// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413/24926 host-only replay. Build with the same include paths as
// session.cpp. Its reference 5 A / 80 W expectations remain independent.
#ifndef ERHAI_IPADOS27
#define ERHAI_IPADOS27 1
#endif
#define ERHAI_SESSION_FIXTURE_ONLY 1
#include "session.cpp"
#include "ChargeModel.h"

namespace {
void envelopes() {
    using namespace erhaipower::envelope;
    const int soc[] = {20, 35, 55, 75, 85, 90};
    const int temp[] = {49, 119, 159, 209, 349, 439, 509};
    for (unsigned s = 0; s < 6; ++s) {
        for (unsigned t = 0; t < 7; ++t) {
            const Curve *p = selectPps(soc[s], temp[t]);
            assert(p == &pps33::profile[s][t] && p->count);
            for (unsigned i = 0; i < p->count; ++i) {
                assert(p->steps[i].ma && p->steps[i].ma <= 3000);
                assert(p->steps[i].last == (i + 1 == p->count));
                if (i) assert(p->steps[i].ma <= p->steps[i-1].ma);
            }
            const Curve *v = select(soc[s], temp[t]);
            assert(v && v->count);
            for (unsigned i = 0; i < v->count; ++i) assert(v->steps[i].ma <= 6100);
        }
    }
    assert(!selectPps(50, 510) && !selectPps(50, -1));
    assert(!selectPps(101, 250) && !selectPps(-1, 250));
    assert(selectPps(50, 250)->steps[0].ma == 3000);
    assert(selectPps(56, 250)->steps[0].ma == 2500);
    for (uint8_t id : {0x6c, 0x4b, 0x3b, 0x32}) assert(entryCode(id) == 61);
    puts("PASS 42 PPS and 42 VOOC curve positions, 3 A and 6.1 A ceilings");
}

void ppsCaps() {
    for (unsigned grant : {1500u, 3000u, 5000u}) {
        Bench b;
        // No TLMM IRQ or D+/D- switch. The simulated read-write probe
        // below is deliberately limited to the host register fixture.
        assert(!b.sim.s.probe(false, false));
        b.sim.log.clear();
        b.open(grant, 21000);
        unsigned target = grant < 3000 ? grant : 3000;
        const PumpStatus &st = b.sim.out.status;
        assert(b.buckOffAtOpen && !st.ready && st.ppsReady && st.ppsTargetMa == target);
        assert(!b.sim.pump[0].on());
        b.run(499);
        assert(!b.sim.pump[0].on());
        b.run(1);
        assert(b.sim.pump[0].on() && !st.delivering);
        assert(b.runSuspended(20000) && st.delivering && b.total() == int(target));
        assert(b.requests.size() >= 2 && b.sim.in.want.ppsMa == target);
        for (auto request : b.requests) {
            assert(request.first >= 5000 && request.first <= 10500);
            assert(request.second && request.second <= target);
            assert(request.first * request.second <= 31500000);
        }
        assert(!b.sim.routes(true) && !b.sim.routes(false));
        assert(b.sim.find(0, 0, 0x2b, [](uint16_t) { return true; }) == SIZE_MAX);
        for (int chip = 0; chip < (target == 3000 ? 2 : 1); ++chip) {
            const size_t wd = b.sim.find(0, chip, 0x09, [](uint16_t v) { return v == 0x14; });
            const size_t enabled = b.sim.find(0, chip, 0x07, chgOn);
            assert(wd < enabled && enabled != SIZE_MAX);
        }
        printf("PASS PPS grant %u mA -> %u mA, no IRQ or D+/D- routing\n", grant, target);
    }
}

void losses() {
    for (int mode = 0; mode < 5; ++mode) {
        Bench b;
        b.open(3000);
        b.run(6000);
        assert(b.sim.out.status.delivering && b.sim.pump[0].on() && b.sim.pump[1].on());
        const char *reason = nullptr;
        switch (mode) {
        case 0: b.sim.in.gauge.ageMs = 1001; reason = "source-or-battery-unavailable"; break;
        case 1: b.sim.in.want.online = false; reason = "source-or-battery-unavailable"; break;
        case 2: b.sim.in.want.ppsRefused = true; reason = "request-refused"; break;
        case 3: b.sim.in.gauge.temp = 510; reason = "battery-limit"; break;
        case 4: b.sim.now += 5100; reason = "pump-watchdog-deadline"; break;
        }
        b.step();
        b.run(600);
        assert(b.sim.out.status.end != PumpStatus::Running && !b.sim.out.status.needsBuckOff);
        assert(!b.sim.pump[0].on() && !b.sim.pump[1].on() && !strcmp(b.sim.s.lastExit, reason));
    }
    for (int ma : {7400, 7401}) {
        Bench b;
        b.open(3000);
        b.run(6000);
        b.sim.in.gauge.ma = ma;
        b.run(10000);
        assert((b.sim.out.status.end == PumpStatus::Running) == (ma == 7400));
        if (ma == 7401) assert(!strcmp(b.sim.s.lastExit, "battery-overcurrent"));
    }
    puts("PASS PPS gauge age, source loss, refusal, cell temperature, watchdog lapse and 7.4 A overcurrent");
}

void connectors() {
    for (int i : {0, 1}) {
        for (int clipped : {-40960, 130048}) {
            Bench invalid;
            invalid.open(3000);
            invalid.run(6000);
            assert(invalid.sim.out.status.delivering);
            invalid.sim.temps[i] = clipped;
            invalid.runSuspended(900);
            assert(invalid.sim.out.status.blocked && !invalid.sim.out.status.delivering);
            assert(!invalid.sim.pump[0].on() && !invalid.sim.pump[1].on());
            assert(!strcmp(invalid.sim.s.lastExit, "connector-adc"));
        }
        Bench b;
        b.open(3000);
        b.run(6000);
        assert(b.sim.out.status.delivering);
        b.sim.temps[i] = 80000;
        const auto start = b.sim.now;
        b.runSuspended(8200);
        const auto elapsed = b.sim.now - start;
        assert(b.sim.out.status.blocked && !b.sim.out.status.delivering);
        assert(!b.sim.pump[0].on() && !b.sim.pump[1].on());
        assert(!strcmp(b.sim.s.lastExit, "connector-hot") && elapsed >= 7200 && elapsed <= 8100);
        printf("OBSERVED connector %d at 80 C to PPS trip %llu ms (debounced)\n",
               i, static_cast<unsigned long long>(elapsed));
    }
    puts("PASS both connector ADC endpoints shut down both simulated pumps");
}

// Feed the simulated source and pump into the actual policy. Only update
// VBUS when the simulated source returns the new voltage. An ACK by itself
// must not retire the rollback obligation.
void rollback() {
    using namespace erhaipower;
    ChargeModel model{};
    model.otgBoostMa = 0;
    model.maxInputUA = 2000000;
    Facts f{};
    f.battery.known = f.battery.qualified = true;
    f.battery.capacity = 5000;
    f.battery.temp = 250;
    f.battery.mv = 3900;
    f.battery.ma = 500;
    f.battery.fccKnown = f.battery.fccMaxKnown = f.battery.enableKnown = true;
    f.battery.fccUA = 4000000;
    f.battery.fccMaxUA = 6000000;
    f.battery.enable = 1;
    f.usb.known = f.usb.online = f.usb.ibusKnown = true;
    f.usb.vbusUV = 5000000;
    f.usb.adapterType = 17;
    f.usb.iclUA = 1500000;
    f.port.known = f.port.connected = f.port.sink = f.port.pd = true;
    f.port.pdos = 3;
    f.port.pdo[0] = (5000u / 50 << 10) | 300;
    f.port.pdo[1] = (9000u / 50 << 10) | 300;
    f.port.pdo[2] = 0xc0000000u | (21000u / 100 << 17) | (3300u / 100 << 8) | 60;
    Bench pump;
    assert(!pump.sim.s.probe(false, false));
    pump.sim.stepNow();
    f.pump = pump.sim.out.status;
    std::vector<Write> log;
    auto step = [&] {
        const Write w = model.decide(f, pump.sim.now);
        pump.sim.in.want = model.pumpWant;
        pump.src.on = model.pumpWant.ppsEntered;
        pump.settle();
        pump.sim.stepNow();
        f.pump = pump.sim.out.status;
        if (w.valid) {
            log.push_back(w);
            model.ack(0, pump.sim.now);
            if (w.lever == Icl) f.usb.iclUA = w.value;
            if (w.lever == Fcc) f.battery.fccUA = w.value;
            if (w.lever == ChgEn) f.battery.enable = w.value;
            if (w.lever == PpsMv && w.value > 5000) f.usb.vbusUV = 1000u * w.value;
            if (f.stop && (w.lever == PpsMv || w.lever == Pdo))
                assert(!pump.sim.pump[0].on() && !pump.sim.pump[1].on() && w.value == 5000);
        }
        pump.sim.now += 50;
    };
    for (int i = 0; i < 160; ++i) step();
    assert(f.pump.delivering && pump.sim.pump[0].on() && pump.sim.pump[1].on());
    assert(model.supply.ppsDirty && f.usb.vbusUV > 5000000);
    f.stop = true;
    log.clear();
    for (int i = 0; i < 16; ++i) step();
    assert(!pump.sim.pump[0].on() && !pump.sim.pump[1].on());
    assert(model.supply.ppsDirty && model.supply.ppsReverted);
    assert(log.size() >= 7);
    assert(log[0].lever == PpsMa && log[1].lever == PpsMv && log[2].lever == Mos && log[2].value == 0);
    assert(log[3].lever == FastAllow && log[3].value == 0 && log[4].lever == ChgEn && log[4].value == 0);
    assert(log[5].lever == PpsEn && log[5].value == 0 && log[6].lever == Pdo);
    f.usb.vbusUV = 5000000;
    for (int i = 0; i < 16; ++i) step();
    assert(!model.supply.ppsDirty && !model.pumpWant.session);
    puts("PASS pump-off before PPS rollback, 5 V requested, ACK with VBUS still high keeps rollback pending");
}
} // namespace

int main() {
    envelopes();
    ppsCaps();
    losses();
    connectors();
    rollback();
    // The original shared suite also exercises these two fault fences.
    fence();
    ppsOvp();
    puts("OBSERVED stop fences: SUPERVOOC 1001 ms, PPS 5001 ms. No device I/O.");
}
