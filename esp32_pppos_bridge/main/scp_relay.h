#pragma once

#include <stdint.h>
#include "sdkconfig.h"

#if CONFIG_BRIDGE_SCP_RELAY_PORT
/* Call from the serialized link state callback. Addresses are in network order.
 * A zero address stops the listener and any existing session. */
void scp_relay_update(uint32_t wifi_ip, uint32_t ppp_ip, uint32_t peer_ip);
const char *scp_relay_state(void);
#endif
