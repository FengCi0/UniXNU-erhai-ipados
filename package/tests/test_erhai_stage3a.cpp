// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host C++20 unit test suite for Stage 3A real interactive drivers on OnePlus Pad 2 Pro
// (erhai / OPD2413, SM8750) running native iPadOS 27.0.1 (24A446, 4K):
//   - Novatek NT36536 65-byte frame checksum, 16-bit/12-bit decode, OPD2413 landscape mapping,
//     and NativeHidInput bottom-edge Home-bar swipe threshold verification
//   - TouchSpiTiming & ErhaiTouchWake recovery/boot signature checks
//   - SM8750 SPMI button decode (Power/Vol+/Vol-), 32 ms debounce, boot-held-key arming guard,
//     and Sm8750SpmiWords layout parity with ErhaiGpuPlatform weak fallback
//   - Dual KTZ8868 build-generated 2048-point calibration table, CoreBrightness nits lookup,
//     and BacklightLogic syncLamps state machine
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "ErhaiBoard.h"
#include "ErhaiTouchWake.h"
#include "TouchSpiTiming.h"
#include "ErhaiStage3aLogic.h"
#include "ErhaiBacklightBoard.h"
#include "BacklightLogic.h"
#include "Sm8750Spmi.h"

namespace {

// Must match ErhaiGpuPlatform.cpp's weak fallback struct byte-for-byte.
struct ErhaiSpmiWordsCompatCheck {
    volatile uint32_t owner;
    volatile uint32_t depth;
    volatile uint64_t holder;
    volatile uint32_t takes, contended, nested, taken_over;
    volatile uint32_t wait_max_us, hold_max_us, last_waiter, last_holder;
    volatile uint64_t wait_total_us;
};

static_assert(sizeof(ErhaiSpmiWordsCompatCheck) == sizeof(Sm8750SpmiWords),
              "ErhaiGpuPlatform weak sm8750_spmi_words size must match Sm8750SpmiWords");
static_assert(alignof(ErhaiSpmiWordsCompatCheck) == alignof(Sm8750SpmiWords),
              "ErhaiGpuPlatform weak sm8750_spmi_words alignment must match Sm8750SpmiWords");
static_assert(offsetof(ErhaiSpmiWordsCompatCheck, owner) == offsetof(Sm8750SpmiWords, owner));
static_assert(offsetof(ErhaiSpmiWordsCompatCheck, holder) == offsetof(Sm8750SpmiWords, holder));
static_assert(offsetof(ErhaiSpmiWordsCompatCheck, wait_total_us) == offsetof(Sm8750SpmiWords, wait_total_us));

void finalizeChecksum(uint8_t frame[65]) {
    uint8_t sum = 0;
    for (unsigned i = 0; i < 64u; ++i) sum = uint8_t(sum + frame[i]);
    frame[64] = uint8_t(-sum);
}

void packWideContact(uint8_t frame[65], unsigned slot, unsigned id, unsigned state, uint16_t x, uint16_t y) {
    uint8_t *p = frame + slot * 6u;
    p[0] = uint8_t((id << 3) | (state & 7u));
    p[1] = uint8_t(x >> 8);
    p[2] = uint8_t(x & 0xffu);
    p[3] = uint8_t(y >> 8);
    p[4] = uint8_t(y & 0xffu);
    p[5] = 0x20u;
}

void pack12BitContact(uint8_t frame[65], unsigned slot, unsigned id, unsigned state, uint16_t x, uint16_t y) {
    uint8_t *p = frame + slot * 6u;
    p[0] = uint8_t((id << 3) | (state & 7u));
    p[1] = uint8_t((x >> 4) & 0xffu);
    p[2] = uint8_t((y >> 4) & 0xffu);
    p[3] = uint8_t(((x & 0x0fu) << 4) | (y & 0x0fu));
    p[4] = 0x10u;
    p[5] = 0x20u;
}

// Mirrors UniXNU/ShengHidInput NativeHidInput.cpp edge threshold math (kEdgeY = 1548 in 0..65536).
uint32_t nativeHidFixedY(int ys) {
    const uint32_t hidY = uint32_t((uint64_t(ys) * 32767ULL) / 20320ULL);
    return uint32_t((uint64_t(hidY) * 65536ULL) / 32767ULL);
}

void testNt36536Frames() {
    uint8_t frame[65]{};
    // Four corners in 16-bit (wide) mode:
    // Top-left: sensor x=23999, y=0 -> HID (0, 0)
    packWideContact(frame, 0, 1, 1, 23999u, 0u);
    // Top-right: sensor x=23999, y=33919 -> HID (30479, 0)
    packWideContact(frame, 1, 2, 2, 23999u, 33919u);
    // Bottom-left: sensor x=0, y=0 -> HID (0, 20319)
    packWideContact(frame, 2, 3, 1, 0u, 0u);
    // Bottom-right: sensor x=0, y=33919 -> HID (30479, 20319)
    packWideContact(frame, 3, 4, 2, 0u, 33919u);
    // Duplicate ID 1 must be ignored; state=3 (lift) must be ignored; out-of-bounds ignored.
    packWideContact(frame, 4, 1, 2, 12000u, 12000u);
    packWideContact(frame, 5, 5, 3, 12000u, 12000u);
    packWideContact(frame, 6, 6, 1, 24000u, 1000u);
    finalizeChecksum(frame);

    assert(erhai_stage3a::ntFrameChecksumOk(frame, sizeof(frame)));
    assert(!erhai_stage3a::ntFrameChecksumOk(frame, 64u));
    frame[10] ^= 1u;
    assert(!erhai_stage3a::ntFrameChecksumOk(frame, sizeof(frame)));
    frame[10] ^= 1u;

    const auto c = erhai_stage3a::decodeNt36536Frame(frame, true);
    assert(c.count == 4u);
    assert(c.ids[0] == 1 && c.xs[0] == 0 && c.ys[0] == 0);
    assert(c.ids[1] == 2 && c.xs[1] == 30479 && c.ys[1] == 0);
    assert(c.ids[2] == 3 && c.xs[2] == 0 && c.ys[2] == 20319);
    assert(c.ids[3] == 4 && c.xs[3] == 30479 && c.ys[3] == 20319);

    // Bottom-edge Home-bar touch (30 px above bottom bezel, center X -> sensor x=300, y=16960).
    // Must exceed NativeHidInput's bottom edge threshold (65536 - 1548 = 63988) for Lock Screen unlock.
    uint8_t homeFrame[65]{};
    packWideContact(homeFrame, 0, 1, 1, 300u, 16960u);
    finalizeChecksum(homeFrame);
    const auto hc = erhai_stage3a::decodeNt36536Frame(homeFrame, true);
    assert(hc.count == 1u);
    assert(hc.xs[0] > 14000 && hc.xs[0] < 16500);
    assert(nativeHidFixedY(hc.ys[0]) > (65536u - 1548u));

    // Mid-screen touch must NOT trigger bottom edge threshold.
    uint8_t midFrame[65]{};
    packWideContact(midFrame, 0, 1, 1, 12000u, 16960u);
    finalizeChecksum(midFrame);
    const auto mc = erhai_stage3a::decodeNt36536Frame(midFrame, true);
    assert(mc.count == 1u);
    assert(nativeHidFixedY(mc.ys[0]) < (65536u - 1548u));

    // 12-bit mode (wide=false) check.
    uint8_t f12[65]{};
    pack12BitContact(f12, 0, 7, 1, 0u, 3391u);
    pack12BitContact(f12, 1, 8, 2, 2399u, 0u);
    finalizeChecksum(f12);
    assert(erhai_stage3a::ntFrameChecksumOk(f12, sizeof(f12)));
    const auto c12 = erhai_stage3a::decodeNt36536Frame(f12, false);
    assert(c12.count == 2u);
    assert(c12.ids[0] == 7 && c12.xs[0] == 30479 && c12.ys[0] == 20319);
    assert(c12.ids[1] == 8 && c12.xs[1] == 0 && c12.ys[1] == 0);

    // Recovery frame (6x 0x77) + SPI timing + firmware pin parity.
    const uint8_t rec[6] = {0x77, 0x77, 0x77, 0x77, 0x77, 0x77};
    assert(erhaitouch::isRecoveryFrame(rec, sizeof(rec)));
    assert(erhaitouch::bootSignatureOk(0xa0u, 0x25u, 0xdau));
    assert(!erhaitouch::bootSignatureOk(0xa0u, 0x25u, 0x00u));
    assert(erhaitouch::spiHalfCycleTicks(19200000ULL, erhai::spiMaxHz) == 2ULL);
    assert(erhai::imageSize == 258048u);
    assert(erhai::digest[0] == 0x3eu && erhai::digest[31] == 0x2bu);
}

void testSpmiButtons() {
    using namespace erhai_stage3a;
    // Idle: PON=0x00, GPIO6=0x01 (active-low released).
    assert(decodeErhaiButtons(0x00u, 0x01u) == 0u);
    // Power pressed (PON bit 7).
    assert(decodeErhaiButtons(0x80u, 0x01u) == kReportPower);
    // Volume Up pressed (PON bit 6).
    assert(decodeErhaiButtons(0x40u, 0x01u) == kReportVolUp);
    // Volume Down pressed (GPIO6 bit 0 LOW).
    assert(decodeErhaiButtons(0x00u, 0x00u) == kReportVolDown);
    // All three simultaneously.
    assert(decodeErhaiButtons(0xc0u, 0x00u) == kReportKeysAll);

    // Debounce + boot-held-key arming guard:
    // Suppose Power is held at boot (t=0..50 ms): must NEVER report Power until released first!
    ButtonDebounce db{};
    assert(db.update(true, kReportPower, 0u) == 0u);
    assert(db.update(true, kReportPower, 40u) == 0u);
    // Release Power -> settles at 80 ms, arming Power.
    assert(db.update(true, 0u, 50u) == 0u);
    assert(db.update(true, 0u, 85u) == 0u);
    // Glitch (< 32 ms) must be ignored.
    assert(db.update(true, kReportPower, 100u) == 0u);
    assert(db.update(true, kReportPower, 120u) == 0u);
    assert(db.update(true, 0u, 125u) == 0u);
    // Deliberate press (>= 32 ms) reports Power.
    assert(db.update(true, kReportPower, 200u) == 0u);
    assert(db.update(true, kReportPower, 232u) == kReportPower);
    // Bus fault longer than 32 ms releases safely instead of sticking key down.
    assert(db.update(false, kReportPower, 300u) == kReportPower);
    assert(db.update(false, kReportPower, 335u) == 0u);
}

struct FakeKtzIo {
    uint8_t regs[2][0x20]{};
    bool read(unsigned i, uint8_t reg, uint8_t &v) {
        if (i >= 2u || reg >= 0x20u) return false;
        v = regs[i][reg];
        return true;
    }
    bool write(unsigned i, uint8_t reg, uint8_t v) {
        if (i >= 2u || reg >= 0x20u) return false;
        regs[i][reg] = v;
        return true;
    }
};

void testBacklightCalibrationAndSync() {
    assert(kTlmm == 0x0f100000ULL);
    assert(kPins[0][0] == 64u && kPins[0][1] == 65u);
    assert(kPins[1][0] == 12u && kPins[1][1] == 13u);
    assert(kAddress == 0x11u);
    assert(kSinks == 0x37u);
    assert(kLastLevel == 2047u);
    assert(kBootLevel == 913u);

    // Table monotonicity across all 2048 points.
    for (unsigned i = 1u; i <= kLastLevel; ++i) {
        assert(kPanel[i].nits >= kPanel[i - 1u].nits);
        assert(kPanel[i].code >= kPanel[i - 1u].code);
    }
    assert(kPanel[kLastLevel].code == 2047u);
    assert(erhai_stage3a::nearestCalIndex(kPanel, kMinLevel, kLastLevel, 0u, true) == kMinLevel);
    assert(erhai_stage3a::nearestCalIndex(kPanel, kMinLevel, kLastLevel, 2047u, true) == kLastLevel);
    const unsigned bootIdx = erhai_stage3a::nearestCalIndex(kPanel, kMinLevel, kLastLevel, kPanel[kBootLevel].nits, false);
    assert(kPanel[bootIdx].nits == kPanel[kBootLevel].nits);
    assert(erhai_stage3a::fixed1616ToMilliNits(140u << 16) == 140000u);

    // Dual KTZ8868 syncLamps bring-up from cold/off -> 913 -> off.
    FakeKtzIo io{};
    erhaibacklight::PolicyState pol{};
    pol.ready = true;
    pol.displayPower = true;
    pol.systemAwake = true;
    pol.target = kPanel[kBootLevel].code;
    pol.seq = 1u;

    erhaibacklight::LampState rb[2]{};
    const bool okOn = erhaibacklight::syncLamps(
        io, [](unsigned) {}, kSinks,
        [&](bool &r, unsigned &c, bool &o, uint64_t &s) {
            r = pol.ready; c = pol.wantCode(); o = pol.wantOn(); s = pol.seq;
        },
        [&](uint64_t s, bool ok, unsigned, bool, const erhaibacklight::LampState[2]) {
            pol.appliedSeq = s; pol.appliedOk = ok;
        },
        rb);
    assert(okOn && pol.appliedOk);
    assert(rb[0].on() && rb[1].on());
    assert(rb[0].code == kPanel[kBootLevel].code && rb[1].code == kPanel[kBootLevel].code);
    assert(rb[0].sinks == uint8_t(0x40u | kSinks) && rb[1].sinks == uint8_t(0x40u | kSinks));

    // Coalescing unchanged target must return false (no redundant bit-banged I2C).
    assert(!pol.updateRequest(false, kPanel[kBootLevel].code, true));

    // Turning display power off blanks both KTZ8868 ICs cleanly.
    assert(pol.updateRequest(true, 0u, false));
    const bool okOff = erhaibacklight::syncLamps(
        io, [](unsigned) {}, kSinks,
        [&](bool &r, unsigned &c, bool &o, uint64_t &s) {
            r = pol.ready; c = pol.wantCode(); o = pol.wantOn(); s = pol.seq;
        },
        [&](uint64_t s, bool ok, unsigned, bool, const erhaibacklight::LampState[2]) {
            pol.appliedSeq = s; pol.appliedOk = ok;
        },
        rb);
    assert(okOff && rb[0].fullyOff() && rb[1].fullyOff());
}

}  // namespace

int main() {
    erhai_stage3a::TouchGpuHint hint{};
    assert(!hint.due(0, false, false, 10));
    assert(!hint.due(1, false, true, 20));
    assert(hint.due(1, false, false, 30));
    assert(!hint.due(2, true, false, 64000029));
    assert(hint.due(2, true, false, 64000030));
    assert(!hint.due(0, true, false, 65000000));
    assert(hint.due(1, false, false, 66000000));
    assert(!hint.due(1, true, true, 400000000));
    assert(hint.due(1, false, false, 410000000));
    std::puts("PASS: first touch, sustained contact rate limit, multi-touch, release, dark panel and resume");
    testNt36536Frames();
    testSpmiButtons();
    testBacklightCalibrationAndSync();
    std::puts("PASS: Stage 3A host verification (NT36536 touch + Home-bar edge + SM8750 SPMI buttons + dual KTZ8868 backlight)");
    return 0;
}
