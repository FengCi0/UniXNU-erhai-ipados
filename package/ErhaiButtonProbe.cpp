// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 2 Pro (erhai / OPD2413, SM8750) hardware buttons producer
// (Power, Volume Up, Volume Down) over read-only SM8750 SPMI PMIC arbiter v7 observer,
// feeding iPadOS 27.0.1 NativeHidInput Consumer Control report 2.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

#define SM8750_KEXT_NAME "ErhaiButtons"
#include "ErhaiBoardConfig.h"
#include "ErhaiStage3aLogic.h"
#include "Sm8750SpmiObserver.h"

extern "C" {
// [0] stage (1 mapped, 2 apids found, 3 running, <0 failed), [1] polls, [2] reports sent,
// [3] live report-2 mask, [4] pon APID, [5] gpio APID, [6] read errors, [7] arbiter version,
// [8] last error code, [9] reserved.
volatile int32_t native_buttons_stats[10];
}

namespace {

static void (*volatile gBtnSink)(void *, uint32_t) = nullptr;
static void *volatile gBtnSinkContext = nullptr;
static volatile uint32_t gBtnStarted = 0;

struct MmioRegion {
    IOMemoryMap *map = nullptr;
    uintptr_t va = 0;

    bool open(uint64_t phys, uint64_t bytes) {
        const uint64_t base = phys & ~0xfffULL;
        const uint64_t len = ((phys + bytes + 0xfffULL) & ~0xfffULL) - base;
        auto *mem = IODeviceMemory::withRange(base, len);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        va = map ? uintptr_t(map->getVirtualAddress()) + uintptr_t(phys - base) : 0u;
        return va != 0u;
    }
    void close() {
        OSSafeReleaseNULL(map);
        va = 0u;
    }
};

struct SpmiContext {
    MmioRegion core{};
    MmioRegion cnfg{};
    MmioRegion obsv{};

    uintptr_t base(sm8750spmi::Window w) const {
        return w == sm8750spmi::Window::core ? core.va
             : w == sm8750spmi::Window::cnfg ? cnfg.va
                                             : obsv.va;
    }
};

static inline uint32_t spmiRd32(uintptr_t addr) {
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

static inline void spmiWr32(uintptr_t addr, uint32_t v) {
    __asm__ volatile("str %w0, [%1]" :: "r"(v), "r"(addr) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t ioRd(void *ctx, sm8750spmi::Window w, uint32_t off) {
    return spmiRd32(static_cast<SpmiContext *>(ctx)->base(w) + off);
}

static void ioWr(void *ctx, sm8750spmi::Window w, uint32_t off, uint32_t v) {
    spmiWr32(static_cast<SpmiContext *>(ctx)->base(w) + off, v);
}

static void ioDelay(void *, unsigned us) { IODelay(us); }

static uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static void buttonsWorkerThread(void *, wait_result_t) {
    SpmiContext spmi{};
    if (!spmi.core.open(sm8750spmi::kSpmiCore, sm8750spmi::kSpmiCoreBytes) ||
        !spmi.cnfg.open(sm8750spmi::kSpmiCnfg, 0x4000u)) {
        native_buttons_stats[8] = -12;
        native_buttons_stats[0] = -1;
        spmi.core.close();
        spmi.cnfg.close();
        IOLog("ErhaiButtons: failed to map SPMI core/cnfg\n");
        thread_terminate(current_thread());
        return;
    }
    native_buttons_stats[0] = 1;

    const sm8750spmi::Io io{&spmi, ioRd, ioWr, ioDelay};
    const sm8750spmi::Arbiter arb = sm8750spmi::spmiArbiter(io);
    native_buttons_stats[7] = int32_t(arb.version);
    if (!arb.v7) {
        native_buttons_stats[8] = -19;
        native_buttons_stats[0] = -2;
        spmi.core.close();
        spmi.cnfg.close();
        IOLog("ErhaiButtons: unexpected SPMI arbiter ver=0x%x count=%u\n", arb.version, arb.count);
        thread_terminate(current_thread());
        return;
    }

    const sm8750spmi::Apid pon = sm8750spmi::spmiFindApid(io, arb, ERHAI_PON_PPID);
    const sm8750spmi::Apid gpio = sm8750spmi::spmiFindApid(io, arb, ERHAI_GPIO_PPID);
    native_buttons_stats[4] = pon.apid;
    native_buttons_stats[5] = gpio.apid;

    const uint64_t obsvBytes = (uint64_t(arb.count) * sm8750spmi::kObsvStride + 0xfffULL) & ~0xfffULL;
    if (pon.apid < 0 || gpio.apid < 0 || !spmi.obsv.open(sm8750spmi::kSpmiObsv, obsvBytes)) {
        native_buttons_stats[8] = -19;
        native_buttons_stats[0] = -3;
        spmi.obsv.close();
        spmi.core.close();
        spmi.cnfg.close();
        IOLog("ErhaiButtons: missing APID pon=%d gpio=%d\n", pon.apid, gpio.apid);
        thread_terminate(current_thread());
        return;
    }
    // Core/cnfg no longer needed after APID discovery.
    spmi.core.close();
    spmi.cnfg.close();

    native_buttons_stats[0] = 3;
    IOLog("ErhaiButtons: SPMI v7 observer ready ver=0x%x pon_apid=%d gpio_apid=%d\n",
          arb.version, pon.apid, gpio.apid);

    erhai_stage3a::ButtonDebounce debounce{};
    uint8_t lastReported = 0;
    uint64_t lastBusyMs = nowMs();

    for (;;) {
        uint8_t ponSts = 0, gpioSts = 0;
        const bool ok =
            sm8750spmi::spmiRead8(io, pon.apid, 0x10u, &ponSts) == sm8750spmi::ReadResult::ok &&
            sm8750spmi::spmiRead8(io, gpio.apid, 0x10u, &gpioSts) == sm8750spmi::ReadResult::ok;
        native_buttons_stats[1] = native_buttons_stats[1] + 1;
        if (!ok) native_buttons_stats[6] = native_buttons_stats[6] + 1;

        const uint64_t t = nowMs();
        const uint8_t rawMask = ok ? erhai_stage3a::decodeErhaiButtons(ponSts, gpioSts) : 0u;
        const uint8_t reported = debounce.update(ok, rawMask, t);
        if (debounce.busy()) lastBusyMs = t;

        if (reported != lastReported) {
            lastReported = reported;
            native_buttons_stats[3] = int32_t(reported);
            void (*sink)(void *, uint32_t) = __atomic_load_n(&gBtnSink, __ATOMIC_ACQUIRE);
            if (sink) {
                sink(gBtnSinkContext, uint32_t(reported));
                native_buttons_stats[2] = native_buttons_stats[2] + 1;
            }
            IOLog("ErhaiButtons: mask=0x%x (pwr=%u vol+=%u vol-=%u)\n",
                  reported,
                  unsigned((reported & erhai_stage3a::kReportPower) != 0),
                  unsigned((reported & erhai_stage3a::kReportVolUp) != 0),
                  unsigned((reported & erhai_stage3a::kReportVolDown) != 0));
        }

        const uint32_t sleepMs = (t >= lastBusyMs && (t - lastBusyMs) < 1000ULL) ? 10u : 40u;
        IOSleep(sleepMs);
    }
}

}  // namespace

extern "C" void native_buttons_set_sink(void (*sink)(void *, uint32_t), void *context) {
    gBtnSinkContext = context;
    __atomic_store_n(&gBtnSink, sink, __ATOMIC_RELEASE);
}

extern "C" bool sheng_buttons_press(uint32_t mask, uint32_t ms) {
    void (*sink)(void *, uint32_t) = __atomic_load_n(&gBtnSink, __ATOMIC_ACQUIRE);
    if (!sink) return false;
    sink(gBtnSinkContext, mask);
    IOSleep(ms);
    sink(gBtnSinkContext, 0u);
    native_buttons_stats[2] = native_buttons_stats[2] + 2;
    return true;
}

extern "C" void sheng_buttons_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("buttons", &enabled, sizeof(enabled)) || enabled != 1u) return;
    if (__atomic_exchange_n(&gBtnStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(buttonsWorkerThread, nullptr, &thread) == KERN_SUCCESS) {
        thread_set_thread_name(thread, "ErhaiButtons");
        thread_deallocate(thread);
    } else {
        native_buttons_stats[8] = -12;
        native_buttons_stats[0] = -4;
        __atomic_store_n(&gBtnStarted, 0u, __ATOMIC_RELEASE);
    }
}
