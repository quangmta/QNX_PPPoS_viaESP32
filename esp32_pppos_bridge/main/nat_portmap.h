#ifndef NAT_PORTMAP_H
#define NAT_PORTMAP_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

struct netif;

/**
 * Enable NAPT on the PPP interface and install TCP port forwards from
 * ESP32 Wi-Fi IP -> KR260 PPP IP (SSH, HTTP, and optional extra port).
 * In pure IP routing mode (CONFIG_BRIDGE_FWD_MODE_IP_FORWARD), this is a no-op.
 */
esp_err_t nat_portmap_apply(struct netif *ppp_netif, uint32_t wifi_ip_nbo,
                            uint32_t ppp_our_ip_nbo, uint32_t kr260_ip_nbo);

/**
 * Remove previously installed port mappings and disable NAPT on the PPP interface.
 */
void nat_portmap_clear(void);

#ifdef __cplusplus
}
#endif

#endif /* NAT_PORTMAP_H */
