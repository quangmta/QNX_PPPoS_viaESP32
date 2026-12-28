#include "nat_portmap.h"

#include "esp_log.h"
#include "lwip/ip4_addr.h"
#include "lwip/lwip_napt.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"
#include "sdkconfig.h"

static const char *TAG = "nat_portmap";

#if CONFIG_BRIDGE_FWD_MODE_PORTMAP
static bool s_napt_active = false;
static uint32_t s_napt_ppp_ip_nbo = 0;

static void add_tcp_forward(uint32_t ext_ip_nbo, uint16_t ext_port,
                            uint32_t dst_ip_nbo, uint16_t dst_port,
                            const char *label)
{
    ip4_addr_t ext_ip = { .addr = ext_ip_nbo };
    ip4_addr_t dst_ip = { .addr = dst_ip_nbo };
    char ext_str[16];
    char dst_str[16];

    ip4addr_ntoa_r(&ext_ip, ext_str, sizeof(ext_str));
    ip4addr_ntoa_r(&dst_ip, dst_str, sizeof(dst_str));

    u8_t ok = ip_portmap_add((u8_t)IPPROTO_TCP, ext_ip_nbo, ext_port, dst_ip_nbo, dst_port);
    if (ok) {
        ESP_LOGI(TAG, "Port map [%s]: %s:%u -> %s:%u (TCP)",
                 label, ext_str, ext_port, dst_str, dst_port);
    } else {
        ESP_LOGE(TAG, "Failed to add port map [%s]: %s:%u -> %s:%u",
                 label, ext_str, ext_port, dst_str, dst_port);
    }
}
#endif

esp_err_t nat_portmap_apply(uint32_t wifi_ip_nbo, uint32_t ppp_our_ip_nbo, uint32_t kr260_ip_nbo)
{
#if CONFIG_BRIDGE_FWD_MODE_PORTMAP
    if (wifi_ip_nbo == 0 || ppp_our_ip_nbo == 0 || kr260_ip_nbo == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    nat_portmap_clear();

    LOCK_TCPIP_CORE();
    /*
     * In esp-lwip, NAPT must be enabled on the interface facing the "hidden"
     * target network (here: PPPoS toward KR260). Inbound connections arriving
     * on Wi-Fi match portmap entries and are forwarded to KR260; replies coming
     * back on the PPP interface are rewritten back to the ESP32 Wi-Fi IP.
     */
    ip_napt_enable(ppp_our_ip_nbo, 1);
    s_napt_active = true;
    s_napt_ppp_ip_nbo = ppp_our_ip_nbo;

    add_tcp_forward(wifi_ip_nbo, (uint16_t)CONFIG_BRIDGE_FWD_SSH_EXT_PORT,
                    kr260_ip_nbo, 22, "SSH/SCP");

    add_tcp_forward(wifi_ip_nbo, (uint16_t)CONFIG_BRIDGE_FWD_HTTP_EXT_PORT,
                    kr260_ip_nbo, (uint16_t)CONFIG_BRIDGE_FWD_HTTP_INT_PORT, "HTTP");

#if CONFIG_BRIDGE_FWD_ENABLE_EXTRA_PORT
    add_tcp_forward(wifi_ip_nbo, (uint16_t)CONFIG_BRIDGE_FWD_EXTRA_EXT_PORT,
                    kr260_ip_nbo, (uint16_t)CONFIG_BRIDGE_FWD_EXTRA_INT_PORT, "EXTRA");
#endif
    UNLOCK_TCPIP_CORE();

    return ESP_OK;
#else
    (void)wifi_ip_nbo;
    (void)ppp_our_ip_nbo;
    (void)kr260_ip_nbo;
    ip4_addr_t kr_ip = { .addr = kr260_ip_nbo };
    ESP_LOGI(TAG, "Pure IP routing mode active (CONFIG_LWIP_IP_FORWARD=y). "
                  "Add static route on PC toward %s via ESP32 Wi-Fi IP.",
             ip4addr_ntoa(&kr_ip));
    return ESP_OK;
#endif
}

void nat_portmap_clear(void)
{
#if CONFIG_BRIDGE_FWD_MODE_PORTMAP
    if (!s_napt_active) {
        return;
    }

    LOCK_TCPIP_CORE();
    ip_portmap_remove((u8_t)IPPROTO_TCP, (uint16_t)CONFIG_BRIDGE_FWD_SSH_EXT_PORT);
    ip_portmap_remove((u8_t)IPPROTO_TCP, (uint16_t)CONFIG_BRIDGE_FWD_HTTP_EXT_PORT);
#if CONFIG_BRIDGE_FWD_ENABLE_EXTRA_PORT
    ip_portmap_remove((u8_t)IPPROTO_TCP, (uint16_t)CONFIG_BRIDGE_FWD_EXTRA_EXT_PORT);
#endif
    ip_napt_enable(s_napt_ppp_ip_nbo, 0);
    s_napt_active = false;
    s_napt_ppp_ip_nbo = 0;
    UNLOCK_TCPIP_CORE();

    ESP_LOGI(TAG, "Cleared NAPT & port mappings");
#endif
}
