// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only IRQ gate test. No IOKit, MMIO, or device code is linked.
#define ERHAI_PUMP_IRQ_HOST_TEST 1
#include "../ErhaiPump.cpp"
#include <cassert>
#include <cstdio>

struct Pin {
    const bool *page = nullptr;
    const bool *s = nullptr;
    bool ok = false;
    mutable unsigned reads = 0;
    bool live() const {
        assert(s && page);
        return ok && *s;
    }
    bool latched() const {
        assert(ok && s && *s && page);
        ++reads;
        return *page;
    }
};

int main() {
    using erhaipump::pumpIrqLive;
    using erhaipump::pumpIrqPending;
    bool edge = true, up = true;
    Pin p;
    // Primary present, GPIO unavailable, or pin not owned by this CPU.
    assert(!pumpIrqPending(p, false, false));
    assert(!pumpIrqLive(p, false));
    p.s = &up;
    assert(!pumpIrqPending(p, true, true)); // No mapped page.
    p.page = &edge;
    p.s = nullptr;
    assert(!pumpIrqPending(p, true, true)); // Slot lookup failed.
    p.s = &up;
    assert(!pumpIrqPending(p, true, true)); // Slot not claimed.
    p.ok = true;
    assert(!pumpIrqPending(p, false, true));
    assert(!pumpIrqPending(p, true, false)); // PPS only, no serial PHY.
    up = false;
    assert(!pumpIrqPending(p, true, true)); // Summary disabled.
    assert(p.reads == 0);
    up = true;
    assert(pumpIrqLive(p, true));
    assert(pumpIrqPending(p, true, true) && p.reads == 1);
    edge = false;
    assert(!pumpIrqPending(p, true, true) && p.reads == 2);
    puts("PASS charge-pump IRQ: unmapped, unbound, PPS only, disabled and live latch");
}
