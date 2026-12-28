#include "pppos_bridge.h"

#include <string.h>
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/init.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "lwip/tcpip.h"
#include "netif/ppp/ppp.h"
#include "netif/ppp/pppapi.h"
#include "netif/ppp/pppos.h"
#include "sdkconfig.h"

static const char *TAG = "pppos_bridge";

#define PPP_EVT_UP         BIT0
#define PPP_EVT_DOWN       BIT1
#define PPP_EVT_RECONNECT  BIT2

#define UART_RX_CHUNK_SIZE 512

static ppp_pcb *s_ppp = NULL;
static struct netif s_ppp_netif;
static EventGroupHandle_t s_evt_group = NULL;
static pppos_link_cb_t s_link_cb = NULL;

static volatile bool s_connected = false;
static volatile uint32_t s_our_ip_nbo = 0;
static volatile uint32_t s_peer_ip_nbo = 0;
static volatile uint32_t s_netmask_nbo = 0;
static volatile uint32_t s_rx_bytes = 0;
static volatile uint32_t s_tx_bytes = 0;

/* Guard callback signature for lwIP 2.1 (u8_t *) vs lwIP 2.2+ (const void *) */
#if (LWIP_VERSION_MAJOR > 2) || ((LWIP_VERSION_MAJOR == 2) && (LWIP_VERSION_MINOR >= 2))
static u32_t pppos_output_cb(ppp_pcb *pcb, const void *data, u32_t len, void *ctx)
#else
static u32_t pppos_output_cb(ppp_pcb *pcb, u8_t *data, u32_t len, void *ctx)
#endif
{
    (void)pcb;
    (void)ctx;

    int written = uart_write_bytes((uart_port_t)CONFIG_BRIDGE_UART_PORT_NUM,
                                   (const char *)data, (size_t)len);
    if (written > 0) {
        s_tx_bytes += (uint32_t)written;
        return (u32_t)written;
    }
    return 0;
}

/* NOTE: Runs inside lwIP tcpip_thread - keep non-blocking! */
static void ppp_status_cb(ppp_pcb *pcb, int err_code, void *ctx)
{
    (void)ctx;
    struct netif *pppif = ppp_netif(pcb);

    switch (err_code) {
    case PPPERR_NONE: {
        ip4_addr_t our_ip, gw_ip, nm_ip;
        ip4_addr_copy(our_ip, *netif_ip4_addr(pppif));
        ip4_addr_copy(gw_ip, *netif_ip4_gw(pppif));
        ip4_addr_copy(nm_ip, *netif_ip4_netmask(pppif));

        s_our_ip_nbo = our_ip.addr;
        s_peer_ip_nbo = gw_ip.addr;
        s_netmask_nbo = nm_ip.addr;
        s_connected = true;

        char our_str[16], gw_str[16], nm_str[16];
        ip4addr_ntoa_r(&our_ip, our_str, sizeof(our_str));
        ip4addr_ntoa_r(&gw_ip, gw_str, sizeof(gw_str));
        ip4addr_ntoa_r(&nm_ip, nm_str, sizeof(nm_str));

        ESP_LOGI(TAG, "PPP connected! ESP32=%s Peer(KR260)=%s Netmask=%s MTU=%u",
                 our_str, gw_str, nm_str, (unsigned)pppif->mtu);

        xEventGroupSetBits(s_evt_group, PPP_EVT_UP);
        break;
    }
    case PPPERR_USER:
        ESP_LOGI(TAG, "PPP stopped by user");
        s_connected = false;
        xEventGroupSetBits(s_evt_group, PPP_EVT_DOWN);
        break;
    case PPPERR_CONNECT:
        ESP_LOGW(TAG, "PPP connection lost (PPPERR_CONNECT)");
        s_connected = false;
        xEventGroupSetBits(s_evt_group, PPP_EVT_DOWN | PPP_EVT_RECONNECT);
        break;
    case PPPERR_PEERDEAD:
        ESP_LOGW(TAG, "PPP peer dead / LCP echo timeout (PPPERR_PEERDEAD)");
        s_connected = false;
        xEventGroupSetBits(s_evt_group, PPP_EVT_DOWN | PPP_EVT_RECONNECT);
        break;
    case PPPERR_PROTOCOL:
        ESP_LOGE(TAG, "PPP protocol negotiation failed (PPPERR_PROTOCOL)");
        s_connected = false;
        xEventGroupSetBits(s_evt_group, PPP_EVT_DOWN | PPP_EVT_RECONNECT);
        break;
    case PPPERR_AUTHFAIL:
        ESP_LOGE(TAG, "PPP authentication failed (PPPERR_AUTHFAIL)");
        s_connected = false;
        xEventGroupSetBits(s_evt_group, PPP_EVT_DOWN | PPP_EVT_RECONNECT);
        break;
    default:
        ESP_LOGW(TAG, "PPP disconnected, err_code=%d", err_code);
        s_connected = false;
        xEventGroupSetBits(s_evt_group, PPP_EVT_DOWN | PPP_EVT_RECONNECT);
        break;
    }
}

static void ppp_uart_rx_task(void *arg)
{
    (void)arg;
    uint8_t rx_buf[UART_RX_CHUNK_SIZE];
    const uart_port_t uart_num = (uart_port_t)CONFIG_BRIDGE_UART_PORT_NUM;

    ESP_LOGI(TAG, "UART RX task started (port=%d, baud=%d, tx=%d, rx=%d, hwfc=%d)",
             CONFIG_BRIDGE_UART_PORT_NUM,
             CONFIG_BRIDGE_UART_BAUDRATE,
             CONFIG_BRIDGE_UART_TX_GPIO,
             CONFIG_BRIDGE_UART_RX_GPIO,
             CONFIG_BRIDGE_UART_HW_FLOWCTRL);

    while (1) {
        int len = uart_read_bytes(uart_num, rx_buf, sizeof(rx_buf), pdMS_TO_TICKS(50));
        if (len > 0) {
            s_rx_bytes += (uint32_t)len;
            if (s_ppp != NULL) {
                pppos_input_tcpip(s_ppp, rx_buf, len);
            }
        }
    }
}

static void ppp_ctrl_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "Starting initial PPPoS negotiation (client mode)...");
    pppapi_connect(s_ppp, 0);

    while (1) {
        EventBits_t bits = xEventGroupWaitBits(
            s_evt_group,
            PPP_EVT_UP | PPP_EVT_DOWN | PPP_EVT_RECONNECT,
            pdTRUE,
            pdFALSE,
            portMAX_DELAY);

        if (bits & PPP_EVT_UP) {
            if (s_link_cb != NULL) {
                s_link_cb(true, s_our_ip_nbo, s_peer_ip_nbo);
            }
        }

        if (bits & PPP_EVT_DOWN) {
            if (s_link_cb != NULL) {
                s_link_cb(false, 0, 0);
            }
        }

        if (bits & PPP_EVT_RECONNECT) {
            ESP_LOGI(TAG, "Reconnecting PPPoS in %d ms...", CONFIG_BRIDGE_PPP_RECONNECT_DELAY_MS);
            vTaskDelay(pdMS_TO_TICKS(CONFIG_BRIDGE_PPP_RECONNECT_DELAY_MS));
            /* Reuse existing pcb to avoid ESP-IDF/lwIP destroy-recreate pitfalls */
            err_t err = pppapi_connect(s_ppp, 0);
            if (err != ERR_OK) {
                ESP_LOGW(TAG, "pppapi_connect returned err=%d, will retry", (int)err);
                xEventGroupSetBits(s_evt_group, PPP_EVT_RECONNECT);
            }
        }
    }
}

static esp_err_t init_uart(void)
{
    const uart_port_t uart_num = (uart_port_t)CONFIG_BRIDGE_UART_PORT_NUM;

    uart_config_t uart_cfg = {
        .baud_rate = CONFIG_BRIDGE_UART_BAUDRATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
#if CONFIG_BRIDGE_UART_HW_FLOWCTRL
        .flow_ctrl = UART_HW_FLOWCTRL_CTS_RTS,
        .rx_flow_ctrl_thresh = 64,
#else
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 0,
#endif
        .source_clk = UART_SCLK_DEFAULT,
    };

    ESP_ERROR_CHECK(uart_driver_install(
        uart_num,
        CONFIG_BRIDGE_UART_RX_BUF_SIZE,
        CONFIG_BRIDGE_UART_TX_BUF_SIZE,
        0,
        NULL,
        0));
    ESP_ERROR_CHECK(uart_param_config(uart_num, &uart_cfg));

#if CONFIG_BRIDGE_UART_HW_FLOWCTRL
    ESP_ERROR_CHECK(uart_set_pin(
        uart_num,
        CONFIG_BRIDGE_UART_TX_GPIO,
        CONFIG_BRIDGE_UART_RX_GPIO,
        CONFIG_BRIDGE_UART_RTS_GPIO,
        CONFIG_BRIDGE_UART_CTS_GPIO));
#else
    ESP_ERROR_CHECK(uart_set_pin(
        uart_num,
        CONFIG_BRIDGE_UART_TX_GPIO,
        CONFIG_BRIDGE_UART_RX_GPIO,
        UART_PIN_NO_CHANGE,
        UART_PIN_NO_CHANGE));
#endif

    uart_flush_input(uart_num);
    return ESP_OK;
}

esp_err_t pppos_bridge_start(pppos_link_cb_t cb)
{
    s_link_cb = cb;

    s_evt_group = xEventGroupCreate();
    if (s_evt_group == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(init_uart());

    s_ppp = pppapi_pppos_create(&s_ppp_netif, pppos_output_cb, ppp_status_cb, NULL);
    if (s_ppp == NULL) {
        ESP_LOGE(TAG, "pppapi_pppos_create failed (is CONFIG_LWIP_PPP_SUPPORT=y?)");
        return ESP_FAIL;
    }

    LOCK_TCPIP_CORE();
#if PPP_AUTH_SUPPORT
    ppp_set_auth(s_ppp, PPPAUTHTYPE_NONE, NULL, NULL);
#endif
    /* Keep Wi-Fi DNS untouched when STA mode is used */
    ppp_set_usepeerdns(s_ppp, 0);
    /* Configure LCP keepalive for automatic recovery after KR260 restart */
    s_ppp->settings.lcp_echo_interval = CONFIG_BRIDGE_PPP_LCP_ECHO_INTERVAL;
    s_ppp->settings.lcp_echo_fails = CONFIG_BRIDGE_PPP_LCP_ECHO_FAILURE;
    UNLOCK_TCPIP_CORE();

    /*
     * Intentionally do NOT call pppapi_set_default(s_ppp):
     * Wi-Fi remains the default route (for STA/Internet), while the peer IP
     * (192.168.10.1) is routed directly over s_ppp_netif.
     */

    xTaskCreate(ppp_uart_rx_task, "ppp_uart_rx", 4096, NULL, 12, NULL);
    xTaskCreate(ppp_ctrl_task, "ppp_ctrl", 4096, NULL, 10, NULL);

    return ESP_OK;
}

void pppos_bridge_get_status(pppos_status_t *out)
{
    if (out == NULL) {
        return;
    }
    out->connected = s_connected;
    out->our_ip_nbo = s_our_ip_nbo;
    out->peer_ip_nbo = s_peer_ip_nbo;
    out->netmask_nbo = s_netmask_nbo;
    out->rx_bytes = s_rx_bytes;
    out->tx_bytes = s_tx_bytes;
}
