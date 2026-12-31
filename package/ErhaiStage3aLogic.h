// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, host-testable Stage 3A input/backlight helper logic for OnePlus Pad 2 Pro
// (erhai / OPD2413, SM8750) running native iPadOS 27.0.1 (24A446, 4K).
#ifndef ERHAI_STAGE3A_LOGIC_H
#define ERHAI_STAGE3A_LOGIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

namespace erhai_stage3a {

// NativeHidInput.cpp (UniXNU/ShengHidInput d2830921) scales producer coordinates
// from [0..30479] x [0..20319] into 0..32767 HID digitizer coordinates.
static constexpr uint32_t kHidAxisMaxX = 30479u;
static constexpr uint32_t kHidAxisMaxY = 20319u;

// NT36536 CSOT XN242 physical sensor axes (drivers/ErhaiBoard/touch/ErhaiBoard.h):
// controller X is the 2400 short edge (inverted), controller Y is the 3392 long edge.
static constexpr uint32_t kNtSensorWidth12 = 2400u;
static constexpr uint32_t kNtSensorHeight12 = 3392u;
static constexpr uint32_t kNtSensorWidth16 = 24000u;
static constexpr uint32_t kNtSensorHeight16 = 33920u;

struct TouchContacts {
    unsigned count = 0;
    int ids[10] = {};
    int xs[10] = {};
    int ys[10] = {};
};

// Per touch worker. Notify the governor on the leading edge, then refresh
// its 300 ms window sparingly, without slowing down HID report delivery.
struct TouchGpuHint {
    uint64_t lastNs = 0;
    static constexpr uint64_t intervalNs = 64000000;
    bool due(unsigned contacts, bool wasDown, bool dark, uint64_t nowNs) {
        if (!contacts || dark) return false;
        if (wasDown && nowNs - lastNs < intervalNs) return false;
        lastNs = nowNs;
        return true;
    }
};

inline bool ntFrameChecksumOk(const uint8_t *frame, size_t len)
{
    if (!frame || len < 65u) return false;
    uint8_t sum = 0;
    for (unsigned i = 0; i < 65u; ++i) sum = uint8_t(sum + frame[i]);
    return sum == 0u;
}

// Decodes a verified 65-byte NT36536 touch frame into NativeHidInput landscape
// coordinates ([0..30479] x [0..20319]). Matches both drivers/ErhaiBoard/touch/Nt36536.cpp
// (landscape panel_x = y, panel_y = width - 1 - x) and UniXNU-erhai ErhaiTouchFirmware.inc.
inline TouchContacts decodeNt36536Frame(const uint8_t frame[65], bool wide)
{
    TouchContacts out{};
    const uint32_t maxX = wide ? kNtSensorWidth16 : kNtSensorWidth12;
    const uint32_t maxY = wide ? kNtSensorHeight16 : kNtSensorHeight12;
    uint32_t seenMask = 0;
    for (unsigned slot = 0; slot < 10u; ++slot) {
        const uint8_t *p = frame + slot * 6u;
        const unsigned id = unsigned(p[0]) >> 3;
        const unsigned state = unsigned(p[0]) & 7u;
        if (!id || id > 10u || (state != 1u && state != 2u) || (seenMask & (1u << id))) {
            continue;
        }
        const uint32_t x = wide ? ((uint32_t(p[1]) << 8) | uint32_t(p[2]))
                                : ((uint32_t(p[1]) << 4) | (uint32_t(p[3]) >> 4));
        const uint32_t y = wide ? ((uint32_t(p[3]) << 8) | uint32_t(p[4]))
                                : ((uint32_t(p[2]) << 4) | (uint32_t(p[3]) & 0x0fu));
        if (x >= maxX || y >= maxY) continue;
        seenMask |= 1u << id;
        out.xs[out.count] = int((uint64_t(y) * uint64_t(kHidAxisMaxX)) / uint64_t(maxY - 1u));
        out.ys[out.count] = int((uint64_t(maxX - 1u - x) * uint64_t(kHidAxisMaxY)) / uint64_t(maxX - 1u));
        out.ids[out.count] = int(id);
        ++out.count;
    }
    return out;
}

// Consumer Control report 2 bitmask for NativeHidInput (bit 0 = Home, 1 = Power, 2 = Vol+, 3 = Vol-).
static constexpr uint8_t kReportPower = 1u << 1;
static constexpr uint8_t kReportVolUp = 1u << 2;
static constexpr uint8_t kReportVolDown = 1u << 3;
static constexpr uint8_t kReportKeysAll = kReportPower | kReportVolUp | kReportVolDown;

// OPD2413 PMIC INT_RT_STS (0x10) decoding:
// PON (PPID 0x013): bit 0x80 = Power (active-high), bit 0x40 = Volume Up (active-high).
// PM8550 GPIO6 (PPID 0x18d): bit 0x01 = Volume Down (active-low).
inline uint8_t decodeErhaiButtons(uint8_t ponRtSts, uint8_t gpioRtSts)
{
    uint8_t mask = 0;
    if (ponRtSts & 0x80u) mask |= kReportPower;
    if (ponRtSts & 0x40u) mask |= kReportVolUp;
    if ((gpioRtSts & 0x01u) == 0u) mask |= kReportVolDown;
    return mask;
}

// 32 ms software debounce with boot-held-key arming guard (matches ErhaiButtons/Buttons.h).
struct ButtonDebounce {
    static constexpr uint32_t kDebounceMs = 32u;
    uint8_t candidate = 0;
    uint8_t stable = 0;
    uint8_t armed = 0;
    bool primed = false;
    bool settled = false;
    uint64_t sinceMs = 0;

    uint8_t update(bool valid, uint8_t rawMask, uint64_t nowMs)
    {
        const uint8_t keys = valid ? uint8_t(rawMask & kReportKeysAll) : 0u;
        if (!primed || keys != candidate || nowMs < sinceMs) {
            candidate = keys;
            sinceMs = nowMs;
            primed = true;
        } else if (nowMs - sinceMs >= kDebounceMs) {
            stable = candidate;
            settled = true;
        }
        if (settled) armed |= uint8_t(~stable & kReportKeysAll);
        return uint8_t(stable & armed);
    }

    bool busy() const { return candidate != 0u || stable != 0u || !settled; }
};

// Backlight level/nits helper for iPadOS 27 CoreBrightness (signed 16.16 nits <-> 11-bit KTZ8868).
template <typename CalPoint>
inline unsigned nearestCalIndex(const CalPoint *panel, unsigned minIdx, unsigned lastIdx,
                                uint32_t value, bool byCode)
{
    auto at = [panel, byCode](unsigned idx) -> uint32_t {
        return byCode ? uint32_t(panel[idx].code) : uint32_t(panel[idx].nits);
    };
    if (value <= at(minIdx)) return minIdx;
    if (value >= at(lastIdx)) return lastIdx;
    unsigned lo = minIdx, hi = lastIdx;
    while (hi - lo > 1u) {
        const unsigned mid = lo + (hi - lo) / 2u;
        if (at(mid) < value) lo = mid;
        else hi = mid;
    }
    return (value - at(lo) <= at(hi) - value) ? lo : hi;
}

inline uint32_t fixed1616ToMilliNits(uint32_t fixed)
{
    return uint32_t((uint64_t(fixed) * 1000ULL + 32768ULL) >> 16);
}

}  // namespace erhai_stage3a

#endif  // ERHAI_STAGE3A_LOGIC_H
