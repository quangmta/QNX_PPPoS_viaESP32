#ifndef PPPOS_BRIDGE_H
#define PPPOS_BRIDGE_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool connected;
    uint32_t our_ip_nbo;     /* ESP32 PPP IP (e.g. 192.168.10.2) */
    uint32_t peer_ip_nbo;    /* KR260 PPP IP (e.g. 192.168.10.1) */
    uint32_t netmask_nbo;
    uint32_t rx_bytes;
    uint32_t tx_bytes;
    uint32_t rx_overflows;
    uint32_t rx_ring_full;
    uint32_t rx_drop_bytes;
    uint32_t tx_drop_bytes;
    uint32_t tx_queued_bytes;
} pppos_status_t;

/**
 * Callback invoked from a dedicated FreeRTOS task (NOT tcpip_thread)
 * whenever the PPP link transitions between up and down.
 */
typedef void (*pppos_link_cb_t)(bool up, uint32_t our_ip_nbo, uint32_t peer_ip_nbo);

struct netif;

esp_err_t pppos_bridge_start(pppos_link_cb_t cb);
void pppos_bridge_get_status(pppos_status_t *out);
struct netif *pppos_bridge_get_netif(void);

#ifdef __cplusplus
}
#endif

#endif /* PPPOS_BRIDGE_H */
