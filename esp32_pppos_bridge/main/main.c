#include <stdio.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/ip4_addr.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "nat_portmap.h"
#include "pppos_bridge.h"
#include "scp_relay.h"
#include "wifi_manager.h"

static const char *TAG = "main";

static SemaphoreHandle_t s_state_lock = NULL;
static volatile bool s_wifi_ready = false;
static uint32_t s_wifi_ip_nbo = 0;
static bool s_ppp_ready = false;
static uint32_t s_ppp_our_ip_nbo = 0;
static uint32_t s_kr260_ip_nbo = 0;

static void update_forwarding_locked(void)
{
#if CONFIG_BRIDGE_SCP_RELAY_PORT
    scp_relay_update(s_wifi_ip_nbo, s_ppp_our_ip_nbo, s_kr260_ip_nbo);
#endif
    if (s_wifi_ready && s_ppp_ready) {
        esp_err_t err = nat_portmap_apply(pppos_bridge_get_netif(),
                                          s_wifi_ip_nbo, s_ppp_our_ip_nbo, s_kr260_ip_nbo);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to apply NAT/portmap rules: %s", esp_err_to_name(err));
            return;
        }

        ip4_addr_t wifi_ip = { .addr = s_wifi_ip_nbo };
        ip4_addr_t kr_ip = { .addr = s_kr260_ip_nbo };
        char wifi_str[16];
        char kr_str[16];
        ip4addr_ntoa_r(&wifi_ip, wifi_str, sizeof(wifi_str));
        ip4addr_ntoa_r(&kr_ip, kr_str, sizeof(kr_str));

#if CONFIG_BRIDGE_FWD_MODE_PORTMAP
        ESP_LOGI(TAG, "=== BRIDGE READY ===");
        ESP_LOGI(TAG, "  SSH : ssh -p %d qnxuser@%s", CONFIG_BRIDGE_FWD_SSH_EXT_PORT, wifi_str);
#if !CONFIG_BRIDGE_SCP_RELAY_PORT
        ESP_LOGI(TAG, "  SCP : scp -P %d <file> qnxuser@%s:/tmp/", CONFIG_BRIDGE_FWD_SSH_EXT_PORT, wifi_str);
#endif
        ESP_LOGI(TAG, "  HTTP: http://%s:%d/", wifi_str, CONFIG_BRIDGE_FWD_HTTP_EXT_PORT);
#if CONFIG_BRIDGE_FWD_ENABLE_EXTRA_PORT
        ESP_LOGI(TAG, "  TCP : %s:%d -> %s:%d", wifi_str, CONFIG_BRIDGE_FWD_EXTRA_EXT_PORT,
                 kr_str, CONFIG_BRIDGE_FWD_EXTRA_INT_PORT);
#endif
#else
        ESP_LOGI(TAG, "=== BRIDGE READY (IP Routing) ===");
        ESP_LOGI(TAG, "  Add route on PC toward %s via %s", kr_str, wifi_str);
        ESP_LOGI(TAG, "  SSH : ssh qnxuser@%s", kr_str);
        ESP_LOGI(TAG, "  HTTP: http://%s/", kr_str);
#endif
    } else {
        nat_portmap_clear();
    }
}

static void on_wifi_ip(bool up, uint32_t ip_nbo)
{
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    if (up && s_wifi_ready && ip_nbo == s_wifi_ip_nbo) {
        xSemaphoreGive(s_state_lock);
        return;
    }
    s_wifi_ready = up;
    s_wifi_ip_nbo = ip_nbo;
    update_forwarding_locked();
    xSemaphoreGive(s_state_lock);
}

static void on_ppp_link(bool up, uint32_t our_ip_nbo, uint32_t peer_ip_nbo)
{
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    /* A repeated IPCP UP notification used to tear down the active relay
     * and remove all port maps even if there was no intervening DOWN. */
    if (up && s_ppp_ready && our_ip_nbo == s_ppp_our_ip_nbo && peer_ip_nbo == s_kr260_ip_nbo) {
        ESP_LOGW(TAG, "Repeated PPP UP with unchanged addresses, keeping active sessions");
        xSemaphoreGive(s_state_lock);
        return;
    }
    s_ppp_ready = up;
    s_ppp_our_ip_nbo = our_ip_nbo;
    s_kr260_ip_nbo = peer_ip_nbo;
    update_forwarding_locked();
    xSemaphoreGive(s_state_lock);
}

static void status_monitor_task(void *arg)
{
    (void)arg;
    pppos_status_t st;
    uint32_t prev_rx = 0;
    uint32_t prev_tx = 0;
    TickType_t last = xTaskGetTickCount();

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        pppos_bridge_get_status(&st);
        TickType_t now = xTaskGetTickCount();
        TickType_t elapsed = now - last;
        last = now;
        if (!elapsed) continue;

        uint32_t rx_delta = st.rx_bytes - prev_rx;
        uint32_t tx_delta = st.tx_bytes - prev_tx;
        prev_rx = st.rx_bytes;
        prev_tx = st.tx_bytes;

#if CONFIG_BRIDGE_SCP_RELAY_PORT
        ESP_LOGI(TAG, "SCP relay TCP %d: %s", CONFIG_BRIDGE_SCP_RELAY_PORT, scp_relay_state());
#endif
        ESP_LOGI(TAG, "Status: Wi-Fi=%s PPP=%s | UART RX=%lu B (%lu B/s) TX=%lu B (%lu B/s)"
                      " | totals: RX_overflow=%lu RX_full=%lu RX_drop=%lu B TX_drop=%lu B",
                 s_wifi_ready ? "UP" : "DOWN",
                 st.connected ? "UP" : "DOWN",
                 (unsigned long)st.rx_bytes, (unsigned long)((uint64_t)rx_delta * configTICK_RATE_HZ / elapsed),
                 (unsigned long)st.tx_bytes, (unsigned long)((uint64_t)tx_delta * configTICK_RATE_HZ / elapsed),
                 (unsigned long)st.rx_overflows, (unsigned long)st.rx_ring_full,
                 (unsigned long)st.rx_drop_bytes, (unsigned long)st.tx_drop_bytes);
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "================================================");
    ESP_LOGI(TAG, "  ESP32 Wi-Fi <-> PPPoS Bridge for KR260 QNX 8.0");
    ESP_LOGI(TAG, "BOOT reset_reason=%d", (int)esp_reset_reason());
#if CONFIG_BRIDGE_SCP_RELAY_PORT
    ESP_LOGI(TAG, "SCP relay enabled: SoftAP TCP %d -> KR260:22", CONFIG_BRIDGE_SCP_RELAY_PORT);
#else
    ESP_LOGW(TAG, "SCP relay disabled in this build (check SoftAP, port mapping and relay port)");
#endif
    ESP_LOGI(TAG, "================================================");

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_state_lock = xSemaphoreCreateMutex();
    configASSERT(s_state_lock != NULL);

    ESP_ERROR_CHECK(wifi_manager_start(on_wifi_ip));
    ESP_ERROR_CHECK(pppos_bridge_start(on_ppp_link));

    xTaskCreate(status_monitor_task, "status_mon", 3072, NULL, 3, NULL);
}
