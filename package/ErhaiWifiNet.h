/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The worker starts en0 once, after obtaining the station's unicast MAC.
 * Link-up means that the data port is authorized. Link and event delivery
 * can sleep. No radio lock may be held across them. */
int erhai_wifi_net_start(const uint8_t mac[6]);
void erhai_wifi_net_link(bool up, uint64_t bps);
void erhai_wifi_net_input(const uint8_t *frame, uint32_t len);
int erhai_wifi_net_event(uint32_t code, const void *payload, uint32_t length);
/* Number of AF_INET SIOCSIFADDR calls. Does not expose an address or lease. */
uint32_t erhai_wifi_net_ipv4(void);
/* Real DLIL address readiness, independent of the callback counter. */
bool erhai_wifi_net_configured(void);
/* Number of non-root SIOCSA80211 SET calls rejected with EPERM. */
uint32_t erhai_wifi_net_eperm(void);

/* Radio and Apple80211 callbacks. Neither may retain the caller's storage.
 * TX copies the frame into the radio queue before returning a Darwin errno.
 * Both GET and SET may have input bytes. *length is their capacity on entry
 * and the number of valid output bytes on success. Scalar requests use
 * *value with buffer == NULL and *length == 0. */
int erhai_wifi_tx(const uint8_t *frame, uint32_t length);
int erhai_wifi_apple_request(bool set, int32_t type, int32_t *value,
                             uint8_t *buffer, uint32_t *length);

#ifdef __cplusplus
}
#endif
