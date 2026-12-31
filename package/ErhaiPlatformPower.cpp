// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 platform power & board identity bridge for OnePlus Pad 2 Pro (erhai / OPD2413).
// Satisfies soc/sm8750-common/patches/xnu-12377/sheng-platform-power.patch (`sheng_pmgr_run`)
// and exposes erhai board constants to early XNU diagnostics and power-management probes.

#include "ErhaiBoardConfig.h"
#include <stdint.h>

#ifdef KERNEL
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#endif

typedef struct ErhaiPlatformPowerInfo {
  uint32_t soc_id;
  uint32_t page_bytes;
  uint32_t cpu_count;
  uint32_t e_cores;
  uint32_t p_cores;
  uint32_t fixed_pd_mv;
  uint32_t charge_pump_addr;
  uint32_t charge_pump_irq_gpio;
  uint32_t hall_lid_gpio;
} ErhaiPlatformPowerInfo;

extern "C" {

static volatile uint32_t gErhaiPmgrInitialized = 0;

void erhai_get_platform_power_info(ErhaiPlatformPowerInfo *out) {
  if (!out) return;
  out->soc_id = ERHAI_SOC_ID;
  out->page_bytes = ERHAI_CPU_PAGE_BYTES;
  out->cpu_count = ERHAI_CPU_COUNT;
  out->e_cores = ERHAI_E_CLUSTER_CORES;
  out->p_cores = ERHAI_P_CLUSTER_CORES;
  out->fixed_pd_mv = ERHAI_FIXED_PD_MV;
  out->charge_pump_addr = ERHAI_CHARGE_PUMP_I2C_ADDR;
  out->charge_pump_irq_gpio = ERHAI_CHARGE_PUMP_IRQ_GPIO;
  out->hall_lid_gpio = ERHAI_HALL_LID_GPIO;
}

const char *erhai_board_identity(void) {
  return ERHAI_BOARD_NAME ":" ERHAI_SOC_NAME ":4K:ipados27";
}

void sheng_pmgr_run(void) {
  gErhaiPmgrInitialized = 1U;
#ifdef KERNEL
  printf("erhai: SM8750 platform power online (soc=%u, 4K pages, E=%u/P=%u, PD=%umV, SC8547A@0x%x)\n",
         ERHAI_SOC_ID, ERHAI_E_CLUSTER_CORES, ERHAI_P_CLUSTER_CORES,
         ERHAI_FIXED_PD_MV, ERHAI_CHARGE_PUMP_I2C_ADDR);
#endif
}

uint32_t erhai_pmgr_is_ready(void) {
  return gErhaiPmgrInitialized;
}

} // extern "C"
