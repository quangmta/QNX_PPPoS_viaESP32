#ifndef WIFI_MANAGER_H
#define WIFI_MANAGER_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Callback invoked when the ESP32 Wi-Fi IPv4 address becomes available
 * (or is lost, in which case up=false and ip_nbo=0).
 *
 * @param up      true when Wi-Fi interface has an active IPv4 address
 * @param ip_nbo  IPv4 address in network byte order
 */
typedef void (*wifi_ip_cb_t)(bool up, uint32_t ip_nbo);

esp_err_t wifi_manager_start(wifi_ip_cb_t cb);
bool wifi_manager_get_ip(uint32_t *out_ip_nbo);

#ifdef __cplusplus
}
#endif

#endif /* WIFI_MANAGER_H */
