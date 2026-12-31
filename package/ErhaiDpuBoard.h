// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only XN242 geometry for DpuSurvey. No panel command sequences.
#pragma once
#include "ErhaiBoardConfig.h"
namespace sm8750dpu {
constexpr uint32_t kPanelWidth = ERHAI_PANEL_WIDTH, kPanelHeight = ERHAI_PANEL_HEIGHT;
// Matches the 4 KiB display SMMU windows in the board-generated host model.
constexpr uint32_t kRenderMaxWidth = 4608u, kRenderMaxHeight = 3200u;
constexpr uint32_t kSmmuSlotBytes = 64u << 20;
constexpr uint32_t kSplashStride = kPanelWidth * 4;
constexpr uint64_t kSplash = 0xfc800000ULL, kSplashBytes = 0x2b00000ULL;
struct Mode { unsigned hz, hfp, hsync, hbp, vfp, vsync, vbp; };
constexpr Mode kModes[] = {{120,100,64,128,26,2,230}, {90,420,160,320,26,2,52}};
static_assert(kPanelWidth == 3392 && kPanelHeight == 2400 && kSplashStride == 13568);
static_assert(kSplashStride * kPanelHeight <= kSplashBytes);
}
