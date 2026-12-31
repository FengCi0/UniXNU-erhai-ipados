// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: lenzhang/UniXNU-xiaomipad8pro@2438556c77c90c22c7b76e57eb8b40c44b35f1af
// GPU ceiling ABI and SCMI/TSENS transport follow Sm8750Thermal, copyright 2026 Leo Zhang.
// Hardware reference: linux-sm8750 91cf63eb6f80c6dec942f7bdc95cb6b031677387 (erhai-v0.12.2),
// drivers/cpufreq/scmi-cpufreq.c, drivers/firmware/arm_scmi/{driver.c,perf.c,quirks.c},
// kernel/sched/cpufreq_schedutil.c, drivers/thermal/qcom/tsens-v2.c and arch/arm64/boot/dts/qcom/sm8750-erhai.dts.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <sys/reboot.h>
#include <sys/sysctl.h>
#include <machine/machine_routines.h>
#include "Scmi.h"
#include "PmicAdc.h"
#include "ErhaiThermalConnectors.h"   // generated from boards/erhai/board.toml [thermal] (board-header.py)
#include "Governor.h"
#include "ThermalEnvelope.h"
using namespace sm8750thermal;

extern "C" {
void adreno830_dcvs_park(void);
#ifdef ERHAI_IPADOS27
void adreno830_dcvs_set_ceiling(uint32_t khz);
#endif
void adreno830_dcvs_park_if_above(uint32_t requiredKhz);
// The fused bin's GPU levels in kHz, lowest first, up to the effective top; returns how many.
uint32_t erhai_gpu_levels_khz(uint32_t *khz, uint32_t capacity);
// The reported thermal state (envelope::Stage), -1 while unknown: before the first poll and after stop.
volatile int32_t sm8750_thermal_state = -1;
int reboot_kernel(int howto, char *message);
}

namespace {
// Mode 2 switches on scheduler events (Governor.h); the poll reads TSENS, applies the cooling states and publishes.
constexpr unsigned kThermalPeriodMs = 100;
// The XO and connector thermistors are read every second: the XO zone's trip-crossing latency.
constexpr uint64_t kXoPollTicks = 1000 / kThermalPeriodMs;
#ifdef ERHAI_IPADOS27
constexpr uint64_t kLogPollTicks = 10000 / kThermalPeriodMs;
#else
constexpr uint64_t kLogPollTicks = 60000 / kThermalPeriodMs;
#endif
constexpr bool shouldPollXo(uint64_t tickNum) { return (tickNum % kXoPollTicks) == 0; }
constexpr bool shouldLog(uint64_t tickNum) { return (tickNum % kLogPollTicks) == 0; }
static_assert(shouldPollXo(0) && shouldLog(0) && shouldPollXo(kLogPollTicks) && shouldLog(kLogPollTicks),
              "periodic log ticks must coincide with XO ADC poll ticks");
int cpuMode = 2, fixed0 = 0, fixed1 = 0, cap0 = 0, cap1 = 0, allClusters = 0;
bool lowPower = false;   // macOS Low Power Mode, from Sm8750Policy's "sm8750-thermal-profile"
int config SYSCTL_HANDLER_ARGS;
SYSCTL_NODE_MANUAL(_kern, OID_AUTO, erhai_cpu, CTLFLAG_RW, 0, "CPU frequency policy");
#define CPU_CTL(name, ptr, description) \
    SYSCTL_OID_MANUAL(_kern_erhai_cpu, OID_AUTO, name, CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED, ptr, 0, config, "I", description)
CPU_CTL(mode, &cpuMode, "0 boot, 1 fixed, 2 schedutil governor");
CPU_CTL(all_clusters, &allClusters, "Allow utility/background thread groups on all CPU clusters");
CPU_CTL(fixed0_khz, &fixed0, "Domain 0 fixed kHz; 0 firmware maximum");
CPU_CTL(fixed1_khz, &fixed1, "Domain 1 fixed kHz; 0 firmware maximum");
CPU_CTL(cap0_khz, &cap0, "Domain 0 ceiling; 0 firmware maximum");
CPU_CTL(cap1_khz, &cap1, "Domain 1 ceiling; 0 firmware maximum");
struct sysctl_oid *controls[] = {&sysctl__kern_erhai_cpu, &sysctl__kern_erhai_cpu_mode,
    &sysctl__kern_erhai_cpu_fixed0_khz, &sysctl__kern_erhai_cpu_fixed1_khz,
    &sysctl__kern_erhai_cpu_cap0_khz, &sysctl__kern_erhai_cpu_cap1_khz,
    &sysctl__kern_erhai_cpu_all_clusters};
uint64_t nowUs(void *) {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}
void delayUs(void *, uint32_t us) {
    if (us >= 1000) IOSleep((us + 999) / 1000);
    else IODelay(us);
}
struct Region {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *base = nullptr;
    bool open(uint64_t pa, uint32_t bytes) {
        auto *mem = IODeviceMemory::withRange(pa, bytes);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (map) base = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        return map;
    }
    uint32_t read(unsigned offset) const { return base[offset / 4]; }
    void write(unsigned offset, uint32_t value) {
        base[offset / 4] = value;
        __builtin_arm_dsb(0xf);
    }
    void close() { OSSafeReleaseNULL(map); base = nullptr; }
};
struct MmioMap {
    IOMemoryMap *map = nullptr;
    volatile void *addr = nullptr;
    bool open(uint64_t pa, uint32_t bytes) {
        if (!pa || !bytes) return false;
        const uint64_t page = pa & ~0xfffULL;
        const uint64_t offset = pa & 0xfffULL;
        const uint64_t span = (offset + bytes + 0xfffULL) & ~0xfffULL;
        auto *mem = IODeviceMemory::withRange(page, span);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (!map) return false;
        addr = reinterpret_cast<volatile void *>(map->getVirtualAddress() + offset);
        return true;
    }
    void close() { OSSafeReleaseNULL(map); addr = nullptr; }
};
// The connector thermistors' last good readings, for the charge pump driver (sm8750_thermal_connector). The lock lives
// as long as the kernel: a reader may come at any time.
struct ConnectorReading { int32_t milliC; uint64_t atMs; bool valid; };
constexpr unsigned kConnectors = sizeof(adc::connectors) / sizeof(adc::connectors[0]);
IOSimpleLock *connectorLock;
ConnectorReading connectorReadings[kConnectors];
void storeConnector(unsigned i, const ConnectorReading &r) {
    IOSimpleLock *lock = __atomic_load_n(&connectorLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOSimpleLockLock(lock);
    connectorReadings[i] = r;
    IOSimpleLockUnlock(lock);
}
void halt(thread_call_param_t, thread_call_param_t) {
    static char reason[] = "Critical TSENS temperature";
    reboot_kernel(RB_HALT, reason);
}
#include "SchedulerCallbacks.inc"
int config SYSCTL_HANDLER_ARGS {
    int value = __atomic_load_n(static_cast<int *>(arg1), __ATOMIC_RELAXED);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value < 0 || (arg1 == &cpuMode && value > 2) || (arg1 == &allClusters && value > 1)) return EINVAL;
    if (arg1 == &cpuMode && value == 2 && !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE))
        return EOPNOTSUPP;
    __atomic_store_n(static_cast<int *>(arg1), value, __ATOMIC_RELAXED);
    return 0;
}
void setArray(IOService *service, const char *name, const uint64_t *values, unsigned count) {
    auto *array = OSArray::withCapacity(count);
    for (unsigned i = 0; array && i < count; ++i) {
        auto *number = OSNumber::withNumber(values[i], 64);
        if (number) array->setObject(number);
        OSSafeReleaseNULL(number);
    }
    if (array) service->setProperty(name, array);
    OSSafeReleaseNULL(array);
}
#ifdef ERHAI_IPADOS27
// The static iPadOS kernel contains the A830 governor directly. Do not
// require a macOS Sm8750Gpu service or publish a vote to an unrelated driver.
uint32_t measuredKhz[2], peakKhz[2], cpuStatus[2];
// Time and GET value published together. No SCMI query on the stall path.
uint64_t lastPrimeSample;
bool gpuCeiling(unsigned khz) {
    adreno830_dcvs_set_ceiling(khz);
    return true;
}
#else
bool gpuCeiling(unsigned khz) {
    auto *matching = IOService::serviceMatching("Sm8750Gpu");
    auto *service = matching ? IOService::copyMatchingService(matching) : nullptr;
    OSSafeReleaseNULL(matching);
    if (!service) return false;
    auto ret = service->callPlatformFunction("sm8750-gpu-ceiling", false,
                           reinterpret_cast<void *>(uintptr_t(khz)), nullptr, nullptr, nullptr);
    service->release();
    return ret == kIOReturnSuccess;
}
#endif
}
// The last good reading of the connector thermistor `name` (board.toml [thermal]) and its uptime in ms: 0, or -61 for
// a channel without one (not read yet, or failed for the boot), -2 for a name that is not a connector.
extern "C" int sm8750_thermal_connector(const char *name, int32_t *milliC, uint64_t *atMs) {
    IOSimpleLock *lock = __atomic_load_n(&connectorLock, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; name && i < kConnectors; ++i) {
        if (strcmp(adc::connectors[i].name, name)) continue;
        if (!lock) return -61;
        IOSimpleLockLock(lock);
        const ConnectorReading r = connectorReadings[i];
        IOSimpleLockUnlock(lock);
        if (!r.valid) return -61;
        *milliC = r.milliC;
        *atMs = r.atMs;
        return 0;
    }
    return -2;
}
extern "C" void sm8750_cpu_input_boost(void) { boostInputNow(); }

class Sm8750Thermal : public IOService {
    OSDeclareDefaultStructors(Sm8750Thermal)
    Region tm[4], shm, mbox, spmi[4];
    MmioMap fcSetChanMap[2], fcSetDbMap[2], fcGetMap[2];
    adc::Adc adc;
    bool adcReady = false;
    scmi::Channel channel;
    scmi::Domain domains[2]{};
    scmi::FastChannel fcGet[2]{};
    int saved[2] = {-1, -1}, applied[2] = {-1, -1};
    uint64_t boostSamples[2]{};
    uint64_t residency[2][scmi::kMaxLevels]{}, residencyStamp[2]{};
    int residencyLevel[2] = {-1, -1};
    bool taskDemand = false, fastSwitchReady = false;
    char fastSwitchReason[128]{};
    int appliedClassPolicy = -1;
    void applyClassPolicy();
    envelope::Zones zones{};
    int hottestDeciC[3] = {-2049, -2049, -2049};   // the passive zones of CPU cluster 0, CPU cluster 1 and the GPU
    envelope::GpuVote gpuVote{};
    int publishedThermalState = -1;
    uint32_t publishedWarningLevel = UINT32_MAX;
    uint32_t publishedSpeedLimitPct = 0;
    unsigned onlineCpuCount = 8;
    const OSSymbol *symThermalWarning = nullptr;
    const OSSymbol *symCpuPowerLimits = nullptr;
    adc::Err connectorErr[sizeof(adc::connectors) / sizeof(adc::connectors[0])]{};
    bool halting = false, attached = false;
    uint64_t polls = 0;
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *timer = nullptr;
    thread_call_t shutdownCall = nullptr;
    bool prepareHardware();
    void startPolling();
    void initScmi();
    void initAdc();
    void readConnectors();
    void readBoard(uint64_t nowMs, bool doLog);
    void publishThermalPressure(envelope::Stage stage, uint32_t speedLimitPct, int peakCpuDeciC);
    void scaleCpu(unsigned domain, unsigned thermalCeilingLevel, unsigned coolingState, uint64_t now, bool critical);
    void poll();
    void cleanup();
    static void tick(OSObject *owner, IOTimerEventSource *) { static_cast<Sm8750Thermal *>(owner)->poll(); }
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                  void *param3, void *param4) override;
};
OSDefineMetaClassAndStructors(Sm8750Thermal, IOService)

void Sm8750Thermal::initScmi() {
    fastSwitchReady = false;
    fastSwitchReason[0] = 0;
    for (auto &lock : schedState.fcLock)
        if (!lock) lock = IOSimpleLockAlloc();
    if (!schedState.fcLock[0] || !schedState.fcLock[1] || !shm.open(scmi::kShmemTx, 4096) || !mbox.open(scmi::kMboxTx, 4096)) {
        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "scmi transport setup failed");
        __atomic_store_n(&cpuMode, 0, __ATOMIC_RELEASE);
        setProperty("cpu-fast-switch", false);
        setProperty("cpu-mode2-disabled-reason", fastSwitchReason);
        return;
    }
    channel.io = {this,
        [](void *p, uint32_t o) { return static_cast<Sm8750Thermal *>(p)->shm.read(o); },
        [](void *p, uint32_t o, uint32_t v) { static_cast<Sm8750Thermal *>(p)->shm.write(o, v); },
        [](void *p) { static_cast<Sm8750Thermal *>(p)->mbox.write(scmi::kDoorbell, 1); }, nowUs, delayUs};
    scmi::Protocol protocol{};
    int r = scmi::queryProtocol(channel, protocol);
    if (r) {
        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "scmi protocol unavailable (%d)", r);
        __atomic_store_n(&cpuMode, 0, __ATOMIC_RELEASE);
        setProperty("cpu-fast-switch", false);
        setProperty("cpu-mode2-disabled-reason", fastSwitchReason);
        IOLog("Sm8750Thermal: SCMI protocol unavailable (%d)\n", r);
        return;
    }
    int32_t fcSetStatus[2] = {-1, -1};
    bool anyDomain = false, allFast = true;
    for (unsigned d = 0; d < 2 && d < protocol.domains; ++d) {
        r = scmi::describeDomain(channel, protocol.version, d, domains[d]);
        if (r) domains[d].count = 0;
        if (domains[d].count) {
            anyDomain = true;
            scmi::DomainFastChannels fcDesc{};
            scmi::describeDomainFastChannels(channel, domains[d], d, fcDesc);
            fcSetStatus[d] = fcDesc.setStatus;
            if (fcDesc.get.valid && fcGetMap[d].open(fcDesc.get.chanAddr, fcDesc.get.chanSize)) {
                fcGet[d].chan = reinterpret_cast<volatile uint32_t *>(fcGetMap[d].addr);
                fcGet[d].rateLimitUs = fcDesc.get.rateLimitUs;
            }
            if (fcDesc.set.valid && fcSetChanMap[d].open(fcDesc.set.chanAddr, fcDesc.set.chanSize)) {
                if (!fcDesc.set.hasDoorbell || fcSetDbMap[d].open(fcDesc.set.dbAddr, fcDesc.set.dbWidth)) {
                    schedState.fcSet[d].chan = reinterpret_cast<volatile uint32_t *>(fcSetChanMap[d].addr);
                    schedState.fcSet[d].db = fcSetDbMap[d].addr;
                    schedState.fcSet[d].dbWidth = fcDesc.set.dbWidth;
                    schedState.fcSet[d].dbSet = fcDesc.set.dbSet;
                    schedState.fcSet[d].dbPreserve = fcDesc.set.dbPreserve;
                    schedState.fcSet[d].rateLimitUs = fcDesc.set.rateLimitUs;
                } else {
                    fcSetChanMap[d].close();
                }
            }
            if (!domains[d].canSet || !schedState.fcSet[d].ready()) {
                allFast = false;
                if (!fastSwitchReason[0]) {
                    if (!domains[d].canSet)
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "domain %u cannot set level", d);
                    else if (!(domains[d].attributes & scmi::kDomFastChannel))
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "domain %u has no fastchannel attribute", d);
                    else if (fcSetStatus[d])
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason),
                                 "domain %u LEVEL_SET fastchannel status %d (%s)",
                                 d, fcSetStatus[d], scmi::statusName(fcSetStatus[d]));
                    else
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason),
                                 "domain %u LEVEL_SET fastchannel map failed", d);
                }
            }
            if (!fcGet[d].ready() || !scmi::fastLevelGet(fcGet[d], domains[d], saved[d]))
                scmi::levelGet(channel, domains[d], d, saved[d]);
            applied[d] = saved[d];
            char name[48];
            snprintf(name, sizeof(name), "cpu%u-boot-khz", d);
            if (saved[d] >= 0) setProperty(name, domains[d].levels[saved[d]].khz, 32);
            snprintf(name, sizeof(name), "cpu%u-levels-khz", d);
            uint32_t levels[scmi::kMaxLevels];
            for (unsigned i = 0; i < domains[d].count; ++i) levels[i] = domains[d].levels[i].khz;
            setProperty(name, levels, domains[d].count * sizeof(uint32_t));
            snprintf(name, sizeof(name), "cpu%u-max-khz", d);
            setProperty(name, domains[d].levels[domains[d].count - 1].khz, 32);
            snprintf(name, sizeof(name), "cpu%u-can-set", d);
            setProperty(name, domains[d].canSet);
            snprintf(name, sizeof(name), "cpu%u-fc-set", d);
            setProperty(name, schedState.fcSet[d].ready());
            snprintf(name, sizeof(name), "cpu%u-fc-get", d);
            setProperty(name, fcGet[d].ready());
        }
        IOLog("Sm8750Thermal: SCMI domain %u levels %u status %d fcSet %d(%s) fcGet %d(%s)\n",
              d, domains[d].count, r,
              schedState.fcSet[d].ready() ? 1 : 0, scmi::statusName(fcSetStatus[d]),
              fcGet[d].ready() ? 1 : 0, fcGet[d].ready() ? "ready" : "msg");
    }
#ifdef ERHAI_IPADOS27
    // This board has two perf domains. Never start the callbacks with
    // an incomplete table, a failed boot-level read or missing CPU sensors.
    for (unsigned d = 0; d < 2; ++d) {
        if (!domains[d].count || saved[d] < 0 || !tm[d].base) {
            allFast = false;
            snprintf(fastSwitchReason, sizeof(fastSwitchReason), "incomplete domain %u", d);
        }
    }
#endif
    fastSwitchReady = anyDomain && allFast;
    if (fastSwitchReady) {
        __atomic_store_n(&schedState.fastSwitchReady, 1u, __ATOMIC_RELEASE);
        setProperty("cpu-fast-switch", true);
    } else {
        if (!fastSwitchReason[0]) snprintf(fastSwitchReason, sizeof(fastSwitchReason), "no perf domains");
        __atomic_store_n(&cpuMode, 0, __ATOMIC_RELEASE);
        setProperty("cpu-fast-switch", false);
        setProperty("cpu-mode2-disabled-reason", fastSwitchReason);
        IOLog("Sm8750Thermal: mode 2 unavailable (%s); running in mode 0\n", fastSwitchReason);
    }
}

void Sm8750Thermal::initAdc() {
    using namespace adc;
    if (!spmi[0].open(kSpmiCore, kCoreBytes) || !spmi[1].open(kSpmiCnfg, kCnfgBytes) ||
        !spmi[2].open(kSpmiObsv, kObsvBytes)) return;
    Io io = {spmi, [](void *p, Win w, uint32_t o) { return static_cast<Region *>(p)[unsigned(w)].read(o); },
          [](void *p, Win w, uint32_t o, uint32_t v) { static_cast<Region *>(p)[unsigned(w)].write(o, v); }, delayUs, nowUs};
    if (adc.find(io) != Err::none ||
        !spmi[3].open(kSpmiChnls + uint64_t(kChnlStride) * adc.where.apid, kChnlBytes)) return;
    Survey survey;
    if (adc.survey(survey) != Err::none) return;
    adc.enableWrites();
    adcReady = true;
}

// The connector thermistors (board.toml [thermal]), published for the charge pump's guard. A channel that fails stays
// off for the boot with its reason published, as the ADC driver's per-channel errors mean.
void Sm8750Thermal::readConnectors() {
    for (unsigned i = 0; i < sizeof(adc::connectors) / sizeof(adc::connectors[0]) && adcReady; ++i) {
        const auto &c = adc::connectors[i];
        if (connectorErr[i] != adc::Err::none) continue;
        adc::Reading reading;
        connectorErr[i] = adc.convert(c, reading);
        char key[48];
        snprintf(key, sizeof(key), "%s-code", c.name);
        setProperty(key, reading.code, 32);
        snprintf(key, sizeof(key), "%s-status", c.name);
        setProperty(key, adc::errName(connectorErr[i]));
        snprintf(key, sizeof(key), "%s-mC", c.name);
        storeConnector(i, {reading.milliC, nowUs(nullptr) / 1000, connectorErr[i] == adc::Err::none});
        if (connectorErr[i] == adc::Err::none) setProperty(key, uint64_t(uint32_t(reading.milliC)), 32);
        else {
            removeProperty(key);
            IOLog("Sm8750Thermal: %s unavailable (%s)\n", c.name, adc::errName(connectorErr[i]));
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
    }
}

void Sm8750Thermal::applyClassPolicy() {
    const int value = __atomic_load_n(&allClusters, __ATOMIC_RELAXED);
    if (value == appliedClassPolicy) return;
    // AMP's default, kept as on a Mac: utility and background work stays on the six-core cluster. A unit of work costs
    // 25-70 % more on the two Prime cores (the firmware's energy model), and eight background threads allowed onto them
    // ran at 86-95 C, 104 C peaks, against 64 C confined, for 25 % less throughput nobody waits for.
    sched_perfcontrol_inherit_recommendation_from_tg(PERFCONTROL_CLASS_UTILITY, value != 0);
    sched_perfcontrol_inherit_recommendation_from_tg(PERFCONTROL_CLASS_BACKGROUND, value != 0);
    appliedClassPolicy = value;
    setProperty("all-clusters", value != 0);
}

void Sm8750Thermal::publishThermalPressure(envelope::Stage stage, uint32_t speedLimitPct, int peakCpuDeciC) {
    const int32_t stateVal = static_cast<int32_t>(stage);
    const uint32_t warnLevel = envelope::iopmThermalWarningLevel(stage);
    __atomic_store_n(&sm8750_thermal_state, stateVal, __ATOMIC_RELEASE);
    setProperty("thermal-state", uint64_t(uint32_t(stateVal)), 32);
    setProperty("thermal-warning-level", warnLevel, 32);
    setProperty("cpu-speed-limit", speedLimitPct, 32);
    if (peakCpuDeciC > -2049)
        setProperty("hottest-cpu-deci-c", uint64_t(uint32_t(peakCpuDeciC)), 32);

    IOPMrootDomain *root = getPMRootDomain();
    if (root && symThermalWarning && warnLevel != publishedWarningLevel) {
        if (root->systemPowerEventOccurred(symThermalWarning, warnLevel) == kIOReturnSuccess)
            publishedWarningLevel = warnLevel;
    }
    if (root && symCpuPowerLimits && (speedLimitPct != publishedSpeedLimitPct || stateVal != publishedThermalState)) {
        OSDictionary *limits = OSDictionary::withCapacity(3);
        OSNumber *speedNum = OSNumber::withNumber(speedLimitPct, 32);
        OSNumber *cpusNum = OSNumber::withNumber(onlineCpuCount, 32);
        OSNumber *schedNum = OSNumber::withNumber(100ULL, 32);
        if (limits && speedNum && cpusNum && schedNum) {
            limits->setObject(kIOPMCPUPowerLimitProcessorSpeedKey, speedNum);
            limits->setObject(kIOPMCPUPowerLimitProcessorCountKey, cpusNum);
            limits->setObject(kIOPMCPUPowerLimitSchedulerTimeKey, schedNum);
            if (root->systemPowerEventOccurred(symCpuPowerLimits, limits) == kIOReturnSuccess)
                publishedSpeedLimitPct = speedLimitPct;
        }
        OSSafeReleaseNULL(schedNum);
        OSSafeReleaseNULL(cpusNum);
        OSSafeReleaseNULL(speedNum);
        OSSafeReleaseNULL(limits);
    }
    if (stateVal != publishedThermalState) {
        IOLog("Sm8750Thermal: thermal state %d -> %d (IOPM warning %u, CPU speed limit %u%%, peak CPU %d deci-C)\n",
              publishedThermalState, stateVal, warnLevel, speedLimitPct, peakCpuDeciC);
        publishedThermalState = stateVal;
        messageClients(kIOMessageServicePropertyChange, const_cast<char *>("thermal-state"));
    }
}

void Sm8750Thermal::scaleCpu(unsigned d, unsigned thermalCeilingLevel, unsigned coolingState, uint64_t now, bool critical) {
    auto &dom = domains[d];
    if (!dom.count) return;
#ifdef ERHAI_IPADOS27
    // A failed GET is not permission to set a cluster to the top OPP.
    // With no boot reference, only an emergency clamp is allowed.
    if (saved[d] < 0 && !critical) {
        __atomic_store_n(&cpuStatus[d], uint32_t(-1), __ATOMIC_RELAXED);
        return;
    }
#endif
    const int rawMode = __atomic_load_n(&cpuMode, __ATOMIC_RELAXED);
    const int effectiveMode = (rawMode == 2 && !fastSwitchReady) ? 0 : rawMode;
    const unsigned cap = governor::effectiveCapKhz(__atomic_load_n(d ? &cap1 : &cap0, __ATOMIC_RELAXED),
                                                   __atomic_load_n(&lowPower, __ATOMIC_RELAXED));
    const unsigned fixed = __atomic_load_n(d ? &fixed1 : &fixed0, __ATOMIC_RELAXED);

    unsigned ceiling = dom.count - 1;
    if (critical) {
        ceiling = 0;
    } else {
        if (effectiveMode == 0 && saved[d] >= 0) ceiling = unsigned(saved[d]);
        else if (effectiveMode == 1 && fixed) ceiling = scmi::fastestAtMost(dom, fixed);
        if (cap) {
            const unsigned capLevel = scmi::fastestAtMost(dom, cap);
            if (ceiling > capLevel) ceiling = capLevel;
        }
        if (ceiling > thermalCeilingLevel) ceiling = thermalCeilingLevel;
    }

    auto &ds = schedState.sched[d];
    const uint32_t curKhz = __atomic_load_n(&schedState.curKhz[d], __ATOMIC_RELAXED);
    const uint32_t thermalCapKhz = dom.levels[ceiling].khz;
    const uint32_t reqKhz = (taskDemand && !critical)
        ? tracker.domainDemandKhz(schedState.domainMask[d], now, curKhz, schedState.maxKhz[d], thermalCapKhz, d)
        : 0;

    int status = 0;
    if (schedState.fcSet[d].ready()) {
        FcGuard guard(schedState.fcLock[d]);
        __atomic_store_n(&ds.maxLevel, ceiling, __ATOMIC_RELEASE);
        if (dom.canSet) {
            const unsigned current = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
            const unsigned desired = (critical || effectiveMode != 2 || current > ceiling) ? ceiling
                : scmi::slowestAtLeast(dom, reqKhz);
            auto request = governor::FastRequest::Demand;
            if (critical || (current > ceiling && (current > thermalCeilingLevel ||
                                                   (cap && dom.levels[current].khz > cap)))) {
                request = governor::FastRequest::Clamp;
            } else if (effectiveMode != 2 && applied[d] < 0) {
                request = governor::FastRequest::SetUnknown;
            }
            const int committed = ds.commitFast(schedState.fcSet[d], dom, desired, mach_absolute_time, request);
            if (committed >= 0) {
                __atomic_store_n(&schedState.curKhz[d], dom.levels[committed].khz, __ATOMIC_RELEASE);
                if (!critical || applied[d] != committed)
                    __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
                applied[d] = committed;
            } else if (effectiveMode == 2) {
                applied[d] = int(current);
            }
        }
    } else {
        __atomic_store_n(&ds.maxLevel, ceiling, __ATOMIC_RELEASE);
        if (dom.canSet && (critical || applied[d] < 0 || int(ceiling) != applied[d])) {
            status = scmi::levelSet(channel, dom, d, ceiling);
            if (!status) {
                applied[d] = int(ceiling);
                __atomic_store_n(&ds.nextLevel, ceiling, __ATOMIC_RELEASE);
                __atomic_store_n(&schedState.curKhz[d], dom.levels[ceiling].khz, __ATOMIC_RELEASE);
                __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
            }
        }
    }

    if (critical) return;

    // Time at each level: the level read at the previous poll held until this one.
    if (residencyLevel[d] >= 0 && now > residencyStamp[d]) residency[d][residencyLevel[d]] += now - residencyStamp[d];
    residencyStamp[d] = now;

    int current = -1;
    int readStatus = 0;
    if (fcGet[d].ready()) {
        if (!scmi::fastLevelGet(fcGet[d], dom, current)) readStatus = -2;
    } else {
        readStatus = scmi::levelGet(channel, dom, d, current);
        if (!readStatus && current < 0) readStatus = -2;
    }
    if (!status) status = readStatus;
    residencyLevel[d] = (!status && current >= 0) ? current : -1;
#ifdef ERHAI_IPADOS27
    // Sample the firmware GET channel, not just the governor's request.
    const uint32_t khz = residencyLevel[d] < 0 ? 0 : dom.levels[current].khz;
    if (d == 1)
        __atomic_store_n(&lastPrimeSample, (nowUs(nullptr) << 16) | (khz / 1000), __ATOMIC_RELEASE);
    __atomic_store_n(&measuredKhz[d], khz, __ATOMIC_RELAXED);
    __atomic_store_n(&cpuStatus[d], uint32_t(status), __ATOMIC_RELAXED);
    if (khz > __atomic_load_n(&peakKhz[d], __ATOMIC_RELAXED))
        __atomic_store_n(&peakKhz[d], khz, __ATOMIC_RELAXED);
#endif

    const unsigned publishedTarget = (schedState.fcSet[d].ready() && dom.canSet)
        ? __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED)
        : ceiling;
    if (!status && current == int(dom.count - 1) && publishedTarget == dom.count - 1) ++boostSamples[d];

    char name[48];
    snprintf(name, sizeof(name), "cpu%u-target-khz", d); setProperty(name, dom.levels[publishedTarget].khz, 32);
    snprintf(name, sizeof(name), "cpu%u-ceiling-khz", d); setProperty(name, dom.levels[ceiling].khz, 32);
    snprintf(name, sizeof(name), "cpu%u-cap-khz", d);
    setProperty(name, cap ? dom.levels[scmi::fastestAtMost(dom, cap)].khz : 0u, 32);
    snprintf(name, sizeof(name), "cpu%u-cooling-state", d); setProperty(name, coolingState, 32);
    if (hottestDeciC[d] > -2049) {
        snprintf(name, sizeof(name), "cpu%u-temp-deci-c", d);
        setProperty(name, uint64_t(uint32_t(hottestDeciC[d])), 32);
    }
    snprintf(name, sizeof(name), "cpu%u-boost-samples", d); setProperty(name, boostSamples[d], 64);
    snprintf(name, sizeof(name), "cpu%u-level-changes", d);
    setProperty(name, __atomic_load_n(&schedState.levelChanges[d], __ATOMIC_RELAXED), 64);
    snprintf(name, sizeof(name), "cpu%u-csw-updates", d);
    setProperty(name, __atomic_load_n(&schedState.cswUpdates[d], __ATOMIC_RELAXED), 64);
    uint64_t ms[scmi::kMaxLevels];
    for (unsigned i = 0; i < dom.count; ++i) { absolutetime_to_nanoseconds(residency[d][i], &ms[i]); ms[i] /= 1000000; }
    snprintf(name, sizeof(name), "cpu%u-residency-ms", d); setArray(this, name, ms, dom.count);
    snprintf(name, sizeof(name), "cpu%u-current-khz", d);
    if (!status && current >= 0) setProperty(name, dom.levels[current].khz, 32);
    else removeProperty(name);
    snprintf(name, sizeof(name), "cpu%u-scmi-status", d); setProperty(name, uint32_t(status), 32);
    snprintf(name, sizeof(name), "cpu%u-demand-khz", d); setProperty(name, reqKhz, 32);
}

void Sm8750Thermal::readBoard(uint64_t nowMs, bool doLog) {
#ifdef ERHAI_IPADOS27
    int xo = envelope::Zones::missing, skin = envelope::Zones::missing;
#endif
    adc::Reading reading;
    auto err = adc.convert(adc::xo, reading);
    if (err == adc::Err::none) {
#ifdef ERHAI_IPADOS27
        xo = reading.milliC;
#else
        zones.sample(zones.xo, reading.milliC, nowMs);
#endif
        setProperty("xo-mC", uint64_t(uint32_t(reading.milliC)), 32);
        if (doLog || reading.milliC >= erhai::xoHot.milliC) IOLog("Sm8750Thermal: XO %d mC\n", reading.milliC);
    } else {
        removeProperty("xo-mC");
        if (doLog || adc.stopped != adc::Err::none) {
            IOLog("Sm8750Thermal: XO unavailable (%s)\n", adc::errName(err));
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
    }
    if (adcReady) {
        err = adc.convert(adc::skin, reading);
        if (err == adc::Err::none) {
#ifdef ERHAI_IPADOS27
            skin = reading.milliC;
#endif
            setProperty("skin-mC", uint64_t(uint32_t(reading.milliC)), 32);
        } else removeProperty("skin-mC");
        if (adc.stopped != adc::Err::none) adcReady = false;
    }
#ifdef ERHAI_IPADOS27
    zones.board(nowMs, xo, skin);
#endif
    readConnectors();
}

void Sm8750Thermal::poll() {
    const uint64_t tickNum = polls++;
    const bool doXo = adcReady && shouldPollXo(tickNum);
    const bool doLog = shouldLog(tickNum);
    const uint64_t nowMs = nowUs(nullptr) / 1000;
    applyClassPolicy();
    uint32_t gpuLevels[scmi::kMaxLevels];
    uint32_t gpuLevelCount = erhai_gpu_levels_khz(gpuLevels, scmi::kMaxLevels);
    if (gpuLevelCount > scmi::kMaxLevels) gpuLevelCount = scmi::kMaxLevels;
#ifdef ERHAI_IPADOS27
    bool incomplete = false;
    bool critical = halting;
#else
    zones.setMaxState(envelope::kGpu, gpuLevelCount ? gpuLevelCount - 1 : 0);
    bool critical = false;
#endif
    for (unsigned c = 0; c < 4; ++c) {
        if (!tm[c].base) continue;
        int peak = -2049, passivePeak = -2049;
        unsigned hottest = 0, valid = 0;
        for (unsigned s = 0; s < erhai::tsens[c].count && s < envelope::Zones::kTsensSensors; ++s) {
            // Linux tsens_read_temp (drivers/thermal/qcom/tsens.c, MAX_READ_RETRY): up to three reads for a sample with the
            // VALID bit; without one, the second read when it equals the first, else the third when it equals the second.
            uint32_t reads[3] = {}, raw = 0;
            bool got = false;
            for (unsigned r = 0; r < 3 && !got; ++r) {
                reads[r] = tm[c].read(0xa0 + 4 * s);
                if (reads[r] & (1u << 21)) { raw = reads[r]; got = true; }
            }
            if (!got) {
#ifdef ERHAI_IPADOS27
                // A stable but invalid sample is not a cold sensor.
                if (s >= 1 && s <= erhai::tsens[c].passiveLast) incomplete = true;
                continue;
#else
                if ((reads[0] & 0xfff) == (reads[1] & 0xfff)) raw = reads[1];
                else if ((reads[1] & 0xfff) == (reads[2] & 0xfff)) raw = reads[2];
                else continue;
#endif
            }
            int temp = int(raw & 0xfff);
            if (temp & 0x800) temp -= 4096;
            if (temp > peak) { peak = temp; hottest = s; }
            ++valid;
            if (temp * 100 >= erhai::criticalMilliC) critical = true;
#ifdef ERHAI_IPADOS27
            if (c == 2 && temp * 100 >= erhai::gpuCriticalMilliC) critical = true;
            if (s >= 1 && s <= erhai::tsens[c].passiveLast && temp < -400) incomplete = true;
#else
            zones.sample(zones.tsens[c][s], temp * 100, nowMs);
#endif
            if (c < 3 && s >= 1 && s <= erhai::tsens[c].passiveLast && temp > passivePeak) passivePeak = temp;
        }
#ifdef ERHAI_IPADOS27
        // Do not retain a previous cold sample when all current readings fail.
        if (c < 3) hottestDeciC[c] = passivePeak;
#else
        if (c < 3 && passivePeak > -2049) hottestDeciC[c] = passivePeak;
#endif
        if (doLog || critical) {
            if (valid) IOLog("Sm8750Thermal: TSENS%u peak s%u = %d deci-C (%u valid)\n", c, hottest, peak, valid);
            else IOLog("Sm8750Thermal: TSENS%u no valid sensors\n", c);
        }
    }
#ifdef ERHAI_IPADOS27
    if (doXo && !critical) readBoard(nowMs, doLog);
    const bool burst = taskDemand && tracker.inputBoostFloorKhz(1, mach_absolute_time()) ==
        governor::kFirstInputPrimeKhz;
    const auto limits = zones.update(nowMs, hottestDeciC[0] * 100, hottestDeciC[1] * 100,
                                     hottestDeciC[2] * 100, incomplete, critical, burst);
    critical = limits.stage == envelope::Stage::Critical;
#endif
    if (critical) {
        const uint64_t critNow = mach_absolute_time();
        uint32_t speedPct = 100u;
        for (unsigned d = 0; d < 2; ++d) {
            scaleCpu(d, 0u, 0u, critNow, true);
            if (domains[d].count) {
                const uint32_t pct = envelope::cpuSpeedLimitPercent(domains[d].levels[0].khz,
                                                                    domains[d].levels[domains[d].count - 1].khz);
                if (pct < speedPct) speedPct = pct;
            }
        }
#ifdef ERHAI_IPADOS27
        gpuCeiling(160000);
        publishThermalPressure(envelope::Stage::Critical, speedPct,
                               hottestDeciC[0] > hottestDeciC[1] ? hottestDeciC[0] : hottestDeciC[1]);
        if (!halting)
            IOLog("ErhaiThermal17: halt requested cpu=%d/%d gpu=%d deci-C xo=%d skin=%d mC\n",
                  hottestDeciC[0], hottestDeciC[1], hottestDeciC[2], zones.xoMc, zones.skinMc);
#else
        publishThermalPressure(envelope::Stage::Critical, speedPct, erhai::criticalMilliC / 100);
#endif
        adreno830_dcvs_park();
        if (!halting) {
            halting = true;
            IOLog("Sm8750Thermal: critical trip, requesting halt\n");
            thread_call_enter(shutdownCall);
        }
        timer->setTimeoutMS(1000);
        return;
    }
#ifndef ERHAI_IPADOS27
    if (doXo) readBoard(nowMs, doLog);
#endif
    const uint64_t now = mach_absolute_time();
    uint32_t speedPct = 100u;
    for (unsigned d = 0; d < 2; ++d) {
        if (!domains[d].count) continue;
#ifdef ERHAI_IPADOS27
        const unsigned level = limits.cpuLevel(d, domains[d]);
        const unsigned state = domains[d].count - 1 - level;
#else
        const unsigned state = zones.cdev[d].state;
        const unsigned level = envelope::cpuCeilingLevel(domains[d], state);
#endif
        scaleCpu(d, level, state, now, false);
        const uint32_t pct = envelope::cpuSpeedLimitPercent(domains[d].levels[level].khz,
                                                            domains[d].levels[domains[d].count - 1].khz);
        if (pct < speedPct) speedPct = pct;
    }
#ifdef ERHAI_IPADOS27
    const uint32_t gpuCap = limits.gpuKhz(gpuLevels, gpuLevelCount);
    unsigned gpuState = 0;
    while (gpuState < gpuLevelCount && gpuLevels[gpuLevelCount - 1 - gpuState] > gpuCap) ++gpuState;
#else
    const unsigned gpuState = zones.cdev[envelope::kGpu].state;
    const uint32_t gpuCap = envelope::gpuCeilingKhz(gpuLevels, gpuLevelCount, gpuState);
#endif
    gpuVote.update(gpuCap, gpuCap, gpuCeiling, adreno830_dcvs_park_if_above);
    setProperty("gpu-cooling-state", gpuState, 32);
    setProperty("gpu-ceiling-khz", gpuCap, 32);
    if (hottestDeciC[2] > -2049) setProperty("gpu-temp-deci-c", uint64_t(uint32_t(hottestDeciC[2])), 32);
    const int peakCpu = hottestDeciC[0] > hottestDeciC[1] ? hottestDeciC[0] : hottestDeciC[1];
    setProperty("cpu-input-boosts", __atomic_load_n(&schedState.inputBoosts, __ATOMIC_RELAXED), 64);
#ifdef ERHAI_IPADOS27
    const bool changed = publishedThermalState != int(limits.stage);
    publishThermalPressure(limits.stage, speedPct, peakCpu);
    if (doLog || changed)
        IOLog("ErhaiThermal17: state=%d cpu=%d/%d gpu=%d deci-C xo=%d skin=%d mC cap_khz=%u/%u/%u incomplete=%u\n",
              int(limits.stage), hottestDeciC[0], hottestDeciC[1], hottestDeciC[2], zones.xoMc,
              zones.skinMc, limits.cpu[0], limits.cpu[1], gpuCap, unsigned(incomplete));
#else
    publishThermalPressure(zones.stage(), speedPct, peakCpu);
    if (doLog)
        IOLog("Sm8750Thermal: thermal state %d (CPU %d/%d deci-C, states %u/%u; GPU %d deci-C, state %u, %u kHz)\n",
              sm8750_thermal_state, hottestDeciC[0], hottestDeciC[1], zones.cdev[0].state, zones.cdev[1].state,
              hottestDeciC[2], gpuState, gpuCap);
#endif
    timer->setTimeoutMS(kThermalPeriodMs);
}

void Sm8750Thermal::cleanup() {
    __atomic_store_n(&schedState.fastSwitchReady, 0u, __ATOMIC_RELEASE);
    for (unsigned d = 0; d < 2; ++d) {
        if (schedState.fcLock[d]) {
            FcGuard guard(schedState.fcLock[d]);
            schedState.fcSet[d] = {};
        }
        fcGet[d] = {};
    }
    if (__atomic_exchange_n(&attached, false, __ATOMIC_ACQ_REL)) {
        timer->cancelTimeout();
        loop->removeEventSource(timer);
    }
    if (shutdownCall) {
        thread_call_cancel_wait(shutdownCall);
        thread_call_free(shutdownCall);
        shutdownCall = nullptr;
    }
    OSSafeReleaseNULL(timer);
    OSSafeReleaseNULL(loop);
    OSSafeReleaseNULL(symThermalWarning);
    OSSafeReleaseNULL(symCpuPowerLimits);
    for (unsigned d = 0; d < 2; ++d) {
        fcSetChanMap[d].close();
        fcSetDbMap[d].close();
        fcGetMap[d].close();
    }
    for (auto &r : tm) r.close();
    for (auto &r : spmi) r.close();
    shm.close(); mbox.close();
}

bool Sm8750Thermal::prepareHardware() {
    if (!connectorLock) __atomic_store_n(&connectorLock, IOSimpleLockAlloc(), __ATOMIC_RELEASE);
    for (unsigned c = 0; c < 4; ++c) {
        if (!tm[c].open(erhai::tsens[c].tm, 4096))
            IOLog("Sm8750Thermal: cannot map TSENS%u\n", c);
    }
    loop = IOWorkLoop::workLoop();
    timer = IOTimerEventSource::timerEventSource(this, tick);
    shutdownCall = thread_call_allocate(halt, nullptr);
    symThermalWarning = OSSymbol::withCStringNoCopy(kIOPMThermalLevelWarningKey);
    symCpuPowerLimits = OSSymbol::withCStringNoCopy(kIOPMCPUPowerLimitsKey);
    if (const auto *topo = ml_get_topology_info(); topo && topo->num_cpus)
        onlineCpuCount = topo->num_cpus;
    const bool ready = loop && timer && shutdownCall &&
#ifdef ERHAI_IPADOS27
                     tm[0].base && tm[1].base && tm[2].base && tm[3].base &&
#endif
                     loop->addEventSource(timer) == kIOReturnSuccess;
    __atomic_store_n(&attached, ready, __ATOMIC_RELEASE);
    if (!ready) {
        cleanup();
        return false;
    }
#ifdef ERHAI_IPADOS27
    gpuCeiling(160000);
#endif
    initScmi();
    for (auto *oid : controls) sysctl_register_oid(oid);
    for (unsigned d = 0; d < 2; ++d) {
        schedState.domains[d] = domains[d];
        if (!domains[d].count) continue;
        schedState.maxKhz[d] = domains[d].levels[domains[d].count - 1].khz;
#ifndef ERHAI_IPADOS27
        zones.setMaxState(d, domains[d].count - 1);
#endif
        const uint32_t initKhz = saved[d] >= 0 ? domains[d].levels[saved[d]].khz : schedState.maxKhz[d];
        __atomic_store_n(&schedState.curKhz[d], initKhz, __ATOMIC_RELEASE);
        __atomic_store_n(&schedState.sched[d].nextLevel, saved[d] >= 0 ? uint32_t(saved[d]) : 0u, __ATOMIC_RELEASE);
#ifdef ERHAI_IPADOS27
        // A new scheduler callback must never observe a full-speed ceiling
        // before the first set of temperature readings.
        __atomic_store_n(&schedState.sched[d].maxLevel, 0u, __ATOMIC_RELEASE);
#else
        __atomic_store_n(&schedState.sched[d].maxLevel, uint32_t(domains[d].count - 1), __ATOMIC_RELEASE);
#endif
        const uint32_t hwRlUs = governor::rateLimitUs(domains[d], schedState.fcSet[d].rateLimitUs);
        const uint32_t upRlUs = governor::upRateLimitUs(domains[d], schedState.fcSet[d].rateLimitUs);
        const uint32_t downRlUs = governor::downRateLimitUs(domains[d], schedState.fcSet[d].rateLimitUs);
        nanoseconds_to_absolutetime(uint64_t(upRlUs) * 1000ULL, &schedState.sched[d].upRateLimitAbs);
        nanoseconds_to_absolutetime(uint64_t(downRlUs) * 1000ULL, &schedState.sched[d].downRateLimitAbs);
        char name[48];
        snprintf(name, sizeof(name), "cpu%u-rate-limit-us", d);
        setProperty(name, hwRlUs, 32);
        snprintf(name, sizeof(name), "cpu%u-up-rate-limit-us", d);
        setProperty(name, upRlUs, 32);
        snprintf(name, sizeof(name), "cpu%u-down-rate-limit-us", d);
        setProperty(name, downRlUs, 32);
    }
#ifdef ERHAI_IPADOS27
    for (unsigned d = 0; d < 2; ++d)
        if (domains[d].count) scaleCpu(d, 0, domains[d].count-1, mach_absolute_time(), false);
#endif
    if (fastSwitchReady) {
        for (auto &cd : schedState.coreDomain) cd = -1;
        schedState.domainMask[0] = schedState.domainMask[1] = 0;
        const auto *topology = ml_get_topology_info();
        for (unsigned i = 0; topology && i < topology->num_cpus && i < governor::Tracker::kCores; ++i) {
            const unsigned d = (topology->cpus[i].phys_id >> 16) & 255;
            const unsigned cid = topology->cpus[i].cpu_id;
            if (d < 2 && cid < governor::Tracker::kCores) {
                schedState.coreDomain[cid] = int8_t(d);
                schedState.domainMask[d] |= uint64_t(1) << cid;
            }
        }
        tracker = {};  // Packed per-core stamps are relative to this registration.
        nanoseconds_to_absolutetime(32 * NSEC_PER_MSEC, &tracker.halfLife);   // PELT's half-life
        tracker.base = mach_absolute_time();
        nanoseconds_to_absolutetime(uint64_t(governor::kInputBoostDurationMs) * NSEC_PER_MSEC,
                                    &schedState.inputBoostDurationAbs);
    }
    return true;
}

void Sm8750Thermal::startPolling() {
    setProperty("task-demand", taskDemand);
    setProperty("low-power-mode", __atomic_load_n(&lowPower, __ATOMIC_RELAXED));
    applyClassPolicy();
    initAdc();
    IOLog("Sm8750Thermal: XO conversion %s\n", adcReady ? "available" : "unavailable");
    timer->setTimeoutMS(1);
    registerService();
}
#include "ThermalServiceStart.inc"

// Sm8750Policy's power profile: 1 with macOS Low Power Mode, 0 or 2 without. The next poll applies it.
IOReturn Sm8750Thermal::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                             void *param3, void *param4) {
    if (!functionName || !functionName->isEqualTo("sm8750-thermal-profile"))
        return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
    const uintptr_t mode = uintptr_t(param1);
    if (mode > 2) return kIOReturnBadArgument;
    const bool on = mode == 1;
    if (__atomic_exchange_n(&lowPower, on, __ATOMIC_RELAXED) != on) {
        if (on) IOLog("Sm8750Thermal: Low Power Mode on: CPU ceiling %u kHz, or cap*_khz if lower\n", governor::kLowPowerCapKhz);
        else IOLog("Sm8750Thermal: Low Power Mode off: CPU ceiling cap*_khz\n");
    }
    setProperty("low-power-mode", on);
    return kIOReturnSuccess;
}

void Sm8750Thermal::stop(IOService *provider) {
    if (taskDemand) unregisterPerfcontrol();
    if (__atomic_exchange_n(&attached, false, __ATOMIC_ACQ_REL)) {
        timer->cancelTimeout();
        loop->removeEventSource(timer);
    }
    taskDemand = false;
    for (unsigned i = sizeof(controls) / sizeof(controls[0]); i > 0; --i) sysctl_unregister_oid(controls[i - 1]);
    for (unsigned d = 0; d < 2; ++d) {
        if (saved[d] < 0 || !domains[d].canSet) continue;
#ifdef ERHAI_IPADOS27
        // No sensor service remains to police a restored boot frequency.
        scaleCpu(d, 0, 0, mach_absolute_time(), true);
        continue;
#endif
        if (schedState.fcSet[d].ready()) {
            // No scheduler or timer writer remains. Honor the last write's
            // firmware interval before restoring the boot OPP, with IRQs enabled.
            auto &ds = schedState.sched[d];
            if (ds.lastUpdate) clock_delay_until(ds.lastUpdate + ds.upRateLimitAbs);
            if (scmi::fastLevelSet(schedState.fcSet[d], domains[d], unsigned(saved[d])))
                __atomic_store_n(&ds.lastUpdate, mach_absolute_time(), __ATOMIC_RELEASE);
        } else {
            scmi::levelSet(channel, domains[d], d, saved[d]);
        }
    }
#ifdef ERHAI_IPADOS27
    gpuCeiling(160000);
#else
    if (gpuVote.acceptedKhz) gpuCeiling(0);
#endif
    __atomic_store_n(&sm8750_thermal_state, -1, __ATOMIC_RELEASE);
    cleanup();
    IOService::stop(provider);
}
#ifdef ERHAI_IPADOS27
// The class is registered after IOKit is ready, like the Erhai backlight.
// The service remains attached for the life of this temporary boot.
extern "C" bool erhai_thermal_start(void) {
    auto *service = OSTypeAlloc(Sm8750Thermal);
    if (!service) return false;
    IOService *provider = IOService::getPlatform();
    const bool attached = provider && service->init() && service->attach(provider);
    const bool ok = attached && service->start(provider);
    if (attached && !ok) service->detach(provider);
    service->release();
    return ok;
}

extern "C" uint64_t erhai_prime_sample(void) {
    return __atomic_load_n(&lastPrimeSample, __ATOMIC_ACQUIRE);
}

extern "C" void erhai_cpu_perf(uint32_t out[12]) {
    for (unsigned d = 0; d < 2; ++d) {
        out[d] = __atomic_load_n(&measuredKhz[d], __ATOMIC_RELAXED);
        out[2+d] = __atomic_load_n(&peakKhz[d], __ATOMIC_RELAXED);
        out[4+d] = __atomic_load_n(&cpuStatus[d], __ATOMIC_RELAXED);
        out[6+d] = uint32_t(__atomic_load_n(&schedState.cswUpdates[d], __ATOMIC_RELAXED));
    }
    out[8] = uint32_t(__atomic_load_n(&schedState.inputBoosts, __ATOMIC_RELAXED));
    out[9] = __atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE);
    out[10] = uint32_t(__atomic_load_n(&sm8750_thermal_state, __ATOMIC_ACQUIRE));
    out[11] = uint32_t(__atomic_load_n(&cpuMode, __ATOMIC_RELAXED));
}
#endif
