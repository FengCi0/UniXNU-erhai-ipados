// SPDX-License-Identifier: GPL-2.0-only
// OPD2413 diagnostic build only. No pump session or USBSS switch writer.
#if !defined(ERHAI_IPADOS27) || !defined(ERHAI_PUMP_PROBE_ONLY)
#error "The pump observer is not part of a daily image"
#endif
#include "Hardware.h"
#include "ErhaiPumpProbeBoard.h"
#include "ErhaiBoardConfig.h"
#include "ErhaiPumpProbe.h"
#include "Sm8750TlmmPins.h"
#include <kern/cpu_data.h>
#include <machine/machine_routines.h>
#include <libkern/libkern.h>
extern "C" int get_preemption_level(void);
extern "C" int armcpu_psci_idle_control(int, int);

namespace erhai_probe {
namespace {
struct Trace {
    unsigned ctl[2], lines, transfers, maxUs, held, released;
    unsigned before, biased, grant, finalCtl[2], pageWrites;
    int rc, io, restored;
};
struct Report {
    Source src;
    Trace tr[3];
    Chip chips[2];
    Switch sw;
    int psci;
    unsigned cycle;
    unsigned irqCtl, irqLevel;
    int irqOwner;
};
Report report{};
unsigned published;
Qualification pumpQualification{};
constexpr uint32_t mux = 0x3c, oe = 1u << 9, egpio = 1u << 11, apps = 1u << 12;
constexpr uint64_t pinStride = 4096;
constexpr unsigned kIrqGpio = ERHAI_CHARGE_PUMP_IRQ_GPIO;
static_assert(kIrqGpio == 163 && switchAddr == 0x0e && pumpAddr == 0x6f);

struct Pin {
    erhai::Mmio port{};
    unsigned ctl = 0, save = 0, free = 0;
    void snapshot() {
        ctl = port.read(0);
        save = port.read(4) & 2u;
        free = sm8750tlmm::released(ctl);
    }
    bool owned() const {
        return !(ctl & oe) && (!(ctl & egpio) || (ctl & apps)) && (ctl & mux) <= 4;
    }
    bool high() const { return port.read(4) & 1; }
    bool unchanged() const { return port.read(0) == ctl && (port.read(4) & 2u) == save; }
    void prepare() { port.write(0, free); port.write(4, 0); }
    void line(bool release) { port.write(0, release ? free : free | oe); }
    void restore() { line(true); port.write(4, save); port.write(0, ctl); }
};

// A read transaction never sleeps. On this kernel PSCI idle is not
// installed. Reject dynamic idle modes, and pin only the executing core
// for a single register read. This is NOT a system-wide PSCI latency vote.
struct Observer {
    unsigned index;
    Trace &log;
    Pin data{}, clock{};
    sm8750i2c::TimedI2c wire{};
    uint64_t limit = 0;
    bool selected = false;
    bool restoring = false;
    static uint64_t ticks(unsigned ns) {
        uint64_t v = 0;
        nanoseconds_to_absolutetime(ns, &v);
        return v + 2;
    }
    unsigned lines() const { return unsigned(data.high()) | (unsigned(clock.high()) << 1); }
    int acquire() {
        const unsigned *pins = busPins[index];
        if (!data.port.open(tlmm + pins[0]*pinStride, pinStride) ||
            !clock.port.open(tlmm + pins[1]*pinStride, pinStride)) return NoMapping;
        data.snapshot(); clock.snapshot();
        log.ctl[0] = data.ctl; log.ctl[1] = clock.ctl;
        log.lines = log.before = lines();
        const bool claim = primaryGrant(index, data.ctl, clock.ctl, log.lines);
        if (!claim && (!data.owned() || !clock.owned() || ((data.ctl ^ clock.ctl) & mux))) return Unowned;
        const bool parked = parkedSecondary(index, data.ctl, clock.ctl, log.lines);
        if (!parked && log.lines != 3) return NotIdle;
        // Reject activity in the original mux. No QUP reset, IRQ or bus recovery.
        for (unsigned i = 0; i < 128; ++i) {
            if ((log.lines = lines()) != log.before) return NotIdle;
            IODelay(1);
        }
        if (!data.unchanged() || !clock.unchanged()) return Changed;
        const auto &n = sm8750i2c::kStandardModeNs;
        wire.configure({this,
            [](void *b, bool release) { static_cast<Observer *>(b)->data.line(release); },
            [](void *b, bool release) { static_cast<Observer *>(b)->clock.line(release); },
            [](void *b) { return static_cast<Observer *>(b)->data.high(); },
            [](void *b) { return static_cast<Observer *>(b)->clock.high(); },
            [](void *) -> uint64_t { return mach_absolute_time(); }},
            {ticks(n[0]), ticks(n[1]), ticks(n[2]), ticks(n[3]), ticks(n[4]), ticks(n[5]),
             ticks(n[6]), ticks(n[7]), ticks(12000)});
        if (lines() != log.before) return NotIdle;
        if (parked) {
            // SDA first, while the clock is low. Only the pull changes.
            // Leave both output enables clear even if the bus stays low.
            data.port.write(0, data.free);
            IODelay(12);
            if (lines() == 1) {
                clock.port.write(0, clock.free);
                IODelay(12);
                log.biased = 1;
            }
            bool idle = log.biased && data.port.read(0)==data.free && clock.port.read(0)==clock.free;
            for (unsigned i = 0; idle && i < 128; ++i) {
                idle = lines() == 3;
                IODelay(1);
            }
            log.lines = lines();
            if (!idle || log.lines != 3) {
                clock.port.write(0,clock.ctl);
                IODelay(12);
                data.port.write(0,data.ctl);
                log.restored = data.unchanged() && clock.unchanged() ? 1 : -1;
                return log.restored == 1 ? NotIdle : Changed;
            }
        }
        // Same take/give ordering as Sm8750TlmmPins.h. The only eGPIO grant
        // is the observed input pair on 206/207. Verify acquisition before
        // sending a START or driving either line low.
        selected = true;
        data.prepare(); clock.prepare();
        IODelay(12);
        if (data.port.read(0) != data.free || clock.port.read(0) != clock.free ||
            (data.port.read(4) & 2u) || (clock.port.read(4) & 2u)) return Changed;
        if ((log.lines = lines()) != 3) return NotIdle;
        if (claim) {
            if (data.free != 0x1803 || clock.free != 0x1803) return Changed;
            log.grant = 1;
            for (unsigned i=0;i<128;++i) {
                if ((log.lines=lines())!=3 || data.port.read(0)!=data.free ||
                    clock.port.read(0)!=clock.free) return NotIdle;
                IODelay(1);
            }
        }
        limit = mach_absolute_time() + ticks(20000000);
        return 0;
    }
    void close() {
        if (selected) {
            if (data.port.read(0) != data.free || clock.port.read(0) != clock.free ||
                (data.port.read(4) & 2u) || (clock.port.read(4) & 2u) || (log.lines = lines()) != 3)
                log.rc = Changed;
            if (log.biased) {
                clock.restore();
                IODelay(12);
                data.restore();
            } else {
                data.restore();
                clock.restore();
            }
            selected = false;
            log.finalCtl[0] = data.port.read(0);
            log.finalCtl[1] = clock.port.read(0);
            log.restored = data.unchanged() && clock.unchanged() ? 1 : -1;
            if (log.restored < 0) log.rc = Changed;
        }
        data.port.close(); clock.port.close();
    }
    bool read(uint8_t reg, uint8_t *dst, unsigned n) {
        if (!dst || !readable(index,reg,n) || (restoring && reg != 0)) return fail(Invalid);
        return transfer(false,reg,dst,n);
    }
    bool selectPage(uint8_t page) {
        if (index != 2 || restoring || (page != 0 && page != 4)) return fail(Invalid);
        // A failed ACK can follow a successful page change. Keep the first
        // fault for reporting, but allow the dedicated restore and read-back.
        if (page == 0) restoring = true;
        return transfer(true,page,nullptr,0);
    }
private:
    bool fail(int rc) {
        if (!log.io) log.io=rc;
        return false;
    }
    bool transfer(bool selector,uint8_t reg,uint8_t *dst,unsigned n) {
        if (!selected || (log.io && !restoring)) return false;
        if (!restoring && mach_absolute_time() >= limit) return fail(TimeLimit);
        if (get_preemption_level() || armcpu_psci_idle_control(0,0) != -1) return fail(NoHold);
        if (data.port.read(0) != data.free || clock.port.read(0) != clock.free ||
            (data.port.read(4) & 2u) || (clock.port.read(4) & 2u) || lines()!=3) return fail(Changed);
        const uint8_t addr = index == 2 ? switchAddr : pumpAddr;
        const uint64_t start = mach_absolute_time();
        disable_preemption();
        ++log.held;
        const int err = selector ? wire.selectUsbssPage(reg) : wire.readIdleRegister(addr,reg,dst,n);
        const uint64_t span = mach_absolute_time() - start;
        enable_preemption();
        ++log.released;
        if (selector) ++log.pageWrites;
        else ++log.transfers;
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(span, &ns);
        if (ns / 1000 > log.maxUs) log.maxUs = unsigned(ns / 1000);
        if (err) return fail(err);
        return ns <= 2000000 || fail(TimeLimit);
    }
};

void sample(Report &r) {
    // Observe the pin only. Never touch INTR_CFG, INTR_STATUS or ownership.
    erhai::Mmio irq{};
    r.irqOwner = -1;
    if (irq.open(tlmm + kIrqGpio * pinStride, pinStride)) {
        r.irqCtl = irq.read(0);
        r.irqLevel = irq.read(4) & 1u;
        if (r.irqCtl != ~0u && r.irqCtl == irq.read(0))
            r.irqOwner = !(r.irqCtl & egpio) || (r.irqCtl & apps);
    }
    irq.close();
    r.psci = armcpu_psci_idle_control(0,0);
    for (auto &t : r.tr) t.rc = Unavailable;
    if (r.psci != -1 || get_preemption_level()) return;
    for (unsigned idx = 0; idx < 3; ++idx) {
        auto &tr = r.tr[idx];
        Observer b{idx,tr};
        tr.rc = b.acquire();
        if (!tr.rc)
            tr.rc = idx == 2 ? inspectSwitch(b,r.sw) : inspectPump(b,r.chips[idx]);
        b.close();
        if (tr.restored < 0 || tr.held != tr.released || tr.rc == Live ||
            tr.rc == Unstable || tr.io == TimeLimit || tr.io == NoHold) break;
    }
}
} // namespace
} // namespace erhai_probe

// Single writer on the battery worker. Once published, no later log
// request, cable change or wake can cause a new transaction.
extern "C" void erhai_pump_probe_once(const erhai_probe::Source *src, unsigned cycle) {
    using namespace erhai_probe;
    if (__atomic_load_n(&published,__ATOMIC_ACQUIRE)) return;
    if (!src || !pumpQualification.accept(*src,cycle,erhai::nowMs())) return;
    report.src=*src; report.cycle=cycle;
    sample(report);
    __atomic_store_n(&published,1u,__ATOMIC_RELEASE);
}

extern "C" int erhai_pump_probe_snapshot(char *dst, unsigned bytes) {
    using namespace erhai_probe;
    if (!dst || !bytes) return 0;
    const bool done = __atomic_load_n(&published,__ATOMIC_ACQUIRE);
    int n;
    if (!done) {
        n=snprintf(dst,bytes,"[pump] probe=1 done=0\n");
    } else {
        const auto &r=report;
        const auto &a=r.chips[0], &b=r.chips[1];
        const auto &m=r.tr[0], &s=r.tr[1], &w=r.tr[2];
        n=snprintf(dst,bytes,
            "[pump] probe=1 done=1 cycle=%u rc=%d/%d/%d i2c=%d/%d/%d id=%d/%d "
            "ctrl=%d/%d status=%d/%d mode=%d/%d adc=%d/%d mask=%d/%d plausible=%u/%u "
            "vbus_mv=%d/%d ibus_ma=%d/%d vbat_mv=%d/%d die_dc=%d/%d page=%d usbss_id=%08x rev=%d "
            "usb_mc=%d batt_mc=%d cell_cc=%d psci=%d held=%u released=%u "
            "ctl=%x/%x/%x/%x/%x/%x before=%u/%u/%u bias=%u lines=%u/%u/%u restore=%d/%d/%d reads=%u/%u/%u max_us=%u/%u/%u "
            "grant=%u primary_after=%x/%x page_writes=%u page_after=%d page_ok=%u enable=%d select0=%d dpdm=%s "
            "irq_gpio=%u irq_ctl=%x irq_ap=%d irq_level=%u qos_api=0\n",
            r.cycle,m.rc,s.rc,w.rc,m.io,s.io,w.io,a.id,b.id,a.ctrl,b.ctrl,a.status,b.status,
            a.mode,b.mode,a.adc,b.adc,a.mask,b.mask,a.valid,b.valid,
            a.vbus,b.vbus,a.ibus,b.ibus,a.vbat,b.vbat,a.die,b.die,r.sw.page,r.sw.signature,r.sw.revision,
            r.src.usbMc,r.src.battMc,r.src.cellCenti,r.psci,
            m.held+s.held+w.held,m.released+s.released+w.released,
            m.ctl[0],m.ctl[1],s.ctl[0],s.ctl[1],w.ctl[0],w.ctl[1],m.before,s.before,w.before,s.biased,
            m.lines,s.lines,w.lines,
            m.restored,s.restored,w.restored,m.transfers,s.transfers,w.transfers,m.maxUs,s.maxUs,w.maxUs,
            m.grant,m.finalCtl[0],m.finalCtl[1],w.pageWrites,r.sw.finalPage,r.sw.restored,r.sw.enable,
            r.sw.select,r.sw.soc ? "soc" : "unknown",kIrqGpio,r.irqCtl,r.irqOwner,r.irqLevel);
    }
    if (n <= 0 || unsigned(n) >= bytes) { dst[0]=0; return 0; }
    return n;
}
