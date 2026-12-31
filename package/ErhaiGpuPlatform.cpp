// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adreno 830 (SM8750, chip_id 0x44050001) NativeMetal ABI v2 platform contract bridge
// connecting Sm8750Gpu (soc/sm8750-common/kits/Sm8750Platform/gpu/Sm8750Gpu) with
// UniXNU's iPadOS 27.0.1 (24A446) IOKit sandbox grant and NativeMetal-A830 (a830-direct).

#include "ErhaiBoardConfig.h"
#include <stdint.h>
#include <stdbool.h>

typedef struct ErhaiGpuPlatformSpec {
  uint32_t chip_id;
  uint32_t soc_id;
  uint32_t open_type;
  uint32_t stat_magic;
  uint64_t gpu_base;
  uint64_t gpu_size;
  uint64_t gmu_base;
  uint64_t gmu_size;
  uint64_t smmu_base;
  uint64_t smmu_size;
  uint64_t gmem_base;
  uint64_t gmem_bytes;
} ErhaiGpuPlatformSpec;

extern "C" {

void erhai_gpu_get_platform_spec(ErhaiGpuPlatformSpec *out) {
  if (!out) return;
  out->chip_id    = ERHAI_GPU_CHIP_ID;
  out->soc_id     = ERHAI_SOC_ID;
  out->open_type  = ERHAI_NATIVEMETAL_OPEN_TYPE;
  out->stat_magic = ERHAI_NATIVEMETAL_STAT_MAGIC;
  out->gpu_base   = ERHAI_GPU_BASE;
  out->gpu_size   = ERHAI_GPU_SIZE;
  out->gmu_base   = ERHAI_GMU_BASE;
  out->gmu_size   = ERHAI_GMU_SIZE;
  out->smmu_base  = ERHAI_GPU_SMMU_BASE;
  out->smmu_size  = ERHAI_GPU_SMMU_SIZE;
  out->gmem_base  = ERHAI_GPU_GMEM_BASE;
  out->gmem_bytes = ERHAI_GPU_GMEM_BYTES;
}

bool erhai_gpu_matches_a830(uint32_t chip_id, uint32_t open_type) {
  const bool known_chip = (chip_id == 0x44050000U || chip_id == 0x44050001U);
  return known_chip && (open_type == ERHAI_NATIVEMETAL_OPEN_TYPE);
}

// Weak fallback for zzzz-sheng-ipados27-bringup.patch `native_kobj_map_grant` when
// built with erhai_ipados27_bringup_defconfig (CONFIG_XNU_NATIVE_ADRENO=n).
// Overridden automatically by Sm8750Gpu when libErhaiAdreno830.a is force-loaded.
__attribute__((weak))
int native_adreno_connect_granted(void *obj) {
  (void)obj;
  return 0;
}

// Weak fallback for SM8750 shared SPMI arbiter v7 spinlock words (Sm8750Spmi.h::Sm8750SpmiWords,
// 56 bytes, 8-byte aligned) when built with erhai_ipados27_bringup_defconfig (ERHAI_GPU_STUB_ONLY=1).
// Overridden automatically by Sm8750Gpu.cpp's strong `sm8750_spmi_words` in full Adreno 830 builds.
typedef struct ErhaiSpmiWordsCompat {
  volatile uint32_t owner;
  volatile uint32_t depth;
  volatile uint64_t holder;
  volatile uint32_t takes, contended, nested, taken_over;
  volatile uint32_t wait_max_us, hold_max_us, last_waiter, last_holder;
  volatile uint64_t wait_total_us;
} ErhaiSpmiWordsCompat;

__attribute__((weak))
ErhaiSpmiWordsCompat sm8750_spmi_words = {};

} // extern "C"
