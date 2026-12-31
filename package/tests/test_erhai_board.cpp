// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host C++20 unit test suite for OnePlus Pad 2 Pro (erhai / OPD2413) board integration:
// verifies hardware constants, SM8750 UFS/SMMU alignment, Adreno 830 NativeMetal ABI v2 contract,
// NT36536 touch scaling & Home-bar gesture detection, KTZ8868 backlight curve, and audio/power bridges.

#include <cassert>
#include <cstdio>
#include <cstring>

#include "../ErhaiBoardConfig.h"
#include "../ErhaiTouchBoard.h"
#include "../../drivers/ShengUfs/GccUfs.h"

extern "C" {
struct ErhaiPlatformPowerInfo {
  uint32_t soc_id, page_bytes, cpu_count, e_cores, p_cores;
  uint32_t fixed_pd_mv, charge_pump_addr, charge_pump_irq_gpio, hall_lid_gpio;
};
struct ErhaiGpuPlatformSpec {
  uint32_t chip_id, soc_id, open_type, stat_magic;
  uint64_t gpu_base, gpu_size, gmu_base, gmu_size, smmu_base, smmu_size, gmem_base, gmem_bytes;
};
struct ErhaiDisplaySpec {
  uint32_t width, height, width_mm, height_mm, ppi, refresh_hz;
  uint64_t splash_base, splash_size;
  uint16_t backlight_default, backlight_max;
};
struct ErhaiAudioSpec {
  uint64_t adsp_base, adsp_size;
  uint32_t sample_rate_hz, channels, amp_count, acoustic_id;
  uint8_t  tdm_pins[4];
};
void erhai_get_platform_power_info(ErhaiPlatformPowerInfo *out);
const char *erhai_board_identity(void);
void sheng_pmgr_run(void);
uint32_t erhai_pmgr_is_ready(void);
void erhai_gpu_get_platform_spec(ErhaiGpuPlatformSpec *out);
bool erhai_gpu_matches_a830(uint32_t chip_id, uint32_t open_type);
void erhai_display_get_spec(ErhaiDisplaySpec *out);
uint16_t erhai_display_set_brightness_permille(uint32_t permille);
uint16_t erhai_display_get_backlight_level(void);
void erhai_audio_get_spec(ErhaiAudioSpec *out);
}

int main() {
  // 1. Platform power & SM8750 4K page topology
  ErhaiPlatformPowerInfo pwr{};
  erhai_get_platform_power_info(&pwr);
  assert(pwr.soc_id == 618U);
  assert(pwr.page_bytes == 4096U);
  assert(pwr.cpu_count == 8U && pwr.e_cores == 6U && pwr.p_cores == 2U);
  assert(pwr.fixed_pd_mv == 9000U && pwr.charge_pump_addr == 0x6FU && pwr.hall_lid_gpio == 97U);
  assert(std::strstr(erhai_board_identity(), "erhai:") != nullptr);
  assert(std::strstr(erhai_board_identity(), ":4K:ipados27") != nullptr);
  assert(erhai_pmgr_is_ready() == 0U);
  sheng_pmgr_run();
  assert(erhai_pmgr_is_ready() == 1U);

  // 2. SM8750 UFS register parity between ErhaiBoardConfig.h and ShengUfs/GccUfs.h
  assert(ERHAI_UFS_HC_BASE == UFS_HC_BASE && ERHAI_UFS_HC_SIZE == UFS_HC_SIZE);
  assert(ERHAI_APPS_SMMU_BASE == UFS_SMMU_BASE && ERHAI_APPS_SMMU_SIZE == UFS_SMMU_SIZE);
  assert(UFS_SMMU_SIZE == 0x100000U); // 1 MiB SM8750 apps_smmu window
  assert(GCC_UFS_PHY_AHB_ENABLE == 0x77028 && GCC_UFS_PHY_UNIPRO_CORE_ENABLE == 0x7706c);
  assert(GCC_AGGRE_UFS_PHY_AXI_ENABLE == 0x770f0);
  assert(ERHAI_UFS_STREAM_ID == UFS_STREAM_ID && ERHAI_UFS_SPI == UFS_IRQ_SPI);

  // 3. OPD2413 512 GB GPT partition geometry & splash inside low 4 GiB identity block
  assert(ERHAI_OPD2413_USERDATA_FIRST == ERHAI_OPD2413_SUPER_LAST_LBA + 1ULL);
  assert(ERHAI_OPD2413_USERDATA_FIRST < ERHAI_LAST_USABLE_LBA_512G);
  assert(ERHAI_LAST_USABLE_LBA_512G < ERHAI_DISK_SECTORS_512G);
  const uint64_t userdata_bytes = (ERHAI_LAST_USABLE_LBA_512G - ERHAI_OPD2413_USERDATA_FIRST + 1ULL) * ERHAI_LBA_BYTES;
  assert(userdata_bytes > (450ULL << 30)); // >450 GiB available on 512 GB OPD2413
  // Splash (0xfc800000..0xff300000) must sit inside ShengUfs's 0x80000000..0xffffffff identity range
  assert(ERHAI_SPLASH_BASE >= 0x80000000ULL && (ERHAI_SPLASH_BASE + ERHAI_SPLASH_SIZE) <= 0x100000000ULL);

  // 4. Adreno 830 NativeMetal ABI v2 contract
  ErhaiGpuPlatformSpec gpu{};
  erhai_gpu_get_platform_spec(&gpu);
  assert(gpu.chip_id == 0x44050001U && gpu.open_type == 0x4147U && gpu.stat_magic == 0x53544154U);
  assert(gpu.gpu_base == 0x3D00000ULL && gpu.gmu_base == 0x3D37000ULL && gpu.smmu_base == 0x3DA0000ULL);
  assert(gpu.gmem_bytes == 0xC00000ULL); // 12 MiB GMEM
  assert(erhai_gpu_matches_a830(0x44050000U, 0x4147U));
  assert(erhai_gpu_matches_a830(0x44050001U, 0x4147U));
  assert(!erhai_gpu_matches_a830(0x43050a01U, 0x4147U)); // Reject Adreno 740
  assert(!erhai_gpu_matches_a830(0x44050001U, 0x0000U)); // Reject legacy non-direct open type

  // 5. CSOT XN242 display & KTZ8868 backlight curve
  ErhaiDisplaySpec disp{};
  erhai_display_get_spec(&disp);
  assert(disp.width == 3392U && disp.height == 2400U && disp.ppi == 315U && disp.refresh_hz == 120U);
  assert(erhai_display_get_backlight_level() == ERHAI_BACKLIGHT_DEFAULT_LEVEL);
  assert(erhai_display_set_brightness_permille(0U) == 0U);
  const uint16_t low = erhai_display_set_brightness_permille(100U);
  const uint16_t mid = erhai_display_set_brightness_permille(500U);
  const uint16_t full = erhai_display_set_brightness_permille(1000U);
  assert(low > 0U && low < mid && mid < full && full == ERHAI_BACKLIGHT_MAX_LEVEL);
  assert(erhai_display_set_brightness_permille(1500U) == ERHAI_BACKLIGHT_MAX_LEVEL);

  // 6. Novatek NT36536 touch coordinate normalization & iPadOS 27 Home-bar swipe
  uint16_t nx = 0, ny = 0;
  erhai_touch_normalize(0, 0, &nx, &ny);
  assert(nx == 0 && ny == 0);
  erhai_touch_normalize(ERHAI_PANEL_WIDTH - 1U, ERHAI_PANEL_HEIGHT - 1U, &nx, &ny);
  assert(nx == 65535U && ny == 65535U);
  erhai_touch_normalize(9999U, 9999U, &nx, &ny); // Out-of-bounds clamped safely
  assert(nx == 65535U && ny == 65535U);

  ErhaiHomeGestureState gs{};
  // Mid-screen drag must NOT trigger Home
  ErhaiTouchPoint mid_start{0, 1, 1600, 1200, 50, 10};
  ErhaiTouchPoint mid_up{0, 1, 1600, 900, 50, 10};
  assert(!erhai_touch_home_gesture_update(&gs, &mid_start));
  assert(!erhai_touch_home_gesture_update(&gs, &mid_up));
  // Bottom-edge upward swipe (>=180 px) MUST trigger Home once
  ErhaiTouchPoint edge_start{1, 1, 1700, 2370, 60, 12};
  ErhaiTouchPoint edge_move1{1, 1, 1700, 2250, 60, 12};
  ErhaiTouchPoint edge_move2{1, 1, 1700, 2150, 60, 12};
  assert(!erhai_touch_home_gesture_update(&gs, &edge_start));
  assert(!erhai_touch_home_gesture_update(&gs, &edge_move1));
  assert(erhai_touch_home_gesture_update(&gs, &edge_move2));
  assert(!gs.tracking);

  // 7. AudioReach + AW88261 bridge spec
  ErhaiAudioSpec aud{};
  erhai_audio_get_spec(&aud);
  assert(aud.adsp_base == 0x9EE00000ULL && aud.sample_rate_hz == 48000U);
  assert(aud.amp_count == 6U && aud.acoustic_id == 2029U && aud.tdm_pins[0] == 121U && aud.tdm_pins[3] == 124U);

  std::puts("PASS: erhai board integration (SM8750 power/UFS/SMMU, OPD2413 512G GPT, A830 NativeMetal ABI v2, XN242/KTZ8868, NT36536 Home gesture, AudioReach)");
  return 0;
}
