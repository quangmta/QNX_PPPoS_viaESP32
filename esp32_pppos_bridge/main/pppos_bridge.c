#include "pppos_bridge.h"

#include <string.h>
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/stream_buffer.h"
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

#define UART_EVT_QUEUE_LEN 32
#define UART_RX_CHUNK_SIZE 512
#define UART_TX_CHUNK_SIZE 512
#define TX_SMALL_PACKET_RESERVE 512U

static ppp_pcb *s_ppp = NULL;
static struct netif s_ppp_netif;
static EventGroupHandle_t s_evt_group = NULL;
static QueueHandle_t s_uart_evt_queue = NULL;
static StreamBufferHandle_t s_tx_stream = NULL;
static pppos_link_cb_t s_link_cb = NULL;

static volatile bool s_ppp_started = false;
static volatile bool s_connected = false;
static volatile uint32_t s_our_ip_nbo = 0;
static volatile uint32_t s_peer_ip_nbo = 0;
static volatile uint32_t s_netmask_nbo = 0;
static volatile uint32_t s_rx_bytes = 0;
static volatile uint32_t s_tx_bytes = 0;
static volatile uint32_t s_rx_overflows = 0;
static volatile uint32_t s_rx_ring_full = 0;
static volatile uint32_t s_rx_drop_bytes = 0;
static volatile uint32_t s_tx_drop_bytes = 0;

/*
 * Guard callback signature for lwIP 2.1 (u8_t *) vs lwIP 2.2+ (const void *).
 * Runs inside lwIP tcpip_thread - must stay strictly non-blocking!
 */
#if (LWIP_VERSION_MAJOR > 2) || ((LWIP_VERSION_MAJOR == 2) && (LWIP_VERSION_MINOR >= 2))
static u32_t pppos_output_cb(ppp_pcb *pcb, const void *data, u32_t len, void *ctx)
#else
static u32_t pppos_output_cb(ppp_pcb *pcb, u8_t *data, u32_t len, void *ctx)
#endif
{
    (void)pcb;
    (void)ctx;

    if (len == 0 || s_tx_stream == NULL) {
        return 0;
    }

    /* The TCP/IP task is the only writer. Avoid queuing a partial lwIP
     * output chunk on overload: lwIP treats a short write as a failed frame. */
    /* Leave room for short writes (LCP echo, TCP ACKs) during bulk NAPT
     * bursts. This is headroom, not a separate priority queue. */
    size_t reserve = len > TX_SMALL_PACKET_RESERVE ? TX_SMALL_PACKET_RESERVE : 0;
    if (xStreamBufferSpacesAvailable(s_tx_stream) < (size_t)len + reserve) {
        s_tx_drop_bytes += len;
        return 0;
    }
    size_t sent = xStreamBufferSend(s_tx_stream, data, (size_t)len, 0);
    if (sent < (size_t)len) {
        s_tx_drop_bytes += (uint32_t)((size_t)len - sent);
    }
    return (u32_t)sent;
}

/* NOTE: Runs inside lwIP tcpip_thread - keep non-blocking! */
static void ppp_status_cb(ppp_pcb *pcb, int err_code, void *ctx)
{
    static unsigned link_ups;
    (void)ctx;
    struct netif *pppif = ppp_netif(pcb);
    if (err_code != PPPERR_NONE) {
        ESP_LOGW(TAG, "PPP down: error=%d, TX_drop=%lu B, TX queue=%u/%u B",
                 err_code, (unsigned long)s_tx_drop_bytes,
                 (unsigned)xStreamBufferBytesAvailable(s_tx_stream),
                 (unsigned)CONFIG_BRIDGE_PPP_TX_STREAM_SIZE);
    }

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

        ++link_ups;
        ESP_LOGI(TAG, "PPP connected! ESP32=%s Peer(KR260)=%s Netmask=%s MTU=%u link_up_count=%u",
                 our_str, gw_str, nm_str, (unsigned)pppif->mtu, link_ups);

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

static void ppp_uart_tx_task(void *arg)
{
    (void)arg;
    uint8_t tx_buf[UART_TX_CHUNK_SIZE];
    const uart_port_t uart_num = (uart_port_t)CONFIG_BRIDGE_UART_PORT_NUM;
    uint32_t last_tx_drops = 0;
    TickType_t last_drop_log = 0;

    ESP_LOGI(TAG, "UART TX task started (PPP queue=%d B, driver=%d B)",
             CONFIG_BRIDGE_PPP_TX_STREAM_SIZE, CONFIG_BRIDGE_UART_TX_BUF_SIZE);

    while (1) {
        size_t n = xStreamBufferReceive(s_tx_stream, tx_buf, sizeof(tx_buf), pdMS_TO_TICKS(1000));
        if (n > 0) {
            size_t off = 0;
            while (off < n) {
                int written = uart_write_bytes(uart_num, (const char *)(tx_buf + off), n - off);
                if (written <= 0) {
                    ESP_LOGE(TAG, "uart_write_bytes failed (%d)", written);
                    break;
                }
                s_tx_bytes += (uint32_t)written;
                off += (size_t)written;
            }
        }

        uint32_t drops = s_tx_drop_bytes;
        TickType_t now = xTaskGetTickCount();
        if (drops != last_tx_drops && now - last_drop_log >= pdMS_TO_TICKS(1000)) {
            ESP_LOGW(TAG, "TX stream buffer full: dropped +%lu B (total=%lu B)",
                     (unsigned long)(drops - last_tx_drops), (unsigned long)drops);
            last_tx_drops = drops;
            last_drop_log = now;
        }
    }
}

static void ppp_uart_rx_task(void *arg)
{
    (void)arg;
    uint8_t rx_buf[UART_RX_CHUNK_SIZE];
    const uart_port_t uart_num = (uart_port_t)CONFIG_BRIDGE_UART_PORT_NUM;
    uart_event_t evt;
    TickType_t last_drop_log = 0;
    uint32_t last_logged_rx_drops = 0;

#if CONFIG_BRIDGE_UART_HW_FLOWCTRL
    const bool hw_flow_ctrl = true;
#else
    const bool hw_flow_ctrl = false;
#endif
    ESP_LOGI(TAG, "UART RX task started (port=%d, baud=%d, tx=%d, rx=%d, hwfc=%d)",
             CONFIG_BRIDGE_UART_PORT_NUM,
             CONFIG_BRIDGE_UART_BAUDRATE,
             CONFIG_BRIDGE_UART_TX_GPIO,
             CONFIG_BRIDGE_UART_RX_GPIO,
             hw_flow_ctrl);

    while (1) {
        /* Recover even if the ISR could not post its last DATA event. */
        if (xQueueReceive(s_uart_evt_queue, &evt, pdMS_TO_TICKS(20)) != pdTRUE) {
            evt.type = UART_DATA;
        }

        switch (evt.type) {
        case UART_FIFO_OVF:
        case UART_BUFFER_FULL:
        case UART_DATA: {
            /* The ISR resets the hardware FIFO on overrun. Preserve bytes
             * already in the driver ring. Reading also releases its RX stash
             * and re-enables interrupts after UART_BUFFER_FULL. */
            if (evt.type == UART_FIFO_OVF) s_rx_overflows++;
            if (evt.type == UART_BUFFER_FULL) s_rx_ring_full++;
            for (;;) {
                int len = uart_read_bytes(uart_num, rx_buf, sizeof(rx_buf), 0);
                if (len <= 0) {
                    break;
                }
                s_rx_bytes += (uint32_t)len;

                if (s_ppp_started && s_ppp != NULL) {
                    err_t err = pppos_input_tcpip(s_ppp, rx_buf, len);
                    if (err == ERR_MEM) {
                        /* lwIP did not accept this chunk. Retry once in order. */
                        vTaskDelay(1);
                        err = pppos_input_tcpip(s_ppp, rx_buf, len);
                    }
                    if (err != ERR_OK) {
                        s_rx_drop_bytes += (uint32_t)len;
                        TickType_t now = xTaskGetTickCount();
                        if ((now - last_drop_log) >= pdMS_TO_TICKS(1000)) {
                            uint32_t drops = s_rx_drop_bytes;
                            ESP_LOGW(TAG, "pppos_input_tcpip err=%d: dropped +%lu B (total=%lu B)",
                                     (int)err,
                                     (unsigned long)(drops - last_logged_rx_drops),
                                     (unsigned long)drops);
                            last_logged_rx_drops = drops;
                            last_drop_log = now;
                        }
                    }
                }
                if ((size_t)len < sizeof(rx_buf)) break;
            }
            break;
        }
        case UART_PARITY_ERR:
            ESP_LOGW(TAG, "UART parity error");
            break;
        case UART_FRAME_ERR:
            ESP_LOGW(TAG, "UART frame error");
            break;
        default:
            break;
        }
    }
}

static void ppp_ctrl_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "Starting initial PPPoS negotiation (client mode)...");
    err_t init_err = pppapi_connect(s_ppp, 0);
    if (init_err == ERR_OK) {
        s_ppp_started = true;
    } else {
        ESP_LOGW(TAG, "Initial pppapi_connect returned err=%d, will retry", (int)init_err);
        xEventGroupSetBits(s_evt_group, PPP_EVT_RECONNECT);
    }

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
            if (err == ERR_OK) {
                s_ppp_started = true;
            } else {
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
        UART_EVT_QUEUE_LEN,
        &s_uart_evt_queue,
        0));
    ESP_ERROR_CHECK(uart_param_config(uart_num, &uart_cfg));
    /* Leave 48 bytes of ISR headroom on the ESP32's 128-byte FIFO.
     * Deliver the last bytes of short ACKs after two idle symbols. */
    ESP_ERROR_CHECK(uart_set_rx_full_threshold(uart_num, 80));
    ESP_ERROR_CHECK(uart_set_rx_timeout(uart_num, 2));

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
    if (s_uart_evt_queue != NULL) {
        xQueueReset(s_uart_evt_queue);
    }
    return ESP_OK;
}

esp_err_t pppos_bridge_start(pppos_link_cb_t cb)
{
    s_link_cb = cb;

    s_evt_group = xEventGroupCreate();
    if (s_evt_group == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_tx_stream = xStreamBufferCreate(CONFIG_BRIDGE_PPP_TX_STREAM_SIZE, 1);
    if (s_tx_stream == NULL) {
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

    /* Create TX and control tasks before RX task; RX also gates on s_ppp_started */
    /* Drain into the driver's TX ring even during a sustained TCP/IP burst.
     * Only the UART task can block on the serial driver. */
    if (xTaskCreate(ppp_uart_tx_task, "ppp_uart_tx", 4096, NULL, 19, NULL) != pdPASS ||
        xTaskCreate(ppp_ctrl_task, "ppp_ctrl", 4096, NULL, 11, NULL) != pdPASS ||
        xTaskCreate(ppp_uart_rx_task, "ppp_uart_rx", 4096, NULL, 12, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create PPPoS FreeRTOS tasks");
        return ESP_ERR_NO_MEM;
    }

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
    out->rx_overflows = s_rx_overflows;
    out->rx_ring_full = s_rx_ring_full;
    out->rx_drop_bytes = s_rx_drop_bytes;
    out->tx_drop_bytes = s_tx_drop_bytes;
    out->tx_queued_bytes = s_tx_stream ? (uint32_t)xStreamBufferBytesAvailable(s_tx_stream) : 0;
}

struct netif *pppos_bridge_get_netif(void)
{
    return &s_ppp_netif;
}
