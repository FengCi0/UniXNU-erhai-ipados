// SPDX-License-Identifier: BSD-2-Clause-Patent
// Static iPadOS 27 (24A446) entry points for OPD2413 dual SC8547A + WCD939x USBSS charge pumps.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif
// mode: 0 disabled, 1 PPS-only (no D+/D- switch or IRQ), 2 full SUPERVOOC 67 W + PPS 31.5 W.
void erhai_pump_start(unsigned mode);
void erhai_pump_prepare_shutdown(void);
int erhai_pump_snapshot(char *dst, unsigned bytes);
#ifdef __cplusplus
}
#endif
