// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 2 Pro (erhai / OPD2413, SM8750) dual KTZ8868 backlight service
// for iPadOS 27.0.1 (24A446) CoreBrightness with arm64e AppleARMBacklight conformance.
//
// Hardware path from real-hardware-verified drivers/ErhaiBoard/backlight/Backlight.cpp:
//   - Two KTZ8868 ICs @ 0x11 on TLMM GPIO 64/65 and 12/13 via temporary-mux bit-banged I2C
//   - Restores TLMM pin mux immediately after every I2C burst (safe alongside ADSP i2c_master_hub_0)
//   - Uses factory 2048-point CSOT XN242 calibration table generated at build time (ErhaiBacklightBoard.h)
//   - Compiled with __DATA,__mod_init_func stripped; registered safely by sheng_backlight_probe()
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

#include "BacklightLogic.h"
#include "ErhaiBacklightBoard.h"
#include "ErhaiStage3aLogic.h"
#include "Sm8750BitI2c.h"

extern "C" {
volatile int32_t native_backlight_stats[16];
volatile int32_t native_backlight_request[6];
volatile uint32_t native_backlight_bl_en[6];
}

namespace {

using sm8750i2c::BitI2c;
using sm8750i2c::I2c;

static void delayUs(void *, unsigned us) {
    uint64_t interval = 0;
    nanoseconds_to_absolutetime(uint64_t(us) * 1000ULL, &interval);
    const uint64_t start = mach_absolute_time();
    while (mach_absolute_time() - start < interval) __asm__ volatile("yield");
}

struct BacklightPin {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *regs = nullptr;
    uint32_t original = 0, output = 0, released = 0;
    bool owned = false;

    void write(unsigned word, uint32_t value) {
        regs[word] = value;
        __builtin_arm_dsb(0xf);
    }
    bool acquire(unsigned number) {
        auto *mem = IODeviceMemory::withRange(kTlmm + uint64_t(number) * 0x1000ULL, 4096u);
        if (!mem) return false;
        map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
        mem->release();
        if (!map) return false;
        regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        original = regs[0];
        output = regs[1] & 2u;
        if ((original & (1u << 11)) && !(original & (1u << 12))) {
            OSSafeReleaseNULL(map);
            regs = nullptr;
            return false;
        }
        released = (original & ~0x23fu) | 3u;
        owned = true;
        return true;
    }
    void mux() {
        if (!owned) return;
        write(1, 0);
        write(0, released);
    }
    void restore() {
        if (!owned) return;
        write(0, released);
        write(1, output);
        write(0, original);
    }
    void line(bool high) { write(0, high ? released : (released | (1u << 9))); }
    bool high() const { return (regs[1] & 1u) != 0u; }
    void close() {
        if (owned) {
            restore();
            owned = false;
        }
        OSSafeReleaseNULL(map);
        regs = nullptr;
    }
};

struct KtzLamp {
    BacklightPin sda{}, scl{};
    BitI2c bus{};
    bool muxed = false;

    bool acquire(unsigned idx) {
        if (!sda.acquire(kPins[idx][0]) || !scl.acquire(kPins[idx][1])) return false;
        bus.configure({this,
            [](void *ctx, bool high) { static_cast<KtzLamp *>(ctx)->sda.line(high); },
            [](void *ctx, bool high) { static_cast<KtzLamp *>(ctx)->scl.line(high); },
            [](void *ctx) { return static_cast<KtzLamp *>(ctx)->sda.high(); },
            [](void *ctx) { return static_cast<KtzLamp *>(ctx)->scl.high(); },
            delayUs}, 5u, 2000u);
        return true;
    }
    void ensureMuxed() {
        if (muxed) return;
        sda.mux();
        scl.mux();
        muxed = true;
        delayUs(nullptr, 12u);
    }
    void finishBurst() {
        if (!muxed) return;
        sda.restore();
        scl.restore();
        muxed = false;
    }
    void close() { finishBurst(); scl.close(); sda.close(); }
    bool write(uint8_t reg, uint8_t value) {
        ensureMuxed();
        const uint8_t tx[2] = {reg, value};
        return bus.write(kAddress, tx, sizeof(tx)) == I2c::ok;
    }
    bool read(uint8_t reg, uint8_t &value) {
        ensureMuxed();
        return bus.writeRead(kAddress, &reg, 1u, &value, 1u) == I2c::ok;
    }
};

struct LampArrayIo {
    KtzLamp *lamps;
    ~LampArrayIo() { finishBurst(); }
    void finishBurst() {
        lamps[0].finishBurst();
        lamps[1].finishBurst();
    }
    bool read(unsigned i, uint8_t reg, uint8_t &value) { return lamps[i].read(reg, value); }
    bool write(unsigned i, uint8_t reg, uint8_t value) { return lamps[i].write(reg, value); }
};

}  // namespace

class ErhaiAppleBacklight;
static ErhaiAppleBacklight *volatile gErhaiBacklight = nullptr;

class ErhaiAppleBacklight : public IOService {
    OSDeclareDefaultStructors(ErhaiAppleBacklight)

    KtzLamp lamps[2]{};
    IOLock *stateLock = nullptr;
    IOLock *hwLock = nullptr;
    erhaibacklight::PolicyState policy{};
    bool workerStop = false;

    static inline const OSMetaClass *gAppleClass = nullptr;
    static inline bool gImpersonating = false;

    bool impersonate() {
        const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
        gAppleClass = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        OSSafeReleaseNULL(name);
        if (!gAppleClass) return false;
#if __has_feature(ptrauth_calls)
        __atomic_store_n(&gImpersonating, true, __ATOMIC_RELEASE);
        return true;
#else
        return false;
#endif
    }

    static unsigned idxForCode(uint32_t code) {
        return erhai_stage3a::nearestCalIndex(kPanel, kMinLevel, kLastLevel, code, true);
    }
    static unsigned idxForNits(uint32_t nitsFixed) {
        return erhai_stage3a::nearestCalIndex(kPanel, kMinLevel, kLastLevel, nitsFixed, false);
    }

    void publishLevel(uint32_t code, bool on) {
        const uint32_t minMilli = erhai_stage3a::fixed1616ToMilliNits(kPanel[kMinLevel].nits);
        const uint32_t maxMilli = erhai_stage3a::fixed1616ToMilliNits(kPanel[kLastLevel].nits);
        const uint32_t curMilli = on ? erhai_stage3a::fixed1616ToMilliNits(kPanel[idxForCode(code)].nits) : 0u;
        OSDictionary *brt = OSDictionary::withCapacity(3);
        OSDictionary *milli = OSDictionary::withCapacity(3);
        OSDictionary *params = OSDictionary::withCapacity(2);
        OSNumber *nMin = OSNumber::withNumber(0ULL, 32);
        OSNumber *nMax = OSNumber::withNumber(uint64_t(kPanel[kLastLevel].code), 32);
        OSNumber *nCur = OSNumber::withNumber(uint64_t(on ? code : 0u), 32);
        OSNumber *mMin = OSNumber::withNumber(uint64_t(minMilli), 32);
        OSNumber *mMax = OSNumber::withNumber(uint64_t(maxMilli), 32);
        OSNumber *mCur = OSNumber::withNumber(uint64_t(curMilli), 32);
        if (brt && milli && params && nMin && nMax && nCur && mMin && mMax && mCur) {
            brt->setObject("min", nMin); brt->setObject("max", nMax); brt->setObject("value", nCur);
            milli->setObject("min", mMin); milli->setObject("max", mMax); milli->setObject("value", mCur);
            params->setObject("brightness", brt);
            params->setObject("BrightnessMilliNits", milli);
            setProperty("IODisplayParameters", params);
        }
        OSSafeReleaseNULL(nMin); OSSafeReleaseNULL(nMax); OSSafeReleaseNULL(nCur);
        OSSafeReleaseNULL(mMin); OSSafeReleaseNULL(mMax); OSSafeReleaseNULL(mCur);
        OSSafeReleaseNULL(brt); OSSafeReleaseNULL(milli); OSSafeReleaseNULL(params);
    }

    void publishCalibration() {
        const uint32_t minFixed = kPanel[kMinLevel].nits;
        const uint32_t midFixed = kPanel[kBootLevel].nits;
        const uint32_t maxFixed = kPanel[kLastLevel].nits;
        const uint32_t minNits = (minFixed + 32768u) >> 16;
        const uint32_t midNits = (midFixed + 32768u) >> 16;
        const uint32_t table[3] = {minFixed, midFixed, maxFixed};
        if (OSData *mkt = OSData::withBytes(table, sizeof(table))) {
            setProperty("backlight-marketing-table", mkt);
            mkt->release();
        }
        if (OSData *lmax = OSData::withBytes(&maxFixed, sizeof(maxFixed))) {
            setProperty("LmaxProduct", lmax);
            lmax->release();
        }
        setProperty("LminProduct", uint64_t(minNits ? minNits : 1u), 32);
        setProperty("LmidProduct", uint64_t(midNits ? midNits : 140u), 32);
        if (OSDictionary *cal = OSDictionary::withCapacity(6)) {
            const struct { const char *k; uint32_t v; } fields[] = {
                {"lMinProduct", minFixed}, {"lMidProduct", midFixed}, {"lMaxProduct", maxFixed},
                {"lMinPanel", minFixed},   {"lMidPanel", midFixed},   {"lMaxPanel", maxFixed},
            };
            for (const auto &f : fields) {
                if (OSNumber *num = OSNumber::withNumber(uint64_t(f.v), 32)) {
                    cal->setObject(f.k, num);
                    num->release();
                }
            }
            setProperty("backlight-calibration-parameters", cal);
            cal->release();
        }
    }

    void syncNow() {
        IOLockLock(hwLock);
        LampArrayIo io{lamps};
        erhaibacklight::LampState rb[2]{};
        (void)erhaibacklight::syncLamps(
            io, [&io](unsigned ms) { io.finishBurst(); IOSleep(ms); }, kSinks,
            [this](bool &r, unsigned &c, bool &o, uint64_t &s) {
                IOLockLock(stateLock);
                r = policy.ready;
                c = policy.wantCode();
                o = policy.wantOn();
                s = policy.seq;
                IOLockUnlock(stateLock);
            },
            [this](uint64_t seq, bool ok, unsigned code, bool on, const erhaibacklight::LampState readback[2]) {
                if (ok) {
                    native_backlight_stats[2] = int32_t(on ? code : 0u);
                    native_backlight_stats[15] = native_backlight_stats[15] + 1;
                    native_backlight_bl_en[1] = readback[0].sinks;
                    native_backlight_bl_en[2] = readback[1].sinks;
                    native_backlight_bl_en[5] = (readback[0].on() ? 1u : 0u) | (readback[1].on() ? 2u : 0u);
                } else {
                    native_backlight_stats[5] = native_backlight_stats[5] + 1;
                }
                IOLockLock(stateLock);
                policy.appliedSeq = seq;
                policy.appliedOk = ok;
                IOLockUnlock(stateLock);
            },
            rb);
        IOLockUnlock(hwLock);
    }

    static void workerEntry(void *arg, wait_result_t) {
        auto *self = static_cast<ErhaiAppleBacklight *>(arg);
        for (;;) {
            IOLockLock(self->stateLock);
            while (!self->workerStop && (!self->policy.ready || self->policy.seq == self->policy.appliedSeq)) {
                IOLockSleep(self->stateLock, &self->policy, THREAD_UNINT);
            }
            if (self->workerStop) {
                IOLockUnlock(self->stateLock);
                thread_terminate(current_thread());
                return;
            }
            IOLockUnlock(self->stateLock);
            self->syncNow();
        }
    }

public:
    bool startErhaiBacklight() {
        stateLock = IOLockAlloc();
        hwLock = IOLockAlloc();
        if (!stateLock || !hwLock) {
            native_backlight_stats[9] = -12;
            native_backlight_stats[0] = -1;
            return false;
        }
        if (!lamps[0].acquire(0u) || !lamps[1].acquire(1u)) {
            native_backlight_stats[9] = -19;
            native_backlight_stats[0] = -1;
            lamps[0].close(); lamps[1].close();
            return false;
        }
        native_backlight_stats[0] = 1;

        erhaibacklight::LampState initState[2]{};
        {
            LampArrayIo io{lamps};
            if (!erhaibacklight::readLampState(io, 0u, initState[0]) ||
                !erhaibacklight::readLampState(io, 1u, initState[1])) {
                native_backlight_stats[9] = -5;
                native_backlight_stats[0] = -2;
                lamps[0].close(); lamps[1].close();
                IOLog("ErhaiBacklight: initial KTZ8868 read failed\n");
                return false;
            }
        }
        native_backlight_stats[3] = int32_t(initState[0].code);
        native_backlight_stats[4] = int32_t(initState[1].code);
        native_backlight_bl_en[0] = 1u;
        native_backlight_bl_en[1] = initState[0].sinks;
        native_backlight_bl_en[2] = initState[1].sinks;
        native_backlight_bl_en[5] = (initState[0].on() ? 1u : 0u) | (initState[1].on() ? 2u : 0u);

        policy.target = initState[0].code ? initState[0].code : kPanel[kBootLevel].code;
        policy.displayPower = initState[0].on() || initState[1].on();
        policy.systemAwake = true;
        policy.appliedOk = true;
        policy.ready = true;
        native_backlight_stats[2] = int32_t(policy.target);
        native_backlight_stats[0] = 2;

        thread_t worker = nullptr;
        if (kernel_thread_start(workerEntry, this, &worker) != KERN_SUCCESS) {
            native_backlight_stats[9] = -12;
            native_backlight_stats[0] = -3;
            lamps[0].close(); lamps[1].close();
            return false;
        }
        thread_set_thread_name(worker, "ErhaiBacklight");
        thread_deallocate(worker);

        uint32_t control = 1u;
        PE_parse_boot_argn("backlight-control", &control, sizeof(control));
        const bool impersonated = (control == 1u) && impersonate();
        if (impersonated) {
            setProperty("NativeSandboxGrantProcess", "backboardd,WindowServer,corebrightnessd");
            setProperty("backlight-control", kOSBooleanTrue);
            const uint8_t force = 1u;
            if (OSData *data = OSData::withBytes(&force, sizeof(force))) {
                setProperty("force-brightness-control", data);
                data->release();
            }
        }
        publishCalibration();
        publishLevel(policy.target, policy.displayPower);
        __atomic_store_n(&gErhaiBacklight, this, __ATOMIC_RELEASE);
        registerService();
        native_backlight_stats[0] = impersonated ? 4 : 3;
        IOLog("ErhaiBacklight: dual KTZ8868 ready (code=%u/%u on=%u impersonated=%u)\n",
              initState[0].code, initState[1].code, unsigned(policy.displayPower), unsigned(impersonated));
        return true;
    }

    void requestDisplayPower(bool on) {
        IOLockLock(stateLock);
        if (!policy.ready) { IOLockUnlock(stateLock); return; }
        const bool wake = policy.updateRequest(true, 0u, on, false);
        if (wake) IOLockWakeup(stateLock, &policy, true);
        IOLockUnlock(stateLock);
    }

    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) return kIOReturnBadArgument;
        uint32_t code = 0;
        bool handled = false;
        if (OSNumber *nits = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"))) {
            const int32_t fixed = int32_t(nits->unsigned32BitValue());
            code = fixed <= 0 ? 0u : kPanel[idxForNits(uint32_t(fixed))].code;
            handled = true;
        } else if (OSNumber *brt = OSDynamicCast(OSNumber, dict->getObject("brightness"))) {
            const int32_t req = int32_t(brt->unsigned32BitValue());
            const uint32_t maxCode = kPanel[kLastLevel].code;
            code = req <= 0 ? 0u : (uint32_t(req) > maxCode ? maxCode : uint32_t(req));
            handled = true;
        }
        if (!handled) return kIOReturnSuccess;

        native_backlight_stats[1] = native_backlight_stats[1] + 1;
        native_backlight_request[0] = int32_t(code);
        native_backlight_request[1] = 0;

        IOLockLock(stateLock);
        const bool wake = policy.updateRequest(false, code, true, false);
        const bool onNow = policy.wantOn();
        if (wake) IOLockWakeup(stateLock, &policy, true);
        IOLockUnlock(stateLock);

        publishLevel(code, onNow);
        return kIOReturnSuccess;
    }
};

#if __has_feature(ptrauth_calls)
ErhaiAppleBacklight::MetaClass ErhaiAppleBacklight::gMetaClass;
const OSMetaClass *const ErhaiAppleBacklight::metaClass = &ErhaiAppleBacklight::gMetaClass;
const OSMetaClass *const ErhaiAppleBacklight::superClass = &IOService::gMetaClass;
ErhaiAppleBacklight::ErhaiAppleBacklight(const OSMetaClass *meta) : IOService(meta) {}
ErhaiAppleBacklight::~ErhaiAppleBacklight() {}
const OSMetaClass *ErhaiAppleBacklight::getMetaClass() const {
    return __atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(ErhaiAppleBacklight, IOService, )
OSDefineDefaultStructors(ErhaiAppleBacklight, IOService)
#else
OSDefineMetaClassAndStructors(ErhaiAppleBacklight, IOService)
#endif

extern "C" void erhai_backlight_start(void) {
    auto *bl = OSTypeAlloc(ErhaiAppleBacklight);
    if (!bl || !bl->init() || !bl->attach(IOService::getPlatform()) || !bl->startErhaiBacklight()) {
        if (bl) bl->release();
        return;
    }
    bl->release();
}

extern "C" void sheng_backlight_display(bool on) {
    if (ErhaiAppleBacklight *bl = __atomic_load_n(&gErhaiBacklight, __ATOMIC_ACQUIRE)) {
        bl->requestDisplayPower(on);
    }
}
