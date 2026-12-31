// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run the display fence and latch waits away from the IOMFB command gate.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include "ErhaiFlipPolicy.h"
#include "Sm8750DpuFlipClient.h"
#include "DpuFlipKernel.h"

extern "C" bool erhai_gpu_prefix(uint32_t *,uint32_t *,uint32_t *);
extern "C" void erhai_gpu_wait_until(uint32_t,uint64_t);
extern "C" void adreno830_dcvs_fence_deadline(uint32_t,uint64_t);
extern "C" uint32_t erhai_deadline_boosts;
extern "C" volatile uint32_t native_touch_hid_reports;
extern "C" void erhai_live_submit(uint64_t);
extern "C" {
volatile int32_t sm8750_dpu_stage = 0;
}
namespace sm8750dpu {
bool erhaiDpuServing();
uint32_t erhaiDpuPresent(Sm8750DpuFlipRequest &);
}

namespace {
using Done = bool (*)(OSObject *, uint64_t, bool, IOMemoryDescriptor *);
struct Work {
    OSObject *owner;
    OSObject *surface;
    IOMemoryDescriptor *memory;
    uint64_t ticket;
    Done complete;
    erhai_flip::Layout layout;
    erhai_flip::Fence fence;
    uint32_t reports;
};
Work queued{};
IOLock *flipQueueLock;
bool showing;
uint32_t lastLayout[7], categories[unsigned(erhai_flip::Reason::Count)];
uint32_t eligibleFrames, flips, fallbacks, lateFences, lastResult, lastLatch, lastWork, incompatible;

uint32_t pendingFrames, waitBins[8], misses[5], maxWaitUs;
uint64_t lastOffer;   // serialized by flipQueueLock
uint32_t lastHid,offerBins[4],longReady,longPresent;
struct GapSlot {
    uint32_t gate,seq,delta,hid,ready,present;
    uint64_t at;
};
GapSlot gapSlots[16]{};
uint32_t gapSeq,lastReportedHid;
uint64_t lastOfferedNs;

uint64_t nowNs() {
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return ns;
}

bool ready(const erhai_flip::Fence &f) {
    using namespace erhai_flip;
    const auto rc=producerReady(f,erhai_gpu_prefix,erhai_gpu_wait_until,nowNs);
    if (rc!=Readiness::Ready) {
        __atomic_fetch_add(&misses[unsigned(rc)],1u,__ATOMIC_RELAXED);
        return false;
    }
    if (f.pending) {
        const uint64_t ns=nowNs()-f.start;
        __atomic_fetch_add(&waitBins[waitBucket(ns)],1u,__ATOMIC_RELAXED);
        // Only the display worker writes this high-water mark.
        if (ns/1000>__atomic_load_n(&maxWaitUs,__ATOMIC_RELAXED))
            __atomic_store_n(&maxWaitUs,uint32_t(ns/1000),__ATOMIC_RELAXED);
    }
    return true;
}

void restore() {
    Sm8750DpuFlipRequest boot{};
    boot.size = sizeof boot;
    boot.version = kSm8750DpuFlipVersion;
    sm8750dpu::erhaiDpuPresent(boot);
    __atomic_store_n(&showing, false, __ATOMIC_RELEASE);
}

void run(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "ErhaiFlip");
    for (;;) {
        IOLockLock(flipQueueLock);
        while (!queued.owner) IOLockSleep(flipQueueLock, &queued, THREAD_UNINT);
        const Work w = queued;
        queued = {};
        IOLockUnlock(flipQueueLock);
        bool success = false;
        if (w.surface && sm8750dpu::erhaiDpuServing()) {
            if (ready(w.fence)) {
                Sm8750DpuFlipRequest req{};
                req.size = sizeof req;
                req.version = kSm8750DpuFlipVersion;
                req.surface = w.surface;
                req.memory = w.memory;
                erhai_flip::apply(req, w.layout);
                const auto start=nowNs();
                if (start>=w.fence.start && start-w.fence.start>=2*erhai_flip::kFrameNs)
                    __atomic_fetch_add(&longReady,1u,__ATOMIC_RELAXED);
                const auto result = sm8750dpu::erhaiDpuPresent(req);
                const auto end=nowNs();
                if (end-start>=2*erhai_flip::kFrameNs)
                    __atomic_fetch_add(&longPresent,1u,__ATOMIC_RELAXED);
                // Align the *preceding* submission gap to BoAlloc in the same
                // monotonic domain. Do not attribute it to the new frame's wait.
                const auto deltaHid=w.reports-lastReportedHid;
                if (erhai_flip::offerClass(lastOfferedNs,w.fence.start,deltaHid)>1) {
                    auto &row=gapSlots[(++gapSeq)%16];
                    if (!__atomic_exchange_n(&row.gate,1u,__ATOMIC_ACQUIRE)) {
                        row.seq=gapSeq;row.at=w.fence.start/1000;
                        row.delta=uint32_t((w.fence.start-lastOfferedNs)/1000);
                        row.hid=deltaHid;
                        row.ready=uint32_t((start-w.fence.start)/1000);
                        row.present=uint32_t((end-start)/1000);
                        __atomic_store_n(&row.gate,0u,__ATOMIC_RELEASE);
                    }
                }
                lastOfferedNs=w.fence.start;
                lastReportedHid=w.reports;
                __atomic_store_n(&lastResult, result, __ATOMIC_RELAXED);
                __atomic_store_n(&lastLatch, req.latchUs, __ATOMIC_RELAXED);
                __atomic_store_n(&lastWork, req.workUs, __ATOMIC_RELAXED);
                success = result == kSm8750DpuFlipShown;
            } else {
                __atomic_fetch_add(&lateFences, 1u, __ATOMIC_RELAXED);
            }
        }
        if (success) {
            __atomic_fetch_add(&flips, 1u, __ATOMIC_RELAXED);
            __atomic_store_n(&showing, true, __ATOMIC_RELEASE);
        } else {
            __atomic_fetch_add(&fallbacks, 1u, __ATOMIC_RELAXED);
            restore();
        }
        // If a timeout cancelled the queued head, never retire its successor.
        if (!w.complete(w.owner, w.ticket, success, w.memory) && success) restore();
        if (w.memory) w.memory->release();
        if (w.surface) w.surface->release();
        w.owner->release();
    }
}
}

extern "C" bool erhai_dpu_worker_start() {
    flipQueueLock = IOLockAlloc();
    if (!flipQueueLock) return false;
    thread_t thread = nullptr;
    if (kernel_thread_start(run, nullptr, &thread) != KERN_SUCCESS) {
        IOLockFree(flipQueueLock);
        flipQueueLock = nullptr;
        return false;
    }
    thread_deallocate(thread);
    return true;
}

extern "C" bool erhai_dpu_submit(OSObject *owner, OSObject *surface, IOMemoryDescriptor *memory,
                                  uint64_t ticket, Done done, const erhai_flip::Layout *layout) {
    using namespace erhai_flip;
    if (!layout || layout->reason>=Reason::Count) return false;
    const auto &l=*layout;
    __atomic_fetch_add(&categories[unsigned(l.reason)],1u,__ATOMIC_RELAXED);
    if (surface) {
        const uint32_t fields[] = {l.format, l.planes, uint32_t(l.width), uint32_t(l.height),
                                   uint32_t(l.stride), uint32_t(l.allocation), unsigned(l.reason)};
        for (unsigned i=0;i<7;++i) __atomic_store_n(&lastLayout[i],fields[i],__ATOMIC_RELAXED);
    }
    if (l.reason!=Reason::Ready || !memory) {surface=nullptr;memory=nullptr;}
    if (surface) __atomic_fetch_add(&eligibleFrames, 1u, __ATOMIC_RELAXED);
    else __atomic_fetch_add(&incompatible, 1u, __ATOMIC_RELAXED);
    if (!sm8750dpu::erhaiDpuServing() || !owner || !done || !flipQueueLock) return false;
    if (!surface && !__atomic_load_n(&showing, __ATOMIC_ACQUIRE)) return false;
    IOLockLock(flipQueueLock);
    if (queued.owner) { IOLockUnlock(flipQueueLock); return false; }
    owner->retain();
    if (surface) surface->retain();
    if (memory) memory->retain();
    Fence prefix{};
    if (surface) {
        prefix=capture(nowNs(),erhai_gpu_prefix);
        const auto hid=__atomic_load_n(&native_touch_hid_reports,__ATOMIC_RELAXED);
        const auto bin=offerClass(lastOffer,prefix.start,hid-lastHid);
        if (bin) __atomic_fetch_add(&offerBins[bin-1],1u,__ATOMIC_RELAXED);
        lastOffer=prefix.start;
        erhai_live_submit(prefix.start);
        lastHid=hid;
        if (prefix.pending) {
            __atomic_fetch_add(&pendingFrames,1u,__ATOMIC_RELAXED);
            adreno830_dcvs_fence_deadline(prefix.target,prefix.start+kFrameNs);
        }
    }
    queued = {owner, surface, memory, ticket, done, l, prefix, lastHid};
    IOLockWakeup(flipQueueLock, &queued, false);
    IOLockUnlock(flipQueueLock);
    return true;
}

extern "C" void erhai_dpu_stats(uint32_t v[9]) {
    const uint32_t *counters[] = {&eligibleFrames, &flips, &fallbacks, &lateFences, &lastResult,
                                  &lastLatch, &lastWork, &incompatible};
    for (unsigned i = 0; i < 8; ++i) v[i] = __atomic_load_n(counters[i], __ATOMIC_RELAXED);
    v[8] = sm8750dpu::erhaiDpuServing();
}

extern "C" int erhai_frame_snapshot(char *buf, unsigned capacity) {
    using namespace erhai_flip;
    uint32_t v[7];
    for (unsigned i=0;i<7;++i) v[i]=__atomic_load_n(&lastLayout[i],__ATOMIC_RELAXED);
    auto n=[](Reason r){return __atomic_load_n(&categories[unsigned(r)],__ATOMIC_RELAXED);};
    return snprintf(buf,capacity,
        "[erhai frame] format=%x planes=%u size=%ux%u stride=%u bytes=%u reason=%u blank=%u crop=%u half=%u "
        "bad_fmt=%u planes_bad=%u size_bad=%u stride_bad=%u bounds=%u bypass=%u\n",
        v[0],v[1],v[2],v[3],v[4],v[5],v[6],n(Reason::Blank),n(Reason::Crop),n(Reason::Half),
        n(Reason::Format),n(Reason::Planes),n(Reason::Size),n(Reason::Stride),n(Reason::Bounds),n(Reason::Bypass));
}

extern "C" int erhai_fence_snapshot(char *buf, unsigned capacity) {
    auto read=[](uint32_t &n){return __atomic_load_n(&n,__ATOMIC_RELAXED);};
    int offset=snprintf(buf,capacity,
        "[erhai fence] pending=%u ready_us_bins=%u/%u/%u/%u/%u/%u/%u/%u max_us=%u invalid=%u reset=%u timeout=%u interrupted=%u boosts=%u\n"
        "[erhai cadence] offers=%u/%u/%u/%u ready2=%u present2=%u\n",
        read(pendingFrames),read(waitBins[0]),read(waitBins[1]),read(waitBins[2]),read(waitBins[3]),
        read(waitBins[4]),read(waitBins[5]),read(waitBins[6]),read(waitBins[7]),read(maxWaitUs),
        read(misses[1]),read(misses[2]),read(misses[3]),read(misses[4]),read(erhai_deadline_boosts),
        read(offerBins[0]),read(offerBins[1]),read(offerBins[2]),read(offerBins[3]),read(longReady),read(longPresent));
    for (auto &row:gapSlots) {
        if (offset<=0 || unsigned(offset)>=capacity) break;
        if (__atomic_exchange_n(&row.gate,1u,__ATOMIC_ACQUIRE)) continue;
        const auto seq=row.seq,delta=row.delta,hid=row.hid,readyUs=row.ready,presentUs=row.present;
        const auto at=row.at;
        __atomic_store_n(&row.gate,0u,__ATOMIC_RELEASE);
        if (seq) offset+=snprintf(buf+offset,capacity-unsigned(offset),
            "[erhai gap] seq=%u at_us=%llu delta=%u hid=%u ready=%u present=%u\n",
            seq,at,delta,hid,readyUs,presentUs);
    }
    return offset;
}
