#include "wifi_manager.h"

#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "sdkconfig.h"

static const char *TAG = "wifi_mgr";

static esp_netif_t *s_wifi_netif = NULL;
static wifi_ip_cb_t s_ip_cb = NULL;
static bool s_wifi_up = false;
static uint32_t s_wifi_ip_nbo = 0;

#if CONFIG_BRIDGE_WIFI_MODE_STA
static int s_sta_retries = 0;
#endif

static void notify_ip_change(bool up, uint32_t ip_nbo)
{
    s_wifi_up = up;
    s_wifi_ip_nbo = up ? ip_nbo : 0;
    if (s_ip_cb != NULL) {
        s_ip_cb(s_wifi_up, s_wifi_ip_nbo);
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;

#if CONFIG_BRIDGE_WIFI_MODE_AP
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_START) {
        esp_netif_ip_info_t ip_info;
        if (esp_netif_get_ip_info(s_wifi_netif, &ip_info) == ESP_OK) {
            ESP_LOGI(TAG, "SoftAP started. SSID=%s IP=" IPSTR,
                     CONFIG_BRIDGE_AP_SSID, IP2STR(&ip_info.ip));
            notify_ip_change(true, ip_info.ip.addr);
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *evt = (wifi_event_ap_staconnected_t *)event_data;
        ESP_LOGI(TAG, "Wi-Fi client connected (AID=%d, MAC=%02x:%02x:%02x:%02x:%02x:%02x)",
                 evt->aid,
                 evt->mac[0], evt->mac[1], evt->mac[2],
                 evt->mac[3], evt->mac[4], evt->mac[5]);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *evt = (wifi_event_ap_stadisconnected_t *)event_data;
        ESP_LOGI(TAG, "Wi-Fi client disconnected (AID=%d, MAC=%02x:%02x:%02x:%02x:%02x:%02x)",
                 evt->aid,
                 evt->mac[0], evt->mac[1], evt->mac[2],
                 evt->mac[3], evt->mac[4], evt->mac[5]);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STOP) {
        ESP_LOGW(TAG, "SoftAP stopped");
        notify_ip_change(false, 0);
    }
#elif CONFIG_BRIDGE_WIFI_MODE_STA
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "Connecting to Wi-Fi SSID=%s ...", CONFIG_BRIDGE_STA_SSID);
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        notify_ip_change(false, 0);
        if (CONFIG_BRIDGE_STA_MAX_RETRY == 0 || s_sta_retries < CONFIG_BRIDGE_STA_MAX_RETRY) {
            s_sta_retries++;
            ESP_LOGW(TAG, "STA disconnected, retrying (%d)...", s_sta_retries);
            esp_wifi_connect();
        } else {
            ESP_LOGE(TAG, "STA failed to reconnect after %d attempts", s_sta_retries);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)event_data;
        s_sta_retries = 0;
        ESP_LOGI(TAG, "STA got IP=" IPSTR " GW=" IPSTR,
                 IP2STR(&evt->ip_info.ip), IP2STR(&evt->ip_info.gw));
        notify_ip_change(true, evt->ip_info.ip.addr);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_LOST_IP) {
        ESP_LOGW(TAG, "STA lost IP (DHCP lease expired or renewed)");
        notify_ip_change(false, 0);
    }
#endif
}

esp_err_t wifi_manager_start(wifi_ip_cb_t cb)
{
    s_ip_cb = cb;

#if CONFIG_BRIDGE_WIFI_MODE_AP
    s_wifi_netif = esp_netif_create_default_wifi_ap();
#else
    s_wifi_netif = esp_netif_create_default_wifi_sta();
#endif
    if (s_wifi_netif == NULL) {
        ESP_LOGE(TAG, "Failed to create Wi-Fi netif");
        return ESP_FAIL;
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
#if CONFIG_BRIDGE_WIFI_MODE_STA
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_LOST_IP, &wifi_event_handler, NULL, NULL));
#endif

    wifi_config_t wifi_cfg;
    memset(&wifi_cfg, 0, sizeof(wifi_cfg));

#if CONFIG_BRIDGE_WIFI_MODE_AP
    size_t raw_ssid_len = strlen(CONFIG_BRIDGE_AP_SSID);
    if (raw_ssid_len == 0) {
        ESP_LOGE(TAG, "CONFIG_BRIDGE_AP_SSID must not be empty");
        return ESP_ERR_INVALID_ARG;
    }
    if (raw_ssid_len >= sizeof(wifi_cfg.ap.ssid)) {
        ESP_LOGW(TAG, "CONFIG_BRIDGE_AP_SSID exceeds %u bytes, truncating",
                 (unsigned)(sizeof(wifi_cfg.ap.ssid) - 1));
    }
    strlcpy((char *)wifi_cfg.ap.ssid, CONFIG_BRIDGE_AP_SSID, sizeof(wifi_cfg.ap.ssid));
    wifi_cfg.ap.ssid_len = (uint8_t)strlen((char *)wifi_cfg.ap.ssid);
    wifi_cfg.ap.channel = CONFIG_BRIDGE_AP_CHANNEL;
    wifi_cfg.ap.max_connection = CONFIG_BRIDGE_AP_MAX_CONN;

    size_t pass_len = strlen(CONFIG_BRIDGE_AP_PASSWORD);
    if (pass_len == 0) {
        wifi_cfg.ap.authmode = WIFI_AUTH_OPEN;
    } else if (pass_len < 8 || pass_len >= sizeof(wifi_cfg.ap.password)) {
        ESP_LOGE(TAG, "Invalid CONFIG_BRIDGE_AP_PASSWORD length (%u): must be 0 (Open) or 8..%u chars (WPA2-PSK)",
                 (unsigned)pass_len, (unsigned)(sizeof(wifi_cfg.ap.password) - 1));
        return ESP_ERR_INVALID_ARG;
    } else {
        strlcpy((char *)wifi_cfg.ap.password, CONFIG_BRIDGE_AP_PASSWORD,
                sizeof(wifi_cfg.ap.password));
        wifi_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_cfg));
#else
    strlcpy((char *)wifi_cfg.sta.ssid, CONFIG_BRIDGE_STA_SSID, sizeof(wifi_cfg.sta.ssid));
    strlcpy((char *)wifi_cfg.sta.password, CONFIG_BRIDGE_STA_PASSWORD,
            sizeof(wifi_cfg.sta.password));
    /* Allow Open when no password is set, or WPA/WPA2/WPA3 when a password is configured */
    wifi_cfg.sta.threshold.authmode = (CONFIG_BRIDGE_STA_PASSWORD[0] == '\0')
                                      ? WIFI_AUTH_OPEN
                                      : WIFI_AUTH_WPA_PSK;
    wifi_cfg.sta.pmf_cfg.capable = true;
    wifi_cfg.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
#endif

    ESP_ERROR_CHECK(esp_wifi_start());
    /* Disable Wi-Fi modem sleep to keep interactive SSH latency low */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    return ESP_OK;
}

bool wifi_manager_get_ip(uint32_t *out_ip_nbo)
{
    if (out_ip_nbo != NULL) {
        *out_ip_nbo = s_wifi_ip_nbo;
    }
    return s_wifi_up;
}
