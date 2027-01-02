// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 (SM8750), iPadOS 27.0.1 (24A446). Single owner of the PMIC GLINK
// channel (PMIC_RTR_ADSP_APPS): runs the SM8750 OPLUS battery manager codec,
// UCSI + firmware PDO contract observer, USBC_PAN notifications, and
// ChargeModel buck + cell supervision + Fixed 9 V PD (no I2C charge pumps or
// D+/D- takeover).
#ifdef ERHAI_IPADOS27
#include "ErhaiBattery.h"
#include "ErhaiBoardConfig.h"
#include "Sm8750Adsp.h"
#include "BatteryWire.h"
#include "ChargeContract.h"
#include "UsbcPan.h"
#include "ChargeModel.h"
#include "PumpLink.h"
#if defined(ERHAI_PUMP_PROBE_ONLY) && !defined(ERHAI_BATTERY_HOST)
#include "ErhaiPumpProbe.h"
extern "C" void erhai_pump_probe_once(const erhai_probe::Source *, unsigned);
#elif !defined(ERHAI_PUMP_PROBE_ONLY) && !defined(ERHAI_BATTERY_HOST)
#include "ErhaiPump27.h"
#endif

extern "C" int sm8750_thermal_connector(const char *, int32_t *, uint64_t *);

#ifndef ERHAI_BATTERY_HOST
#include <IOKit/IOService.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/thread.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
extern kmod_info_t g_kernel_kmod_info;
extern "C" void battery_meta_init(void) __asm__("__GLOBAL__sub_I_ErhaiBattery.cpp");
#endif

namespace erhai_battery {
constexpr uint32_t kPdUp = 0x1fffffffu;
constexpr uint32_t kDefaultFixedMv = ERHAI_FIXED_PD_MV;
constexpr uint32_t kDefaultMaxInputUA = ERHAI_FIXED_PD_MAX_INPUT_UA;
constexpr uint32_t kWarmMaxInputUA = 1500000u;
constexpr uint32_t kPumpSource5VUA = 2000000u;
constexpr uint32_t kMinConfigInputMa = 500u;
constexpr uint32_t kMaxConfigInputMa = 3000u;
constexpr uint32_t kUcsiConnector = ERHAI_UCSI_CONNECTOR;
constexpr uint64_t kPumpPeriodMs = 250u;
constexpr int32_t kConnWarmMc = 65000;
constexpr int32_t kConnHotMc = 80000;
constexpr int32_t kConnCoolMc = 70000;
constexpr uint64_t kConnMaxAgeMs = 10000;
constexpr int kBatteryWarmDeciC = 420;

static int bounded(int32_t value, int high, int divisor = 1) {
    return value >= 0 && value <= high ? value / divisor : -1;
}

static bool dedicatedAdapter(int adapter) {
    return adapter == 2 || (adapter >= 0x80 && adapter <= 0x82);
}

// Defense-in-depth allowlist: permit charge-pump PPS levers only when pumpMode > 0
// (and never in ERHAI_PUMP_PROBE_ONLY), and always block OTG boost levers.
static bool leverAllowed(erhaipower::Lever lever, bool allowPump = false) {
    using namespace erhaipower;
    switch (lever) {
    case ChgEn:
    case Fv:
    case Fcc:
    case FullPara:
    case SetFull:
    case Icl:
    case Pdo:
    case Aicl:
    case Qc:
    case QcDetect:
        return true;
    case PpsEn:
    case PpsMv:
    case PpsMa:
    case FastAllow:
    case CpInit:
    case Mos:
        return allowPump;
    default:
        return false;
    }
}

struct SupplyView {
    int status, capable, vbus, ibus, mw, maximum, limit, adapter, real, enabled, health;
};

struct Sample {
    int pct, mv, ma, temp, rawMah, designMah, fullMah;
    bool usb, charging, full;
    SupplyView input;
};

// Decode one completed battery-manager sweep for IOPMPowerSource and [battery].
static bool decode(const PbmState &b, Sample &s, bool supervised = false, bool modelFull = false) {
    auto has = [&](int field) { return pagani_bm_has(&b, field) != 0; };
    if (!has(PbmPresent) || !has(PbmCapacity) || !has(PbmTemperature) ||
        !has(PbmChargeCounter) || !has(PbmDesign) || !has(PbmFull) ||
        !has(PbmVoltage) || !has(PbmCurrent) || !has(PbmUsbOnline) || !has(PbmStatus))
        return false;
    const int32_t *v = b.value;
    const int cap = v[PbmCapacity], raw = v[PbmChargeCounter], full = v[PbmFull];
    const int design = v[PbmDesign], temp = v[PbmTemperature];
    const int uv = v[PbmVoltage], ua = v[PbmCurrent];
    const int usb = v[PbmUsbOnline], status = v[PbmStatus];
    if (v[PbmPresent] != 1 || cap < 0 || cap > 10000 || usb < 0 || usb > 1 ||
        status < 1 || status > 4 || uv < 2500000 || uv > 5000000 ||
        temp < -4000 || temp > 12500 || ua < -30000000 || ua > 30000000 ||
        full < 4000000 || full > 20000000 || design < 4000000 || design > 20000000 ||
        raw < 0 || raw > full + full / 20)
        return false;
    const int pct = (cap + 50) / 100;
    const bool charged = usb && (modelFull || status == 4 || (cap == 10000 && ua >= 0));
    SupplyView input{
        status, 0, -1, -1, -1, -1, -1, -1, -1,
        has(PbmChargeEnable) ? bounded(v[PbmChargeEnable], 1) : -1,
        has(PbmHealth) ? bounded(v[PbmHealth], 255) : -1,
    };
    const bool charging = usb && !charged && ua < 0 && input.enabled != 0 && (status == 1 || supervised);
    if (usb) {
        if (has(PbmUsbVoltage)) input.vbus = bounded(v[PbmUsbVoltage], 22000000, 1000);
        if (has(PbmUsbCurrent)) input.ibus = bounded(v[PbmUsbCurrent], 10000000, 1000);
        if (has(PbmUsbCurrentMax)) input.maximum = bounded(v[PbmUsbCurrentMax], 10000000, 1000);
        if (has(PbmUsbInputLimit))
            input.limit = v[PbmUsbInputLimit] == -1 ? -2 : bounded(v[PbmUsbInputLimit], 10000000, 1000);
        if (has(PbmUsbAdapter)) input.adapter = bounded(v[PbmUsbAdapter], 255);
        if (has(PbmUsbRealType)) input.real = bounded(v[PbmUsbRealType], 255);
        if (input.vbus >= 0 && input.ibus >= 0) input.mw = int(int64_t(input.vbus) * input.ibus / 1000);
        input.capable = charging || charged || input.ibus > 0 || input.maximum > 0;
    }
    s = {pct, uv / 1000, -ua / 1000, temp, raw / 1000, design / 1000, full / 1000,
         usb != 0, charging, charged, input};
    return true;
}

// Lock-free single-producer (ADSP GLINK callback) / single-consumer (worker)
// ring buffer. No locks, heap allocation, or blocking inside the DSP callback.
struct Frame {
    uint32_t epoch, size;
    uint8_t bytes[SM8750_CONTRACT_REQUEST_MAX];
};
struct Ring {
    static constexpr uint32_t kSlots = 32;
    static constexpr uint32_t kMask = kSlots - 1;
    uint32_t head, tail, dropped;
    Frame slots[kSlots];

    bool push(uint32_t epoch, const uint8_t *data, uint32_t length) {
        if (!data || length < 12 || length > sizeof(Frame::bytes)) return false;
        const uint32_t t = __atomic_load_n(&tail, __ATOMIC_RELAXED);
        const uint32_t h = __atomic_load_n(&head, __ATOMIC_ACQUIRE);
        if (t - h >= kSlots) {
            __atomic_fetch_add(&dropped, 1u, __ATOMIC_RELAXED);
            return false;
        }
        Frame &f = slots[t & kMask];
        f.epoch = epoch;
        f.size = length;
        __builtin_memcpy(f.bytes, data, length);
        __atomic_store_n(&tail, t + 1u, __ATOMIC_RELEASE);
        return true;
    }
    bool pop(Frame &out) {
        const uint32_t h = __atomic_load_n(&head, __ATOMIC_RELAXED);
        const uint32_t t = __atomic_load_n(&tail, __ATOMIC_ACQUIRE);
        if (h == t) return false;
        out = slots[h & kMask];
        __atomic_store_n(&head, h + 1u, __ATOMIC_RELEASE);
        return true;
    }
    void clear() {
        __atomic_store_n(&head, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&tail, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&dropped, 0u, __ATOMIC_RELAXED);
    }
};

static Ring inbox;
static uint32_t linkUp, lost, linkEpoch;
static uint32_t stopRequested, shutdownSafe;
#ifndef ERHAI_BATTERY_HOST
static uint32_t workerRunning;
static uint32_t cfgControlEnabled = 1u;
static uint32_t cfgMaxInputUA = kDefaultMaxInputUA;
#ifdef ERHAI_PUMP_PROBE_ONLY
static uint32_t cfgPumpMode = 0u;
#else
static uint32_t cfgPumpMode = 2u;
#endif
static IOLock *pumpLinkLock;
#else
static uint64_t hostPumpClockMs;
#endif

struct PumpLinkState {
    void (*wake)(void *);
    void *ctx;
    uint32_t calls;
    erhaipower::PumpStatus status;
    bool recheck;
    erhaipower::PumpFeed feed;
    uint64_t gaugeAt;
    erhaipower::PumpPower power;
};
static PumpLinkState pumpLink;

static inline void lockPumpLink() {
#ifndef ERHAI_BATTERY_HOST
    if (IOLock *l = __atomic_load_n(&pumpLinkLock, __ATOMIC_ACQUIRE)) IOLockLock(l);
#endif
}
static inline void unlockPumpLink() {
#ifndef ERHAI_BATTERY_HOST
    if (IOLock *l = __atomic_load_n(&pumpLinkLock, __ATOMIC_ACQUIRE)) IOLockUnlock(l);
#endif
}
static inline uint64_t pumpClockNow() {
#ifndef ERHAI_BATTERY_HOST
    return sm8750_adsp_now_ms();
#else
    return hostPumpClockMs;
#endif
}
static void wakePump() {
    __atomic_add_fetch(&pumpLink.calls, 1u, __ATOMIC_SEQ_CST);
    void (*fn)(void *) = __atomic_load_n(&pumpLink.wake, __ATOMIC_SEQ_CST);
    void *ctx = __atomic_load_n(&pumpLink.ctx, __ATOMIC_SEQ_CST);
    if (fn) fn(ctx);
    __atomic_sub_fetch(&pumpLink.calls, 1u, __ATOMIC_SEQ_CST);
}

static bool online() { return __atomic_load_n(&linkUp, __ATOMIC_ACQUIRE) != 0; }
static bool failed() { return __atomic_load_n(&lost, __ATOMIC_ACQUIRE) != 0; }

struct Report {
    int stage, pct, mv, ma, temp, usb, charging, full;
    bool chargeOnly;
    unsigned cycles, sent, rx, timeout;
    int error;
    SupplyView input;
    // Charge model and UCSI diagnostic fields for [charge] and [ucsi].
    uint8_t ctrlEnabled, stopping, connHot, layout, notifyAck, path, pathReason, cellPhase;
    uint8_t ucsiInit, ucsiValid, ucsiStatus, ucsiConn, ucsiSink, ucsiPd, ucsiOrigin, ucsiPdos;
    uint8_t ucsiObj, ucsiStage, ucsiQuar;
    int32_t usbMc, battMc, ucsiErr;
    int32_t fvSet, fccSet, iclSet, pdoSet, chgEnSet;
    int32_t chargeType, usbType, fastType, fccNow, bcStatus;
    uint32_t fixedStep, fixedAicl, fixedCycle, zeroCount, offAfterMs;
    int32_t aiclRc, offRc, onRc;
    uint32_t notifications, lastNotif, rearms, setsOk, setsFail, dropped;
    uint32_t lastOp, lastProp, lastVal;
    int32_t lastRc;
    uint32_t ucsiMv, ucsiMa, ucsiMaxMa, ucsiRdo, ucsiRelinks, ucsiTimeouts;
    uint32_t ucsiPdo[7];
};

static Report published;
static uint32_t sequence;

#define BATTERY_REPORT_FIELDS(F) \
    F(stage) F(pct) F(mv) F(ma) F(temp) F(usb) F(charging) F(full) \
    F(chargeOnly) F(cycles) F(sent) F(rx) F(timeout) F(error) \
    F(input.status) F(input.capable) F(input.vbus) F(input.ibus) F(input.mw) \
    F(input.maximum) F(input.limit) F(input.adapter) F(input.real) F(input.enabled) F(input.health) \
    F(ctrlEnabled) F(stopping) F(connHot) F(layout) F(notifyAck) F(path) F(pathReason) F(cellPhase) \
    F(ucsiInit) F(ucsiValid) F(ucsiStatus) F(ucsiConn) F(ucsiSink) F(ucsiPd) F(ucsiOrigin) F(ucsiPdos) \
    F(ucsiObj) F(ucsiStage) F(ucsiQuar) \
    F(usbMc) F(battMc) F(ucsiErr) \
    F(fvSet) F(fccSet) F(iclSet) F(pdoSet) F(chgEnSet) \
    F(chargeType) F(usbType) F(fastType) F(fccNow) F(bcStatus) \
    F(fixedStep) F(fixedAicl) F(fixedCycle) F(zeroCount) F(offAfterMs) F(aiclRc) F(offRc) F(onRc) \
    F(notifications) F(lastNotif) F(rearms) F(setsOk) F(setsFail) F(dropped) \
    F(lastOp) F(lastProp) F(lastVal) F(lastRc) \
    F(ucsiMv) F(ucsiMa) F(ucsiMaxMa) F(ucsiRdo) F(ucsiRelinks) F(ucsiTimeouts) \
    F(ucsiPdo[0]) F(ucsiPdo[1]) F(ucsiPdo[2]) F(ucsiPdo[3]) F(ucsiPdo[4]) F(ucsiPdo[5]) F(ucsiPdo[6])

static void record(const Report &r) {
    __atomic_fetch_add(&sequence, 1u, __ATOMIC_ACQ_REL);
#define STORE(k) __atomic_store_n(&published.k, r.k, __ATOMIC_RELAXED);
    BATTERY_REPORT_FIELDS(STORE)
#undef STORE
    __atomic_fetch_add(&sequence, 1u, __ATOMIC_RELEASE);
}

static Report readReport() {
    Report r{};
    for (unsigned i = 0; i < 3; ++i) {
        const auto seq = __atomic_load_n(&sequence, __ATOMIC_ACQUIRE);
        if (seq & 1u) continue;
#define LOAD(k) r.k = __atomic_load_n(&published.k, __ATOMIC_RELAXED);
        BATTERY_REPORT_FIELDS(LOAD)
#undef LOAD
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (seq == __atomic_load_n(&sequence, __ATOMIC_RELAXED)) return r;
    }
    return {};
}
#undef BATTERY_REPORT_FIELDS
} // namespace erhai_battery

class AppleSmartBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(AppleSmartBattery)
    void flag(const char *name, bool value) {
        const OSSymbol *key = OSSymbol::withCString(name);
        if (key) { setPSProperty(key, value ? kOSBooleanTrue : kOSBooleanFalse); key->release(); }
    }
    void number(const char *name, int value) {
        const OSSymbol *key = OSSymbol::withCString(name);
        OSNumber *n = OSNumber::withNumber(uint64_t(value), 32);
        if (key && n) setPSProperty(key, n);
        OSSafeReleaseNULL(n);
        OSSafeReleaseNULL(key);
    }
public:
#ifndef ERHAI_BATTERY_HOST
    void systemWillShutdown(IOOptionBits specifier) override {
        if (specifier == kIOMessageSystemWillPowerOff || specifier == kIOMessageSystemWillRestart)
            erhai_battery_prepare_shutdown();
        IOPMPowerSource::systemWillShutdown(specifier);
    }
#endif
    void apply(const erhai_battery::Sample &s) {
        setMaxCapacity(100);
        setCurrentCapacity(unsigned(s.pct));
        setVoltage(unsigned(s.mv));
        setAmperage(s.ma);
        setTimeRemaining(0xffff);
        setBatteryInstalled(true);
        setExternalConnected(s.usb);
        setExternalChargeCapable(s.input.capable != 0);
        setIsCharging(s.charging);
        setAtWarnLevel(!s.usb && s.pct <= 10);
        setAtCriticalLevel(!s.usb && s.pct <= 2);
        flag("FullyCharged", s.full);
        flag("AppleRawExternalConnected", s.usb);
        number("InstantAmperage", s.ma);
        number("Temperature", s.temp);
        number("ErhaiInputVoltageMV", s.input.vbus);
        number("ErhaiInputCurrentMA", s.input.ibus);
        number("ErhaiInputPowerMW", s.input.mw);
        number("AppleRawCurrentCapacity", s.rawMah);
        number("AppleRawMaxCapacity", s.fullMah);
        number("NominalChargeCapacity", s.fullMah);
        number("DesignCapacity", s.designMah);
        flag("TelemetryValid", true);
        updateStatus();
    }
    void invalidate() {
        setBatteryInstalled(false);
        setIsCharging(false);
        setExternalConnected(false);
        setExternalChargeCapable(false);
        setAtWarnLevel(false);
        setAtCriticalLevel(false);
        flag("AppleRawExternalConnected", false);
        flag("FullyCharged", false);
        number("ErhaiInputVoltageMV", -1);
        number("ErhaiInputCurrentMA", -1);
        number("ErhaiInputPowerMW", -1);
        flag("TelemetryValid", false);
        updateStatus();
    }
};
OSDefineMetaClassAndStructors(AppleSmartBattery, IOPMPowerSource)

namespace erhai_battery {
struct Reader {
    Sm8750AdspChannel *channel;
    AppleSmartBattery *service;
    Report report;
    PbmState battery;
    Sm8750ChargeContract contract;
    UsbcPanState port;
    erhaipower::ChargeModel model;
    uint32_t sessionEpoch, linkGeneration, chargerGeneration;
    uint32_t publishedCycles, decided, decideAfter, setDone, relinks, sentFrames;
    int32_t cycles, auth, hmac;
    int32_t usbMc, battMc;
    bool cyclesKnown, authKnown, usbOnlineSeen, sessionReady, wasQuiet;
    bool subscribe, awaitingSubscription, readingPdos, attemptedPdos;
    bool connectorHot, controlEnabled;
    uint32_t pumpMode;
    uint32_t recoveryGeneration, recoveryErrors, recoveryTimeouts, recoveryDrops;
    uint32_t configuredMaxInputUA;
    uint64_t deadline, refresh, slowRefresh, contractRefresh, relinkAt, relinkMs;
    uint64_t readAt[PbmFields];

    void init(Sm8750AdspChannel *ch, bool enableControl, uint32_t maxInputUA, uint32_t mode = 0u) {
        channel = ch;
        service = nullptr;
        report = {};
        battery = {};
        contract = {};
        port = {};
        model = {};
        model.fixedMv = kDefaultFixedMv;
        model.maxInputUA = maxInputUA;
        model.pumpSourceUA = kPumpSource5VUA;
        model.otgBoostMa = 0; // OTG boost disabled in iPadOS mode
        model.fixed.enabled = enableControl;
        recoveryGeneration = recoveryErrors = recoveryTimeouts = recoveryDrops = 0;
        sessionEpoch = linkGeneration = chargerGeneration = 0;
        publishedCycles = decided = decideAfter = setDone = relinks = sentFrames = 0;
        cycles = auth = hmac = 0;
        usbMc = battMc = INT32_MIN;
        cyclesKnown = authKnown = usbOnlineSeen = sessionReady = wasQuiet = false;
        subscribe = awaitingSubscription = readingPdos = attemptedPdos = false;
        connectorHot = false;
        controlEnabled = enableControl;
        pumpMode = enableControl ? (mode > 2u ? 2u : mode) : 0u;
        configuredMaxInputUA = maxInputUA;
        deadline = refresh = slowRefresh = contractRefresh = relinkAt = relinkMs = 0;
        for (uint64_t &t : readAt) t = 0;
        pagani_bm_init(&battery);
        sm8750_contract_init(&contract);
        sm8750_contract_allow_firmware_pdos(&contract, 1);
        contract.connector = kUcsiConnector;
    }

    void invalidateService(int stage, int err) {
        if (report.stage == 3 && service) service->invalidate();
        report.stage = stage;
        report.error = err;
        report.chargeOnly = false;
    }

    void resetSession(uint32_t epoch, uint32_t linkGen, uint32_t chargerGen, bool ready, bool firmwareChanged) {
        model.fixed.cancel();
        if (firmwareChanged) model.firmwareReset();
        else model.transportReset();
        sessionEpoch = epoch;
        linkGeneration = linkGen;
        chargerGeneration = chargerGen;
        sessionReady = ready;
        publishedCycles = decided = decideAfter = setDone = 0;
        cyclesKnown = authKnown = usbOnlineSeen = false;
        subscribe = ready;
        awaitingSubscription = readingPdos = attemptedPdos = false;
        deadline = refresh = slowRefresh = contractRefresh = relinkAt = 0;
        for (uint64_t &t : readAt) t = 0;
        port = {};
        port.enable = ready ? 1u : 0u;
        // Require live OPLUS layout probe on each channel session before any vendor SET.
        pagani_bm_init(&battery);
        sm8750_contract_init(&contract);
        sm8750_contract_allow_firmware_pdos(&contract, 1);
        sm8750_contract_link(&contract, ready ? 1 : 0);
        contract.connector = kUcsiConnector;
        invalidateService(ready ? 2 : 1, 0);
    }

    static bool readConnector(const char *name, uint64_t now, int32_t &mcOut) {
        int32_t mc = 0;
        uint64_t at = 0;
        if (sm8750_thermal_connector(name, &mc, &at) != 0) {
            mcOut = INT32_MIN;
            return false;
        }
        if (mc < -40000 || mc > 125000 || !at || now < at || now - at > kConnMaxAgeMs) {
            mcOut = INT32_MIN;
            return false;
        }
        mcOut = mc;
        return true;
    }

    void updateThermistors(uint64_t now) {
        const bool usbOk = readConnector("usb-connector", now, usbMc);
        const bool battOk = readConnector("battery-connector", now, battMc);
        if ((usbOk && usbMc >= kConnHotMc) || (battOk && battMc >= kConnHotMc)) {
            connectorHot = true;
        } else if (connectorHot && usbOk && battOk && usbMc <= kConnCoolMc && battMc <= kConnCoolMc) {
            connectorHot = false;
        }
    }

    erhaipower::Facts buildFacts(uint64_t now) {
        const PbmState &b = battery;
        const Sm8750ChargeContract &c = contract;
        const int32_t *v = b.value;
        auto has = [&](int field) { return pagani_bm_has(&b, field) != 0; };

        if (has(PbmCycles) && v[PbmCycles] >= 0) { cycles = v[PbmCycles]; cyclesKnown = true; }
        if (has(PbmAuth) && has(PbmHmac)) { auth = v[PbmAuth]; hmac = v[PbmHmac]; authKnown = true; }

        erhaipower::Facts f;
        f.battery.known = has(PbmVoltage) && has(PbmCurrent) && has(PbmTemperature) && has(PbmCapacity) &&
            cyclesKnown && authKnown &&
            v[PbmVoltage] > 0 && v[PbmCapacity] >= 0 && v[PbmCapacity] <= 10000 && v[PbmCurrent] != INT32_MIN;
        f.battery.mv = v[PbmVoltage] / 1000;
        f.battery.ma = -v[PbmCurrent] / 1000; // firmware reports discharge positive
        f.battery.temp = v[PbmTemperature] / 10; // 0.1 C
        f.battery.capacity = uint32_t(v[PbmCapacity]);
        f.battery.cycles = cycles;
        f.battery.qualified = auth == 1 && hmac == 1;
        f.battery.enableKnown = has(PbmChargeEnable);
        f.battery.enable = uint32_t(v[PbmChargeEnable]);
        f.battery.fccKnown = has(PbmChargeLimit);
        f.battery.fccUA = uint32_t(v[PbmChargeLimit]);
        f.battery.fccMaxKnown = has(PbmChargeLimitMax) && v[PbmChargeLimitMax] > 0;
        f.battery.fccMaxUA = uint32_t(v[PbmChargeLimitMax]);

        f.usb.known = has(PbmUsbOnline) && has(PbmUsbVoltage) && has(PbmUsbAdapter) && has(PbmUsbInputLimit);
        f.usb.online = v[PbmUsbOnline] != 0;
        f.usb.vbusUV = uint32_t(v[PbmUsbVoltage]);
        f.usb.adapterType = uint32_t(v[PbmUsbAdapter]);
        f.usb.iclUA = uint32_t(v[PbmUsbInputLimit]);
        f.usb.ibusKnown = has(PbmUsbCurrent);
        f.usb.ibusUA = v[PbmUsbCurrent];
        f.usb.realKnown = has(PbmUsbRealType);
        f.usb.realType = uint32_t(v[PbmUsbRealType]);
        f.usb.cidKnown = has(PbmUsbCid);
        f.usb.cid = uint32_t(v[PbmUsbCid]);
        f.usb.maxKnown = has(PbmUsbCurrentMax) && v[PbmUsbCurrentMax] > 0;
        f.usb.maxUA = uint32_t(v[PbmUsbCurrentMax]);
        f.usb.ppsMaxKnown = has(PbmUsbPpsMax);
        f.usb.ppsMaxMa = v[PbmUsbPpsMax] > 0 ? uint32_t(v[PbmUsbPpsMax]) : 0;

        if (pumpMode == 0u) {
            f.pump = {};
        } else {
            lockPumpLink();
            f.pump = pumpLink.status;
            unlockPumpLink();
            if (pumpMode == 1u) f.pump.ready = false;
        }

        f.port.known = sm8750_contract_status_fresh(&c, now) != 0;
        if (f.port.known) {
            f.port.connected = c.connected != 0;
            f.port.sink = c.sink != 0;
            f.port.pd = c.pd != 0;
            f.port.pdos = c.pdos < 7 ? c.pdos : 7;
            for (unsigned i = 0; i < f.port.pdos; ++i) f.port.pdo[i] = c.source_pdo[i];
        }

        const bool warm = (usbMc != INT32_MIN && usbMc >= kConnWarmMc) ||
                          (battMc != INT32_MIN && battMc >= kConnWarmMc) ||
                          (f.battery.known && f.battery.temp >= kBatteryWarmDeciC);
        model.maxInputUA = (warm && configuredMaxInputUA > kWarmMaxInputUA) ? kWarmMaxInputUA : configuredMaxInputUA;

        const bool stopping = __atomic_load_n(&stopRequested, __ATOMIC_ACQUIRE) != 0;
        f.stop = stopping || connectorHot;
        f.inputSuspend = connectorHot;
        return f;
    }

    bool computeChargeOnly(const Sample &s, uint64_t now) const {
        if (!s.usb) return false;
        if (sm8750_contract_status_fresh(&contract, now) && contract.connected && contract.sink &&
            contract.pd && contract.pdos > 0) {
            // USB PD fixed 5 V PDO bit 26 = USB Communications Capable.
            return (contract.source_pdo[0] & (1u << 26)) == 0;
        }
        const int adapter = s.input.adapter;
        if (dedicatedAdapter(adapter)) return true;
        if (adapter == 1 || adapter == 3 || adapter == 17) return false;
        return report.chargeOnly;
    }

    void dispatch(const Frame &f, uint64_t now) {
        if (f.epoch != sessionEpoch || !sessionReady || f.size < 12) return;
        const uint32_t owner = pbat_le32(f.bytes);
        if (owner == USBC_PAN_OWNER) {
            if (usbc_pan_receive(&port, f.bytes, f.size) == UsbcPanNotified) {
                sm8750_contract_refresh(&contract);
                contractRefresh = now + 5000;
            }
            return;
        }
        if (owner == SM8750_CONTRACT_OWNER) {
            const int change = sm8750_contract_receive(&contract, now, f.bytes, f.size);
            if (change == 2 && contract.valid && !(contract.features & 16u) && contract.pdos)
                contract.pdo_origin = SM8750_CONTRACT_PDO_FIRMWARE;
            return;
        }
        if (owner == PBM_OWNER && pbat_le32(f.bytes + 8) == ERHAI_READ_PDOS) {
            if (readingPdos) {
                readingPdos = false;
                if (contract.stage == Sm8750ContractVerify && !contract.wire)
                    contract.stage_pdos = uint8_t(erhai_source_pdos(f.bytes, f.size, contract.stage_pdo));
            }
            return;
        }
        if (owner == PBM_OWNER) {
            const unsigned asked = battery.in_flight ? unsigned(battery.cursor) : unsigned(PbmFields);
            const int res = ::erhai_battery_receive(&battery, f.bytes, f.size);
            if (asked < PbmFields && (res == PbmAnswer || res == PbmCycleDone) && pagani_bm_has(&battery, asked))
                readAt[asked] = now;
            if (res == PbmEnabled) awaitingSubscription = false;
            if (res == PbmNotified && contract.stage == Sm8750ContractIdle)
                sm8750_contract_refresh(&contract);
        }
    }

    // A fresh dedicated fixed contract, not just the cached SET result
    // or the Type-C adapter classification. No new PMIC reads are issued.
    bool allowFixedRecovery(const erhaipower::Facts &f, uint64_t now) const {
        const auto &c = contract;
        const auto &v = battery.value;
        const uint32_t drops = __atomic_load_n(&inbox.dropped, __ATOMIC_ACQUIRE);
        if (model.fixed.attempted &&
            (recoveryGeneration != c.generation || recoveryErrors != battery.errors ||
             recoveryTimeouts != battery.timeouts || recoveryDrops != drops)) return false;
        return !f.stop && !f.inputSuspend && controlEnabled && battery.enabled &&
            c.initialized && c.linked && !c.quarantined && !c.last_error && !c.connector_event &&
            c.version == 0x110 && c.status_bytes == 9 && (c.status_flags >> 16) == 0x200bu &&
            !(c.status_flags & 0x8000u) && !(c.status_raw[8] & 0xfeu) &&
            sm8750_contract_fresh(&c, now) && f.port.known && c.connected && c.sink && c.pd &&
            c.protocol == SM8750_CONTRACT_FIXED && c.object == 2 && c.mv == 9000 &&
            c.pdos >= 2 && c.pdos <= 7 && !(c.source_pdo[0] & (1u << 26)) &&
            erhaipower::fixedPdo(c.source_pdo[1], 9000) &&
            c.ma >= model.supply.lockedUA / 1000 && c.source_ma >= model.supply.lockedUA / 1000 &&
            f.usb.known && f.usb.online && f.usb.vbusUV >= 8550000 && f.usb.vbusUV <= 9450000 &&
            f.usb.adapterType == 2 && f.usb.realKnown && f.usb.realType == 8 &&
            f.usb.ibusKnown && f.usb.ibusUA >= 0 && f.usb.ibusUA <= 2000000 &&
            f.usb.iclUA == model.supply.lockedUA && f.usb.iclUA <= kDefaultMaxInputUA &&
            f.battery.known && f.battery.qualified && f.battery.enableKnown &&
            f.battery.temp >= 150 && f.battery.temp < 400 &&
            f.battery.capacity >= 1000 && f.battery.capacity < 9000 &&
            f.battery.mv >= 3300 && f.battery.mv < 4350 &&
            f.battery.fccKnown && f.battery.fccMaxKnown && f.battery.fccUA &&
            f.battery.fccUA <= f.battery.fccMaxUA &&
            pagani_bm_has(&battery, PbmPresent) && v[PbmPresent] == 1 &&
            pagani_bm_has(&battery, PbmHealth) && v[PbmHealth] == 1 &&
            pagani_bm_has(&battery, PbmStatus) &&
            (v[PbmStatus] == 1 || v[PbmStatus] == 2) &&
            pagani_bm_has(&battery, PbmUsbFastType) && !v[PbmUsbFastType] &&
            pagani_bm_has(&battery, PbmUsbPpsStatus) && !v[PbmUsbPpsStatus] &&
            usbMc >= 10000 && usbMc < kConnWarmMc && battMc >= 10000 && battMc < kConnWarmMc;
    }

    void runChargeModel(uint64_t now) {
        PbmState &b = battery;
        erhaipower::ChargeModel &m = model;
        if (b.last_set_done != setDone) {
            setDone = b.last_set_done;
            const PbmSet &w = b.last_set;
            const auto &a = erhaipower::leverAddress[m.levers.pending.lever];
            const bool ours = m.levers.inFlight && w.tag == m.levers.pending.lever + 1u &&
                w.opcode == a.opcode && w.property == a.property && w.value == m.levers.pending.value;
            if (ours) m.ack(b.last_set_result, now);
            decideAfter = b.cycles_done + (b.refresh_wanted ? 2u : 1u);
            if (ours || b.refresh_wanted) refresh = now;
        }
        if (!controlEnabled || b.layout != PbmLayoutOplus || b.layout_assumed) return;
        if (m.levers.inFlight || b.queued || b.set_in_flight || readingPdos ||
            b.cycles_done == decided || b.cycles_done < decideAfter)
            return;
        decided = b.cycles_done;
        const erhaipower::Facts f = buildFacts(now);
        m.fixed.verified = allowFixedRecovery(f, now);
        // Defer a recovery decision while a UCSI transaction or an
        // attachment event is unresolved. Normal rollback takes priority.
        m.fixed.refreshing = contract.stage != Sm8750ContractIdle || contract.in_flight ||
            contract.wire || contract.notify_pending || contract.wanted;
        const bool before = m.fixed.attempted;
        const erhaipower::Write w = m.decide(f, now);
        if (!before && m.fixed.attempted) {
            recoveryGeneration = contract.generation;
            recoveryErrors = b.errors;
            recoveryTimeouts = b.timeouts;
            recoveryDrops = __atomic_load_n(&inbox.dropped, __ATOMIC_ACQUIRE);
            refresh = now + 1000;
        }
        if (w.valid) {
#ifdef ERHAI_PUMP_PROBE_ONLY
            // The observer has no reason to initiate a QC handshake or
            // negotiate a higher input, even if the cable changes mid-boot.
            if (w.lever == erhaipower::QcDetect || w.lever == erhaipower::Qc ||
                (w.lever == erhaipower::Pdo && w.value != 5000)) {
                m.ack(-1,now);
                return;
            }
#endif
            if (!leverAllowed(w.lever, pumpMode > 0u)) {
                m.ack(-1, now);
                return;
            }
            const auto &a = erhaipower::leverAddress[w.lever];
            if (pagani_bm_set(&b, a.opcode, a.property, w.value, w.lever + 1u))
                m.ack(-1, now);
        }
    }

    void feedPump(uint64_t now) {
        using namespace erhaipower;
        const PbmState &b = battery;
        const int32_t *v = b.value;
        auto has = [&](int field) { return pagani_bm_has(&b, field) != 0; };
        PumpFeed feed{};
        if (controlEnabled && pumpMode > 0u && sessionReady) {
            feed.want = model.pumpWant;
        }
        feed.gaugeKnown = sessionReady && has(PbmCapacity) && has(PbmVoltage) && has(PbmCurrent) &&
            has(PbmTemperature) && v[PbmVoltage] > 0 && v[PbmCapacity] >= 0 && v[PbmCapacity] <= 10000 &&
            v[PbmCurrent] != INT32_MIN;
        uint64_t at = now;
        if (feed.gaugeKnown) {
            const int32_t t = v[PbmTemperature]; // 0.01 C
            feed.soc = v[PbmCapacity] / 100;
            feed.temp = t >= 0 ? (t + 5) / 10 : (t - 5) / 10;
            feed.mv = v[PbmVoltage] / 1000;
            feed.ma = int32_t(-int64_t(v[PbmCurrent]) / 1000); // firmware reports discharge positive
            const int gauge[] = {PbmCapacity, PbmVoltage, PbmCurrent, PbmTemperature};
            for (int g : gauge) {
                if (readAt[g] && readAt[g] < at) at = readAt[g];
            }
        }
        lockPumpLink();
        const bool changed = feed.want != pumpLink.feed.want;
        pumpLink.feed = feed;
        pumpLink.gaugeAt = at;
        unlockPumpLink();
        if (changed) wakePump();
    }

    void publishSample(uint64_t now) {
        Sample sample{};
        const bool supervised = controlEnabled && model.online && model.cell.phase != erhaipower::Cell::Off;
        if (!decode(battery, sample, supervised, supervised && model.full())) {
            if (battery.layout != PbmLayoutUnknown) invalidateService(2, -22);
            return;
        }
        if (controlEnabled && pumpMode > 0u && model.online &&
            (model.supply.path == erhaipower::Supply::Pump || model.supply.path == erhaipower::Supply::Pps)) {
            lockPumpLink();
            const erhaipower::PumpPower p = pumpLink.power;
            unlockPumpLink();
            if (p.vbusMv > 0 && p.ibusMa > 0) {
                sample.input.vbus = int(p.vbusMv);
                sample.input.ibus = int(p.ibusMa);
                sample.input.mw = int((uint64_t(p.vbusMv) * uint64_t(p.ibusMa)) / 1000ULL);
            }
        }
        const bool first = !service;
        if (first) {
            IOService *owner = IOService::getPlatform();
            if (!owner) return;
            service = OSTypeAlloc(AppleSmartBattery);
            if (!service || !service->init() || !service->attach(owner)) {
                OSSafeReleaseNULL(service);
                return;
            }
        }
        service->apply(sample);
        if (first) service->registerService();
        if (sample.usb != usbOnlineSeen) {
            usbOnlineSeen = sample.usb;
            sm8750_contract_refresh(&contract);
            contractRefresh = now + 5000;
        }
        report.pct = sample.pct;
        report.mv = sample.mv;
        report.ma = sample.ma;
        report.temp = sample.temp;
        report.usb = sample.usb ? 1 : 0;
        report.charging = sample.charging ? 1 : 0;
        report.full = sample.full ? 1 : 0;
        report.input = sample.input;
        auto field = [&](int k) {
            return pagani_bm_has(&battery, k) ? battery.value[k] : int32_t(-1);
        };
        report.chargeType = field(PbmChargeType);
        report.usbType = field(PbmUsbType);
        report.fastType = field(PbmUsbFastType);
        report.fccNow = bounded(field(PbmChargeLimit), 30000000, 1000);
        report.chargeOnly = computeChargeOnly(sample, now);
        report.cycles = battery.cycles_done;
        report.stage = 3;
        report.error = 0;
    }

    void syncTelemetry(uint64_t now) {
        using namespace erhaipower;
        report.sent = sentFrames;
        report.rx = battery.responses;
        report.timeout = battery.timeouts;
        report.ctrlEnabled = controlEnabled ? 1u : 0u;
        report.stopping = __atomic_load_n(&stopRequested, __ATOMIC_ACQUIRE) ? 1u : 0u;
        report.connHot = connectorHot ? 1u : 0u;
        report.layout = battery.layout;
        report.notifyAck = battery.enabled;
        report.notifications = battery.notifications;
        report.lastNotif = battery.last_notification;
        report.usbMc = usbMc;
        report.battMc = battMc;
        report.path = uint8_t(model.supply.path);
        report.pathReason = uint8_t(model.supply.reason);
        report.cellPhase = uint8_t(model.cell.phase);
        auto appliedVal = [&](Lever l) -> int32_t {
            const auto &a = model.levers.applied[l];
            return a.known ? int32_t(a.value) : -1;
        };
        report.fvSet = appliedVal(Fv);
        report.fccSet = appliedVal(Fcc) >= 0 ? appliedVal(Fcc) / 1000 : -1;
        report.iclSet = appliedVal(Icl) == -1 ? -1 :
            (model.levers.applied[Icl].value == Supply::releaseUA ? -2 : int32_t(model.levers.applied[Icl].value / 1000u));
        report.pdoSet = appliedVal(Pdo);
        report.chgEnSet = appliedVal(ChgEn);
        report.rearms = model.cell.rearms;
        report.fixedStep = model.fixed.step;
        report.fixedAicl = model.fixed.attempted;
        report.fixedCycle = model.fixed.cycled;
        report.zeroCount = model.fixed.zeroCount;
        report.offAfterMs = model.fixed.offAfterMs;
        report.aiclRc = model.fixed.aiclRc;
        report.offRc = model.fixed.offRc;
        report.onRc = model.fixed.onRc;
        report.setsOk = battery.sets_ok;
        report.setsFail = battery.sets_failed;
        report.dropped = __atomic_load_n(&inbox.dropped, __ATOMIC_RELAXED);
        if (model.last.valid) {
            const auto &a = leverAddress[model.last.lever];
            report.lastOp = a.opcode;
            report.lastProp = a.property;
            report.lastVal = model.last.value;
            report.lastRc = model.lastResult;
        }
        report.ucsiInit = contract.initialized;
        report.ucsiValid = sm8750_contract_fresh(&contract, now) ? 1u : 0u;
        report.ucsiStatus = sm8750_contract_status_fresh(&contract, now) ? 1u : 0u;
        report.ucsiConn = contract.connected;
        report.ucsiSink = contract.sink;
        report.ucsiPd = contract.pd;
        report.ucsiOrigin = contract.pdo_origin;
        report.ucsiPdos = contract.pdos;
        report.ucsiObj = contract.object;
        report.ucsiStage = contract.stage;
        report.ucsiQuar = contract.quarantined;
        report.ucsiErr = contract.last_error;
        report.ucsiMv = contract.mv;
        report.ucsiMa = contract.ma;
        report.ucsiMaxMa = contract.source_ma;
        report.ucsiRdo = contract.rdo;
        report.ucsiRelinks = relinks;
        report.ucsiTimeouts = contract.timeouts;
        report.bcStatus = report.ucsiStatus && contract.status_bytes >= 9 ? contract.status_raw[8] : -1;
        for (unsigned i = 0; i < 7; ++i) report.ucsiPdo[i] = contract.source_pdo[i];
        if (report.stage == 3 && report.usb && report.ucsiStatus &&
            contract.connected && contract.sink && contract.pd && contract.pdos > 0) {
            report.chargeOnly = (contract.source_pdo[0] & (1u << 26)) == 0;
        }
    }

    int sendFrame(const void *data, uint32_t len) {
        const int rc = sm8750_adsp_send(channel, data, len);
        if (!rc) ++sentFrames;
        return rc;
    }

    unsigned step(uint64_t now, const Sm8750AdspHealth &h) {
#ifdef ERHAI_BATTERY_HOST
        hostPumpClockMs = now;
#endif
        if (h.version != SM8750_ADSP_HEALTH_VERSION || h.fatal || h.fatal_reports || h.crash[0] || h.stage < 0) {
            if (sessionReady) resetSession(sessionEpoch, linkGeneration, chargerGeneration, false, true);
            feedPump(now);
            invalidateService(-3, -3);
            syncTelemetry(now);
            __atomic_store_n(&shutdownSafe, 1u, __ATOMIC_RELEASE);
            return 0;
        }
        const bool up = online() && !failed() && h.dsp_up && h.charger_pd == kPdUp;
        const uint32_t curEpoch = __atomic_load_n(&linkEpoch, __ATOMIC_ACQUIRE);
        if (sessionReady != up || sessionEpoch != curEpoch ||
            linkGeneration != h.link_generation || chargerGeneration != h.charger_generation) {
            const bool fwChanged = chargerGeneration != h.charger_generation;
            resetSession(curEpoch, h.link_generation, h.charger_generation, up, fwChanged);
        }
        if (!up) {
            feedPump(now);
            syncTelemetry(now);
            __atomic_store_n(&shutdownSafe, 1u, __ATOMIC_RELEASE);
            return 250;
        }
        if (h.quiet) {
            model.fixed.cancel();
            wasQuiet = true;
            invalidateService(2, -16);
            syncTelemetry(now);
            return 250;
        }
        if (wasQuiet) {
            wasQuiet = false;
            model.wake();
            refresh = now;
            contractRefresh = now;
        }

        // Drain all queued RX frames before checking deadlines so replies are
        // never spuriously timed out.
        Frame frame;
        while (inbox.pop(frame)) dispatch(frame, now);

        updateThermistors(now);

        if (now >= deadline) {
            if (awaitingSubscription) awaitingSubscription = false;
            else if (readingPdos) readingPdos = false;
            else if (pagani_bm_busy(&battery)) pagani_bm_timeout(&battery);
        }

        // Recover UCSI from a one-off transport timeout with exponential backoff.
        if (contract.quarantined) {
            if (!relinkAt) {
                relinkMs = relinkMs ? (relinkMs * 2 < 480000 ? relinkMs * 2 : 480000) : 30000;
                relinkAt = now + relinkMs;
            }
            if (now >= relinkAt) {
                sm8750_contract_link(&contract, 1);
                contract.connector = kUcsiConnector;
                ++relinks;
                relinkAt = 0;
            }
        } else if (sm8750_contract_status_fresh(&contract, now)) {
            relinkMs = 0;
        }

        // Run ChargeModel first, push pump want/gauge, then publish IOPMPowerSource & telemetry.
        const bool completed = battery.cycles_done != publishedCycles;
        runChargeModel(now);
        feedPump(now);
        if (completed) {
            publishedCycles = battery.cycles_done;
            publishSample(now);
        }

        erhaipower::PumpStatus curPumpStatus{};
        bool pumpRecheck = false;
        if (pumpMode > 0u) {
            lockPumpLink();
            curPumpStatus = pumpLink.status;
            pumpRecheck = pumpLink.recheck;
            pumpLink.recheck = false;
            unlockPumpLink();
        }
        if (pumpRecheck) refresh = now;

        const bool pumping = (pumpMode > 0u) &&
            (model.pumpWant.session || model.pumpFirst || model.levers.script.active() ||
             curPumpStatus.end == erhaipower::PumpStatus::Running ||
             model.supply.pump.closing || model.supply.ppsDirty);

        const bool stopping = __atomic_load_n(&stopRequested, __ATOMIC_ACQUIRE) != 0;
        const bool rolledBack = !controlEnabled ||
            (!model.supply.raisedPath() && !model.supply.pdoTouched && !model.supply.qcTouched &&
             !model.supply.iclTouched && !model.supply.pump.open && !model.supply.pump.closing &&
             !model.supply.ppsDirty && !model.levers.script.active() &&
             curPumpStatus.end != erhaipower::PumpStatus::Running &&
             !model.levers.inFlight && !battery.queued && !battery.set_in_flight);
        __atomic_store_n(&shutdownSafe, (stopping && rolledBack) ? 1u : 0u, __ATOMIC_RELEASE);

        // Pump outbound PMIC GLINK traffic (serialized per sub-owner).
        uint8_t tx[SM8750_CONTRACT_REQUEST_MAX];
        {
            const uint8_t pending = port.pending, enable = port.enable;
            const unsigned n = usbc_pan_next(&port, tx);
            if (n && sendFrame(tx, n)) {
                port.in_flight = 0;
                port.pending = pending;
                port.enable = enable;
            }
        }
        if (subscribe) {
            const uint32_t size = pagani_bm_enable_request(tx);
            if (sendFrame(tx, size)) {
                syncTelemetry(now);
                return 20;
            }
            subscribe = false;
            awaitingSubscription = true;
            deadline = now + 1000;
        }
        if (awaitingSubscription) {
            syncTelemetry(now);
            return 20;
        }

        const bool idleCycle = battery.cursor == 0xffu;
        const bool needInitial = idleCycle && (battery.layout == PbmLayoutUnknown ||
            !pagani_bm_has(&battery, PbmDesign) || !pagani_bm_has(&battery, PbmFull));
        const bool needPostSet = controlEnabled && (battery.cycles_done < decideAfter) && idleCycle &&
            !pagani_bm_busy(&battery) && !battery.queued;
        const bool needRollback = stopping && !rolledBack && idleCycle &&
            !pagani_bm_busy(&battery) && !battery.queued;
        if (now >= refresh || needInitial || needPostSet || needRollback) {
            const bool slow = now >= slowRefresh || battery.layout == PbmLayoutUnknown ||
                !pagani_bm_has(&battery, PbmDesign) || !pagani_bm_has(&battery, PbmFull) || !cyclesKnown;
            pagani_bm_refresh(&battery, slow ? 1 : 0);
            const bool usbOn = pagani_bm_has(&battery, PbmUsbOnline) && battery.value[PbmUsbOnline] != 0;
            const erhaipower::Facts curFacts = buildFacts(now);
            const uint64_t period = (stopping && !rolledBack) ? 250 :
                pumping ? kPumpPeriodMs :
                (model.rising(curFacts) || model.fixed.sampling()) ? 1000 :
                usbOn ? erhaipower::cellPeriodMs : 5000;
            refresh = now + period;
            if (slow) slowRefresh = now + 60000;
        }
        if (now >= contractRefresh) {
            sm8750_contract_refresh(&contract);
            contractRefresh = now + 5000;
        }

        // Between two agreeing UCSI GET_CONNECTOR_STATUS reads, fetch the OPLUS
        // firmware PDO list (ERHAI_READ_PDOS) while the battery owner is idle.
        const bool verify = contract.stage == Sm8750ContractVerify && !contract.wire &&
            !contract.in_flight && !(contract.features & 16u);
        if (!verify) attemptedPdos = false;
        if (verify && !attemptedPdos && !pagani_bm_busy(&battery)) {
            pbat_put32(tx, PBM_OWNER);
            pbat_put32(tx + 4, PBM_TYPE_REQUEST);
            pbat_put32(tx + 8, ERHAI_READ_PDOS);
            pbat_put32(tx + 12, 512u);
            attemptedPdos = true;
            if (!sendFrame(tx, 16u)) {
                readingPdos = true;
                deadline = now + 1000;
            }
        }
        if (!readingPdos && (!verify || attemptedPdos)) {
            const uint32_t n = sm8750_contract_next(&contract, now, tx);
            if (n && sendFrame(tx, n)) sm8750_contract_timeout(&contract, now);
        }
        if (!readingPdos && (!verify || attemptedPdos)) {
            const uint32_t n = pagani_bm_next(&battery, tx);
            if (n) {
                if (sendFrame(tx, n)) pagani_bm_timeout(&battery);
                else deadline = now + (battery.set_in_flight ? 2500 : 1000);
            }
        }

        syncTelemetry(now);
        const bool busy = pagani_bm_busy(&battery) || readingPdos || contract.in_flight || port.in_flight;
        if (stopping && !rolledBack) return busy ? 2 : 10;
        if (busy) return 5;
        if (pumping || contract.stage != Sm8750ContractIdle) return 25;
        return 150;
    }
};

static_assert(sizeof(Reader) <= 4096, "Reader must stay compact on the kernel thread stack");

#ifndef ERHAI_BATTERY_HOST
static bool registerBattery() {
    const OSSymbol *key = OSSymbol::withCString("AppleSmartBattery");
    if (!key) return false;
    const bool collision = OSMetaClass::getMetaClassWithName(key) != nullptr;
    key->release();
    if (collision) return false;
    void *token = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!token) return false;
    battery_meta_init();
    return OSMetaClass::postModLoad(token) == kOSReturnSuccess &&
           AppleSmartBattery::metaClass->getSuperClass() == IOPMPowerSource::metaClass;
}

static void worker(void *context, wait_result_t) {
    thread_set_thread_name(current_thread(), "erhai-battery");
    __atomic_store_n(&workerRunning, 1u, __ATOMIC_RELEASE);
    Reader reader;
    reader.init(static_cast<Sm8750AdspChannel *>(context),
                __atomic_load_n(&cfgControlEnabled, __ATOMIC_ACQUIRE) != 0,
                __atomic_load_n(&cfgMaxInputUA, __ATOMIC_ACQUIRE),
                __atomic_load_n(&cfgPumpMode, __ATOMIC_ACQUIRE));
    if (!registerBattery()) {
        reader.invalidateService(-2, -2);
        record(reader.report);
        __atomic_store_n(&shutdownSafe, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&workerRunning, 0u, __ATOMIC_RELEASE);
        return;
    }
    for (;;) {
        Sm8750AdspHealth h{};
        sm8750_adsp_health(&h);
        const unsigned delay = reader.step(sm8750_adsp_now_ms(), h);
        record(reader.report);
#ifdef ERHAI_PUMP_PROBE_ONLY
        // One observation on this worker, between completed PMIC transactions.
        // No extra GLINK commands. Never acquire the pins from the log writer.
        if (delay == 150 && !__atomic_load_n(&stopRequested, __ATOMIC_ACQUIRE)) {
            const auto &r = reader.report;
            const auto &c = reader.contract;
            const bool stable = online() && !failed() && !h.quiet && r.stage == 3 && r.usb == 1 &&
                r.input.health == 1 && !r.error && !r.timeout && !r.setsFail && !r.dropped &&
                !r.connHot && !r.stopping && !reader.model.levers.inFlight && !reader.battery.queued &&
                !c.connector_event && !c.notify_pending && !c.wanted && !c.quarantined && !c.last_error;
            erhai_probe::Source src{r.pct, r.temp, r.usbMc, r.battMc, r.input.vbus, r.input.ibus,
                !r.chargeOnly && (r.input.adapter == 1 || r.input.adapter == 3) &&
                    r.input.real == r.input.adapter,
                r.ucsiStatus && r.ucsiConn && r.ucsiSink && !r.ucsiPd, stable,
                c.generation, reader.sessionEpoch};
            erhai_pump_probe_once(&src, r.cycles);
        }
#endif
        if (!delay) break;
        IOSleep(delay);
    }
    __atomic_store_n(&shutdownSafe, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&workerRunning, 0u, __ATOMIC_RELEASE);
}
#endif
} // namespace erhai_battery

#ifndef ERHAI_PUMP_PROBE_ONLY
extern "C" bool erhai_power_pump_attach(void (*wake)(void *ctx), void *ctx) {
    if (!wake || __atomic_load_n(&erhai_battery::pumpLink.wake, __ATOMIC_SEQ_CST)) return false;
    __atomic_store_n(&erhai_battery::pumpLink.ctx, ctx, __ATOMIC_SEQ_CST);
    __atomic_store_n(&erhai_battery::pumpLink.wake, wake, __ATOMIC_SEQ_CST);
    return true;
}

extern "C" void erhai_power_pump_detach(void) {
    __atomic_store_n(&erhai_battery::pumpLink.wake, nullptr, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&erhai_battery::pumpLink.calls, __ATOMIC_SEQ_CST)) {
#ifndef ERHAI_BATTERY_HOST
        IODelay(10);
#endif
    }
}

extern "C" void erhai_power_pump_sync(const erhaipower::PumpStatus *status, bool recheck,
                                      erhaipower::PumpFeed *out) {
    *out = {};
    out->gaugeAgeMs = UINT32_MAX;
    if (!status) return;
    const uint64_t now = erhai_battery::pumpClockNow();
    erhai_battery::lockPumpLink();
    if (recheck || *status != erhai_battery::pumpLink.status) erhai_battery::pumpLink.recheck = true;
    erhai_battery::pumpLink.status = *status;
    *out = erhai_battery::pumpLink.feed;
    if (out->gaugeKnown) {
        const uint64_t age = now >= erhai_battery::pumpLink.gaugeAt ? now - erhai_battery::pumpLink.gaugeAt : 0ULL;
        out->gaugeAgeMs = age < UINT32_MAX ? uint32_t(age) : UINT32_MAX;
    }
    erhai_battery::unlockPumpLink();
}

extern "C" void erhai_power_pump_power(const erhaipower::PumpPower *power) {
    if (!power) return;
    erhai_battery::lockPumpLink();
    erhai_battery::pumpLink.power = *power;
    erhai_battery::unlockPumpLink();
}
#endif

#ifndef ERHAI_BATTERY_HOST
extern "C" void erhai_battery_start(Sm8750AdspChannel *channel) {
    static unsigned once;
    if (!channel || __atomic_exchange_n(&once, 1u, __ATOMIC_ACQ_REL)) return;
    IOLock *l = IOLockAlloc();
    __atomic_store_n(&erhai_battery::pumpLinkLock, l, __ATOMIC_RELEASE);
    uint32_t chargeArg = 1u;
    PE_parse_boot_argn("erhai-charge", &chargeArg, sizeof(chargeArg));
    __atomic_store_n(&erhai_battery::cfgControlEnabled, chargeArg != 0 ? 1u : 0u, __ATOMIC_RELEASE);
    uint32_t maxMa = erhai_battery::kDefaultMaxInputUA / 1000u;
    if (PE_parse_boot_argn("erhai-charge-max-ma", &maxMa, sizeof(maxMa))) {
        if (maxMa < erhai_battery::kMinConfigInputMa) maxMa = erhai_battery::kMinConfigInputMa;
        if (maxMa > erhai_battery::kMaxConfigInputMa) maxMa = erhai_battery::kMaxConfigInputMa;
    }
    __atomic_store_n(&erhai_battery::cfgMaxInputUA, maxMa * 1000u, __ATOMIC_RELEASE);
#ifdef ERHAI_PUMP_PROBE_ONLY
    const uint32_t pumpArg = 0u;
#else
    uint32_t pumpArg = chargeArg != 0 ? 2u : 0u;
    if (PE_parse_boot_argn("erhai-pump", &pumpArg, sizeof(pumpArg))) {
        if (pumpArg > 2u) pumpArg = 2u;
    }
    if (!chargeArg) pumpArg = 0u;
#endif
    __atomic_store_n(&erhai_battery::cfgPumpMode, pumpArg, __ATOMIC_RELEASE);
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(erhai_battery::worker, channel, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
#ifndef ERHAI_PUMP_PROBE_ONLY
        if (pumpArg > 0u) erhai_pump_start(pumpArg);
#endif
    } else {
        erhai_battery::Report r{};
        r.stage = r.error = -1;
        erhai_battery::record(r);
    }
}
#endif

extern "C" void erhai_battery_link(int up) {
    const uint32_t next = up ? 1u : 0u;
    const uint32_t prev = __atomic_exchange_n(&erhai_battery::linkUp, next, __ATOMIC_ACQ_REL);
    if (next) {
        __atomic_store_n(&erhai_battery::lost, 0u, __ATOMIC_RELEASE);
        if (!prev) __atomic_fetch_add(&erhai_battery::linkEpoch, 1u, __ATOMIC_ACQ_REL);
    } else if (prev) {
        erhai_battery_transport_lost();
    }
}

extern "C" void erhai_battery_transport_lost(void) {
    __atomic_store_n(&erhai_battery::lost, 1u, __ATOMIC_RELEASE);
    __atomic_fetch_add(&erhai_battery::linkEpoch, 1u, __ATOMIC_ACQ_REL);
}

extern "C" void erhai_battery_receive(const uint8_t *bytes, uint32_t length) {
    if (!bytes || length < 12 || length > SM8750_CONTRACT_REQUEST_MAX) return;
    if (!erhai_battery::online() || erhai_battery::failed()) return;
    const uint32_t owner = pbat_le32(bytes);
    if (owner != PBM_OWNER && owner != SM8750_CONTRACT_OWNER && owner != USBC_PAN_OWNER) return;
    const uint32_t epoch = __atomic_load_n(&erhai_battery::linkEpoch, __ATOMIC_ACQUIRE);
    erhai_battery::inbox.push(epoch, bytes, length);
}

extern "C" void erhai_battery_prepare_shutdown(void) {
    __atomic_store_n(&erhai_battery::stopRequested, 1u, __ATOMIC_RELEASE);
#ifndef ERHAI_BATTERY_HOST
    if (__atomic_load_n(&erhai_battery::workerRunning, __ATOMIC_ACQUIRE)) {
        for (unsigned i = 0; i < 120; ++i) {
            if (__atomic_load_n(&erhai_battery::shutdownSafe, __ATOMIC_ACQUIRE)) break;
            IOSleep(25);
        }
    }
#ifndef ERHAI_PUMP_PROBE_ONLY
    erhai_pump_prepare_shutdown();
#endif
#endif
}

extern "C" int erhai_battery_external(void) {
    const auto r = erhai_battery::readReport();
    if (r.stage != 3 || !erhai_battery::online() || erhai_battery::failed()) return -1;
    return r.usb;
}

extern "C" int erhai_battery_data_allowed(void) {
    const auto r = erhai_battery::readReport();
    return r.stage == 3 && erhai_battery::online() && !erhai_battery::failed() &&
           r.usb && !r.chargeOnly;
}

extern "C" int erhai_battery_snapshot(char *dst, unsigned bytes) {
    if (!dst || !bytes) return 0;
    const auto r = erhai_battery::readReport();
    const bool ready = r.stage == 3 && erhai_battery::online() && !erhai_battery::failed();
    const auto &p = r.input;
    const int n = snprintf(dst, bytes,
        "[battery] stage=%d ready=%u pct=%d mv=%d ma=%d temp=%d usb=%d charging=%d full=%d "
        "cycles=%u sent=%u rx=%u timeout=%u err=%d status=%d capable=%d vbus_mv=%d ibus_ma=%d "
        "in_mw=%d max_ma=%d icl_ma=%d adapter=%d real=%d enabled=%d health=%d\n",
        r.stage, unsigned(ready), ready ? r.pct : -1, ready ? r.mv : -1, ready ? r.ma : -1, ready ? r.temp : -1,
        ready ? r.usb : -1, ready ? r.charging : -1, ready ? r.full : -1, r.cycles, r.sent, r.rx, r.timeout, r.error,
        ready ? p.status : -1, ready ? p.capable : -1, ready ? p.vbus : -1, ready ? p.ibus : -1, ready ? p.mw : -1,
        ready ? p.maximum : -1, ready ? p.limit : -1, ready ? p.adapter : -1, ready ? p.real : -1,
        ready ? p.enabled : -1, ready ? p.health : -1);
    if (n <= 0 || unsigned(n) >= bytes) { dst[0] = 0; return 0; }
    return n;
}

extern "C" int erhai_charge_snapshot(char *dst, unsigned bytes) {
    if (!dst || !bytes) return 0;
    const auto r = erhai_battery::readReport();
    if (r.stage != 3 || !erhai_battery::online() || erhai_battery::failed()) return 0;
    const int n = snprintf(dst, bytes,
        "[charge] ctrl=%u stop=%u hot=%u data_off=%u layout=%u notify=%u notif_cnt=%u last_n=%x "
        "usb_mc=%d batt_mc=%d path=%u reason=%u cell=%u fv=%d fcc=%d icl_set=%d pdo_set=%d "
        "chgen_set=%d rearms=%u sets_ok=%u sets_fail=%u drop=%u last=%x:%u=%u(%d) "
        "chg_type=%d usb_type=%d fast_type=%d fcc_now=%d bc_raw=%d "
        "aicl9=%u rearm9=%u state9=%u zero9=%u off_after_ms=%u aicl9_rc=%d off9_rc=%d on9_rc=%d\n"
        "[ucsi] init=%u valid=%u status=%u conn=%u sink=%u pd=%u origin=%u pdos=%u obj=%u "
        "mv=%u ma=%u max_ma=%u rdo=%08x st=%u err=%d quar=%u relink=%u to=%u "
        "pdo=%08x/%08x/%08x/%08x/%08x/%08x\n",
        r.ctrlEnabled, r.stopping, r.connHot, unsigned(r.chargeOnly), r.layout, r.notifyAck,
        r.notifications, r.lastNotif, r.usbMc, r.battMc, r.path, r.pathReason, r.cellPhase,
        r.fvSet, r.fccSet, r.iclSet, r.pdoSet, r.chgEnSet, r.rearms, r.setsOk, r.setsFail, r.dropped,
        r.lastOp, r.lastProp, r.lastVal, r.lastRc,
        r.chargeType, r.usbType, r.fastType, r.fccNow, r.bcStatus,
        r.fixedAicl, r.fixedCycle, r.fixedStep, r.zeroCount, r.offAfterMs, r.aiclRc, r.offRc, r.onRc,
        r.ucsiInit, r.ucsiValid, r.ucsiStatus, r.ucsiConn, r.ucsiSink, r.ucsiPd, r.ucsiOrigin,
        r.ucsiPdos, r.ucsiObj, r.ucsiMv, r.ucsiMa, r.ucsiMaxMa, r.ucsiRdo, r.ucsiStage, r.ucsiErr,
        r.ucsiQuar, r.ucsiRelinks, r.ucsiTimeouts,
        r.ucsiPdo[0], r.ucsiPdo[1], r.ucsiPdo[2], r.ucsiPdo[3], r.ucsiPdo[4], r.ucsiPdo[5]);
    if (n <= 0 || unsigned(n) >= bytes) { dst[0] = 0; return 0; }
    return n;
}
#endif
