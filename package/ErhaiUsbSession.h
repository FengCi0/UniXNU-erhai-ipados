// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 DWC3 glue. The controller may sample a disconnected session
// after ABL exits. These bits describe VBUS to the *device* controller;
// they do not enable a regulator, source VBUS, or change the Type-C role.
#pragma once
#include "Sm8750UsbHw.h"

namespace erhai_usb {
struct SessionSignals {
    static constexpr unsigned hs=sm8750hw::kQsHsPhyCtrl, ss=sm8750hw::kQsSsPhyCtrl;
    static constexpr unsigned hsMask=sm8750hw::kQsUtmiOtgVbusValid|sm8750hw::kQsSwSessvldSel;
    static constexpr unsigned ssMask=sm8750hw::kQsLane0PwrPresent;
    unsigned beforeHs, beforeSs;
    bool active, changed;

    template<class IO>
    bool patch(IO &io,unsigned reg,unsigned mask,unsigned expected,unsigned target) {
        if (!io.allowed()) return false;
        const auto was=io.read(reg);
        if (was==~0u || (was&mask)!=expected) return false;
        const auto next=(was&~mask)|target;
        if (next==was) return true;
        if (!io.allowed()) return false;
        io.write(reg,next);
        if (!io.allowed()) return false;
        const unsigned current=io.read(reg);
        return current!=~0u && (current&mask)==target;
    }
    template<class IO>
    bool enable(IO &io,bool external) {
        if (!external || active || !io.allowed()) return false;
        const auto high=io.read(hs),super=io.read(ss);
        if (high==~0u || super==~0u) return false;
        beforeHs=high&hsMask;
        beforeSs=super&ssMask;
        changed=(beforeHs!=hsMask || beforeSs!=ssMask);
        if (!patch(io,ss,ssMask,beforeSs,ssMask) ||
            !patch(io,hs,hsMask,beforeHs,hsMask)) {
            // Only undo owned bits that still match the requested value.
            if (beforeHs!=hsMask) (void)patch(io,hs,hsMask,hsMask,beforeHs);
            if (beforeSs!=ssMask) (void)patch(io,ss,ssMask,ssMask,beforeSs);
            return false;
        }
        active=true;
        return true;
    }
    template<class IO>
    bool restore(IO &io) {
        if (!active) return true;
        if (!io.allowed()) return false;
        const bool a=beforeHs==hsMask || patch(io,hs,hsMask,hsMask,beforeHs);
        const bool b=beforeSs==ssMask || patch(io,ss,ssMask,ssMask,beforeSs);
        active=false;
        return a && b;
    }
};
} // namespace erhai_usb
