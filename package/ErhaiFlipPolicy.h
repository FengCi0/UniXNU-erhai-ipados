// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Separate from the SM8550 DPU9 entry points. No MMIO in these predicates.
namespace erhai_flip {
constexpr unsigned kWidth = 3392, kHeight = 2400;
constexpr unsigned kStride = 13568, kBgra = 0x42475241;
constexpr uint32_t kFrame = kStride * kHeight;

constexpr uint32_t kBga = 0x26424741, kHalf = 0x52476841;
constexpr uint64_t kSlot = 64ULL<<20, kGuard = 4*4096;
enum class Reason : unsigned { Blank, Ready, Crop, Half, Format, Planes, Size, Stride, Bounds, Bypass, Count };
struct Layout {
    uint64_t width{}, height{}, stride{}, allocation{};
    uint32_t format{}, planes{};
    Reason reason{};
};

// NativeLegacyDisplay uses a linear, zero-origin 4-byte view for both
// BGRA spellings on this non-compressing renderer. No UBWC or FP16 fetch.
inline Layout classify(bool full, uint64_t w, uint64_t h, uint64_t stride,
                       uint32_t fmt, uint32_t planes, uint64_t allocation,
                       uint64_t descriptor, bool bypass=false) {
    Layout l{w,h,stride,allocation,fmt,planes,Reason::Ready};
    if (bypass) l.reason=Reason::Bypass;
    else if (!full) l.reason=Reason::Crop;
    else if (fmt==kHalf) l.reason=Reason::Half;
    else if (fmt!=kBgra && fmt!=kBga) l.reason=Reason::Format;
    else if (planes>1) l.reason=Reason::Planes;
    else if (w<kWidth || h<kHeight || w>4608 || h>3200) l.reason=Reason::Size;
    else if (stride>0xffff || stride%64 || w>stride/4) l.reason=Reason::Stride;
    else {
        const uint64_t end=(kHeight-1)*stride+kStride;
        if (end>allocation || end>descriptor || end+4096>kSlot-kGuard ||
            descriptor>kSlot-kGuard) l.reason=Reason::Bounds;
    }
    return l;
}

inline bool eligible(bool full, uint64_t w, uint64_t h, uint64_t stride,
                     uint32_t format, uint32_t planes, uint64_t allocation) {
    return classify(full,w,h,stride,format,planes,allocation,allocation).reason==Reason::Ready;
}

template<class Request>
inline void apply(Request &r, const Layout &l) {
    r.width=l.width;
    r.height=l.height;
    r.rowBytes=l.stride;
    r.format=kBgra;
    r.planes=l.planes;
}

inline bool permitted(unsigned level, unsigned flip, bool clock, bool voteOK,
                      unsigned pipes, unsigned flags, unsigned route, unsigned refresh,
                      bool exclusive, bool stable) {
    return level == 2 && flip == 4 && clock && voteOK && pipes && (flags & 7u) == 7u &&
           (route == 4 || route == 5) && refresh >= 55000 && refresh <= 125000 && exclusive && stable;
}

// Capture the ring prefix while the swap still owns the IOMFB gate. A later
// client's submission must not extend this frame's wait. A GPU reset invalidates it.
constexpr uint64_t kFrameNs=8333333, kBudgetNs=24000000;
struct Fence {
    uint64_t start;
    uint32_t target, epoch;
    bool pending;
};
enum class Readiness : unsigned { Ready, Invalid, Reset, Timeout, Interrupted };

template<class Query>
inline Fence capture(uint64_t now, Query query) {
    uint32_t issued=0,done=0,epoch=0;
    if (!query(&issued,&done,&epoch) || !issued) return {};
    return {now,issued,epoch,int32_t(done-issued)<0};
}

template<class Query, class Wait, class Clock>
Readiness producerReady(const Fence &f, Query query, Wait wait, Clock clock) {
    if (!f.target) return Readiness::Invalid;
    auto inspect=[&]() {
        uint32_t issued=0,done=0,epoch=0;
        if (!query(&issued,&done,&epoch)) return Readiness::Invalid;
        if (epoch!=f.epoch || int32_t(issued-f.target)<0) return Readiness::Reset;
        return int32_t(done-f.target)>=0 ? Readiness::Ready : Readiness::Timeout;
    };
    const auto first=inspect();
    if (first!=Readiness::Timeout) return first;
    const uint64_t elapsed=clock()-f.start;
    if (elapsed>=kBudgetNs) return Readiness::Timeout;
    // One interrupt-driven wait, outside the gate. A wake by itself does
    // not establish completion. Re-read the CP stamp and the recovery epoch.
    wait(f.target,f.start+kBudgetNs);
    const auto last=inspect();
    if (last==Readiness::Timeout && clock()-f.start<kBudgetNs) return Readiness::Interrupted;
    return last;
}

// Count offer intervals with at least two HID reports. A gap can still
// include idle time. Exclude first use, invalid tickets and long idles.
inline unsigned offerClass(uint64_t previous,uint64_t now,uint32_t reports) {
    if (!previous || now<=previous || now-previous>400000000 || reports<2) return 0;
    const uint64_t gap=now-previous;
    return gap>=100000000 ? 4 : gap>=50000000 ? 3 : gap>=25000000 ? 2 : 1;
}
inline unsigned waitBucket(uint64_t ns) {
    return ns<=1000000 ? 0 : ns<=4000000 ? 1 : ns<=kFrameNs ? 2 :
           ns<=12000000 ? 3 : ns<=16000000 ? 4 : ns<=20000000 ? 5 : ns<=kBudgetNs ? 6 : 7;
}

inline bool streamMatches(uint32_t smr, unsigned bank, uint32_t s2cr) {
    if (!(smr & (1u << 31)) || ((s2cr >> 16) & 3u) != 0 || (s2cr & 255u) != bank) return true;
    // A write to this bank must affect only nonsecure display streams 0x800 and 0x802.
    return ((smr & 0x7fffu) & ~2u) == 0x800 && (((smr >> 16) & 0x7fffu) & ~2u) == 0;
}
}
