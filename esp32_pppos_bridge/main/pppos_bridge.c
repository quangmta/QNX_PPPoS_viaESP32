#include "pppos_bridge.h"

#include <string.h>
#include "sdkconfig.h"
#if CONFIG_BRIDGE_SPI
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "spi_frame.h"
#else
#include "driver/uart.h"
#endif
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

static const char *TAG = "pppos_bridge";

#define PPP_EVT_UP         BIT0
#define PPP_EVT_DOWN       BIT1
#define PPP_EVT_RECONNECT  BIT2

#define UART_EVT_QUEUE_LEN 20
#define UART_RX_CHUNK_SIZE 512
#define UART_TX_CHUNK_SIZE 512

static ppp_pcb *s_ppp = NULL;
static struct netif s_ppp_netif;
static EventGroupHandle_t s_evt_group = NULL;
#if CONFIG_BRIDGE_SPI
static TaskHandle_t s_spi_task;
static spi_device_handle_t s_spi;
static DMA_ATTR uint8_t s_tx_slot[SLOT_BYTES];
static DMA_ATTR uint8_t s_rx_slot[SLOT_BYTES];
#else
static QueueHandle_t s_uart_evt_queue = NULL;
#endif
static StreamBufferHandle_t s_tx_stream = NULL;
static pppos_link_cb_t s_link_cb = NULL;

static volatile bool s_ppp_started = false;
static volatile bool s_connected = false;
static volatile uint32_t s_our_ip_nbo = 0;
static volatile uint32_t s_peer_ip_nbo = 0;
static volatile uint32_t s_netmask_nbo = 0;
static volatile uint32_t s_rx_bytes = 0;
static volatile uint32_t s_tx_bytes = 0;
static volatile uint32_t s_bus_errors = 0;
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

    /* One producer. Never enqueue a partial lwIP output chunk. */
    size_t sent = xStreamBufferSpacesAvailable(s_tx_stream) >= len
                ? xStreamBufferSend(s_tx_stream, data, (size_t)len, 0) : 0;
#if CONFIG_BRIDGE_SPI
    if (sent && s_spi_task) xTaskNotifyGive(s_spi_task);
#endif
    if (sent < (size_t)len) {
        s_tx_drop_bytes += (uint32_t)((size_t)len - sent);
    }
    return (u32_t)sent;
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

#if !CONFIG_BRIDGE_SPI
static void ppp_uart_tx_task(void *arg)
{
    (void)arg;
    uint8_t tx_buf[UART_TX_CHUNK_SIZE];
    const uart_port_t uart_num = (uart_port_t)CONFIG_BRIDGE_UART_PORT_NUM;
    uint32_t last_tx_drops = 0;

    ESP_LOGI(TAG, "UART TX task started (stream_buf=%d B)", CONFIG_BRIDGE_UART_TX_BUF_SIZE);

    while (1) {
        size_t n = xStreamBufferReceive(s_tx_stream, tx_buf, sizeof(tx_buf), pdMS_TO_TICKS(1000));
        if (n > 0) {
            size_t off = 0;
            while (off < n) {
                int written = uart_write_bytes(uart_num, (const char *)(tx_buf + off), n - off);
                if (written < 0) {
                    ESP_LOGE(TAG, "uart_write_bytes failed (%d)", written);
                    break;
                }
                s_tx_bytes += (uint32_t)written;
                off += (size_t)written;
            }
        }

        uint32_t drops = s_tx_drop_bytes;
        if (drops != last_tx_drops) {
            ESP_LOGW(TAG, "TX stream buffer full: dropped +%lu B (total=%lu B)",
                     (unsigned long)(drops - last_tx_drops), (unsigned long)drops);
            last_tx_drops = drops;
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
        if (xQueueReceive(s_uart_evt_queue, &evt, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        switch (evt.type) {
        case UART_DATA: {
            size_t avail = 0;
            if (uart_get_buffered_data_len(uart_num, &avail) != ESP_OK) {
                break;
            }
            while (avail > 0) {
                size_t to_read = (avail > sizeof(rx_buf)) ? sizeof(rx_buf) : avail;
                int len = uart_read_bytes(uart_num, rx_buf, to_read, 0);
                if (len <= 0) {
                    break;
                }
                s_rx_bytes += (uint32_t)len;
                avail = (avail > (size_t)len) ? (avail - (size_t)len) : 0;

                if (s_ppp_started && s_ppp != NULL) {
                    err_t err = pppos_input_tcpip(s_ppp, rx_buf, len);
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
            }
            break;
        }
        case UART_FIFO_OVF:
            s_bus_errors++;
            ESP_LOGW(TAG, "UART hardware FIFO overflow (count=%lu), flushing RX",
                     (unsigned long)s_bus_errors);
            uart_flush_input(uart_num);
            xQueueReset(s_uart_evt_queue);
            break;
        case UART_BUFFER_FULL:
            s_bus_errors++;
            ESP_LOGW(TAG, "UART RX ring buffer full (count=%lu), flushing RX",
                     (unsigned long)s_bus_errors);
            uart_flush_input(uart_num);
            xQueueReset(s_uart_evt_queue);
            break;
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

#endif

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

#if !CONFIG_BRIDGE_SPI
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

#else
static void spi_wakeup(void *arg)
{
    (void)arg;
    BaseType_t wake = pdFALSE;
    if (s_spi_task) vTaskNotifyGiveFromISR(s_spi_task, &wake);
    if (wake) portYIELD_FROM_ISR();
}

static esp_err_t init_spi(void)
{
    const int pins[] = { CONFIG_BRIDGE_SPI_SCLK, CONFIG_BRIDGE_SPI_CS,
        CONFIG_BRIDGE_SPI_MOSI, CONFIG_BRIDGE_SPI_MISO,
        CONFIG_BRIDGE_SPI_DATA_READY, CONFIG_BRIDGE_SPI_RX_READY };
    uint64_t mask = 0;
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); ++i) {
        if (!GPIO_IS_VALID_GPIO(pins[i]) || (i < 3 && !GPIO_IS_VALID_OUTPUT_GPIO(pins[i]))
            || (mask & (1ULL << pins[i]))) return ESP_ERR_INVALID_ARG;
        mask |= 1ULL << pins[i];
    }
    spi_bus_config_t bus = {
        .mosi_io_num = CONFIG_BRIDGE_SPI_MOSI, .miso_io_num = CONFIG_BRIDGE_SPI_MISO,
        .sclk_io_num = CONFIG_BRIDGE_SPI_SCLK, .quadwp_io_num = -1, .quadhd_io_num = -1,
        .max_transfer_sz = SLOT_BYTES,
    };
    spi_device_interface_config_t dev = {
        .mode = 0, .clock_speed_hz = CONFIG_BRIDGE_SPI_MHZ * 1000000,
        .spics_io_num = CONFIG_BRIDGE_SPI_CS, .queue_size = 1,
        .cs_ena_posttrans = 2,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO));
    ESP_ERROR_CHECK(spi_bus_add_device(SPI3_HOST, &dev, &s_spi));
    gpio_config_t ready = {
        .pin_bit_mask = (1ULL << CONFIG_BRIDGE_SPI_DATA_READY) |
                        (1ULL << CONFIG_BRIDGE_SPI_RX_READY),
        .mode = GPIO_MODE_INPUT, .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_POSEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&ready));
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    ESP_ERROR_CHECK(gpio_isr_handler_add(CONFIG_BRIDGE_SPI_DATA_READY, spi_wakeup, NULL));
    ESP_ERROR_CHECK(gpio_isr_handler_add(CONFIG_BRIDGE_SPI_RX_READY, spi_wakeup, NULL));
    ESP_LOGI(TAG, "SPI3 master mode 0, %d MHz, %d B, SCLK=%d MOSI=%d MISO=%d CS=%d DATA_READY=%d RX_READY=%d",
             CONFIG_BRIDGE_SPI_MHZ, SLOT_BYTES, CONFIG_BRIDGE_SPI_SCLK, CONFIG_BRIDGE_SPI_MOSI,
             CONFIG_BRIDGE_SPI_MISO, CONFIG_BRIDGE_SPI_CS, CONFIG_BRIDGE_SPI_DATA_READY,
             CONFIG_BRIDGE_SPI_RX_READY);
    return ESP_OK;
}

static void ppp_spi_task(void *arg)
{
    (void)arg;
    spi_transaction_t tr = {
        .length = SLOT_BYTES * 8, .tx_buffer = s_tx_slot, .rx_buffer = s_rx_slot,
    };
    for (;;) {
        bool can_send = gpio_get_level(CONFIG_BRIDGE_SPI_RX_READY) &&
                        xStreamBufferBytesAvailable(s_tx_stream);
        bool can_read = gpio_get_level(CONFIG_BRIDGE_SPI_DATA_READY);
        if (!s_ppp_started || (!can_send && !can_read)) {
            /* Interrupts reduce latency. Periodic level checks recover a missed edge. */
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20) + 1);
            continue;
        }
        /* Still clock MISO when the FPGA RX FIFO is full. */
        size_t n = can_send ? xStreamBufferReceive(s_tx_stream,
                       s_tx_slot + SLOT_HEADER, SLOT_MAX, 0) : 0;
        slot_seal(s_tx_slot, n);
        esp_err_t err = spi_device_transmit(s_spi, &tr);
        if (err != ESP_OK) {
            s_bus_errors++;
            s_tx_drop_bytes += n;
            ESP_LOGE(TAG, "SPI transfer failed: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(100) + 1);
            continue;
        }
        s_tx_bytes += n;
        int len = slot_decode(s_rx_slot);
        if (len < 0 || (can_read && !len)) {
            if ((++s_bus_errors & 63) == 1)
                ESP_LOGW(TAG, "Invalid SPI slot or stale DATA_READY; check MISO and SCLK");
            vTaskDelay(1);
        } else if (len > 0) {
            if (pppos_input_tcpip(s_ppp, s_rx_slot + SLOT_HEADER, len) == ERR_OK)
                s_rx_bytes += len;
            else
                s_rx_drop_bytes += len;
        }
    }
}
#endif

esp_err_t pppos_bridge_start(pppos_link_cb_t cb)
{
    s_link_cb = cb;

    s_evt_group = xEventGroupCreate();
    if (s_evt_group == NULL) {
        return ESP_ERR_NO_MEM;
    }

#if CONFIG_BRIDGE_SPI
    s_tx_stream = xStreamBufferCreate(CONFIG_BRIDGE_SPI_TX_BUF_SIZE, 1);
#else
    s_tx_stream = xStreamBufferCreate(CONFIG_BRIDGE_UART_TX_BUF_SIZE, 1);
#endif
    if (s_tx_stream == NULL) {
        return ESP_ERR_NO_MEM;
    }

#if CONFIG_BRIDGE_SPI
    ESP_ERROR_CHECK(init_spi());
#else
    ESP_ERROR_CHECK(init_uart());
#endif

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

#if CONFIG_BRIDGE_SPI
    if (xTaskCreate(ppp_spi_task, "ppp_spi", 4096, NULL, 12, &s_spi_task) != pdPASS ||
        xTaskCreate(ppp_ctrl_task, "ppp_ctrl", 4096, NULL, 11, NULL) != pdPASS) {
#else
    if (xTaskCreate(ppp_uart_tx_task, "ppp_uart_tx", 4096, NULL, 12, NULL) != pdPASS ||
        xTaskCreate(ppp_ctrl_task, "ppp_ctrl", 4096, NULL, 11, NULL) != pdPASS ||
        xTaskCreate(ppp_uart_rx_task, "ppp_uart_rx", 4096, NULL, 12, NULL) != pdPASS) {
#endif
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
    out->errors = s_bus_errors;
    out->dropped_bytes = s_rx_drop_bytes + s_tx_drop_bytes;
}

struct netif *pppos_bridge_get_netif(void)
{
    return &s_ppp_netif;
}
