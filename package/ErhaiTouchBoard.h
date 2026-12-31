// SPDX-License-Identifier: BSD-2-Clause-Patent
// Novatek NT36536 touch coordinate normalization, iPadOS 27 Home-bar gesture detection,
// and KTZ8868 11-bit backlight curve helpers for OnePlus Pad 2 Pro (CSOT XN242 3392x2400).
#ifndef ERHAI_TOUCH_BOARD_H
#define ERHAI_TOUCH_BOARD_H

#include <stdint.h>
#include <stdbool.h>
#include "ErhaiBoardConfig.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ErhaiTouchPoint {
  uint8_t  slot;
  uint8_t  active;
  uint16_t x;
  uint16_t y;
  uint16_t pressure;
  uint16_t major;
} ErhaiTouchPoint;

typedef struct ErhaiHomeGestureState {
  bool     tracking;
  uint8_t  slot;
  uint16_t start_x;
  uint16_t start_y;
} ErhaiHomeGestureState;

// Clamp raw NT36536 sensor coordinates to the CSOT XN242 3392x2400 panel active area
// and scale into 16-bit normalized HID digitizer coordinates [0..65535].
static inline void erhai_touch_normalize(uint16_t raw_x, uint16_t raw_y,
                                         uint16_t *out_x, uint16_t *out_y) {
  const uint32_t cx = (raw_x >= ERHAI_PANEL_WIDTH) ? (ERHAI_PANEL_WIDTH - 1U) : raw_x;
  const uint32_t cy = (raw_y >= ERHAI_PANEL_HEIGHT) ? (ERHAI_PANEL_HEIGHT - 1U) : raw_y;
  if (out_x) *out_x = (uint16_t)((cx * 65535ULL) / (ERHAI_PANEL_WIDTH - 1U));
  if (out_y) *out_y = (uint16_t)((cy * 65535ULL) / (ERHAI_PANEL_HEIGHT - 1U));
}

// Detect upward Home-bar swipe originating in the bottom 96 px (~7.7 mm at 315 ppi)
// of the 3392x2400 display; triggers synthetic HID Home pulse when `offline-hid-home=1`.
static inline bool erhai_touch_home_gesture_update(ErhaiHomeGestureState *st,
                                                   const ErhaiTouchPoint *pt) {
  if (!st || !pt) return false;
  const uint16_t edge_band = 96U;
  const uint16_t trigger_dy = 180U;
  if (!pt->active) {
    if (st->tracking && pt->slot == st->slot) {
      st->tracking = false;
    }
    return false;
  }
  if (!st->tracking) {
    if (pt->y >= (ERHAI_PANEL_HEIGHT - edge_band) && pt->y < ERHAI_PANEL_HEIGHT) {
      st->tracking = true;
      st->slot = pt->slot;
      st->start_x = pt->x;
      st->start_y = pt->y;
    }
    return false;
  }
  if (pt->slot != st->slot) return false;
  if (st->start_y > pt->y && (st->start_y - pt->y) >= trigger_dy) {
    st->tracking = false;
    return true;
  }
  return false;
}

// Map iPadOS logical brightness [0..1000] to KTZ8868 11-bit register value [0..2047]
// using a smooth quadratic perceptual curve (0 stays strictly off; 1000 hits 2047).
static inline uint16_t erhai_backlight_percent_to_ktz8868(uint32_t permille) {
  if (permille == 0U) return 0U;
  if (permille >= 1000U) return ERHAI_BACKLIGHT_MAX_LEVEL;
  // Minimum visible floor = 16 (~0.8%) + perceptual quadratic ramp up to 2047.
  const uint64_t scaled = (uint64_t)permille * (uint64_t)permille;
  const uint32_t level = 16U + (uint32_t)((scaled * (ERHAI_BACKLIGHT_MAX_LEVEL - 16U)) / 1000000ULL);
  return (level > ERHAI_BACKLIGHT_MAX_LEVEL) ? ERHAI_BACKLIGHT_MAX_LEVEL : (uint16_t)level;
}

#ifdef __cplusplus
}
#endif

#endif // ERHAI_TOUCH_BOARD_H
