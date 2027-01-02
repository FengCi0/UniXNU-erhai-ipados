// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 (SM8750), iPadOS 27.0.1 (24A446). Static-kernel host for upstream
// erhaipump::Session (dual SC8547A + WCD939x USBSS: 67 W SUPERVOOC and 31.5 W PPS)
// driven by ErhaiBattery's ChargeModel over PumpLink.h.
#if defined(ERHAI_IPADOS27) && !defined(ERHAI_PUMP_PROBE_ONLY)
#include "ErhaiPump27.h"
#include "ErhaiPumpBoard.h"
#include "PumpLink.h"
#include "PumpSession.h"
#include "PumpRegisters.h"
#include "UsbssSwitch.h"
#include "ErhaiPumpCpuHold.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <sys/random.h>
#include <libkern/libkern.h>
#include <Sm8750TlmmIrq.h>
#include <Sm8750TlmmPins.h>

extern "C" int sm8750_thermal_connector(const char *name, int32_t *milliC, uint64_t *atMs);
extern "C" int armcpu_psci_idle_control(int set, int value);

namespace erhaipump27 {
namespace {
using erhaipower::PumpFeed;
using erhaipower::PumpPower;
using erhaipower::PumpStatus;
using erhaipower::PumpWant;
using erhaipump::CpuLatencyHold;
using erhaipump::Hardware;
using erhaipump::Input;
using erhaipump::Output;
using erhaipump::Session;
using erhaipump::kConnectors;
using erhaipump::kIrqGpio;
using erhaipump::kPumpAddress;
using erhaipump::kPumpPins;
using erhaipump::kSessionConfig;
using erhaipump::kTlmm;
using erhaipump::kUsbssAddress;
using erhaipump::kUsbssPins;
namespace sc8547a = erhaipump::sc8547a;
namespace usbss = erhaipump::usbss;
using sm8750i2c::I2cTiming;
using sm8750i2c::kFastModeNs;
using sm8750i2c::kStandardModeNs;
using sm8750tlmm::Gpio;
using sm8750tlmm::i2cTiming;
using sm8750tlmm::kCtlConfig;
using sm8750tlmm::kCtlPullUp;
using Bus = sm8750tlmm::I2cBus;

constexpr uint8_t kRxDataDone = 0x02;
constexpr uint64_t kConnectorMaxAgeMs = 3000;
constexpr uint64_t kIdleWaitMs = 5000;
constexpr uint64_t kTeardownRetryMs = 1100;
constexpr uint32_t kTelemetryMs = 500;
constexpr int kENODATA = 96;

static uint64_t uptimeMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static uint64_t ticks(uint64_t ns) {
    uint64_t t = 0;
    nanoseconds_to_absolutetime(ns, &t);
    return t;
}

static int scaled(const sc8547a::Adc &a, const uint8_t d[2]) {
    return int((uint32_t(d[0] & a.highMask) << 8 | d[1]) * a.num / a.den);
}

static bool irqLive(const sm8750tlmm::Pin &pin, bool attached) {
    return attached && pin.page && pin.s && pin.live();
}

static bool irqPending(const sm8750tlmm::Pin &pin, bool attached, bool ready) {
    return ready && irqLive(pin, attached) && pin.latched();
}

// On iPadOS 27 (24A446) PSCI deep CPU idle is disabled (armcpu_psci_idle_control(0,0) == -1).
// If dynamic PSCI idle is ever enabled at runtime, pause it while SUPERVOOC holds the bus.
struct StaticCpuLatencyPort {
    int savedMode = -1;
    int hold(uint32_t) {
        const int cur = armcpu_psci_idle_control(0, 0);
        if (cur <= 0) return 1;
        if (armcpu_psci_idle_control(1, 0) < 0) return -1;
        savedMode = cur;
        return 2;
    }
    void release(int handle) {
        if (handle == 2 && savedMode > 0) {
            (void)armcpu_psci_idle_control(1, savedMode);
            savedMode = -1;
        }
    }
};

struct SessionBox {
    Session s;
    SessionBox(const Hardware &hw, const Session::Config &cfg) : s(hw, cfg) {}
    static void *operator new(size_t, void *p) noexcept { return p; }
    static void operator delete(void *, void *) noexcept {}
};

struct Snap {
    uint32_t started, mode, ready, ppsReady, irqAttached, switchPresent, usable;
    uint32_t irqState, irqForeign;
    uint32_t kind, end, responded, delivering, needsBuckOff, buckReady, blocked, faulted;
    uint32_t watts, code, rehandshakes, rxErrors, txErrors, missedAsks, maxFrameUs, maxGapMs;
    uint32_t i2cErrors[3];
    uint64_t frames;
    int32_t model, vbusMv, ibus0, ibus1, vbatMv;
    char lastExit[32];
};

static volatile uint32_t snapSeq;
static Snap publishedSnap{};

static void recordSnap(const Snap &s) {
    __atomic_fetch_add(&snapSeq, 1u, __ATOMIC_RELEASE);
    publishedSnap = s;
    __atomic_fetch_add(&snapSeq, 1u, __ATOMIC_RELEASE);
}

static Snap readSnap() {
    Snap out{};
    for (unsigned tries = 0; tries < 64; ++tries) {
        const uint32_t a = __atomic_load_n(&snapSeq, __ATOMIC_ACQUIRE);
        if (a & 1u) continue;
        out = publishedSnap;
        const uint32_t b = __atomic_load_n(&snapSeq, __ATOMIC_ACQUIRE);
        if (a == b) return out;
    }
    return out;
}

alignas(SessionBox) static uint8_t sessionStorage[sizeof(SessionBox)];

struct Driver {
    unsigned mode = 0;
    Bus pumps[2]{}, usbss{};
    Gpio irqGpio{};
    sm8750tlmm::Pin irqPin{};
    sm8750irq::Waiter own{};
    volatile uint32_t *word = nullptr;
    SessionBox *box = nullptr;
    Session *session = nullptr;
    CpuLatencyHold cpuHold{};
    StaticCpuLatencyPort cpuPort{};
    bool ready = false, irqAttached = false, switchPresent = false, usable = false;
    PumpStatus status{};
    uint8_t activeKind = PumpWant::Svooc;
    uint32_t attachment = 0;
    uint64_t random = 0;
    int32_t ibus[2] = {}, vbusMv = 0, vbatMv = 0;
    uint64_t frames = 0, lastFrameMs = 0;
    uint32_t maxFrameUs = 0, maxGapMs = 0;
    uint64_t publishedAt = 0;
    IOLock *lock = nullptr;
    bool quit = false, finished = false, modelWoke = false, running = false;
    char irqWhy[64] = {};

    void kick() {
        volatile uint32_t *w = __atomic_load_n(&word, __ATOMIC_ACQUIRE);
        if (w) sm8750irq::kick(w);
    }

    static void wakeEntry(void *ctx) {
        auto *self = static_cast<Driver *>(ctx);
        if (!self->lock) return;
        IOLockLock(self->lock);
        self->modelWoke = true;
        IOLockUnlock(self->lock);
        self->kick();
    }

    int pumpRead(unsigned chip, uint8_t reg, uint8_t *data, unsigned n) {
        Bus &b = pumps[chip & 1u];
        return b.taken ? b.read(kPumpAddress, reg, data, n) : -19;
    }

    int pumpWrite(unsigned chip, const uint8_t *bytes, unsigned n) {
        Bus &b = pumps[chip & 1u];
        return b.taken ? b.write(kPumpAddress, bytes, n) : -19;
    }

    int switchPage(uint16_t reg) {
        uint8_t page = 0;
        int ret = usbss.read(kUsbssAddress, usbss::kPageSelect, &page, 1);
        if (!ret && page != uint8_t(reg >> 8)) {
            const uint8_t tx[] = {usbss::kPageSelect, uint8_t(reg >> 8)};
            ret = usbss.write(kUsbssAddress, tx, sizeof tx);
        }
        return ret;
    }

    int switchRead(uint16_t reg, uint8_t *value) {
        const int ret = switchPage(reg);
        return ret ? ret : usbss.read(kUsbssAddress, uint8_t(reg), value, 1);
    }

    int switchWrite(uint16_t reg, uint8_t value) {
        const int ret = switchPage(reg);
        const uint8_t tx[] = {uint8_t(reg), value};
        return ret ? ret : usbss.write(kUsbssAddress, tx, sizeof tx);
    }

    usbss::UsbssIo usbssIo() {
        return {this,
            [](void *ctx, uint16_t reg, uint8_t *value) {
                return static_cast<Driver *>(ctx)->switchRead(reg, value);
            },
            [](void *ctx, uint16_t reg, uint8_t value) {
                return static_cast<Driver *>(ctx)->switchWrite(reg, value);
            },
            [](void *, uint32_t us) { IODelay(us); }};
    }

    int routeDpdm(bool pump) {
        if (!switchPresent) return usbss::kErrNoDev;
        return usbss::routeDpdm(usbssIo(), pump);
    }

    int connectorTemp(unsigned which, int *mc) {
        int32_t milliC = 0;
        uint64_t at = 0;
        int ret = sm8750_thermal_connector(kConnectors[which & 1u], &milliC, &at);
        const uint64_t now = uptimeMs();
        if (!ret && (!at || now < at || now - at > kConnectorMaxAgeMs)) ret = -kENODATA;
        if (!ret) *mc = milliC;
        return ret;
    }

    Hardware hardware() {
        return {this,
            [](void *ctx, unsigned chip, uint8_t reg, uint8_t *value) {
                return static_cast<Driver *>(ctx)->pumpRead(chip, reg, value, 1);
            },
            [](void *ctx, unsigned chip, uint8_t reg, uint8_t value) {
                const uint8_t tx[] = {reg, value};
                return static_cast<Driver *>(ctx)->pumpWrite(chip, tx, sizeof tx);
            },
            [](void *ctx, unsigned chip, uint8_t reg, uint16_t *value) {
                auto *self = static_cast<Driver *>(ctx);
                uint8_t d[2] = {};
                const int ret = self->pumpRead(chip, reg, d, 2);
                if (ret) return ret;
                *value = uint16_t(d[0] | uint16_t(d[1]) << 8);
                if (reg == sc8547a::kIbus.reg) self->ibus[chip & 1u] = scaled(sc8547a::kIbus, d);
                else if (chip == 0 && reg == sc8547a::kVbus.reg) self->vbusMv = scaled(sc8547a::kVbus, d);
                else if (chip == 0 && reg == sc8547a::kVbat.reg) self->vbatMv = scaled(sc8547a::kVbat, d);
                else if (chip == 0 && reg == sc8547a::kRxBuffer && (d[1] & kRxDataDone)) {
                    const uint64_t now = uptimeMs();
                    ++self->frames;
                    if (self->lastFrameMs && now - self->lastFrameMs > self->maxGapMs)
                        self->maxGapMs = uint32_t(now - self->lastFrameMs);
                    self->lastFrameMs = now;
                }
                return 0;
            },
            [](void *ctx, unsigned chip, uint8_t reg, uint16_t value) {
                const uint8_t tx[] = {reg, uint8_t(value), uint8_t(value >> 8)};
                return static_cast<Driver *>(ctx)->pumpWrite(chip, tx, sizeof tx);
            },
            [](void *ctx, bool pump) { return static_cast<Driver *>(ctx)->routeDpdm(pump); },
            [](void *ctx, unsigned which, int *mc) { return static_cast<Driver *>(ctx)->connectorTemp(which, mc); },
            [](void *) { return uptimeMs(); },
            [](void *ctx) {
                auto *self = static_cast<Driver *>(ctx);
                const uint16_t v = uint16_t(self->random);
                self->random = (self->random >> 16) | (self->random << 48);
                return v;
            }};
    }

    bool probeBus(Bus &b, const unsigned pins[2], const I2cTiming &t) {
        if (!b.map(kTlmm, pins)) return false;
        b.take(t);
        // Secondary SC8547A (GPIO 68/69) boots pulled-down on OPD2413; wait for pull-up settle.
        for (unsigned i = 0; i < 20 && b.idle != 3u; ++i) {
            IODelay(10);
            b.idle = (b.sda.high() ? 1u : 0u) | (b.scl.high() ? 2u : 0u);
        }
        if (b.idle != 3u) {
            b.close();
            return false;
        }
        return true;
    }

    void setUp() {
        const I2cTiming fast = i2cTiming(kFastModeNs);
        const bool p0 = probeBus(pumps[0], kPumpPins[0], fast);
        const bool p1 = probeBus(pumps[1], kPumpPins[1], fast);

        if (mode >= 2u) {
            if (probeBus(usbss, kUsbssPins, i2cTiming(kStandardModeNs))) {
                uint8_t enable = 0, select = 0;
                switchPresent = !switchRead(usbss::kSwitchEnable, &enable) &&
                                !switchRead(usbss::kSwitchSelect0, &select);
                if (switchPresent) {
                    const unsigned dnl = (select >> 4) & 3u, dpr = (select >> 2) & 3u;
                    const bool on = (enable & usbss::kSwitchDpdmOn) == usbss::kSwitchDpdmOn;
                    if (on && dnl == 2u && dpr == 2u) (void)routeDpdm(false);
                }
                (void)switchPage(0);
            }
            if (irqGpio.open(kTlmm, kIrqGpio)) {
                irqGpio.snapshot();
                if (!irqGpio.island()) {
                    irqGpio.write(0, (irqGpio.ctl & ~kCtlConfig) | kCtlPullUp);
                    irqAttached = irqPin.open("ErhaiPump", kIrqGpio,
                                              reinterpret_cast<uintptr_t>(irqGpio.regs),
                                              sm8750irq::tlmm::Trigger::falling,
                                              irqWhy, sizeof irqWhy, true);
                    if (irqAttached) __atomic_store_n(&word, &irqPin.s->gen[irqPin.slot], __ATOMIC_RELEASE);
                }
            }
        }

        if (p0) {
            box = new (sessionStorage) SessionBox(hardware(), kSessionConfig);
            session = &box->s;
            ready = session->probe(mode >= 2u && irqAttached, mode >= 2u && switchPresent);
            status = session->step(Input{}).status;
        }
        (void)p1;
        usable = ready || status.ppsReady;
        if (ready && irqAttached) {
            irqPin.clear();
            irqPin.arm();
        }
        status.ready = ready;
    }

    bool frame(uint64_t wokeAt) {
        read_random(&random, sizeof random);
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(wokeAt, &ns);
        const boolean_t enabled = ml_set_interrupts_enabled(FALSE);
        const bool stepNow = session->irq(ns / 1000000ULL);
        const uint64_t done = mach_absolute_time();
        ml_set_interrupts_enabled(enabled);
        absolutetime_to_nanoseconds(done - wokeAt, &ns);
        if (ns / 1000ULL > maxFrameUs) maxFrameUs = uint32_t(ns / 1000ULL);
        return stepNow;
    }

    void sleepUntil(uint32_t seen, uint64_t deadline) {
        volatile uint32_t *w = __atomic_load_n(&word, __ATOMIC_ACQUIRE);
        if (!w || sm8750irq::generation(w) != seen) return;
        const uint64_t target = deadline ? deadline : mach_absolute_time() + ticks(kIdleWaitMs * 1000000ULL);
        if (assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(w)), THREAD_UNINT, target) != THREAD_WAITING)
            return;
        if (sm8750irq::generation(w) != seen) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            return;
        }
        thread_block(THREAD_CONTINUE_NULL);
    }

    void publish(uint64_t now, bool force) {
        if (!force && publishedAt && now < publishedAt + kTelemetryMs) return;
        publishedAt = now;
        Snap s{};
        s.started = 1u;
        s.mode = mode;
        s.ready = ready ? 1u : 0u;
        s.ppsReady = status.ppsReady ? 1u : 0u;
        s.irqAttached = irqAttached ? 1u : 0u;
        s.switchPresent = switchPresent ? 1u : 0u;
        s.usable = usable ? 1u : 0u;
        s.irqState = (irqPin.s ? irqPin.s->state : 0u);
        s.irqForeign = (irqPin.s ? irqPin.s->foreign : 0u);
        s.kind = activeKind;
        s.end = uint32_t(status.end);
        s.responded = status.responded ? 1u : 0u;
        s.delivering = status.delivering ? 1u : 0u;
        s.needsBuckOff = status.needsBuckOff ? 1u : 0u;
        s.buckReady = status.buckReady ? 1u : 0u;
        s.blocked = status.blocked ? 1u : 0u;
        s.faulted = status.faulted ? 1u : 0u;
        s.watts = (status.delivering && session) ? session->adapterWatts() : 0u;
        s.code = session ? session->requestCode() : 0u;
        s.rehandshakes = session ? session->rehandshakes : 0u;
        s.rxErrors = session ? session->rxErrors : 0u;
        s.txErrors = session ? session->txErrors : 0u;
        s.missedAsks = session ? session->missedAsks : 0u;
        s.model = session ? session->model() : -1;
        s.vbusMv = vbusMv;
        s.ibus0 = ibus[0];
        s.ibus1 = ibus[1];
        s.vbatMv = vbatMv;
        s.frames = frames;
        s.maxFrameUs = maxFrameUs;
        s.maxGapMs = maxGapMs;
        s.i2cErrors[0] = pumps[0].errors;
        s.i2cErrors[1] = pumps[1].errors;
        s.i2cErrors[2] = usbss.errors;
        const char *exitStr = (session && session->lastExit) ? session->lastExit : "none";
        strlcpy(s.lastExit, exitStr, sizeof s.lastExit);
        recordSnap(s);

        const PumpPower power = {
            status.delivering && vbusMv > 0 ? uint32_t(vbusMv) : 0u,
            status.delivering && (ibus[0] + ibus[1]) > 0 ? uint32_t(ibus[0] + ibus[1]) : 0u,
            s.watts
        };
        erhai_power_pump_power(&power);
    }

    void tearDown() {
        if (usable && session) {
            Input in{};
            in.want.attachment = attachment + 1u;
            for (unsigned i = 0; i < 4; ++i) {
                const Output out = session->step(in);
                status = out.status;
                if (out.status.end != PumpStatus::Running) break;
                const uint32_t waitMs = out.nextMs < kTeardownRetryMs
                    ? (out.nextMs ? out.nextMs : 1u)
                    : uint32_t(kTeardownRetryMs);
                IOSleep(waitMs);
            }
        }
        status = {};
        cpuHold.release(cpuPort);
        PumpFeed feed{};
        erhai_power_pump_sync(&status, true, &feed);
        erhai_power_pump_detach();
        const PumpPower none = {0, 0, 0};
        erhai_power_pump_power(&none);
        if (switchPresent) (void)switchPage(0);
        if (irqAttached) irqPin.mask();
        irqPin.ok = false;
        pumps[0].close();
        pumps[1].close();
        usbss.close();
        if (irqGpio.regs) irqGpio.write(0, irqGpio.ctl);
        irqGpio.close();
        if (box) {
            box->~SessionBox();
            box = nullptr;
            session = nullptr;
        }
        publish(uptimeMs(), true);
    }

    void run() {
        thread_set_thread_name(current_thread(), "ErhaiPump");
        setUp();
        publish(uptimeMs(), true);
        erhai_power_pump_attach(wakeEntry, this);
        PumpFeed feed{};
        bool stepDue = true;
        uint64_t nextAt = 0;
        for (;;) {
            volatile uint32_t *w = __atomic_load_n(&word, __ATOMIC_ACQUIRE);
            const uint32_t seen = sm8750irq::generation(w);
            const uint64_t wokeAt = mach_absolute_time();
            IOLockLock(lock);
            const bool leaving = quit;
            if (modelWoke) stepDue = true;
            modelWoke = false;
            IOLockUnlock(lock);
            if (leaving) break;

            if (irqPending(irqPin, irqAttached, ready)) {
                irqPin.clear();
                irqPin.arm();
                if (frame(wokeAt)) stepDue = true;
            }
            erhai_power_pump_sync(&status, false, &feed);
            if (usable && (stepDue || (nextAt && mach_absolute_time() >= nextAt))) {
                const bool openingSvooc = feed.want.session &&
                                          feed.want.kind == PumpWant::Svooc &&
                                          status.seen != feed.want.sequence;
                cpuHold.sync(cpuPort,
                             CpuLatencyHold::shouldHold(usable, false, status, session->kind(), openingSvooc));
                Input in{};
                in.want = feed.want;
                in.gauge = {feed.gaugeKnown, feed.soc, feed.temp, feed.mv, feed.ma, feed.gaugeAgeMs};
                in.irqPendingSinceMs = irqPending(irqPin, irqAttached, ready) ? uptimeMs() : 0ULL;
                read_random(&random, sizeof random);
                const Output out = session->step(in);
                activeKind = in.want.kind;
                attachment = in.want.attachment;
                stepDue = false;
                nextAt = out.nextMs == Session::kIdle
                    ? 0ULL
                    : mach_absolute_time() + ticks(uint64_t(out.nextMs) * 1000000ULL);
                if (out.status.end != PumpStatus::Running) lastFrameMs = 0;
                status = out.status;
                erhai_power_pump_sync(&status, out.recheck, &feed);
            }
            cpuHold.sync(cpuPort,
                         CpuLatencyHold::shouldHold(usable, false, status,
                                                    session ? session->kind() : PumpWant::Svooc));
            publish(uptimeMs(), false);
            if (usable && stepDue) continue;
            sleepUntil(seen, nextAt);
        }
        tearDown();
        IOLockLock(lock);
        finished = true;
        running = false;
        IOLockWakeup(lock, &finished, false);
        IOLockUnlock(lock);
    }

    static void entry(void *ctx, wait_result_t) {
        static_cast<Driver *>(ctx)->run();
    }
};

static Driver driver{};
static unsigned startedOnce;
} // namespace
} // namespace erhaipump27

extern "C" void erhai_pump_start(unsigned mode) {
    if (!mode || __atomic_exchange_n(&erhaipump27::startedOnce, 1u, __ATOMIC_ACQ_REL)) return;
    auto &d = erhaipump27::driver;
    d.lock = IOLockAlloc();
    if (!d.lock) return;
    d.mode = mode > 2u ? 2u : mode;
    __atomic_store_n(&d.word, &d.own.gen, __ATOMIC_RELEASE);
    d.running = true;
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(erhaipump27::Driver::entry, &d, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        d.running = false;
        IOLockFree(d.lock);
        d.lock = nullptr;
    }
}

extern "C" void erhai_pump_prepare_shutdown(void) {
    auto &d = erhaipump27::driver;
    if (!d.lock) return;
    IOLockLock(d.lock);
    if (!d.running && d.finished) {
        IOLockUnlock(d.lock);
        return;
    }
    d.quit = true;
    IOLockUnlock(d.lock);
    d.kick();
    for (unsigned i = 0; i < 120; ++i) {
        IOLockLock(d.lock);
        const bool done = d.finished || !d.running;
        IOLockUnlock(d.lock);
        if (done) return;
        IOSleep(25);
    }
}

extern "C" int erhai_pump_snapshot(char *dst, unsigned bytes) {
    if (!dst || bytes < 256) return 0;
    const auto s = erhaipump27::readSnap();
    if (!s.started) return 0;
    const int n = snprintf(dst, bytes,
        "[pump] mode=%u ready=%u pps=%u irq=%u(%u/%u) sw=%u kind=%u end=%u resp=%u deliv=%u "
        "buck_off=%u blk=%u flt=%u vbus=%d ibus=%d/%d vbat=%d w=%u code=%u mdl=%d "
        "frm=%llu rx=%u tx=%u miss=%u rehs=%u us=%u gap=%u i2c=%u/%u/%u exit=%s\n",
        s.mode, s.ready, s.ppsReady, s.irqAttached, s.irqState, s.irqForeign, s.switchPresent,
        s.kind, s.end, s.responded, s.delivering, s.needsBuckOff, s.blocked, s.faulted,
        s.vbusMv, s.ibus0, s.ibus1, s.vbatMv, s.watts, s.code, s.model,
        (unsigned long long)s.frames, s.rxErrors, s.txErrors, s.missedAsks, s.rehandshakes, s.maxFrameUs, s.maxGapMs,
        s.i2cErrors[0], s.i2cErrors[1], s.i2cErrors[2], s.lastExit[0] ? s.lastExit : "none");
    if (n <= 0 || unsigned(n) >= bytes) { dst[0] = 0; return 0; }
    return n;
}
#endif
