// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 primary DWC3. The caller owns the stopped controller, pins both
// allocations, cleans the three tables to PoC and holds Sm8750AppsSmmuGuard
// for plan/apply/restore. MMIO writes include a system barrier. Never use a
// CPU physical address in a TRB or event ring: the gadget sees kIova.
#pragma once
#include "../soc/sm8750-common/kits/Sm8750Platform/wifi/Sm8750Wifi/WifiSmmuWindow.h"
#include "../soc/sm8750-common/kits/Sm8750Platform/common/smmu/SmmuAsid.h"

namespace erhai_usb_dma {
namespace hw = sm8750wifi::iova;
constexpr uint32_t kPage = 4096, kBytes = 0x20000, kTableBytes = 3 * kPage;
constexpr uint32_t kSmmuBytes = 0x100000, kIova = 0x28000000;
constexpr uint16_t kSid = 0x40;
constexpr uint32_t kMatch = 0x80000000u | kSid;
constexpr unsigned kEntries = kPage / sizeof(uint64_t);
static_assert(kBytes == 32 * kPage && !(kIova & 0x1fffffu) && kBytes <= 0x200000);

enum Error : int {
    Ok = 0, NotHalted = -1, Unsupported = -2, StreamBusy = -3, NoBank = -4,
    Stale = -5, BadTables = -6, InstallFailed = -7, VerifyFailed = -8,
    InUse = -9, DetachFailed = -10, SyncFailed = -11,
};

struct State {
    unsigned slot = ~0u, bank = ~0u;
    uint32_t cb = 0, control = 0, id1 = 0, oldSmr = 0, oldRoute = 0;
    hw::Plan domain{};
    const uint64_t *tables = nullptr;
    uint64_t tablePa = 0, dmaPa = 0;
    int error = Ok;
    bool planned = false, touched = false, routed = false, active = false;
};

inline bool safeToRelease(const State &s) { return !s.touched && !s.active; }

namespace detail {
inline bool fail(State &s, int error) { s.error = error; return false; }
constexpr uint64_t kNonGlobal = 1ull << 11; // S1 leaf nG: translation belongs to this ASID
constexpr uint32_t kStalled = 1u << 30;     // CB_FSR.SS needs explicit transaction termination

// As for the board's audio DMA, allocate contiguous, page-aligned segments
// below 2^36. The table pages themselves must never be visible to the core.
inline bool ranges(const uint64_t *tables, uint64_t root, uint64_t data) {
    constexpr uint64_t limit = 1ull << 36;
    return tables && !(uintptr_t(tables) & 7u) && root && data &&
           !((root | data) & (kPage - 1)) &&
           root <= limit - kTableBytes && data <= limit - kBytes &&
           (root + kTableBytes <= data || data + kBytes <= root);
}

inline uint64_t entry(unsigned i, uint64_t root, uint64_t data) {
    if (i == kIova >> 30) return hw::tableDesc(root + kPage);
    if (i == kEntries + ((kIova >> 21) & 511)) return hw::tableDesc(root + 2 * kPage);
    if (i >= 2 * kEntries && i < 2 * kEntries + kBytes / kPage)
        return (data + (i - 2 * kEntries) * kPage) | kNonGlobal | hw::kLeafRw | 3ull;
    return 0;
}

inline bool valid(const uint64_t *tables, uint64_t root, uint64_t data) {
    if (!ranges(tables, root, data)) return false;
    for (unsigned i = 0; i < 3 * kEntries; ++i)
        if (tables[i] != entry(i, root, data)) return false;
    return true;
}

template<class Read>
bool sameGeometry(const State &s, Read rd) {
    return rd(0) == s.control && rd(hw::kIdr0) == s.domain.idr0 &&
           rd(hw::kIdr1) == s.id1 && rd(hw::kIdr2) == s.domain.idr2;
}

template<class Read>
bool unchangedRoute(const State &s, Read rd) {
    if (rd(hw::smrOffset(s.slot)) != s.oldSmr || rd(hw::s2crOffset(s.slot)) != s.oldRoute)
        return false;
    if (!(s.oldSmr >> 31)) return true;
    const unsigned kind = (s.oldRoute >> 16) & 3u, old = s.oldRoute & 255u;
    return s.oldSmr == kMatch && kind != 3 &&
           (kind != 0 || (old < s.domain.banks &&
                          !(rd((s.domain.pages + old) * kPage) & hw::kSctlrM)));
}

// No other SID, including a disabled bank referenced by another stream,
// may own the selected bank. Never redirect a mask covering other clients.
template<class Read>
bool exclusive(const State &s, Read rd) {
    for (unsigned i = 0; i < s.domain.groups; ++i) {
        if (i == s.slot) continue;
        const uint32_t smr = rd(hw::smrOffset(i));
        if (!(smr >> 31)) continue;
        const uint32_t mask = (smr >> 16) & 0x7fffu;
        if (!((smr ^ kSid) & ~mask & 0x7fffu) ||
            (rd(hw::s2crOffset(i)) & 0x300ffu) == s.bank) return false;
    }
    return !sm8750smmu::smmuAsidInUse(s.domain.pages, s.domain.banks, s.bank, s.bank, rd);
}

template<class Read>
bool idle(const State &s, Read rd) {
    if (s.domain.reuse && (s.oldRoute & 0x300ffu) == s.bank) return false;
    return !(rd(s.cb) & hw::kSctlrM) && !rd(s.cb + hw::kCbTtbr0Lo) &&
           !rd(s.cb + hw::kCbTtbr0Hi) && !rd(s.cb + hw::kCbTtbr1Lo) &&
           !rd(s.cb + hw::kCbTtbr1Lo + 4) && !(rd(s.cb + hw::kCbFsr) & hw::kFsrFaults);
}

template<class Read>
bool bankValid(const State &s, Read rd) {
    const unsigned cb = s.cb;
    // ASIDPNE can read back as zero. With EPD1 set, hardware can mirror
    // the TTBR0 ASID in TTBR1, but no second translation base is allowed.
    const uint32_t high = rd(cb + hw::kCbTtbr1Lo + 4);
    return (rd(cb) & hw::kSctlrRequired) == hw::kSctlrRequired &&
           rd(hw::cbarOffset(s.bank)) == hw::kCbarStage1 && rd(hw::cba2rOffset(s.bank)) == 1 &&
           (rd(cb + hw::kCbTcr2) & 0x3801fu) == hw::tcr2Window(s.domain.pasize) &&
           rd(cb + hw::kCbTcr) == hw::kTcrWindow &&
           rd(cb + hw::kCbTtbr0Lo) == uint32_t(s.tablePa) &&
           rd(cb + hw::kCbTtbr0Hi) == hw::ttbr0Hi(s.tablePa, s.bank) &&
           !rd(cb + hw::kCbTtbr1Lo) && (!high || high == (s.bank << 16)) &&
           !rd(cb + hw::kCbContextIdr) && rd(cb + hw::kCbMair0) == hw::kMair0Nc &&
           !rd(cb + hw::kCbMair1) && !(rd(cb + hw::kCbFsr) & hw::kFsrFaults);
}
} // namespace detail

inline bool build(uint64_t *tables, uint64_t tablePa, uint64_t dmaPa) {
    if (!detail::ranges(tables, tablePa, dmaPa)) return false;
    for (unsigned i = 0; i < 3 * kEntries; ++i)
        tables[i] = detail::entry(i, tablePa, dmaPa);
    return true;
}

template<class Read>
bool plan(State &s, bool halted, Read rd) {
    if (!safeToRelease(s)) return detail::fail(s, InUse);
    s = State{};
    if (!halted) return detail::fail(s, NotHalted);
    s.control = rd(0);
    s.id1 = rd(hw::kIdr1);
    // Reject CLIENTPD and EXIDENABLE: this owner requires normal SMRs.
    if (s.control & 9u) return detail::fail(s, Unsupported);
    s.domain = hw::plan(kSid, kSmmuBytes, rd);
    auto &p = s.domain;
    if (p.error || hw::idr2Oas(p.idr2) > 5 || p.pages < 2)
        return detail::fail(s, Unsupported);
    s.slot = p.slot;
    s.oldSmr = rd(hw::smrOffset(s.slot));
    s.oldRoute = rd(hw::s2crOffset(s.slot));
    if (p.reuse != bool(s.oldSmr >> 31) || !detail::unchangedRoute(s, rd))
        return detail::fail(s, StreamBusy);
    const unsigned firstS1 = (s.id1 >> 16) & 255u;
    // Keep bank 0 and the top bank reserved. The PCIe owner may reprogram
    // its own old bank. USB must instead find an untouched one.
    for (unsigned b = p.banks - 2; b && b >= firstS1; --b) {
        s.bank = b;
        s.cb = (p.pages + b) * kPage;
        if (!detail::idle(s, rd) || !detail::exclusive(s, rd)) continue;
        p.bank = b;
        p.cb = s.cb;
        if (!detail::sameGeometry(s, rd)) return detail::fail(s, Stale);
        s.planned = true;
        return true;
    }
    return detail::fail(s, NoBank);
}

template<class Read>
bool verify(const State &s, Read rd) {
    return s.active && s.touched && s.routed && detail::sameGeometry(s, rd) &&
           rd(hw::smrOffset(s.slot)) == kMatch && (rd(hw::s2crOffset(s.slot)) & 0x300ffu) == s.bank &&
           detail::exclusive(s, rd) && detail::bankValid(s, rd) &&
           detail::valid(s.tables, s.tablePa, s.dmaPa);
}

template<class Read, class Write, class Expired>
bool apply(State &s, bool halted, const uint64_t *tables, uint64_t tablePa, uint64_t dmaPa,
           Read rd, Write wr, Expired expired) {
    if (!halted) return detail::fail(s, NotHalted);
    if (!s.planned || !safeToRelease(s)) return detail::fail(s, InUse);
    s.planned = false;
    if (!detail::valid(tables, tablePa, dmaPa)) return detail::fail(s, BadTables);
    if (!detail::sameGeometry(s, rd) || !detail::unchangedRoute(s, rd) ||
        !detail::idle(s, rd) || !detail::exclusive(s, rd)) return detail::fail(s, Stale);
    s.tables = tables;
    s.tablePa = tablePa;
    s.dmaPa = dmaPa;
    bool lost = false;
    // The shared programmer installs a translated S1 context first. Check
    // ownership again immediately before each write making a route live.
    auto guardedWrite = [&](uint32_t reg, uint32_t value) {
        if (lost) return;
        if (reg == hw::s2crOffset(s.slot) || reg == hw::smrOffset(s.slot)) {
            const bool route = reg == hw::s2crOffset(s.slot);
            const bool intended = route ? value == s.bank && detail::unchangedRoute(s, rd)
                                        : !s.domain.reuse && value == kMatch &&
                                          rd(reg) == s.oldSmr && rd(hw::s2crOffset(s.slot)) == s.bank;
            if (!intended || !detail::sameGeometry(s, rd) || !detail::exclusive(s, rd) ||
                !detail::bankValid(s, rd) || !detail::valid(tables, tablePa, dmaPa)) {
                lost = true;
                return;
            }
            s.routed = true;
        }
        s.touched = true;
        wr(reg, value);
    };
    const char *failure = hw::apply(s.domain, kSid, tablePa, rd, guardedWrite, expired, false);
    if (lost || failure) return detail::fail(s, lost ? Stale : InstallFailed);
    s.active = true;
    if (!verify(s, rd)) {
        s.active = false;
        return detail::fail(s, VerifyFailed);
    }
    s.error = Ok;
    return true;
}

// Fail closed. Never replay an unknown reset CBAR, request bypass or restore
// an untrusted DMA route. Disconnect this SID while halted, retain the legal
// disabled stage-1 bank, and release pages only after both TLB syncs succeed.
// A failed restore leaves all backing pinned. Use a fresh timeout for it.
template<class Read, class Write, class Expired>
bool restore(State &s, bool halted, Read rd, Write wr, Expired expired) {
    if (safeToRelease(s)) {
        s.planned = false;
        return true;
    }
    if (!halted) return detail::fail(s, NotHalted);
    if (!detail::sameGeometry(s, rd) || !detail::exclusive(s, rd))
        return detail::fail(s, Stale);
    const uint32_t smr = hw::smrOffset(s.slot), route = hw::s2crOffset(s.slot);
    const uint32_t cb = s.cb;
    // Controller halt does not complete a transaction stalled by the SMMU.
    // Do not acknowledge its fault, resume it or release its backing.
    if (rd(cb + hw::kCbFsr) & detail::kStalled) return detail::fail(s, DetachFailed);
    if (rd(cb + hw::kCbTtbr0Lo) != uint32_t(s.tablePa) ||
        rd(cb + hw::kCbTtbr0Hi) != hw::ttbr0Hi(s.tablePa, s.bank))
        return detail::fail(s, Stale);
    if (s.routed && (rd(route) & 0x300ffu) == s.bank) {
        if (rd(smr) == kMatch) {
            wr(smr, 0);
            if (rd(smr) & 0x80000000u) return detail::fail(s, DetachFailed);
        } else if (s.active || rd(smr) != s.oldSmr) {
            return detail::fail(s, Stale);
        }
    } else if (s.active || !detail::unchangedRoute(s, rd)) {
        return detail::fail(s, Stale);
    }
    wr(hw::kTlbiAllNsNh, ~0u);
    wr(hw::kTlbGSync, ~0u);
    while (rd(hw::kTlbGStatus) & 1u)
        if (expired()) return detail::fail(s, SyncFailed);
    if (!detail::exclusive(s, rd) ||
        ((rd(smr) >> 31) && (rd(route) & 0x300ffu) == s.bank))
        return detail::fail(s, Stale);
    if (rd(cb + hw::kCbFsr) & detail::kStalled) return detail::fail(s, DetachFailed);
    wr(cb + hw::kCbSctlr, 0);
    if (rd(cb + hw::kCbSctlr) & hw::kSctlrM) return detail::fail(s, DetachFailed);
    wr(cb + hw::kCbTlbiAll, ~0u);
    wr(cb + hw::kCbTlbSync, ~0u);
    while (rd(cb + hw::kCbTlbStatus) & 1u)
        if (expired()) return detail::fail(s, SyncFailed);
    wr(cb + hw::kCbTtbr0Lo, 0);
    wr(cb + hw::kCbTtbr0Hi, 0);
    if (rd(cb + hw::kCbTtbr0Lo) || rd(cb + hw::kCbTtbr0Hi))
        return detail::fail(s, DetachFailed);
    s.active = s.touched = s.routed = false;
    s.tables = nullptr;
    return true;
}
} // namespace erhai_usb_dma
