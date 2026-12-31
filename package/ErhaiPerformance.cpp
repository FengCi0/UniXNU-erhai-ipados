// SPDX-License-Identifier: BSD-2-Clause-Patent
// Erhai iPadOS 27. Static driver setup, conditional DPU scanout, compact BootLog rows.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include "ErhaiDpuBoard.h"
#include "DpuSurvey.h"
#include "DpuAhbVote.h"
#include "DpuFlipKernel.h"
#include "ErhaiDisplayBank.h"
#include "DpuFlip.h"
#include "ErhaiMetalTrace.h"
#include "ErhaiMetalHealth.h"
#include "ErhaiMetalDetails.h"
#include "Adreno830Status.h"
#include "NativeAdrenoPoolBypass.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" {
void erhai_thermal_static_init(void) __asm__("__GLOBAL__sub_I_Sm8750Thermal.cpp");
bool erhai_thermal_start(void);
void erhai_cpu_perf(uint32_t out[12]);
bool erhai_dpu_worker_start(void);
void erhai_dpu_stats(uint32_t out[9]);
extern volatile int32_t sm8750_dpu_stage;
extern volatile uint32_t sm8750_gcc_vote_owner;
extern volatile uint32_t native_adreno_pool_stats[8], native_adreno_slot_pressure[2];
extern volatile uint64_t native_adreno_wait_outer[6];
extern volatile uint32_t native_touch_hid_reports, native_legacy_swap_timeouts;
extern uint32_t erhai_app_gpu[2][9];
void erhai_ui_wait_snapshot(int, const char *, uint32_t out[8]);
int erhai_frame_snapshot(char *, unsigned);
int erhai_fence_snapshot(char *, unsigned);
#ifdef ERHAI_IPADOS27
int erhai_speaker_snapshot(char *, unsigned);
#endif
void erhai_ui_trace_start(void);
int erhai_ui_details(char *,unsigned,int);
int erhai_vm_snapshot(char *, unsigned);
extern uint32_t erhai_hid_route, erhai_hid_paired;
extern volatile int native_ls_store_status;
extern uint32_t erhai_registry[42],erhai_ls_journal[6];
void erhai_desktop_tick(unsigned,unsigned,int);
extern volatile uint32_t erhai_registry_ready;
extern volatile int erhai_ifnamer_stage, erhai_ifnamer_status;
extern volatile uint32_t native_legacy_formats[10];
extern uint32_t processor_avail_count;
extern int vm_shared_region_unnest_log_interval, shared_region_unnest_log_count_threshold;
// ARMCPU_SMP_SLOTS in the selected ArmCpu driver.
extern volatile uint32_t armcpu_smp_step[16], armcpu_smp_fail[16], armcpu_smp_seen_mpidr[16];
extern uint32_t erhai_dcvs_inputs, erhai_dcvs_touch_mhz;
extern volatile uint64_t native_gop_gpu_offers, native_gop_gpu_completions, native_gop_gpu_failures;
extern volatile uint32_t native_legacy_gpu_fallbacks;
}

namespace {
using namespace sm8750dpu;
int cpuState, surveyState;
uint32_t dpuRoute, pipes, flags, refresh;
uint32_t clockBefore, clockAfter, mdssPower, mdssAhb, mdssMdp, checks;
static_assert(kPanelWidth == erhai_flip::kWidth && kPanelHeight == erhai_flip::kHeight &&
              kSplashStride == erhai_flip::kStride);
uint32_t once;

// Map pages lazily. The only survey store is a reversible AHB enable vote.
struct Page { uint64_t pa; IOMemoryMap *map; };
Page pages[96];
unsigned used, failures;
Survey sample;

uint32_t load(uint64_t addr) {
    if ((addr & 3) || failures) return ~0u;
    const uint64_t base = addr & ~4095ULL;
    unsigned i = 0;
    while (i < used && pages[i].pa != base) ++i;
    if (i == used) {
        if (used == sizeof pages / sizeof *pages) { ++failures; return ~0u; }
        auto *md = IODeviceMemory::withRange(base, 4096);
        auto *map = md ? md->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (md) md->release();
        if (!map || !map->getVirtualAddress()) {
            if (map) map->release();
            ++failures;
            return ~0u;
        }
        pages[used++] = {base, map};
    }
    const uintptr_t va = pages[i].map->getVirtualAddress() + (addr & 4095ULL);
    return *reinterpret_cast<volatile const uint32_t *>(va);
}

struct ClockLock {
    bool take(unsigned *tries) {
        for (*tries=0; *tries<kGccLockTries; ++*tries) {
            uint32_t expected=0;
            if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, kDpuGccVoteTag, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return true;
            IODelay(10);
        }
        return false;
    }
    void give() { __atomic_store_n(&sm8750_gcc_vote_owner, 0u, __ATOMIC_RELEASE); }
};

void clockStore(uint64_t pa, uint32_t value) {
    if (pa != kGcc+kGccDispAhb) return;
    for (unsigned i=0; i<used; ++i) {
        if (pages[i].pa != (pa & ~4095ULL)) continue;
        const auto va = pages[i].map->getVirtualAddress() + (pa & 4095u);
        __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(value), "r"(va) : "memory");
        return;
    }
}

SmmuSurvey bank;
erhai_flip::BankCheck ownership;
static_assert(smmu::kSlotBytes == erhai_flip::kSlot && smmu::kGuardPages*4096 == erhai_flip::kGuard);

void survey(unsigned level) {
    uint32_t mode=0, flipLevel=0, counters[9]{};
    PE_parse_boot_argn("sm8750-dpu-ahb-vote", &mode, sizeof mode);
    PE_parse_boot_argn("sm8750-dpu-flip", &flipLevel, sizeof flipLevel);
    const bool request=level==2 && flipLevel==4 && mode==2;
    if (request) {
        // Leave the boot path alone until the compositor actually submits native BGRA.
        for (unsigned i=0; i<360; ++i) {
            erhai_dpu_stats(counters);
            if (counters[0]) break;
            IOSleep(250);
        }
    }
    ClockLock lock;
    auto vote=ahbVote(request ? 2 : 0, load, clockStore, [](unsigned us){ IODelay(us); }, lock);
    clockBefore=vote.found;
    clockAfter=vote.after;
    sample.clocks=surveyClocks(load,&sample.loads,false);
    mdssPower=sample.clocks.gdsc;
    mdssAhb=sample.clocks.ahb;
    mdssMdp=sample.clocks.mdp;
    bool exclusive=false, stable=false;
    if (!failures && sample.clocks.readable && vote.on && !vote.lockFailed) {
        surveyDpu(sample,load);
        const auto path=viewPath(sample);
        pipes=path.splashPipes;
        flags=unsigned(path.dualDsi) | (unsigned(path.flippable)<<1) |
              (unsigned(path.stagedOk)<<2) | (unsigned(path.alpha)<<3);
        if (!failures) {
            const auto t=mach_absolute_time();
            const auto first=readCounters(load);
            IOSleep(250);
            static Survey again;
            again.clocks=surveyClocks(load,&again.loads,false);
            if (again.clocks.readable && !failures) {
                const auto last=readCounters(load);
                uint64_t ns=0;
                absolutetime_to_nanoseconds(mach_absolute_time()-t,&ns);
                refresh=uint32_t(refreshMilliHz(first.frame[0],last.frame[0],ns));
                surveyDpu(again,load);
                const auto next=viewPath(again);
                stable=!failures && flip::flipPath(sample,0).ok && flip::flipPath(again,0).ok &&
                       path.ctl==next.ctl && pipes==next.splashPipes && path.stride==next.stride &&
                       path.alpha==next.alpha && next.dualDsi;
                sample=again;
            }
        }
        bank=surveySmmu(2,[](uint32_t off){return load(kSmmu+off);});
        dpuRoute=unsigned(route(bank));
        ownership=erhai_flip::checkBank(bank,[](uint32_t off){return load(kSmmu+off);});
        exclusive=ownership.ok && !failures;
    }
    checks=unsigned(vote.wrote) | (unsigned(vote.lockFailed)<<1) |
           (unsigned(exclusive)<<2) | (unsigned(stable)<<3);
    const bool run=request && counters[0] && !failures &&
        erhai_flip::permitted(level,flipLevel,sample.clocks.readable,vote.on && !vote.lockFailed,
                              pipes,flags,dpuRoute,refresh,exclusive,stable);
    __atomic_store_n(&surveyState, failures ? -1 : (sample.clocks.readable ? 2 : 1), __ATOMIC_RELEASE);
    // Step four verifies the boot mapping and latch, then monitors the display.
    if (run && erhai_dpu_worker_start()) flipRun(nullptr,sample,bank,3);
    ahbUndo(vote,load,clockStore,lock);
    for (unsigned i=0; i<used; ++i) pages[i].map->release();
}

void start(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "ErhaiPerformance");
    unsigned detail=0,logging=0;
    if (PE_parse_boot_argn("erhai-perf",&detail,sizeof detail) && detail==1 &&
        PE_parse_boot_argn("log",&logging,sizeof logging) && logging==1) erhai_ui_trace_start();
    unsigned v = 0;
    if (PE_parse_boot_argn("cpufreq", &v, sizeof v) && v == 4) {
        void *token = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        bool ok = false;
        if (token) {
            erhai_thermal_static_init();
            if (!OSMetaClass::postModLoad(token)) ok = erhai_thermal_start();
        }
        __atomic_store_n(&cpuState, ok ? 1 : -1, __ATOMIC_RELEASE);
    }
    if (PE_parse_boot_argn("sm8750-dpu", &v, sizeof v) && (v == 1 || v == 2)) survey(v);
}
}

extern "C" void sheng_cpufreq_probe(void) {
    if (__atomic_exchange_n(&once, 1u, __ATOMIC_ACQ_REL)) return;
    unsigned compact = 0;
    if (PE_parse_boot_argn("erhai-perf", &compact, sizeof compact) && compact == 1) {
        // XNU's existing limiter: keep the first reports, at most two per
        // minute in the default logging mode. Leave VM operations untouched.
        __atomic_store_n(&vm_shared_region_unnest_log_interval, 60, __ATOMIC_RELAXED);
        __atomic_store_n(&shared_region_unnest_log_count_threshold, 0, __ATOMIC_RELAXED);
    }
    thread_t worker = nullptr;
    if (kernel_thread_start(start, nullptr, &worker) == KERN_SUCCESS) thread_deallocate(worker);
    else __atomic_store_n(&cpuState, -2, __ATOMIC_RELEASE);
}

extern "C" int erhai_perf_snapshot(char *buf, unsigned capacity) {
    uint32_t cpu[12]{};
    const int state = __atomic_load_n(&cpuState, __ATOMIC_ACQUIRE);
    if (state == 1) erhai_cpu_perf(cpu);
    const int dpu = __atomic_load_n(&surveyState, __ATOMIC_ACQUIRE);
    uint32_t seen = 1;
    for (unsigned i=1; i<8; ++i)
        if (armcpu_smp_step[i] >= 7 && !armcpu_smp_fail[i]) seen |= 1u << i;
    const auto stats = erhaiMetalTrace.frames.summary();
    const volatile auto &gpu = adreno830_status;
    uint32_t flip[9]{};
    erhai_dpu_stats(flip);
    int length = snprintf(buf, capacity,
        "[erhai cpu] online=%u seen=%02x aff6=%x aff7=%x init=%d fast=%u mode=%u khz=%u/%u peak=%u/%u "
        "rc=%x/%x sched=%u/%u touch=%u thermal=%d\n"
        "[erhai gpu] mhz=%u touch=%u/%u sub=%llu ret=%llu fault=%u hang=%u\n"
        "[erhai display] gop=%llu/%llu fail=%llu fallback=%u n=%u service95=%u gap95=%u over33=%u maxgap=%u "
        "survey=%d pipes=%x flags=%x route=%u refresh_mHz=%u\n"
        "[erhai dpu] stage=%d serving=%u eligible=%u shown=%u gop=%u fence_late=%u last=%u latch_us=%u work_us=%u other=%u "
        "gcc=%x/%x gdsc=%x ahb=%x mdp=%x checks=%x\n"
        "[erhai pool] mib=%u used=%u peak=%u alloc=%u dynamic=%u slot_peak=%u slot_refused=%u "
        "wait_timeout=%llu wait_max_us=%llu hid=%u swap_timeout=%u\n",
        __atomic_load_n(&processor_avail_count, __ATOMIC_RELAXED), seen,
        armcpu_smp_seen_mpidr[6] & 0xffffffu, armcpu_smp_seen_mpidr[7] & 0xffffffu,
        state, cpu[9], cpu[11], cpu[0], cpu[1], cpu[2], cpu[3], cpu[4], cpu[5], cpu[6], cpu[7], cpu[8], int(cpu[10]),
        gpu.mhz, __atomic_load_n(&erhai_dcvs_inputs, __ATOMIC_RELAXED),
        __atomic_load_n(&erhai_dcvs_touch_mhz, __ATOMIC_RELAXED), gpu.submits, gpu.retired, gpu.faults, gpu.hangs,
        native_gop_gpu_offers, native_gop_gpu_completions, native_gop_gpu_failures,
        native_legacy_gpu_fallbacks, stats.n, stats.service95, stats.gap95, stats.over33, stats.maxGap,
        dpu, dpu == 2 ? pipes : 0, dpu == 2 ? flags : 0, dpu == 2 ? dpuRoute : 0, dpu == 2 ? refresh : 0,
        int(sm8750_dpu_stage), flip[8], flip[0], flip[1], flip[2], flip[3], flip[4], flip[5], flip[6], flip[7],
        dpu ? clockBefore : 0, dpu ? clockAfter : 0, dpu ? mdssPower : 0,
        dpu ? mdssAhb : 0, dpu ? mdssMdp : 0, dpu ? checks : 0,
        native_adreno_pool_stats[0], native_adreno_pool_stats[3], native_adreno_pool_stats[4],
        native_adreno_pool_stats[1], native_adreno_pool_stats[2], native_adreno_slot_pressure[0],
        native_adreno_slot_pressure[1], native_adreno_wait_outer[4], native_adreno_wait_outer[3],
        native_touch_hid_reports,native_legacy_swap_timeouts);
    auto room=[&]() {return length>0 && unsigned(length)<capacity;};
    // Existing allocation timers, only sampled by the slow BootLog worker.
    // Report cumulative count, total, maximum and >=16 ms, never BO handles.
    for (unsigned i=0;i<NativeAdrenoPaths && room();++i) {
        volatile uint64_t *row=native_adreno_p0b_alloc_us[i];
        auto value=[&](unsigned n){return __atomic_load_n(row+n,__ATOMIC_RELAXED);};
        if (value(0)) length+=snprintf(buf+length,capacity-unsigned(length),
            "[erhai alloc] path=%u n=%llu us=%llu peak=%llu ge16=%llu\n",
            i,value(0),value(1),value(2),value(9)+value(10));
    }
    if (room()) length+=erhai_frame_snapshot(buf+length,capacity-unsigned(length));
    if (room()) length+=erhai_fence_snapshot(buf+length,capacity-unsigned(length));
#ifdef ERHAI_IPADOS27
    if (room()) length+=erhai_speaker_snapshot(buf+length,capacity-unsigned(length));
#endif
    if (room()) length+=erhai_vm_snapshot(buf+length,capacity-unsigned(length));
    if (room()) length+=snprintf(buf+length,capacity-unsigned(length),
        "[erhai ui] hid_route=%u pair=%u ls_store=%d bgra=%u bga=%u rgba16=%u\n",
        __atomic_load_n(&erhai_hid_route,__ATOMIC_ACQUIRE),__atomic_load_n(&erhai_hid_paired,__ATOMIC_ACQUIRE),
        native_ls_store_status,native_legacy_formats[0],native_legacy_formats[1],native_legacy_formats[2]);
    if (room()) length+=snprintf(buf+length,capacity-unsigned(length),
        "[erhai namer] stage=%d status=%d\n",erhai_ifnamer_stage,erhai_ifnamer_status);
    if (room() && __atomic_load_n(&erhai_registry_ready,__ATOMIC_ACQUIRE)) {
        const auto *s=erhai_registry;
        length+=snprintf(buf+length,capacity-unsigned(length),
            "[erhai registry] stores=%u nonempty=%u kib=%u error=%u\n",
            s[25],s[26],s[27],s[28]);
        auto journal=[](unsigned k){return __atomic_load_n(&erhai_ls_journal[k],__ATOMIC_ACQUIRE);};
        if (room()) length+=snprintf(buf+length,capacity-unsigned(length),
            "[erhai ls] reason=%u phase=%u failures=%u errno=%u volumes=%x restart=%u\n",
            journal(0),journal(1),journal(2),journal(3),journal(4),journal(5));
        for (unsigned i=0;i<7 && room();++i) {
            const auto *v=s+5*i+(i>=5?7:0);
            length+=snprintf(buf+length,capacity-unsigned(length),
                "[erhai volume] index=%u rc=%u fs=%x/%x uuid_tag=%08x file_tag=%08x\n",
                i,v[0],v[1],v[2],v[3],v[4]);
        }
    }
    if (dpu && room()) {
        length+=snprintf(buf+length,capacity-unsigned(length),
            "[erhai bank] why=%s cb=%u streams=%x group=%u smr=%08x s2cr=%08x found=%u more=%u scr0=%x\n",
            ownership.why,ownership.bank,ownership.streams,ownership.group,ownership.smr,ownership.s2cr,
            bank.count,bank.more,bank.scr0);
        for (unsigned i=0;i<bank.count && room();++i) {
            const auto &e=bank.found[i];
            length+=snprintf(buf+length,capacity-unsigned(length),
                "[erhai stream] group=%u smr=%08x s2cr=%08x read=%u cbar=%x ctl=%x fsr=%x\n",
                e.group,e.smr,e.s2cr,unsigned(e.bank.read),e.bank.cbar,e.bank.sctlr,e.bank.fsr);
        }
    }
    for (unsigned i=0; i<2 && room(); ++i) {
        uint32_t app[9], w[8]{};
        for (unsigned j=0;j<9;++j) app[j]=__atomic_load_n(&erhai_app_gpu[i][j],__ATOMIC_ACQUIRE);
        if (!app[0]) continue;
        erhai_ui_wait_snapshot(int(app[0]), i ? "WidgetRenderer_D" : "Preferences", w);
        const int added=snprintf(buf+length,capacity-unsigned(length),
            "[erhai %s] pid=%u slot=%u window_mib=%u calls=%u busy=%u method=%u errors=%u last=%u/%x "
            "sample=%u state=%u hint=%u switches=%u peer=%u trap=%u ipc_flags=%x lookup=%u\n",
            i ? "widget":"settings",app[0],app[1],app[2],app[3],app[4],app[5],app[6],app[7],app[8],
            w[0],w[1],w[2],w[3],w[4],w[5],w[6],w[7]);
        if (added<=0) break;
        length+=added;
    }
    // Fixed roles, numeric counters, no resource contents or filesystem names.
    {
        using namespace erhai_health;
        static const char *const labels[Roles]={"","bb","home","icons","widget","chrono","settings"};
        for (unsigned i=1;i<Roles && room();++i) {
            uint32_t v[Count]{};
            uint32_t pid=reports[i].copy(v);
            if (!pid) continue;
            const int added=snprintf(buf+length,capacity-unsigned(length),
                "[erhai metal] role=%s pid=%u q=%u disk=%u early=%u seed=%u other=%u cold=%u "
                "compile=%u total_us=%u peak_us=%u store=%u io_error=%u no_root=%u temp=%u failed=%u "
                "read=%u read_fail=%u waited=%u wait_fail=%u sync=%u shadow=%u published=%u "
                "icon56=%u alpha0=%u white=%u linear=%u staged=%u large_tex=%u/%u/%u\n",
                labels[i],pid,v[Queries],v[DiskHit],v[FirstHit],v[SeedHit],v[OtherHit],v[Cold],
                v[Compiled],v[CompileUs],v[MaxCompileUs],v[Wrote],v[WriteError],v[NoCache],v[Temporary],
                v[FailedCompile],v[Reads],v[ReadFailed],v[Waited],v[WaitFailed],v[BlitSync],v[Shadow],
                v[Published],v[SmallReads],v[ZeroAlpha],v[White],v[LinearColor],v[Staged],v[LargeHit],v[LargeMiss],v[LargeTrim]);
            if (added<=0 || unsigned(added)>=capacity-unsigned(length)) break;
            length+=added;
        }
    }
    {
        using namespace erhai_detail;
        static const char *const labels[erhai_health::Roles]={"","bb","home","icons","widget","chrono","settings"};
        auto append=[&](int count) {
            if (count<=0 || unsigned(count)>=capacity-unsigned(length)) return false;
            length+=count;
            return true;
        };
        for (unsigned i=1;i<erhai_health::Roles && room();++i) {
            uint32_t v[Width]{};
#ifdef ERHAI_IPADOS27
            if (i==erhai_health::Icons) {
                const auto agent=reports[i][Artwork].copy(v);
                if (agent && !append(snprintf(buf+length,capacity-unsigned(length),
                    "[erhai artwork] pid=%u installed=%u requests=%u target=%u unknown=%u visible=%u "
                    "retry=%u vector=%u repaired=%u failed=%u seen=%02x ok=%02x\n",
                    agent,v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7],v[8],v[9],v[10]))) break;
            }
#endif
            uint32_t pid=reports[i][RB4Checks].copy(v);
            if (pid && !append(snprintf(buf+length,capacity-unsigned(length),
                "[erhai rbcheck] role=%s pid=%u checks=%u seed=%u br=%u g=%u both=%u retry=%u "
                "sample_error=%u submit_error=%u refreshed=%u\n",labels[i],pid,v[Checked],v[NewSeed],
                v[OnlyBR],v[OnlyG],v[Both],v[Retry],v[SampleFailed],v[SubmitFailed],v[Refreshed]))) break;
            if (pid && !append(snprintf(buf+length,capacity-unsigned(length),
                "[erhai rbpath] role=%s pid=%u linear=%u layout_error=%u views=%u view_error=%u "
                "fragment=%u compute=%u vertex=%u copy=%u buffer=%u arg=%u mip=%u "
                "role_reject=%u shape_reject=%u g=%u br=%u other=%u view=%u usage=%u rejected_fmt=%u\n",
                labels[i],pid,v[LinearTarget],v[UnexpectedLayout],v[SampleView],v[ViewError],
                v[FragmentBind],v[ComputeBind],v[VertexBind],v[CopyTexture],v[CopyBuffer],v[ArgHandle],
                v[MipCall],v[RoleReject],v[ShapeReject],v[PlaneG],v[PlaneBR],v[OtherPlane],v[LastView],
                v[LastUsage],v[LastRejectedFormat]))) break;
            pid=reports[i][Paths].copy(v);
            if (pid && !append(snprintf(buf+length,capacity-unsigned(length),
                "[erhai air] role=%s pid=%u root=%u attempts=%u errno_last=%u probe=%u/%u/%u/%u "
                "icon_store=%08x defer=%u terminal=%u fc=%u link=%u vft=%u stitch=%u raw=%u corrupt=%u busy=%u "
                "slow=%08x/%u/%x/%x nokey=%u deferred_id=%08x/%08x rb4=%u/%u why=%u layout=%08x\n",
                labels[i],pid,v[erhai_detail::Route],v[Attempts],v[LastPathError],v[DarwinError],v[ContainerError],
                v[JobError],v[MetalError],v[StoreStatus],v[Deferred],v[Terminal],v[WithConstants],v[WithLinked],
                v[WithTables],v[Stitched],v[RawAir],v[DiskCorrupt],v[StoreBusy],v[LastSlowId],
                v[LastSlowUs],v[LastSlowFlags],v[LastSlowMode],v[NoKey],v[23],v[24],v[25],v[26],v[27],v[28]))) break;
            const uint32_t groupError=pid ? v[GroupError] : 0;
            pid=reports[i][Surfaces].copy(v);
            if (pid && !append(snprintf(buf+length,capacity-unsigned(length),
                "[erhai surface] role=%s pid=%u import=%u unsupported=%u shadow=%u direct=%u "
                "fourcc=%08x mtl=%u size=%ux%u pitch=%u tagged=%u compressed=%u samples=%u "
                "read=%u alpha0=%u white=%u mixed=%u unknown=%u last=%u/%ux%u load=%u clear=%u "
                "clearwhite=%u clearzero=%u discard=%u blend=%u masked=%u stored=%u\n",
                labels[i],pid,v[Import],v[Unsupported],v[Shadow],v[Direct],v[FourCC],v[Pixel],v[WidthPx],
                v[HeightPx],v[Pitch],v[ColorTagged],v[PlaneCompression],v[MetaSamples],v[Read],v[ReadZero],
                v[ReadWhite],v[ReadMixed],v[ReadUnknown],v[ReadPixel],v[ReadWidth],v[ReadHeight],v[Load],
                v[Clear],v[ClearWhite],v[ClearZero],v[Discard],v[Blend],v[Masked],v[Stored]))) break;
            pid=reports[i][Delivery].copy(v);
            if (pid && !append(snprintf(buf+length,capacity-unsigned(length),
                "[erhai delivery] role=%s pid=%u dir=%u group=%u rb4=%u/%u/%u/%u/%u "
                "reject=%u/%u/%u/%u format=%u reason=%08x completed=%u/%u "
                "small=%u/%u/%u/%u/%u pitch=%u mtl=%u wh=%08x mask=%u views=%u "
                "icon_rb4=%u clear=%u blend=%u shadow=%u store=%u\n",
                labels[i],pid,v[JobStat],groupError,v[RB4Requested],v[RB4Write],v[RB4Encoded],
                v[RB4Published],v[RB4Failed],v[ImportNil],v[TextureNil],v[ViewNil],v[PipelineNil],
                v[LastRejectFmt],v[LastRejectWhy],v[SubmitOk],v[SubmitError],v[IconTarget],
                v[IconPublished],v[IconZero],v[IconMixed],v[IconOther],v[IconPitch],v[IconFormat],
                v[IconSize],v[IconMask],v[IconView],v[IconRB4],v[IconClear],v[IconBlend],
                v[IconOverride],v[IconStore]))) break;
            pid=reports[i][Errors].copy(v);
            if (pid) for (unsigned j=0;j+3<Width;j+=4) {
                if (!v[j]) continue;
                const auto code=v[j+2];
                if (!append(snprintf(buf+length,capacity-unsigned(length),
                    "[erhai airerr] role=%s pid=%u seq=%u id=%08x rc=-%u stage=%u shape=%x reason=%u flags=%x\n",
                    labels[i],pid,v[j],v[j+1],code&255u,code>>8&255u,code>>16&255u,code>>24,v[j+3]))) break;
            }
        }
    }
    {
        using namespace erhai_detail;
        // Never use untrusted note fields as sizes, pointers or offsets.
        for (unsigned i=0;i<16 && room() && capacity-unsigned(length)>=576;++i) {
            uint32_t v[Width]{};
            const auto owner=airQueue.take(v);
            if (!owner)break;
            length+=snprintf(buf+length,capacity-unsigned(length),
                "[erhai compile] pid=%u seq=%u tid=%llu fn=%08x flags=%x shape=%x fc=%u fcid=%08x stage=%u "
                "query_us=%llu begin_us=%llu end_us=%llu done_us=%llu key=%08x%08x%08x%08x keyed=%u "
                "pack=%d disk=%d recheck=%d compile=%d store=%d result=%u lost=%u dropped=%u\n",
                owner,v[Serial],airTime(v,ThreadLo),v[Function],v[Flags],v[Shape],v[FcCount],v[FcId],v[Stage],
                airTime(v,QueryLo),airTime(v,BeginLo),airTime(v,EndLo),airTime(v,DoneLo),
                v[Key0],v[Key1],v[Key2],v[Key3],v[HasKey],
                int32_t(v[Pack]),int32_t(v[Disk]),int32_t(v[Recheck]),int32_t(v[Compile]),
                int32_t(v[Store]),v[Result],v[Lost],__atomic_load_n(&airQueue.lost,__ATOMIC_RELAXED));
        }
    }
    {
        using namespace erhai_detail;
        // Save only the first 128 exact specialization records. A single
        // repeated row per round survives rollover even after a long idle.
        struct Recipe { uint32_t owner,words[Width]; };
        static Recipe history[128];
        static unsigned kept,repeat;
        auto emit=[&](const Recipe &q){
            const uint32_t *v=q.words;
            char hex[201];
            const auto *bytes=reinterpret_cast<const uint8_t *>(v+4);
            for(unsigned j=0;j<100;++j) {
                hex[j*2]="0123456789abcdef"[bytes[j]>>4];
                hex[j*2+1]="0123456789abcdef"[bytes[j]&15];
            }
            hex[200]=0;
            length+=snprintf(buf+length,capacity-unsigned(length),
                "[erhai qc] pid=%u seq=%u flags=%x fn=%08x fcid=%08x dropped=%u data=%s\n",
                q.owner,v[0],v[1],v[2],v[3],__atomic_load_n(&qcQueue.lost,__ATOMIC_RELAXED),hex);
        };
        for(unsigned j=0;j<16 && room() && capacity-unsigned(length)>=384;++j) {
            Recipe q{};
            q.owner=qcQueue.take(q.words);
            if(!q.owner)break;
            if(kept<128)history[kept++]=q;
            emit(q);
        }
        if(kept && room() && capacity-unsigned(length)>=384) {
            emit(history[repeat]);repeat=(repeat+1)%kept;
        }
    }
    const auto settings=int(__atomic_load_n(&erhai_app_gpu[0][0],__ATOMIC_ACQUIRE));
    erhai_desktop_tick(flip[1],native_touch_hid_reports,settings);
    if (room()) length+=erhai_ui_details(buf+length,capacity-unsigned(length),settings);
    return length;
}
