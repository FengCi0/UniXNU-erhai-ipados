// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "DpuSmmu.h"
#include "ErhaiFlipPolicy.h"

namespace erhai_flip {
// Read-only, including the repeat check made just before the flip ladder.
// Firmware owns the stream table. Never re-route a stream to make a plan fit.
struct BankCheck {
    const char *why = "not-read";
    uint32_t bank = ~0u, group = ~0u, smr = 0, s2cr = 0, streams = 0;
    bool ok = false;
};

template<class Read>
BankCheck checkBank(const sm8750dpu::SmmuSurvey &m, Read read) {
    using namespace sm8750dpu;
    BankCheck result;
    auto fail = [&](const char *reason) { result.why = reason; return result; };
    if (m.error || m.more || !m.count || m.count > sizeof(m.found)/sizeof(m.found[0]) ||
        !m.groups || m.groups > 128 || !m.banks || m.banks > 128) return fail("survey");
    const SmmuEntry *display = nullptr;
    for (unsigned i=0; i<m.count; ++i) {
        const auto &e=m.found[i];
        if (smrCovers(e.smr, kStreamDpu)) {display=&e; break;}
    }
    if (!display || !display->bank.read || (display->s2cr & 0x30000u)) return fail("route");
    result.bank = display->s2cr & 255u;
    if (result.bank >= m.banks) return fail("bank");
    const uint32_t cb = (m.pages + result.bank) * 4096;
    if ((display->bank.fsr | read(cb + smmu::kFsr)) & smmu::kFsrFaults) return fail("fault");
    if (read(cb + smmu::kSctlr) != display->bank.sctlr) return fail("changed-ctl");
    for (unsigned i=0; i<m.groups; ++i) {
        result.group = i;
        result.smr = read(0x800 + i*4);
        result.s2cr = 0;
        if (result.smr == ~0u) return fail("read-smr");
        if (!(result.smr & (1u<<31))) continue;
        result.s2cr = read(0xc00 + i*4);
        if (result.s2cr == ~0u) return fail("read-s2cr");
        if (!streamMatches(result.smr, result.bank, result.s2cr)) return fail("shared");
        const bool a = smrCovers(result.smr,kStreamDpu);
        const bool b = smrCovers(result.smr,kStreamDpu+2);
        if (!a && !b) continue; // Including secure 801/803 on a different bank.
        if ((result.s2cr & 0x300ffu) != result.bank) return fail("other-route");
        bool same=false;
        for (unsigned k=0; k<m.count; ++k) {
            const auto &e=m.found[k];
            if (e.group==i && e.smr==result.smr && e.s2cr==result.s2cr) same=true;
        }
        if (!same) return fail("changed-stream");
        const unsigned hits=unsigned(a) | (unsigned(b)<<2);
        if (result.streams & hits) return fail("ambiguous");
        result.streams |= hits;
    }
    if (!(result.streams & 1)) return fail("missing-800");
    // Some firmware programs just the display master. Accept that layout
    // only when unmatched streams fault (sCR0.USFCFG), never bypass to PA.
    if (!(result.streams & 4) && (m.scr0 == ~0u || !(m.scr0 & (1u<<10)) ||
                                  read(smmu::kScr0) != m.scr0)) return fail("missing-802");
    for (unsigned k=0; k<m.count; ++k) {
        const auto &e=m.found[k];
        if (e.group>=m.groups || read(0x800+e.group*4)!=e.smr || read(0xc00+e.group*4)!=e.s2cr)
            return fail("changed-stream");
    }
    result.group=display->group;
    result.smr=display->smr;
    result.s2cr=display->s2cr;
    result.ok=true;
    result.why="ok";
    return result;
}
}
