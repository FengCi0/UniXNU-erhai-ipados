// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 2 Pro (SM8750 AudioReach ADSP + 6x AW88261 TDM speakers + WCD9390 capture)
// pure-kernel IOAudio2Device bridge metadata for NativeIOA2Audio on iPadOS 27.0.1 (24A446).

#include "ErhaiBoardConfig.h"
#include <stdint.h>

typedef struct ErhaiAudioSpec {
  uint64_t adsp_base;
  uint64_t adsp_size;
  uint32_t sample_rate_hz;
  uint32_t channels;
  uint32_t amp_count;
  uint32_t acoustic_id;
  uint8_t  tdm_pins[4];
} ErhaiAudioSpec;

extern "C" {

void erhai_audio_get_spec(ErhaiAudioSpec *out) {
  if (!out) return;
  out->adsp_base      = ERHAI_ADSP_IMAGE_BASE;
  out->adsp_size      = ERHAI_ADSP_IMAGE_SIZE;
  out->sample_rate_hz = ERHAI_AUDIO_SAMPLE_RATE_HZ;
  out->channels       = 2U;
  out->amp_count      = ERHAI_AUDIO_AMP_COUNT;
  out->acoustic_id    = ERHAI_AUDIO_ACOUSTIC_ID;
  out->tdm_pins[0]    = 121U;
  out->tdm_pins[1]    = 122U;
  out->tdm_pins[2]    = 123U;
  out->tdm_pins[3]    = 124U;
}

} // extern "C"
