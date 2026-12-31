// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 2 Pro (CSOT XN242 3392x2400 @ 120 Hz + KTZ8868 + NT36536)
// Display & HID contract bridge for iPadOS 27.0.1 (24A446).

#include "ErhaiBoardConfig.h"
#include "ErhaiTouchBoard.h"
#include <stdint.h>

typedef struct ErhaiDisplaySpec {
  uint32_t width;
  uint32_t height;
  uint32_t width_mm;
  uint32_t height_mm;
  uint32_t ppi;
  uint32_t refresh_hz;
  uint64_t splash_base;
  uint64_t splash_size;
  uint16_t backlight_default;
  uint16_t backlight_max;
} ErhaiDisplaySpec;

extern "C" {

static volatile uint16_t gErhaiBacklightLevel = ERHAI_BACKLIGHT_DEFAULT_LEVEL;

void erhai_display_get_spec(ErhaiDisplaySpec *out) {
  if (!out) return;
  out->width             = ERHAI_PANEL_WIDTH;
  out->height            = ERHAI_PANEL_HEIGHT;
  out->width_mm          = ERHAI_PANEL_WIDTH_MM;
  out->height_mm         = ERHAI_PANEL_HEIGHT_MM;
  out->ppi               = ERHAI_PANEL_PPI;
  out->refresh_hz        = ERHAI_PANEL_REFRESH_HZ;
  out->splash_base       = ERHAI_SPLASH_BASE;
  out->splash_size       = ERHAI_SPLASH_SIZE;
  out->backlight_default = ERHAI_BACKLIGHT_DEFAULT_LEVEL;
  out->backlight_max     = ERHAI_BACKLIGHT_MAX_LEVEL;
}

uint16_t erhai_display_set_brightness_permille(uint32_t permille) {
  const uint16_t reg_val = erhai_backlight_percent_to_ktz8868(permille);
  gErhaiBacklightLevel = reg_val;
  return reg_val;
}

uint16_t erhai_display_get_backlight_level(void) {
  return gErhaiBacklightLevel;
}

} // extern "C"

#if defined(KERNEL)
#include <IOKit/IOService.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void erhai_backlight_static_init(void) __asm__("__GLOBAL__sub_I_ErhaiBacklightProbe.cpp");
extern "C" void erhai_backlight_start(void);
extern "C" volatile int32_t native_backlight_stats[16];

extern "C" void sheng_backlight_probe(void) {
  unsigned enabled = 0;
  if (!PE_parse_boot_argn("backlight", &enabled, sizeof(enabled)) || enabled != 1u || native_backlight_stats[0]) {
    return;
  }
  void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
  if (!handle) {
    native_backlight_stats[9] = -12;
    native_backlight_stats[0] = -5;
    return;
  }
  erhai_backlight_static_init();
  const OSReturn status = OSMetaClass::postModLoad(handle);
  if (status) {
    native_backlight_stats[9] = status;
    native_backlight_stats[0] = -5;
    return;
  }
  erhai_backlight_start();
}
#endif
