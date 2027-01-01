// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Sm8750AdspContract.h"

#ifdef __cplusplus
extern "C" {
#endif
void erhai_battery_start(Sm8750AdspChannel *channel);
void erhai_battery_link(int up);
void erhai_battery_receive(const uint8_t *bytes, uint32_t size);
void erhai_battery_transport_lost(void);
void erhai_battery_prepare_shutdown(void);
int erhai_battery_snapshot(char *dst, unsigned bytes);
int erhai_charge_snapshot(char *dst, unsigned bytes);
int erhai_battery_external(void);
int erhai_battery_data_allowed(void);
#ifdef __cplusplus
}
#endif
