// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "WifiBringup.h"
#include <Sm8750WcnRails.h>

namespace sm8750wifi::erhai {
// Call with the shared PMU lock. powerUp() sequences the pins and
// checks the voted values. The shared owner alone sends PMU votes.
inline int railsAndPins(Sm8750WcnRails &rails, PowerState &power, const Hw &hw, const Options &opt) {
    auto fail=[&](int step,int err) {
        power.step=-step;
        power.error=err;
        safeOff(hw,power,opt);
        return err;
    };
    if (opt.blind || opt.release || !hw.pmic) return fail(kStepRailsRead,kErrArgument);
    for (unsigned i=0;i<kRailCount;i++) {
        if (!power.rails[i].address) return fail(kStepRailsRead,kErrRailVote);
        if (!(rails.ppid[i]=power.rails[i].ppid)) return fail(kStepRailsRead,kErrRailRead);
    }
    rails.blind=0;
    struct Reading { uint8_t status,enable,mode; uint16_t mv; };
    Reading before[kRailCount-kVotedRails]{};
    auto observe=[&](unsigned i,Reading &r) {
        return !hw.pmic(hw.ctx,rails.ppid[i],&r.status,&r.enable,&r.mode,&r.mv) &&
               (r.enable&0x80u) && r.mv>=kRails[i].minMv && r.mv<=kRails[i].maxMv;
    };
    for (unsigned i=kVotedRails;i<kRailCount;i++)
        if (!observe(i,before[i-kVotedRails])) return fail(kStepRailsRead,kErrRailRead);
    int rc=sm8750_wcn_rails_get(&rails,SM8750_WCN_WLAN);
    if (rc) return fail(rails.step<0 ? -rails.step : kStepRailVote,rc);
    for (unsigned i=kVotedRails;i<kRailCount;i++) {
        const Reading &saved=before[i-kVotedRails];
        Reading current{};
        if (!observe(i,current) || saved.enable!=current.enable ||
            saved.mode!=current.mode || saved.mv!=current.mv)
            return fail(kStepRailsCheck,kErrRailDropped);
    }
    return powerUp(power,hw,opt);
}
} // namespace sm8750wifi::erhai
