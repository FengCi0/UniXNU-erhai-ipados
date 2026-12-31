// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 tables adapted from Sm8750Gpu/board/Sm8750GpuBoard.cpp.
#pragma once
#include "Adreno830Board.h"
#include "erhai/ErhaiGpuInputs.h"
#include "erhai/StockFirmware.h"
#include <string.h>

namespace erhai_gpu {
constexpr uint32_t poolMiB(uint64_t memory)
{
  // Account for the window XNU actually owns. Leave room for wired UFS and display buffers.
  const uint64_t mib = memory >> 20;
  return mib >= 12288 ? 1536 : mib >= 6144 ? 1024 : mib >= 4096 ? 768 : 512;
}

static_assert(SM8750_GPU_IRQ_SMMU_CB_COUNT == 4 && SM8750_GPU_DDR_KBPS_COUNT <= 255 && SM8750_GPU_CNOC_LEVELS_COUNT == 2 &&
                  SM8750_GPU_GMU_KHZ_COUNT == 2 && SM8750_GPU_GMU_VLVL_COUNT == 2 && SM8750_GPU_BIN_COUNT == Adreno830BinCount &&
                  SM8750_GPU_WINDOW_LLCC_COUNT == Adreno830LlccWindows,
              "generated table sizes match Adreno830Board");
static_assert(SM8750_GPU_BIN0_COUNT <= Adreno830LevelMax && SM8750_GPU_BIN1_COUNT <= Adreno830LevelMax &&
                  SM8750_GPU_BIN2_COUNT <= Adreno830LevelMax && SM8750_GPU_BIN3_COUNT <= Adreno830LevelMax &&
                  SM8750_GPU_BIN4_COUNT <= Adreno830LevelMax && SM8750_GPU_BIN5_COUNT <= Adreno830LevelMax &&
                  SM8750_GPU_COMMON_LEVEL_COUNT <= SM8750_GPU_BIN0_COUNT,
              "power-level bins fit the driver's tables");
inline constexpr uint32_t ddrKbps[] = SM8750_GPU_DDR_KBPS;
inline constexpr Adreno830Level bin0[] = SM8750_GPU_BIN0_LEVELS, bin1[] = SM8750_GPU_BIN1_LEVELS, bin2[] = SM8750_GPU_BIN2_LEVELS,
                     bin3[] = SM8750_GPU_BIN3_LEVELS, bin4[] = SM8750_GPU_BIN4_LEVELS, bin5[] = SM8750_GPU_BIN5_LEVELS;
inline constexpr const Adreno830Level *binLevels[Adreno830BinCount] = {bin0, bin1, bin2, bin3, bin4, bin5};
inline constexpr uint8_t binCounts[Adreno830BinCount] = {SM8750_GPU_BIN0_COUNT, SM8750_GPU_BIN1_COUNT, SM8750_GPU_BIN2_COUNT,
                                              SM8750_GPU_BIN3_COUNT, SM8750_GPU_BIN4_COUNT, SM8750_GPU_BIN5_COUNT};
inline constexpr uint32_t socIds[] = SM8750_GPU_SOC_IDS;

inline void fillBoard(Adreno830Board *b, uint64_t memory)
{
  *b = {};
  b->magic = Adreno830BoardMagic;
  b->version = Adreno830BoardVersion;
  b->gpu = SM8750_GPU_WINDOW_GPU;
  b->rscc = SM8750_GPU_WINDOW_RSCC;
  b->cx_dbgc = SM8750_GPU_WINDOW_CX_DBGC;
  b->cx_misc = SM8750_GPU_WINDOW_CX_MISC;
  b->gmu = SM8750_GPU_WINDOW_GMU;
  b->gmu_ao = SM8750_GPU_WINDOW_GMU_AO;
  b->gpucc = SM8750_GPU_WINDOW_GPUCC;
  b->gcc = SM8750_GPU_WINDOW_GCC;
  b->smmu = SM8750_GPU_WINDOW_SMMU;
  b->cmd_db = SM8750_GPU_WINDOW_CMD_DB;
  b->smem = SM8750_GPU_WINDOW_SMEM;
  b->zap = SM8750_GPU_WINDOW_ZAP;
  b->qfprom = SM8750_GPU_WINDOW_QFPROM;
  b->rsc_drv2 = SM8750_GPU_WINDOW_RSC_DRV2;
  b->aoss_msgram = SM8750_GPU_WINDOW_AOSS_MSGRAM;
  b->ipcc = SM8750_GPU_WINDOW_IPCC;
  b->tsens_tm = SM8750_GPU_WINDOW_TSENS_TM;
  const Adreno830Window llcc[] = SM8750_GPU_WINDOW_LLCC;
  for (unsigned i = 0; i < Adreno830LlccWindows; ++i) b->llcc[i] = llcc[i];
  b->chip_id = SM8750_GPU_CHIP_ID;
  b->soc_id = SM8750_GPU_SOC_ID;
  b->irq_gpu = SM8750_GPU_IRQ_GPU;
  b->irq_cx_host = SM8750_GPU_IRQ_CX_HOST;
  b->irq_hfi = SM8750_GPU_IRQ_HFI;
  b->irq_gmu = SM8750_GPU_IRQ_GMU;
  b->irq_smmu_global = SM8750_GPU_IRQ_SMMU_GLOBAL;
  const uint32_t banks[] = SM8750_GPU_IRQ_SMMU_CB;
  for (unsigned i = 0; i < 4; ++i) b->irq_smmu_cb[i] = banks[i];
  b->irq_scm_waitq = SM8750_GPU_IRQ_SCM_WAITQ;
  b->sid_gpu = SM8750_GPU_SID_GPU;
  b->sid_lpac = SM8750_GPU_SID_LPAC;
  b->sid_gmu = SM8750_GPU_SID_GMU;
  // Context policy of the driver's ARCHITECTURE 4.5.4 (as the 13T): GPU on CB0 through stream-match slot 0 (LPAC slot 3), GMU on CB2
  // through slot 1; the driver moves to the next free slot when a preferred one is taken.
  b->slot_gpu = 0;
  b->slot_lpac = 3;
  b->slot_gmu = 1;
  b->cb_gpu = 0;
  b->cb_gmu = 2;
  b->smmu_actlr = SM8750_GPU_SMMU_ACTLR_DT;
  b->pool_mib = poolMiB(memory);
  b->qfprom_speedbin_offset = SM8750_GPU_QFPROM_SPEEDBIN_OFFSET;
  b->speedbin_bits = SM8750_GPU_SPEEDBIN_BITS;
  const uint32_t speed[] = SM8750_GPU_BIN_SPEED, skuCount[] = SM8750_GPU_BIN_SKU_COUNT, sku[][Adreno830BinSkus] = SM8750_GPU_BIN_SKU,
                 initial[] = SM8750_GPU_BIN_INITIAL;
  for (unsigned i = 0; i < Adreno830BinCount; ++i) {
    b->levels[i] = binLevels[i];
    b->level_count[i] = binCounts[i];
    b->initial_level[i] = uint8_t(initial[i]);
    b->bin_speed[i] = speed[i];
    b->bin_sku_count[i] = skuCount[i];
    for (unsigned k = 0; k < Adreno830BinSkus; ++k) b->bin_sku[i][k] = sku[i][k];
  }
  b->common_level_count = SM8750_GPU_COMMON_LEVEL_COUNT;
  b->ddr_kbps = ddrKbps;
  b->ddr_levels = uint8_t(SM8750_GPU_DDR_KBPS_COUNT);
  const uint32_t cnoc[] = SM8750_GPU_CNOC_LEVELS, gmuKhz[] = SM8750_GPU_GMU_KHZ, gmuVlvl[] = SM8750_GPU_GMU_VLVL;
  for (unsigned i = 0; i < 2; ++i) {
    b->cnoc_levels[i] = cnoc[i];
    b->gmu_khz[i] = gmuKhz[i];
    b->gmu_vlvl[i] = gmuVlvl[i];
  }
  b->ubwc_mode = SM8750_GPU_UBWC_MODE;
  b->min_access_length = SM8750_GPU_MIN_ACCESS_LENGTH;
  b->highest_bank_bit = 16;   // Gen8 constant (the driver's ARCHITECTURE 3.2 D, 4.14.3), not a DT value
}

inline bool supportedSoc(uint32_t id)
{
  for (auto candidate : socIds) if (candidate == id) return true;
  return false;
}

inline bool bindImage(Adreno830Firmware &dest, unsigned index, const uint8_t *data, uint64_t size)
{
  if (index >= sizeof(kFiles)/sizeof(kFiles[0]) || !data || size != kFiles[index].length) return false;
  dest.bytes = data;
  dest.length = size;
  memcpy(dest.sha256, kFiles[index].digest, sizeof(dest.sha256));
  return true; // S0 recomputes all four digests before power-up.
}

struct Arguments {
  unsigned level;
  bool (*read)(const char *, uint32_t *);
};

inline bool knob(void *cookie, const char *name, uint32_t *value)
{
  auto &args = *static_cast<Arguments *>(cookie);
  // All pagani-* names in Adreno830KnobTable have a same-length sm8750-* spelling.
  char key[48] = "sm8750-";
  const size_t length = strlen(name);
  if (length >= sizeof(key) || strncmp(name, "pagani-", 7)) return false;
  memcpy(key + 7, name + 7, length - 6);
  if (args.level == 1 && !strcmp(key,"sm8750-gpu-stop")) {
    *value = 0;
    return true;
  }
  if (args.read(key, value)) return true;
  if (!strcmp(key,"sm8750-gpu-dcvs") && args.read("gpu-dcvs", value)) return true;
  if (!strcmp(key,"sm8750-gpu-speedbin") || !strcmp(key,"sm8750-gpu-acd") || !strcmp(key,"sm8750-gpu-irq")) {
    *value = 1;
    return true;
  }
  if (!strcmp(key,"sm8750-gpu-trace") || !strcmp(key,"sm8750-gpu-status")) {
    *value = 0;
    return true;
  }
  return false;
}
} // namespace erhai_gpu
