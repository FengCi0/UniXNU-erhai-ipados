// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413, 24A446. Single owner of the speaker's PMIC channel.
#ifdef ERHAI_IPADOS27
#include "ErhaiBattery.h"
#include "Sm8750Adsp.h"
#include "BatteryBattmgr.h"
#include "BatteryText.h"
#include "ErhaiChargeInput.h"
#if defined(ERHAI_FIXED_TRIAL) && (!defined(ERHAI_BASE5V_TRIAL) || defined(ERHAI_BUCK_TRIAL) || defined(ERHAI_PD_EVIDENCE))
#error "The fixed 5 V fallback requires an exclusive timed PPM session"
#endif
#if defined(ERHAI_BUCK_TRIAL) && (!defined(ERHAI_BASE5V_TRIAL) || defined(ERHAI_PD_EVIDENCE))
#error "The 5 V input trial must own the timed PPM link exclusively"
#endif
#if defined(ERHAI_BASE5V_TRIAL)
#include "ErhaiBaseSupply.h"
#if defined(ERHAI_FIXED_TRIAL)
#include "ErhaiFixed.h"
#elif defined(ERHAI_BUCK_TRIAL)
#include "ErhaiBuck.h"
#elif defined(ERHAI_PD_EVIDENCE)
#include "ErhaiPdCheck.h"
#endif
extern "C" int erhai_usb_charge_idle(void);
extern "C" volatile int32_t sm8750_thermal_state;
#endif
extern "C" int sm8750_thermal_connector(const char *,int32_t *,uint64_t *);
#ifndef ERHAI_BATTERY_HOST
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/thread.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
extern kmod_info_t g_kernel_kmod_info;
extern "C" void battery_meta_init(void) __asm__("__GLOBAL__sub_I_ErhaiBattery.cpp");
#endif

namespace erhai_battery {
// OPLUS layout (board.toml [power]). The host test compares every request
// with BatteryBattmgr.c. This scalar table is always GET-only.
struct Field { unsigned index, opcode, property; bool optional=false, charger=false; };
constexpr Field fields[] = {
    {PbmPresent, PBM_OP_BATTERY_GET, 2},
    {PbmCapacity, PBM_OP_BATTERY_GET, 4},
    {PbmTemperature, PBM_OP_BATTERY_GET, 12},
    {PbmChargeCounter, PBM_OP_BATTERY_GET, 14},
    {PbmDesign, PBM_OP_BATTERY_GET, 16},
    {PbmFull, PBM_OP_BATTERY_GET, 17},
    {PbmHealth, PBM_OP_BATTERY_GET, 1, true},
    {PbmProbe13, PBM_OP_BATTERY_GET, 13, true},
    {PbmChargeEnable, PBM_OP_BATTERY_GET, 24, true},
    {PbmUsbAdapter, PBM_OP_USB_GET, 7, true},
    {PbmUsbRealType, PBM_OP_USB_GET, 11, true},
    // These extra reads are for positively classified chargers only.
    // Never request data buffers, identifiers, secrets or register dumps.
    {PbmChargeLimit, PBM_OP_BATTERY_GET, 10, true, true},
    {PbmChargeLimitMax, PBM_OP_BATTERY_GET, 11, true, true},
    {PbmCycles, PBM_OP_BATTERY_GET, 15, true, true},
    {PbmAuth, PBM_OP_BATTERY_GET, 30, true, true},
    {PbmHmac, PBM_OP_BATTERY_GET, 40, true, true},
    {PbmUsbCid, PBM_OP_USB_GET, 21, true, true},
    {PbmUsbFastType, PBM_OP_USB_GET, 26, true, true},
    {PbmUsbPpsStatus, PBM_OP_USB_GET, 33, true, true},
    {PbmUsbPpsMax, PBM_OP_USB_GET, 36, true, true},
    {erhai_input::Subtype, PBM_OP_USB_GET, 13, true, true},
    {erhai_input::Collapse, PBM_OP_USB_GET, 14, true, true},
    {erhai_input::UsbIn, PBM_OP_USB_GET, 50, true, true},
    {erhai_input::Role, PBM_OP_USB_GET, 71, true, true},
    {PbmUsbCurrentMax, PBM_OP_USB_GET, 4, true},
    // Keep the battery and bus samples adjacent across both source layouts.
    // Optional charger queries used to separate them by up to 26 requests.
    {PbmVoltage, PBM_OP_BATTERY_GET, 7},
    {PbmCurrent, PBM_OP_BATTERY_GET, 9},
    {PbmUsbVoltage, PBM_OP_USB_GET, 1, true},
    {PbmUsbCurrent, PBM_OP_USB_GET, 3, true},
    // Check presence after sampling VBUS and IBUS. A detached supply
    // must never inherit the last cable's capability or power.
    {PbmUsbOnline, PBM_OP_USB_GET, 0},
    {PbmStatus, PBM_OP_BATTERY_GET, 0},
    // The last property must be the existing input limit. This is a
    // bounded observation, not an atomic compare-and-set in firmware.
    {PbmUsbInputLimit, PBM_OP_USB_GET, 5, true},
};
constexpr unsigned count = sizeof(fields)/sizeof(fields[0]);
constexpr uint32_t pdUp = 0x1fffffff;
static_assert(PBM_REQUEST_BYTES == 24 && count<=32);
static_assert(fields[count-1].index==PbmUsbInputLimit);
static_assert([]{
    for (unsigned i=0;i<count;i++) {
        if (fields[i].index>=erhai_input::Fields) return false;
        for (unsigned j=0;j<i;j++)
            if (fields[j].opcode==fields[i].opcode && fields[j].property==fields[i].property) return false;
    }
    return true;
}());
constexpr int32_t missing = INT32_MIN;
static bool oplus(const int32_t *v) {
    return v[PbmTemperature]>=-4000 && v[PbmTemperature]<=9000 &&
           v[PbmProbe13]>=0 && v[PbmProbe13]<=15;
}
static int bounded(int32_t value,int high,int divisor=1) {
    return value>=0 && value<=high ? value/divisor : -1;
}
struct Supply {
    int status, capable, vbus, ibus, mw, maximum, limit, adapter, real, enabled, health;
};
struct Sample {
    int pct, mv, ma, temp, rawMah, designMah, fullMah;
    bool usb, charging, full;
    Supply input;
};

// Only use fields from one completed sweep. Units and pack plausibility
// follow ErhaiPower/PowerSourceMap. Do not derive charging just from USB.
static bool decode(const int32_t *v, Sample &s) {
    const int cap = v[PbmCapacity], raw = v[PbmChargeCounter], full = v[PbmFull];
    const int design = v[PbmDesign], temp = v[PbmTemperature];
    const int uv = v[PbmVoltage], ua = v[PbmCurrent];
    const int usb = v[PbmUsbOnline], status = v[PbmStatus];
    if (v[PbmPresent]!=1 || cap<0 || cap>10000 || usb<0 || usb>1 ||
        status<1 || status>4 || uv<2500000 || uv>5000000 ||
        temp < -4000 || temp>12500 || ua < -30000000 || ua>30000000 ||
        full<4000000 || full>20000000 || design<4000000 || design>20000000 ||
        raw<0 || raw>full+full/20) return false;
    const int pct = (cap+50)/100;
    // A percentage rounded to 100 can still have positive net charge.
    const bool charged = usb && (status==4 || (cap==10000 && ua>=0));
    Supply input{status,0,-1,-1,-1,-1,-1,-1,-1,
                 oplus(v)?bounded(v[PbmChargeEnable],1):-1,bounded(v[PbmHealth],255)};
    const bool charging=usb && !charged && status==1 && ua<0 && input.enabled!=0;
    if (usb) {
        input.vbus=bounded(v[PbmUsbVoltage],22000000,1000);
        input.ibus=bounded(v[PbmUsbCurrent],10000000,1000);
        input.maximum=bounded(v[PbmUsbCurrentMax],10000000,1000);
        // 0 disables input. UINT32_MAX means no AP vote, not a current.
        input.limit=v[PbmUsbInputLimit]==-1 ? -2 : bounded(v[PbmUsbInputLimit],10000000,1000);
        input.adapter=bounded(v[PbmUsbAdapter],255);
        input.real=bounded(v[PbmUsbRealType],255);
        if (input.vbus>=0 && input.ibus>=0) input.mw=input.vbus*input.ibus/1000;
        input.capable=charging || charged || input.ibus>0 || input.maximum>0;
    }
    s = {pct,uv/1000,-ua/1000,temp,raw/1000,design/1000,full/1000,
         usb!=0,charging,charged,input};
    return true;
}

// One producer on the DSP thread, one consumer on the battery worker.
// Claim only the requested opcode/property pair. No callback sleeps, takes
// an IOKit lock, allocates, or calls a driver. PMIC frames may be unaligned.
struct Mailbox {
    enum : uint32_t { Idle=0, Writing=1, Ready=2 };
    uint32_t state, value, result;
    static uint32_t token(uint32_t op, uint32_t prop) { return (op<<8)|prop; }
    void receive(const uint8_t *data, uint32_t n) {
        if (!data || n!=PBM_REQUEST_BYTES || pbat_le32(data)!=PBM_OWNER ||
            pbat_le32(data+4)!=PBM_TYPE_REQUEST) return;
        const uint32_t op=pbat_le32(data+8), prop=pbat_le32(data+12);
        if ((op!=PBM_OP_BATTERY_GET && op!=PBM_OP_USB_GET) || prop>255) return;
        auto expected=token(op,prop);
        if (!__atomic_compare_exchange_n(&state,&expected,Writing,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) return;
        value=pbat_le32(data+16);
        result=pbat_le32(data+20);
        __atomic_store_n(&state,Ready,__ATOMIC_RELEASE);
    }
    bool ready() const { return __atomic_load_n(&state,__ATOMIC_ACQUIRE)==Ready; }
    void arm(uint32_t code) { __atomic_store_n(&state,code,__ATOMIC_RELEASE); }
};
static Mailbox inbox;
static erhai_input::EventCounter events;
#if defined(ERHAI_BASE5V_TRIAL)
// One consumer, the same battery owner. No UCSI service in a regular build.
#if defined(ERHAI_FIXED_TRIAL)
using TrialController=erhai_fixed::Controller;
static_assert(!erhai_fixed::kPump && !erhai_fixed::kCellWrites);
static_assert(!erhai_fixed::kCanRaiseVoltage);
static bool trialPermitted(const uint8_t *p,unsigned n) {return erhai_fixed::permitted(p,n);}
#elif defined(ERHAI_BUCK_TRIAL)
using TrialController=erhai_buck::Controller;
static_assert(!erhai_buck::kCanRaiseVoltage && !erhai_buck::kCanIncreaseLimit);
static bool trialPermitted(const uint8_t *p,unsigned n) {return erhai_buck::permitted(p,n);}
#elif defined(ERHAI_PD_EVIDENCE)
using TrialController=erhai_pd::Controller;
static_assert(!erhai_pd::kCanSetPower);
static bool trialPermitted(const uint8_t *p,unsigned n) {return erhai_pd::permitted(p,n);}
#else
using TrialController=erhai_base::Controller;
static bool trialPermitted(const uint8_t *p,unsigned n) {return erhai_base::permitted(p,n);}
#endif
static erhai_base::Queue responses;
static erhai_input::EventCounter routeEvents;
static bool failed();
static bool online();
// The one-slot mailbox is separate from Sm8750Adsp's retryable TX queue.
// Its storage is permanent and only one thread owns it at a time.
struct Dispatch {
    enum : unsigned { Empty, Pending, Taken, Failed };
    unsigned state,bytes,link,charger,publishedAicl;
#ifdef ERHAI_FIXED_TRIAL
    unsigned publishedStep,action;
    uint64_t limitRequest;
#elif defined(ERHAI_BUCK_TRIAL)
    unsigned publishedLimit;
    bool authorizedSameLimit;
    uint64_t limitRequest;
#endif
    int idle;
    uint64_t issued,expiry,watch,notices,gauge,epoch;
    Sm8750AdspChannel *dest;
    uint8_t packet[64];
    unsigned current() const {return __atomic_load_n(&state,__ATOMIC_ACQUIRE);}
    void set(unsigned s) {__atomic_store_n(&state,s,__ATOMIC_RELEASE);}
    void cancel() {
        unsigned expected=Pending;
        __atomic_compare_exchange_n(&state,&expected,Failed,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    }
    void publish(int (*send)(Sm8750AdspChannel *,const void *,unsigned)) {
        unsigned expected=Pending;
        if (!__atomic_compare_exchange_n(&state,&expected,Taken,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return;
        Sm8750AdspHealth h{};
        sm8750_adsp_health(&h);
        erhai_input::Connector b{},u{};
        const int br=sm8750_thermal_connector("battery-connector",&b.mc,&b.at);
        const int ur=sm8750_thermal_connector("usb-connector",&u.mc,&u.at);
        const auto temp=__atomic_load_n(&sm8750_thermal_state,__ATOMIC_ACQUIRE);
        const auto t=sm8750_adsp_now_ms();
        const bool clean=events.read()==notices && !responses.front();
        // Completion hints trigger a read of CCI. They never grant a
        // write (including an ACK) and never override a connector event.
        const bool readCci=bytes==12 && pbat_le32(packet)==SM8750_CONTRACT_OWNER &&
            pbat_le32(packet+8)==SM8750_CONTRACT_READ && responses.completionOnly(epoch);
        const bool ok=send && t>=issued && t-issued<=40 && t<expiry && !br && !ur &&
#ifdef ERHAI_FIXED_TRIAL
            erhai_fixed::command(packet,bytes)==action && (!action || (gauge && clean &&
                erhai_fixed::nextAllowed(__atomic_load_n(&publishedStep,__ATOMIC_ACQUIRE),action))) &&
#elif defined(ERHAI_BUCK_TRIAL)
            (erhai_buck::sameLimit(packet,bytes)==authorizedSameLimit) &&
            (!authorizedSameLimit || (gauge && clean && !__atomic_load_n(&publishedLimit,__ATOMIC_ACQUIRE))) &&
#endif
            erhai_base::validTemperature(b,t) && erhai_base::validTemperature(u,t) &&
            temp>=0 && temp<=1 && h.version==SM8750_ADSP_HEALTH_VERSION && !h.quiet &&
            !h.fatal && !h.fatal_reports && !h.crash[0] && h.stage>=0 && h.dsp_up &&
            h.charger_pd==pdUp && h.link_generation==link && h.charger_generation==charger &&
            (!gauge || erhai_input::age(t,gauge)<=1000) && bytes<=sizeof packet &&
            trialPermitted(packet,bytes) && idle>0 && erhai_usb_charge_idle()==idle &&
            routeEvents.read()==watch && (clean || readCci) && !responses.failed() &&
#ifdef ERHAI_FIXED_TRIAL
            __atomic_load_n(&responses.epoch,__ATOMIC_ACQUIRE)==epoch &&
            (!action || (events.read()==notices && !responses.front() &&
             limitRequest && erhai_input::age(sm8750_adsp_now_ms(),limitRequest)<50 &&
             sm8750_adsp_now_ms()<expiry)) &&
#elif defined(ERHAI_BUCK_TRIAL)
            __atomic_load_n(&responses.epoch,__ATOMIC_ACQUIRE)==epoch &&
            (!authorizedSameLimit || (events.read()==notices && !responses.front() &&
              limitRequest && erhai_input::age(sm8750_adsp_now_ms(),limitRequest)<50 &&
              sm8750_adsp_now_ms()<expiry)) &&
#endif
            !failed() && online() && send(dest,packet,bytes)==0;
#if defined(ERHAI_FIXED_TRIAL)
        if (ok && action) __atomic_store_n(&publishedStep,action,__ATOMIC_RELEASE);
#elif defined(ERHAI_BUCK_TRIAL)
        if (ok && authorizedSameLimit) __atomic_store_n(&publishedLimit,1u,__ATOMIC_RELEASE);
#elif !defined(ERHAI_PD_EVIDENCE)
        if (ok && erhai_base::isDetection(packet,bytes))
            __atomic_store_n(&publishedAicl,1u,__ATOMIC_RELEASE);
#endif
        set(ok?Empty:Failed);
    }
};
static Dispatch dispatch;
#endif
static uint32_t linkUp, lost;
static bool online() { return __atomic_load_n(&linkUp,__ATOMIC_ACQUIRE)!=0; }
static bool failed() { return __atomic_load_n(&lost,__ATOMIC_ACQUIRE)!=0; }

struct Report {
#if defined(ERHAI_BASE5V_TRIAL)
    erhai_base::Status base;
#if defined(ERHAI_FIXED_TRIAL)
    erhai_fixed::Receipt fixed;
#elif defined(ERHAI_BUCK_TRIAL)
    erhai_buck::Result buck;
#elif defined(ERHAI_PD_EVIDENCE)
    erhai_pd::Result pd;
#endif
#endif
    int stage, pct, mv, ma, temp, usb, charging, full;
    bool chargeOnly;
    unsigned cycles, sent, rx, timeout;
    int error;
    Supply input;
    erhai_input::Assessment observation;
    uint64_t sampleMs, eventMs, eventCode;
    uint32_t losses, recoveries, collapses;
    int fastType, ppsMv, ppsMa;
};
// BootLog and USB readers must never see half of a new sample.
static Report published;
static uint32_t sequence;
#if defined(ERHAI_FIXED_TRIAL)
#define PD_FIELDS(F) F(fixed.phase) F(fixed.acks) F(fixed.measuredLower) F(fixed.measuredDefault) \
    F(fixed.rechecked) F(fixed.measuredRestored) F(fixed.positive) F(fixed.net) F(fixed.run) F(fixed.best)
#elif defined(ERHAI_BUCK_TRIAL)
#define PD_FIELDS(F) F(buck.previouslyMa) F(buck.zeroes) F(buck.proofs) F(buck.history) \
    F(buck.bc) F(buck.postSamples) F(buck.limitOk) F(buck.netPositive) F(buck.run) F(buck.maxRun)
#elif defined(ERHAI_PD_EVIDENCE)
#define PD_FIELDS(F) F(pd.round) F(pd.committed) F(pd.checked) F(pd.connected) F(pd.flags) \
    F(pd.partner) F(pd.origin) F(pd.gen) F(pd.rdo) F(pd.count) F(pd.object) F(pd.proto) \
    F(pd.mv) F(pd.ma) F(pd.maxMa) F(pd.bytes) F(pd.positions) F(pd.padded) F(pd.hole) \
    F(pd.extra) F(pd.checkCount) F(pd.beforeMa) F(pd.beforeMv) F(pd.fcc) F(pd.fccMax) F(pd.ppsMax) \
    F(pd.rawCount) F(pd.seen) F(pd.diff) F(pd.discarded) F(pd.cci0) F(pd.cci1) \
    F(pd.flags0) F(pd.flags1) F(pd.rdo0) F(pd.rdo1) \
    F(pd.list[0]) F(pd.list[1]) F(pd.list[2]) F(pd.list[3]) F(pd.list[4]) F(pd.list[5]) F(pd.list[6])
#else
#define PD_FIELDS(F)
#endif
#if defined(ERHAI_BASE5V_TRIAL)
#define TRIAL_FIELDS(F) F(base.phase) F(base.why) F(base.trips) F(base.seq) F(base.mode) F(base.dir) \
                      F(base.peer) F(base.pd) F(base.ppmError) F(base.query) F(base.requests) \
                      F(base.done) F(base.observed) F(base.result) F(base.stage) F(base.cmd) \
                      F(base.op) F(base.len) F(base.layer) F(base.failedPhase) F(base.queued)
#else
#define TRIAL_FIELDS(F)
#endif
#define BATTERY_FIELDS(F) F(stage) F(pct) F(mv) F(ma) F(temp) F(usb) F(charging) F(full) \
                          F(chargeOnly) F(cycles) F(sent) F(rx) F(timeout) F(error) \
                          F(input.status) F(input.capable) F(input.vbus) F(input.ibus) F(input.mw) \
                          F(input.maximum) F(input.limit) F(input.adapter) F(input.real) F(input.enabled) F(input.health) \
                          F(observation.blocked) F(observation.usbMc) F(observation.batteryMc) F(observation.ageMs) \
                          F(observation.collapsed) F(observation.plug) F(observation.role) F(observation.subtype) \
                          F(observation.gaugeVerified) F(sampleMs) F(eventMs) F(eventCode) F(losses) F(recoveries) \
                          F(collapses) F(fastType) F(ppsMv) F(ppsMa) TRIAL_FIELDS(F) PD_FIELDS(F)
static void record(const Report &r) {
    __atomic_fetch_add(&sequence,1u,__ATOMIC_ACQ_REL);
#define STORE(k) __atomic_store_n(&published.k,r.k,__ATOMIC_RELAXED);
    BATTERY_FIELDS(STORE)
#undef STORE
    __atomic_fetch_add(&sequence,1u,__ATOMIC_RELEASE);
}
static Report readReport() {
    Report r{};
    for (unsigned i=0;i<3;i++) {
        auto seq=__atomic_load_n(&sequence,__ATOMIC_ACQUIRE);
        if (seq&1) continue;
#define LOAD(k) r.k=__atomic_load_n(&published.k,__ATOMIC_RELAXED);
        BATTERY_FIELDS(LOAD)
#undef LOAD
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (seq==__atomic_load_n(&sequence,__ATOMIC_RELAXED)) return r;
    }
    return {};
}
#undef BATTERY_FIELDS
#undef TRIAL_FIELDS
#undef PD_FIELDS
}

class AppleSmartBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(AppleSmartBattery)
    void flag(const char *name, bool value) {
        const OSSymbol *key=OSSymbol::withCString(name);
        if (key) { setPSProperty(key,value?kOSBooleanTrue:kOSBooleanFalse); key->release(); }
    }
    void number(const char *name, int value) {
        const OSSymbol *key=OSSymbol::withCString(name);
        OSNumber *n=OSNumber::withNumber(uint64_t(value),32);
        if (key && n) setPSProperty(key,n);
        OSSafeReleaseNULL(n);
        OSSafeReleaseNULL(key);
    }
public:
    void apply(const erhai_battery::Sample &s) {
        setMaxCapacity(100);
        setCurrentCapacity(unsigned(s.pct));
        setVoltage(unsigned(s.mv));
        setAmperage(s.ma);
        setTimeRemaining(0xffff); // no time estimate available
        setBatteryInstalled(true);
        setExternalConnected(s.usb);
        setExternalChargeCapable(s.input.capable!=0);
        setIsCharging(s.charging);
        setAtWarnLevel(!s.usb && s.pct<=10);
        setAtCriticalLevel(!s.usb && s.pct<=2);
        flag("FullyCharged",s.full);
        flag("AppleRawExternalConnected",s.usb);
        number("InstantAmperage",s.ma);
        number("Temperature",s.temp);
        number("ErhaiInputVoltageMV",s.input.vbus);
        number("ErhaiInputCurrentMA",s.input.ibus);
        number("ErhaiInputPowerMW",s.input.mw);
        number("AppleRawCurrentCapacity",s.rawMah);
        number("AppleRawMaxCapacity",s.fullMah);
        number("NominalChargeCapacity",s.fullMah);
        number("DesignCapacity",s.designMah);
        flag("TelemetryValid",true);
        updateStatus();
    }
    void invalidate() {
        // Retract the source from powerd without substituting 0% on failure.
        setBatteryInstalled(false);
        setIsCharging(false);
        setExternalConnected(false);
        setExternalChargeCapable(false);
        setAtWarnLevel(false);
        setAtCriticalLevel(false);
        flag("AppleRawExternalConnected",false);
        flag("FullyCharged",false);
        number("ErhaiInputVoltageMV",-1);
        number("ErhaiInputCurrentMA",-1);
        number("ErhaiInputPowerMW",-1);
        flag("TelemetryValid",false);
        updateStatus();
    }
};
OSDefineMetaClassAndStructors(AppleSmartBattery,IOPMPowerSource)

namespace erhai_battery {
struct Reader {
    Sm8750AdspChannel *channel;
    AppleSmartBattery *service;
    Report report;
    int32_t values[erhai_input::Fields];
    unsigned cursor, linkGeneration, chargerGeneration, quarantine;
    bool bound, waiting, expired, refresh, flowing, starved;
    uint64_t due, deadline, started, startEvent;
#if defined(ERHAI_BASE5V_TRIAL)
    TrialController base;
    uint8_t outgoing[SM8750_CONTRACT_REQUEST_MAX];
    int idleGeneration;
#if defined(ERHAI_FIXED_TRIAL) || defined(ERHAI_BUCK_TRIAL)
    uint64_t lastLimitRequest;
    uint32_t priorTypeC;
#endif
    erhai_base::Window window(uint64_t now,bool quiet) {
        const int idle=erhai_usb_charge_idle();
        if (base.status.phase==erhai_base::Watch && idleGeneration!=idle) {
            idleGeneration=idle;
#if defined(ERHAI_FIXED_TRIAL) || defined(ERHAI_BUCK_TRIAL)
            base.clearAnchor();
#else
            base.first={};
#endif
        }
        return {now,started,routeEvents.read(),connector("battery-connector"),connector("usb-connector"),
                __atomic_load_n(&sm8750_thermal_state,__ATOMIC_ACQUIRE),idle>0 && idleGeneration==idle,quiet};
    }
    void publishPort() {
        report.base=base.status;
#if defined(ERHAI_FIXED_TRIAL)
        report.fixed=base.fixed;
#elif defined(ERHAI_BUCK_TRIAL)
        report.buck=base.result;
#elif defined(ERHAI_PD_EVIDENCE)
        report.pd=base.result;
#endif
    }
    void cancelBase() {
        dispatch.cancel();
        base.abort(responses);
        publishPort();
    }
    unsigned servicePort(uint64_t now,bool quiet) {
        const auto phase=base.status.phase;
        if (phase==erhai_base::Watch || phase==erhai_base::End || phase==erhai_base::Observe) return 0;
        if (quiet || waiting || cursor) {cancelBase();return 0;}
        unsigned state=dispatch.current();
        if (state==Dispatch::Failed) {base.status.queued=2;cancelBase();return 0;}
        if (state!=Dispatch::Empty) {
            if (now<dispatch.issued || now-dispatch.issued>40) cancelBase();
            return 10;
        }
        base.status.queued=0;
        const auto notices=events.read();
        const auto countOut=base.step(responses,window(now,quiet),outgoing);
        publishPort();
        if (countOut) {
            // Last check on the sending thread. An interrupted write is
            // ambiguous, so no retry is ever issued, even after detach.
            const uint64_t at=sm8750_adsp_now_ms();
            const auto thermal=__atomic_load_n(&sm8750_thermal_state,__ATOMIC_ACQUIRE);
            const bool changed=responses.failed() || responses.front() || events.read()!=notices;
            const bool cciRead=countOut==12 && pbat_le32(outgoing)==SM8750_CONTRACT_OWNER &&
                pbat_le32(outgoing+8)==SM8750_CONTRACT_READ && responses.completionOnly(base.epoch);
            if (!online() || failed() || erhai_usb_charge_idle()!=idleGeneration || at<now || at-now>20 ||
                thermal<0 || thermal>1 || responses.failed() || (changed && !cciRead) ||
                countOut>sizeof dispatch.packet ||
                routeEvents.read()!=base.witness || !trialPermitted(outgoing,countOut)) {
                cancelBase();return 0;
            }
            dispatch.issued=now;dispatch.expiry=base.since+9500;dispatch.epoch=base.epoch;
            dispatch.link=linkGeneration;dispatch.charger=chargerGeneration;
            dispatch.notices=notices;dispatch.watch=base.witness;
            dispatch.gauge=base.status.phase==erhai_base::Ack?base.first.start:0;
#ifdef ERHAI_FIXED_TRIAL
            dispatch.action=erhai_fixed::command(outgoing,countOut);
            dispatch.limitRequest=lastLimitRequest;
            if (dispatch.action) {
                if (!base.authorized(dispatch.action,values,at) || lastLimitRequest<base.first.start ||
                    erhai_input::age(at,lastLimitRequest)>=50) {cancelBase();return 0;}
                if(base.proofExpiry()<dispatch.expiry) dispatch.expiry=base.proofExpiry();
            }
#elif defined(ERHAI_BUCK_TRIAL)
            dispatch.limitRequest=lastLimitRequest;
            dispatch.authorizedSameLimit=base.status.phase==erhai_base::Ack &&
                base.status.requests==1 && base.result.proofs==2 && base.result.zeroes>=4 &&
                values[PbmUsbInputLimit]==int(erhai_buck::kIcl) && !values[PbmUsbCurrent] &&
                lastLimitRequest>=base.first.start && erhai_input::age(at,lastLimitRequest)<50;
            if (dispatch.authorizedSameLimit && base.initial.at+3500<dispatch.expiry)
                dispatch.expiry=base.initial.at+3500;
            if (erhai_buck::sameLimit(outgoing,countOut)!=dispatch.authorizedSameLimit) {
                cancelBase();return 0;
            }
#endif
            dispatch.idle=idleGeneration;dispatch.dest=channel;dispatch.bytes=countOut;
            __builtin_memcpy(dispatch.packet,outgoing,countOut);
            base.status.queued=1;
            dispatch.set(Dispatch::Pending);
            sm8750_adsp_wake();
            return 10;
        }
        if (base.owns()) return 10;
        if (phase!=base.status.phase) due=now;
        return 0;
    }
#endif
    void invalidate(int stage,int err) {
#if defined(ERHAI_BASE5V_TRIAL)
        cancelBase();
#endif
        if (report.stage==3 && service) service->invalidate();
        report.stage=stage;
        report.error=err;
    }
    static erhai_input::Connector connector(const char *name) {
        erhai_input::Connector value{};
        if (sm8750_thermal_connector(name,&value.mc,&value.at)) return {};
        return value;
    }
    void observe(const Sample &s,uint64_t now) {
        // Data-role release, the UCSI contract and shutdown acknowledgement
        // cannot be inferred from the USB online bit. Keep those gates closed.
        erhai_input::Context c{};
        c.now=now; c.started=started; c.changed=startEvent!=events.read();
        c.battery=connector("battery-connector"); c.usb=connector("usb-connector");
        erhaipower::Facts facts{};
        report.observation=erhai_input::evaluate(values,c,facts);
#if defined(ERHAI_BASE5V_TRIAL)
        const auto a=window(now,false);
#if defined(ERHAI_FIXED_TRIAL) || defined(ERHAI_BUCK_TRIAL)
        if (base.status.phase==erhai_base::Watch) {
            const auto countC=uint32_t((events.read()>>32)-(a.events>>32));
            if (priorTypeC!=countC) base.clearAnchor();
            priorTypeC=countC;
        }
#endif
        base.sample(responses,values,a,c.changed);
        publishPort();
#endif
        report.sampleMs=now;
        const auto &p=s.input;
        if (report.observation.collapsed==1) ++report.collapses;
        if (!s.usb || !erhai_input::dedicated(p.adapter) || c.changed ||
            report.observation.ageMs>1000 || p.ibus<0 || p.vbus<4000) {
            flowing=starved=false;
        } else if (p.ibus>0) {
            if (starved) ++report.recoveries;
            flowing=true;starved=false;
        } else if (flowing && !starved) {
            ++report.losses;
            starved=true;
        }
        report.fastType=s.usb?bounded(values[PbmUsbFastType],255):-1;
        const auto raw=uint32_t(values[PbmUsbPpsStatus]);
        const bool pps=s.usb && raw && !(raw>>24) && (raw&65535u)<=1100u && (raw>>16)<=100u;
        report.ppsMv=pps?int(raw&65535u)*20:-1;
        report.ppsMa=pps?int(raw>>16)*50:-1;
    }
    bool publish(uint64_t now) {
        Sample sample{};
        if (!decode(values,sample)) return false;
        const bool first=!service;
        if (first) {
            IOService *owner=IOService::getPlatform();
            if (!owner) return false;
            service=OSTypeAlloc(AppleSmartBattery);
            if (!service || !service->init() || !service->attach(owner)) {
                OSSafeReleaseNULL(service);
                return false;
            }
        }
        service->apply(sample);
        if (first) service->registerService();
        report.pct=sample.pct; report.mv=sample.mv; report.ma=sample.ma;
        report.temp=sample.temp; report.usb=sample.usb;
        report.charging=sample.charging; report.full=sample.full;
        report.input=sample.input;
        observe(sample,now);
        // OPLUS USB_ADAP_TYPE (property 7). A dedicated charging port is
        // external power but never a CDC data peer. REAL_TYPE is a separate
        // namespace (the wall supply reported adapter=2, real=8).
        // A missing optional field must not undo a known DCP classification.
        const int adapter=sample.input.adapter;
        if (!sample.usb) report.chargeOnly=false;
        else if (erhai_input::dedicated(adapter)) report.chargeOnly=true;
        else if (adapter==1 || adapter==3 || adapter==17) report.chargeOnly=false;
        report.cycles++;
        report.stage=3; report.error=0;
        return true;
    }

    void complete(uint64_t now) {
        cursor=0;
        if (!publish(now)) invalidate(2,-22);
        due=now+(report.stage==3 && report.chargeOnly?240:5000);
    }

    // Returns milliseconds until the next service check. A transport fault
    // or a new generation ends the reader for this boot, not the audio path.
    unsigned step(uint64_t now, const Sm8750AdspHealth &h) {
        if (failed() || h.version!=SM8750_ADSP_HEALTH_VERSION || h.fatal ||
            h.fatal_reports || h.crash[0] || h.stage<0) {
            invalidate(-3,-3);
            return 0;
        }
        const bool up=online() && h.dsp_up && h.charger_pd==pdUp;
        if (bound && (!up || linkGeneration!=h.link_generation ||
                      chargerGeneration!=h.charger_generation)) {
            invalidate(-4,-4);
            return 0;
        }
        if (!up) { report.stage=1; return 250; }
        if (!bound) {
            bound=true;
            linkGeneration=h.link_generation;
            chargerGeneration=h.charger_generation;
            report.stage=2;
        }
        const uint64_t notification=events.read();
        if (notification!=report.eventCode) {
            report.eventCode=notification;
            report.eventMs=now;
            refresh=true;
        }
        if (waiting && fields[cursor].optional && now>=deadline) {
            // A missing optional property must not kill the gauge or CDC.
            // No transaction IDs: never ask the same pair again this boot.
            // If the producer claimed it, drain its reply before changing slots.
            auto expected=Mailbox::token(fields[cursor].opcode,fields[cursor].property);
            if (!__atomic_compare_exchange_n(&inbox.state,&expected,Mailbox::Idle,false,
                                             __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
                if (!inbox.ready()) return 20;
                ++report.rx;
                inbox.arm(Mailbox::Idle);
            }
            ++report.timeout;
            quarantine|=1u<<cursor;
            waiting=false;
        }
        if (waiting) {
            if (!expired && now>=deadline) {
                ++report.timeout;
                expired=true;
                invalidate(2,-60);
            }
            // There is no transaction ID. Drain a timed-out reply before
            // beginning another sweep so it cannot be mistaken for a new one.
            if (!inbox.ready()) return expired?1000:20;
            const uint32_t error=inbox.result, value=inbox.value;
            inbox.arm(Mailbox::Idle);
            waiting=false;
            ++report.rx;
            if (error && fields[cursor].optional) {
                values[fields[cursor++].index]=missing;
            } else if (expired || error) {
                if (!expired) invalidate(2,int32_t(error));
                expired=false;
                cursor=0;
                due=now+5000;
            } else {
                values[fields[cursor].index]=int32_t(value);
                ++cursor;
            }
        }
        if (cursor==count)complete(now);
#if defined(ERHAI_BASE5V_TRIAL)
        if (!cursor && !waiting) {
            const auto wait=servicePort(now,h.quiet!=0);
            if (wait) return wait;
        }
#endif
        if (refresh && !cursor && !waiting && report.stage==3 && now>=started+800) due=now;
        if (now<due) return due-now<250?unsigned(due-now):250;
        if (h.quiet) {
            // A charge-domain quiet hold can span a suspend.
            cursor=0;
            invalidate(2,-16);
            return 500;
        }
        if (!cursor) { started=now; startEvent=notification; refresh=false; }
        while (cursor<count && fields[cursor].optional &&
               ((quarantine & (1u<<cursor)) || (fields[cursor].index==PbmChargeEnable && !oplus(values)) ||
                (fields[cursor].charger && (!oplus(values) || !erhai_input::dedicated(values[PbmUsbAdapter]))))) {
            values[fields[cursor++].index]=missing;
        }
        if (cursor==count) {complete(now);return 20;}
        const auto field=fields[cursor];
#if defined(ERHAI_FIXED_TRIAL) || defined(ERHAI_BUCK_TRIAL)
        if (field.index==PbmUsbInputLimit)lastLimitRequest=now;
#endif
        uint8_t request[PBM_REQUEST_BYTES]{};
        pbat_put32(request,PBM_OWNER);
        pbat_put32(request+4,PBM_TYPE_REQUEST);
        pbat_put32(request+8,field.opcode);
        pbat_put32(request+16,field.property);
        inbox.arm(Mailbox::token(field.opcode,field.property));
        int err=sm8750_adsp_send(channel,request,sizeof request);
        if (err) {
            inbox.arm(Mailbox::Idle);
            if (field.optional) {
                values[field.index]=missing;
                ++cursor;
                return 20;
            }
            cursor=0;
            due=now+5000;
            invalidate(2,err);
            return 500;
        }
        ++report.sent;
        deadline=now+1000;
        waiting=true;
        return 20;
    }
};

#ifndef ERHAI_BATTERY_HOST
static bool registerBattery() {
    const OSSymbol *key=OSSymbol::withCString("AppleSmartBattery");
    if (!key) return false;
    const bool collision=OSMetaClass::getMetaClassWithName(key)!=nullptr;
    key->release();
    if (collision) return false;
    void *token=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!token) return false;
    battery_meta_init();
    return OSMetaClass::postModLoad(token)==kOSReturnSuccess &&
           AppleSmartBattery::metaClass->getSuperClass()==IOPMPowerSource::metaClass;
}
static void worker(void *context,wait_result_t) {
    thread_set_thread_name(current_thread(),"erhai-battery");
    Reader reader{};
    reader.channel=static_cast<Sm8750AdspChannel *>(context);
    if (!registerBattery()) {
        reader.invalidate(-2,-2);
        record(reader.report);
        return;
    }
    for (;;) {
        Sm8750AdspHealth h{};
        sm8750_adsp_health(&h);
        const unsigned delay=reader.step(sm8750_adsp_now_ms(),h);
        record(reader.report);
        if (!delay) return;
        IOSleep(delay);
    }
}
#endif
}

#ifndef ERHAI_BATTERY_HOST
extern "C" void erhai_battery_start(Sm8750AdspChannel *channel) {
    static unsigned once;
    if (!channel || __atomic_exchange_n(&once,1u,__ATOMIC_ACQ_REL)) return;
    thread_t th=THREAD_NULL;
    if (kernel_thread_start(erhai_battery::worker,channel,&th)==KERN_SUCCESS) thread_deallocate(th);
    else {
        erhai_battery::Report r{};
        r.stage=r.error=-1;
        erhai_battery::record(r);
    }
}
#endif

#if defined(ERHAI_BASE5V_TRIAL)
extern "C" void erhai_battery_control_pump(int (*send)(Sm8750AdspChannel *,const void *,unsigned)) {
    if (erhai_battery::dispatch.current()==erhai_battery::Dispatch::Pending)
        erhai_battery::dispatch.publish(send);
}
#endif
extern "C" void erhai_battery_link(int up) {
    if (__atomic_exchange_n(&erhai_battery::linkUp,unsigned(up!=0),__ATOMIC_ACQ_REL) && !up)
        erhai_battery_transport_lost();
}
extern "C" void erhai_battery_transport_lost(void) {
    __atomic_store_n(&erhai_battery::lost,1u,__ATOMIC_RELEASE);
}
extern "C" void erhai_battery_receive(const uint8_t *bytes,uint32_t length) {
    if (erhai_battery::online() && !erhai_battery::failed()) {
        const auto kind=erhai_input::event(bytes,length);
        erhai_battery::events.push(kind);
#if defined(ERHAI_BASE5V_TRIAL)
        if (kind!=erhai_input::TypeCNotification) erhai_battery::routeEvents.push(kind);
        erhai_battery::responses.push(bytes,length);
#endif
        erhai_battery::inbox.receive(bytes,length);
    }
}
extern "C" int erhai_charge_snapshot(char *dst,unsigned bytes) {
    if (!dst || !bytes) return 0;
    const auto r=erhai_battery::readReport();
    if (r.stage!=3 || !erhai_battery::online() || erhai_battery::failed()) return 0;
    const auto &a=r.observation;
    int n=snprintf(dst,bytes,
        "[charge] ms=%llu age=%u data_off=%u guard=%x plug=%d role=%d sub=%d droop=%d "
        "fast=%d pps_mv=%d pps_ma=%d gauge=%d usb_mc=%d batt_mc=%d "
        "events=%u kind=%u at=%llu loss=%u back=%u low=%u\n",
        (unsigned long long)r.sampleMs,a.ageMs,unsigned(r.chargeOnly),a.blocked,a.plug,a.role,a.subtype,a.collapsed,
        r.fastType,r.ppsMv,r.ppsMa,a.gaugeVerified,a.usbMc,a.batteryMc,
        unsigned(r.eventCode>>32),unsigned(r.eventCode),(unsigned long long)r.eventMs,r.losses,r.recoveries,r.collapses);
    if (n<=0 || unsigned(n)>=bytes) { dst[0]=0;return 0; }
#if defined(ERHAI_BASE5V_TRIAL)
    auto &p=r.base;
    const int more=snprintf(dst+n,bytes-unsigned(n),
        "[base5v] phase=%u reason=%u start=%u seq=%u mode=%u sink=%u peer=%u pd=%u err=%u "
        "ucsi=%u attempt=%u aicl=%u ack=%u result=%d positive=%u "
        "stage=%u cmd=%u op=%u len=%u layer=%u stopped_at=%u queued=%u\n",
        p.phase,p.why,p.trips,p.seq,p.mode,p.dir,p.peer,p.pd,p.ppmError,p.query,
        p.requests,__atomic_load_n(&erhai_battery::dispatch.publishedAicl,__ATOMIC_ACQUIRE),
        p.done,p.result,p.observed,p.stage,p.cmd,p.op,p.len,p.layer,p.failedPhase,p.queued);
    if (more<=0 || unsigned(more)>=bytes-unsigned(n)) {dst[0]=0;return 0;}
    n+=more;
#if defined(ERHAI_FIXED_TRIAL)
    const auto &d=r.fixed;
    const int extra=snprintf(dst+n,bytes-unsigned(n),
        "[fixed] step=%u issued=%u acks=%u lower=%u default=%u proofs=%u restored=%u "
        "input=%u net=%u run=%u best=%u\n",
        d.phase,__atomic_load_n(&erhai_battery::dispatch.publishedStep,__ATOMIC_ACQUIRE),
        d.acks,d.measuredLower,d.measuredDefault,d.rechecked,d.measuredRestored,d.positive,d.net,d.run,d.best);
    if (extra<=0 || unsigned(extra)>=bytes-unsigned(n)) {dst[0]=0;return 0;}
    n+=extra;
#elif defined(ERHAI_BUCK_TRIAL)
    const auto &d=r.buck;
    const int extra=snprintf(dst+n,bytes-unsigned(n),
        "[buck5] prior=%u zeroes=%u proofs=%u residual=%u bc=%u sent=%u "
        "samples=%u limit_ok=%u net_positive=%u run=%u best=%u\n",
        d.previouslyMa,d.zeroes,d.proofs,d.history,d.bc,
        __atomic_load_n(&erhai_battery::dispatch.publishedLimit,__ATOMIC_ACQUIRE),
        d.postSamples,d.limitOk,d.netPositive,d.run,d.maxRun);
    if (extra<=0 || unsigned(extra)>=bytes-unsigned(n)) {dst[0]=0;return 0;}
    n+=extra;
#elif defined(ERHAI_PD_EVIDENCE)
    const auto &d=r.pd;
    const int extra=snprintf(dst+n,bytes-unsigned(n),
        "[pd-check] round=%u commit=%u checked=%u conn=%u flags=%u partner=%u src=%u gen=%u "
        "request=%08x count=%u obj=%u proto=%u mv=%u ma=%u max=%u bytes=%u pos=%u "
        "pad=%u hole=%u tail=%u verify=%u before_ma=%d before_mv=%d fcc=%d fccmax=%d ppsmax=%d "
        "raw=%u seen=%u diff=%u discard=%u c0=%08x c1=%08x f0=%08x f1=%08x r0=%08x r1=%08x "
        "pdo=%08x/%08x/%08x/%08x/%08x/%08x/%08x\n",
        d.round,d.committed,d.checked,d.connected,d.flags,d.partner,d.origin,d.gen,
        d.rdo,d.count,d.object,d.proto,d.mv,d.ma,d.maxMa,d.bytes,d.positions,d.padded,d.hole,
        d.extra,d.checkCount,d.beforeMa,d.beforeMv,d.fcc,d.fccMax,d.ppsMax,
        d.rawCount,d.seen,d.diff,d.discarded,d.cci0,d.cci1,d.flags0,d.flags1,d.rdo0,d.rdo1,
        d.list[0],d.list[1],d.list[2],d.list[3],d.list[4],d.list[5],d.list[6]);
    if (extra<=0 || unsigned(extra)>=bytes-unsigned(n)) {dst[0]=0;return 0;}
    n+=extra;
#endif
#endif
    return n;
}
extern "C" int erhai_battery_external(void) {
    const auto r=erhai_battery::readReport();
    if (r.stage!=3 || !erhai_battery::online() || erhai_battery::failed()) return -1;
    return r.usb;
}
extern "C" int erhai_battery_data_allowed(void) {
    const auto r=erhai_battery::readReport();
    return r.stage==3 && erhai_battery::online() && !erhai_battery::failed() &&
           r.usb && !r.chargeOnly;
}
extern "C" int erhai_battery_snapshot(char *dst,unsigned bytes) {
    if (!dst || !bytes) return 0;
    const auto r=erhai_battery::readReport();
    const bool ready=r.stage==3 && erhai_battery::online() && !erhai_battery::failed();
    const auto &p=r.input;
    const int n=snprintf(dst,bytes,
        "[battery] stage=%d ready=%u pct=%d mv=%d ma=%d temp=%d usb=%d charging=%d full=%d "
        "cycles=%u sent=%u rx=%u timeout=%u err=%d status=%d capable=%d vbus_mv=%d ibus_ma=%d "
        "in_mw=%d max_ma=%d icl_ma=%d adapter=%d real=%d enabled=%d health=%d\n",
        r.stage,unsigned(ready),ready?r.pct:-1,ready?r.mv:-1,ready?r.ma:-1,ready?r.temp:-1,
        ready?r.usb:-1,ready?r.charging:-1,ready?r.full:-1,r.cycles,r.sent,r.rx,r.timeout,r.error,
        ready?p.status:-1,ready?p.capable:-1,ready?p.vbus:-1,ready?p.ibus:-1,ready?p.mw:-1,
        ready?p.maximum:-1,ready?p.limit:-1,ready?p.adapter:-1,ready?p.real:-1,
        ready?p.enabled:-1,ready?p.health:-1);
    if (n<=0 || unsigned(n)>=bytes) { dst[0]=0; return 0; }
    return n;
}
#endif
