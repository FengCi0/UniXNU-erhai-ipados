// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstddef>
#include <algorithm>
#include "erhai-dual/erhai_late.h"
#include "DpuSmmu.h"

namespace smmu = sm8750dpu::smmu;
using vm_size_t = size_t;
using vm_offset_t = uintptr_t;
using ppnum_t = uint32_t;
static uint64_t gPhysBase = ER_MAIN, real_phys_size = ER_LIMIT - ER_MAIN;
static uint32_t page_size = 4096;
static uint64_t inactive = 0, unknown = 0;
static bool pmap_valid_address(uint64_t pa) { return pa != inactive; }
static bool pmap_valid_page(ppnum_t pn) { return pn != unknown; }
static int depth = 0, error = 0;
static bool split = false;
static unsigned calls = 0;
static uint64_t cleaned = 0, cursor = 0;
static const uint64_t *list = nullptr;
static constexpr uintptr_t offsetVA = 0x140000000000ULL;

static vm_offset_t phystokv_range(uint64_t address, vm_size_t *bytes) {
    assert(!depth);
    if (error == 1) return 0;
    if (error == 2) *bytes = 0;
    if (error == 3) return UINTPTR_MAX - 1;
    if (error == 4) *bytes = SIZE_MAX;
    if (split) *bytes = std::min(*bytes, size_t(4096 - (address & 4095)));
    return address + offsetVA;
}
static void disable_preemption() { assert(depth == 0); ++depth; }
static void enable_preemption() { assert(depth == 1); --depth; }
static void cleanRange(const void *p, size_t n) {
    assert(depth == 1 && n && n <= 64 * 4096);
    ++calls;
    uint64_t pa = reinterpret_cast<uintptr_t>(p) - offsetVA;
    for (size_t i = 0; i < n; ) {
        uint64_t expect = (list[cursor >> 12] & smmu::kOutMask) + (cursor & 4095);
        assert(expect == pa + i);
        size_t delta = std::min(n - i, size_t(4096 - (cursor & 4095)));
        cursor += delta;
        cleaned += delta;
        i += delta;
    }
}
#include "actual.inc"

static void reset(const uint64_t *ptes, uint64_t off = 0) {
    assert(depth == 0);
    calls = 0;
    cleaned = 0;
    cursor = off;
    list = ptes;
}
int main() {
    static_assert(smmu::kSlotBytes == (64U << 20));
    constexpr uint64_t lo = 0xbe360000, hi = 0xb00000000ULL;
    const uint64_t mix[] = {ER_MAIN | 3, lo | 3, ER_HBASE | 3, hi | 3,
                            (hi + 4096) | 3, (ER_LIMIT - 4096) | 3, ER_LIMIT | 3};
    reset(mix, 19);
    assert(!legacy::surfaceCleanPhysical(mix, 19, sizeof(mix)/8*4096-51));
    assert(cleaned == 4096 - 19);
    reset(mix, 19);
    assert(banked::surfaceCleanPhysical(mix, 19, sizeof(mix)/8*4096-51));
    assert(cleaned == sizeof(mix)/8*4096-51);
    const uint64_t neg[] = {0,0x9ee00000,0xfc800000,ER_LEND,ER_HBASE-4096,
                            0x8af6fd000ULL,0xafff00000ULL,ER_END,UINT64_MAX-4095};
    for (uint64_t pa : neg) {
        reset(&pa);
        assert(!banked::surfaceCleanPhysical(&pa,0,4096));
        assert(!cleaned);
    }
    unsigned count = 0;
    const auto *ranges = erhai_ext_allowed(&count);
    assert(count == 18);
    for (unsigned i=0; i<count; ++i) {
        uint64_t probes[] = {ranges[i].lo, ranges[i].hi-4096};
        for (auto pa : probes) {
            reset(&pa);
            assert(!legacy::aperturePage(pa));
            assert(banked::aperturePage(pa) && !banked::aperturePage(pa+1));
            assert(banked::surfaceCleanPhysical(&pa,0,4096) && cleaned==4096);
            inactive=pa;
            assert(!banked::aperturePage(pa));
            inactive=0;
            unknown=pa>>12;
            assert(!banked::aperturePage(pa));
            unknown=0;
        }
    }
    for (unsigned i = 0; i < 2097152; ++i) {
        auto pa = ER_MAIN + (uint64_t(i) << 12);
        assert(legacy::aperturePage(pa) && banked::aperturePage(pa));
    }
    page_size=16384;
    assert(!banked::aperturePage(lo) && !banked::aperturePage(ER_MAIN));
    page_size=4096;
    gPhysBase+=4096;
    assert(!banked::aperturePage(hi));
    gPhysBase=ER_MAIN;
    real_phys_size-=4096;
    assert(!banked::aperturePage(lo));
    real_phys_size+=4096;
    assert(!banked::surfaceCleanPhysical(nullptr, UINT64_MAX, 1));
    assert(!banked::surfaceCleanPhysical(nullptr, 1, UINT64_MAX));
    for (error = 1; error <= 4; ++error) {
        reset(mix);
        assert(!banked::surfaceCleanPhysical(mix, 0, 4096) && !calls);
    }
    error=0;
    uint64_t run[131];
    for (unsigned i=0;i<131;++i) run[i] = hi+i*4096;
    for (bool cut : {false, true}) {
        split=cut;
        reset(run, 4093);
        assert(banked::surfaceCleanPhysical(run,4093,130*4096+3));
        assert(cleaned == 130*4096+3 && calls == (cut ? 131 : 3));
        reset(run);
        inactive=run[59];
        assert(!banked::surfaceCleanPhysical(run,0,130*4096));
        assert(cleaned == 59*4096);
        inactive=0;
    }
    assert(!depth);
    puts("PASS legacy refusal, mixed banks, 18 intervals, invalid mappings, unchanged 2097152 primary pages, preemption/clean ordering");
}
