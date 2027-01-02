// SPDX-License-Identifier: GPL-2.0-only
// OPD2413 (Erhai): identification only. The sole writable field is the USBSS page.
// Register sources: power/pump/PumpRegisters.h and OnePlusOSS
// android_kernel_oneplus_sm8750 fe7332c9, drivers/soc/qcom/wcd-usbss-{registers.h,tables.c,regmap.c}.
#pragma once
#include <stdint.h>
#include "pump/PumpRegisters.h"
#include "pump/UsbssSwitch.h"

namespace erhai_probe {
namespace sc = erhaipump::sc8547a;

enum : int { Unavailable = -1, BadId = -2, Unstable = -3, Live = -4, WrongPage = -5,
             Unowned = -6, NotIdle = -7, Changed = -8, NoMapping = -9, NoHold = -10,
             Transport = -11, Unsafe = -12, Invalid = -13, TimeLimit = -14,
             PageRestore = -15, WrongRoute = -16 };

// Only the primary's matching, released pair is eligible for a scoped
// AP claim. The IRQ is never borrowed. Verify the readbacks on both sides.
constexpr bool primaryGrant(unsigned bus, unsigned sda, unsigned scl, unsigned lines) {
    return bus == 0 && sda == 0x801 && scl == 0x801 && lines == 3;
}

// The AP-owned secondary comes up in GPIO input mode with both internal
// pull-downs enabled. Only that precise pair may be sampled with passive
// pull-ups. Never reset an active I2C bus.
constexpr bool parkedSecondary(unsigned bus, unsigned sda, unsigned scl, unsigned lines) {
    return bus == 1 && sda == 1 && scl == 1 && lines == 0;
}

struct Source {
    int pct, cellCenti, usbMc, battMc, vbus, ibus;
    bool data, sink, fresh;
    unsigned generation = 0, epoch = 0;
    bool safe() const {
        return data && sink && fresh && pct >= 20 && pct < 90 &&
            cellCenti >= 1500 && cellCenti < 4000 &&
            usbMc >= 10000 && usbMc < 45000 && battMc >= 10000 && battMc < 45000 &&
            vbus >= 4400 && vbus <= 5500 && ibus > 0 && ibus <= 2000;
    }
};

struct Qualification {
    unsigned cycle = 0, generation = 0, epoch = 0;
    uint64_t at = 0;
    bool accept(const Source &s, unsigned next, uint64_t now) {
        if (!s.safe() || !next) { cycle = 0; return false; }
        if (!cycle || generation != s.generation || epoch != s.epoch ||
            next < cycle || now < at || now-at > 7000) {
            generation = s.generation;
            epoch = s.epoch;
            cycle = next;
            at = now;
            return false;
        }
        return next != cycle && now-at >= 1000;
    }
};

struct Chip {
    int id = -1, ctrl = -1, mode = -1, status = -1, adc = -1, mask = -1;
    int vbus = -1, ibus = -1, vbat = -1, die = -1;
    unsigned valid = 0;
};
struct Switch {
    int page = -1, revision = -1;
    int finalPage = -1, enable = -1, select = -1;
    unsigned restored = 0, soc = 0;
    uint32_t signature = 0;
};

// Only a register pointer, repeated START and a short read are allowed.
// No interrupts (notably 0x0f), FIFO or bus recovery. Page selection has
// its own fixed-address helper and is never implemented by a generic writer.
constexpr bool readable(unsigned index, unsigned reg, unsigned width) {
    if (index == 2)
        return width == 1 && (reg == 0 || reg == 3 || reg == 4 || (reg >= 0x38 && reg <= 0x3b));
    if (index > 1) return false;
    if (width == 1)
        return reg == sc::kDeviceIdReg || reg == sc::kChgCtrl || reg == sc::kConverterStatus ||
               reg == sc::kModeWatchdog || reg == sc::kAdcCtrl || reg == 0x12;
    return width == 2 && (reg == sc::kIbus.reg || reg == sc::kVbus.reg ||
                          reg == sc::kVbat.reg || reg == sc::kTdie.reg);
}

template<class Bus>
int inspectPump(Bus &bus, Chip &p) {
    p = {};
    auto byte = [&](uint8_t reg, int &value) {
        uint8_t data = 0;
        if (!bus.read(reg, &data, 1)) return false;
        value = data;
        return true;
    };
    if (!byte(sc::kDeviceIdReg, p.id)) return Transport;
    if (p.id != sc::kDeviceId) return BadId;
    if (!byte(sc::kChgCtrl, p.ctrl) || !byte(sc::kConverterStatus, p.status)) return Transport;
    if ((p.ctrl & (sc::kChgEn | sc::kRegReset)) || (p.status & sc::kSwitching)) return Live;
    if (!byte(sc::kModeWatchdog, p.mode) || !byte(sc::kAdcCtrl, p.adc) || !byte(0x12, p.mask))
        return Transport;
    // Preserve raw converted values even if disabled. Never claim such
    // a snapshot is a live measurement. No ADC start/enable or freeze.
    auto sample = [&](const sc::Adc &a, int &value) {
        uint8_t b[2]{};
        if (!bus.read(a.reg, b, 2)) return false;
        value = int((((uint32_t(b[0]) & a.highMask) << 8) | b[1]) * a.num / a.den);
        return true;
    };
    if (!sample(sc::kIbus,p.ibus) || !sample(sc::kVbus,p.vbus) ||
        !sample(sc::kVbat,p.vbat) || !sample(sc::kTdie,p.die)) return Transport;
    int ctrl, state, adc, mask, id;
    if (!byte(sc::kChgCtrl,ctrl) || !byte(sc::kConverterStatus,state) ||
        !byte(sc::kAdcCtrl,adc) || !byte(0x12,mask) || !byte(sc::kDeviceIdReg,id)) return Transport;
    if (id != p.id || mask != p.mask || ctrl != p.ctrl || ((state ^ p.status) & sc::kSwitching) ||
        ((adc ^ p.adc) & 0xe0)) return Unstable;
    // A conservative plausibility filter, not an ADC calibration test.
    p.valid = (adc & 0xe0) == sc::kAdcEnable && p.mask == 0 &&
              p.vbus >= 4000 && p.vbus <= 5500 && p.vbat >= 3000 && p.vbat < 4500 &&
              p.die > 0 && p.die < 850;
    return 0;
}

template<class Bus>
int inspectPage4(Bus &bus, Switch &chip) {
    using namespace erhaipump::usbss;
    uint8_t page = 0;
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (!bus.read(0, &page, 1)) return Transport;
        if (page != 4) return Unstable;
        uint32_t id = 0;
        for (unsigned i = 0; i < 4; ++i) {
            uint8_t v = 0;
            if (!bus.read(uint8_t(0x38+i), &v, 1)) return Transport;
            id = (id << 8) | v;
        }
        uint8_t en = 0, sel = 0;
        if (!bus.read(uint8_t(kSwitchEnable), &en, 1) ||
            !bus.read(uint8_t(kSwitchSelect0), &sel, 1) || !bus.read(0, &page, 1)) return Transport;
        if (page != 4 || (pass && (id != chip.signature || en != chip.enable || sel != chip.select)))
            return Unstable;
        chip.enable = en;
        chip.select = sel;
        chip.signature = id;
    }
    if (chip.signature != 0x00000103 && chip.signature != 0x00010103) return BadId;
    chip.revision = int(chip.signature >> 16);
    chip.soc = (chip.enable & kSwitchDpdmOn) == kSwitchDpdmOn &&
               (chip.select & kSelectDpdmMask) == kSelectSoc;
    return chip.soc ? 0 : WrongRoute;
}

template<class Bus>
int inspectSwitch(Bus &bus, Switch &chip) {
    chip = {};
    uint8_t initial = 0, page = 0;
    if (!bus.read(0, &initial, 1)) return Transport;
    chip.page = initial;
    if (initial != 0 && initial != 4) return WrongPage;
    if (!bus.read(0, &page, 1)) return Transport;
    if (page != initial) return Unstable;
    // A lost ACK can still mean the selection took effect. From here every
    // exit goes through restoration, even on identity, route or I/O errors.
    const bool changed = initial == 0;
    const bool entered = !changed || bus.selectPage(4);
    const int result = entered ? inspectPage4(bus,chip) : Transport;
    const bool restored = !changed || bus.selectPage(0);
    const bool observed = bus.read(0, &page, 1);
    if (observed) chip.finalPage = page;
    chip.restored = observed && page == initial;
    if (!chip.restored || !restored || result) chip.soc = 0;
    if (!chip.restored) return PageRestore;
    return restored ? result : Transport;
}
} // namespace erhai_probe
