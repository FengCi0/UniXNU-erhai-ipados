// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -Ipackage package/tests/test_erhai_usb_dma.cpp
// Offline register model only. No device, platform firmware or credentials.
#include "ErhaiUsbDma.h"
#include <cassert>
#include <cstdio>
#include <map>
#include <utility>
#include <vector>

namespace {
using namespace erhai_usb_dma;
using namespace sm8750wifi::iova;
constexpr uint64_t root = 0x180001000ull, data = 0x21f123000ull;
constexpr unsigned pages = 128, banks = 83, groups = 128;
constexpr unsigned base(unsigned b) { return (pages + b) * 4096; }
alignas(4096) uint64_t pt[erhai_usb_dma::kTableBytes / 8];

struct Model {
    std::map<uint32_t, uint32_t> r;
    std::vector<std::pair<uint32_t, uint32_t>> writes;
    State state;
    unsigned polls = 0;
    uint32_t ignore = ~0u, stall = ~0u;
    bool contest = false;
    Model() {
        assert(build(pt, root, data));
        r[kIdr0] = kIdr0S1ts | groups;
        r[kIdr1] = (6u << 28) | (2u << 16) | banks;
        r[kIdr2] = kIdr2Ptfs4k | (2u << 4);
        // UFS and Wi-Fi already own neighboring banks.
        route(0, 0x60, 82);
        route(1, 0x1401, 81);
        r[base(81)] = kSctlrRequired;
        r[cbarOffset(81)] = kCbarStage1;
        r[base(81) + kCbTtbr0Hi] = 81u << 16;
    }
    void route(unsigned slot, unsigned sid, unsigned bank) {
        r[smrOffset(slot)] = 0x80000000u | sid;
        r[s2crOffset(slot)] = bank;
    }
    auto rd() {
        return [this](uint32_t offset) {
            assert(offset < kSmmuBytes && !(offset & 3));
            return offset == stall ? 1u : r[offset];
        };
    }
    auto wr() {
        return [this](uint32_t o, uint32_t v) {
            assert(o < kSmmuBytes && !(o & 3));
            assert(o == kTlbiAllNsNh || o == kTlbGSync || o == cbarOffset(state.bank) ||
                   o == cba2rOffset(state.bank) || o == smrOffset(state.slot) ||
                   o == s2crOffset(state.slot) || (o >= state.cb && o < state.cb + kPage));
            if (o == s2crOffset(state.slot)) {
                assert(v == state.bank && v != 0 && v < 81); // translate only
                assert((r[state.cb] & kSctlrRequired) == kSctlrRequired);
            }
            if (o == smrOffset(state.slot)) assert(!v || (v == kMatch && r[s2crOffset(state.slot)] == state.bank));
            if (o == state.cb && !v) {
                for (unsigned i = 0; i < groups; ++i)
                    assert(!(r[smrOffset(i)] >> 31) || (r[s2crOffset(i)] & 0x300ffu) != state.bank);
            }
            writes.emplace_back(o,v);
            if (o == ignore) return;
            if (contest && o == state.cb && v) route(5, 0x1410, state.bank);
            // The observed ASIDPNE RAZ behavior is supported.
            r[o] = o == state.cb ? v & ~kSctlrAsidpne : v;
        };
    }
    auto timeout() {
        polls = 0;
        return [this] { assert(polls < 5); return ++polls == 5; };
    }
    bool planReady(bool halt = true) { return erhai_usb_dma::plan(state, halt, rd()); }
    bool load(bool halt = true) {
        return erhai_usb_dma::apply(state, halt, pt, root, data, rd(), wr(), timeout());
    }
    bool release(bool halt = true) {
        return erhai_usb_dma::restore(state, halt, rd(), wr(), timeout());
    }
    bool valid() { return verify(state, rd()); }
};

void pageTables() {
    static_assert(sizeof pt == 3 * 4096 && kBytes == 128 * 1024 && kSid == 0x40);
    for (auto &e : pt) e = ~0ull;
    assert(!build(nullptr, root, data));
    assert(!build(pt, 0, data) && !build(pt, root, 0));
    assert(!build(pt, root + 1, data) && !build(pt, root, data + 64));
    assert(!build(pt, root, root + 8192) && !build(pt, data + kBytes - 4096, data));
    assert(!build(pt, 0xffffff000ull, data) && !build(pt, root, 0xfffff0000ull));
    assert(!build(pt, ~4095ull, data) && !build(pt, root, ~4095ull));
    assert(pt[0] == ~0ull);
    assert(build(pt, root, data));
    assert(pt[0] == (root + 4096 + 3) && pt[512 + 320] == (root + 8192 + 3));
    for (unsigned i = 0; i < 512; ++i) {
        if (i) assert(!pt[i]);
        if (i != 320) assert(!pt[512+i]);
        const auto leaf = pt[1024+i];
        if (i >= 32) assert(!leaf);
        else {
            assert((leaf & kOutMask) == data + i * 4096);
            assert((leaf & ~kOutMask) == ((3ull << 53) | 0xc43u)); // XN, PXN, nG, AF, NC, RW, page
        }
    }
    // Walk the entire 4 GiB virtual aperture independently.
    unsigned mapped = 0;
    for (uint64_t a = 0; a < (1ull << 32); a += 4096) {
        if (!pt[a >> 30] || !pt[512 + ((a >> 21) & 511)]) continue;
        const uint64_t e = pt[1024 + ((a >> 12) & 511)];
        if (!e) continue;
        ++mapped;
        assert(a >= kIova && a < kIova + kBytes && (e & kOutMask) == data + (a - kIova));
    }
    assert(mapped == 32);
}
void ownership() {
    Model s;
    assert(!s.planReady(false) && s.writes.empty());
    assert(!s.load() && s.writes.empty());
    assert(s.planReady() && s.state.slot == 2 && s.state.bank == 80);
    assert(!s.load(false) && s.writes.empty());
    for (uint32_t bit : {1u, 8u}) {
        Model a; a.r[0] = bit;
        assert(!a.planReady() && a.writes.empty());
    }
    for (uint32_t bad : {0u, kIdr2Ptfs4k, kIdr2Ptfs4k | (6u << 4)}) {
        Model a; a.r[kIdr2] = bad; assert(!a.planReady());
    }
    { Model a; a.r[kIdr1] |= 1u << 31; assert(!a.planReady()); }
    { Model a; a.r[kIdr1] = (6u << 28) | (80u << 16) | banks;
      a.r[base(80) + kCbTtbr1Lo] = 1; assert(!a.planReady()); }
    { Model a; a.route(2, kSid, 4); a.route(3, kSid, 5); assert(!a.planReady()); }
    { Model a; a.route(2, kSid | (1u << 16), 4); assert(!a.planReady()); }
    { Model a; a.route(2, kSid, 81); assert(!a.planReady()); }
    { Model a; a.route(2, kSid, (3u << 16)); assert(!a.planReady()); }
    { Model a; a.route(2, kSid, 80); assert(a.planReady() && a.state.bank == 79); }
    { Model a; a.r[base(81) + kCbTtbr1Lo + 4] = 80u << 16;
      a.r[base(79) + kCbFsr] = 2; a.route(4, 0x80, 78);
      assert(a.planReady() && a.state.bank == 77); }
    for (int change = 0; change < 6; ++change) {
        Model a; assert(a.planReady());
        if (change == 0) a.route(4, 0x80, a.state.bank);
        if (change == 1) a.route(a.state.slot, 0x90, 4);
        if (change == 2) ++a.r[kIdr1];
        if (change == 3) a.r[base(81) + kCbTtbr0Hi] = a.state.bank << 16;
        if (change == 4) pt[1024 + 32] = data | kLeafRw | 3;
        if (change == 5) pt[1024] &= ~(1ull << 11);
        assert(!a.load() && a.writes.empty() && safeToRelease(a.state));
    }
}
void transactions() {
    for (bool existing : {false, true}) {
        Model a;
        if (existing) a.route(5, kSid, 1u << 16);
        assert(a.planReady() && a.writes.empty());
        assert(a.load() && a.valid() && !safeToRelease(a.state));
        auto &s = a.state;
        assert(s.slot == (existing ? 5u : 2u));
        const auto n = a.writes.size();
        assert(!a.planReady() && !a.load() && !a.release(false) && a.writes.size() == n);
        pt[1024 + 7] ^= 4096; assert(!a.valid()); pt[1024 + 7] ^= 4096;
        a.r[s.cb + kCbFsr] = 2; assert(!a.valid()); a.r[s.cb + kCbFsr] = 0;
        a.r[s.cb + kCbTcr2] ^= 1; assert(!a.valid()); a.r[s.cb + kCbTcr2] ^= 1;
        assert(a.valid() && a.release() && safeToRelease(s));
        assert(!a.r[smrOffset(s.slot)] && !a.r[s.cb] && !a.r[s.cb + kCbTtbr0Hi]);
    }
    { Model a; assert(a.planReady()); a.stall = a.state.cb + kCbTlbStatus;
      assert(!a.load() && a.polls == 5 && !a.state.routed && !safeToRelease(a.state));
      a.stall = ~0u; assert(a.release() && safeToRelease(a.state)); }
    { Model a; assert(a.planReady()); a.stall = kTlbGStatus;
      assert(!a.load() && a.polls == 5 && a.state.routed);
      assert(!a.release() && !safeToRelease(a.state)); }
    { Model a; assert(a.planReady()); a.ignore = a.state.cb + kCbTcr2;
      assert(!a.load() && !a.state.routed && a.release()); }
    { Model a; assert(a.planReady()); a.ignore = smrOffset(a.state.slot);
      assert(!a.load() && !a.valid() && a.release()); }
    { Model a; assert(a.planReady()); a.contest = true;
      assert(!a.load() && !a.state.routed && !a.release() && !safeToRelease(a.state)); }
    { Model a; assert(a.planReady() && a.load()); a.r[a.state.cb + kCbFsr] = 1u << 30;
      const auto n = a.writes.size();
      assert(!a.valid() && !a.release() && !safeToRelease(a.state) && n == a.writes.size()); }
    { Model a; assert(a.planReady() && a.load());
      auto wr = a.wr();
      auto stalledDuringSync = [&](uint32_t o, uint32_t v) {
          wr(o,v);
          if (o == kTlbGSync) a.r[a.state.cb + kCbFsr] = 1u << 30;
      };
      assert(!restore(a.state, true, a.rd(), stalledDuringSync, a.timeout()));
      assert(!safeToRelease(a.state) && a.r[a.state.cb] && !a.r[smrOffset(a.state.slot)]); }
    { Model a; assert(a.planReady() && a.load()); a.ignore = smrOffset(a.state.slot);
      assert(!a.release() && !safeToRelease(a.state) && a.r[a.state.cb]); }
    { Model a; assert(a.planReady() && a.load()); a.route(a.state.slot, 0x72, 4);
      const auto n = a.writes.size();
      assert(!a.valid() && !a.release() && !safeToRelease(a.state) && n == a.writes.size()); }
}
} // namespace

int main() {
    pageTables();
    ownership();
    transactions();
    std::puts("PASS OPD2413 USB S1 128 KiB, 32 pages only, 4 GiB aperture, halted ownership and rollback");
}
