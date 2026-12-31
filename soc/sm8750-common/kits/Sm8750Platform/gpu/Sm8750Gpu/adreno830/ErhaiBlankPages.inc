// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by NativeAdrenoMemory.cpp in the board kernel only.
#include <kern/clock.h>
extern "C" uint32_t memorystatus_available_pages;
extern "C" int memorystatus_vm_pressure_level;

#if defined(ERHAI_IPADOS27) && !defined(ADRENO830_HOST_TEST)
extern "C" void erhai_diag_bo(uint64_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
#endif

namespace erhai_bo {
namespace {
IOLock *gate;
Reserve reserve{};
IOBufferMemoryDescriptor *blank[MaxSlots]{};

bool safe() {
    return Reserve::room(__atomic_load_n(&memorystatus_available_pages,__ATOMIC_RELAXED),
                uint32_t(__atomic_load_n(&memorystatus_vm_pressure_level,__ATOMIC_RELAXED)));
}

void fillWorker(void *context,wait_result_t) {
    auto *lock=static_cast<IOLock *>(context);
    (void)wireApplyPriority(NativeAdrenoWirePriorityKernel);
    IOLockLock(lock);
    for (;;) {
        const int i=reserve.next(NativeAdrenoP0bNow(),safe());
        if (i<0) {
            if (!reserve.pending()) IOLockSleep(lock,&reserve,THREAD_UNINT);
            else {
                uint64_t limit=0;
                clock_interval_to_deadline(250,kMillisecondScale,&limit);
                IOLockSleepDeadline(lock,&reserve,limit,THREAD_UNINT);
            }
            continue;
        }
        if (reserve.slots[i].state==Releasing) {
            IOBufferMemoryDescriptor *entry=blank[i];
            IOLockUnlock(lock);
            const bool retired=entry && entry->complete()==kIOReturnSuccess;
            if (retired) entry->release();
            IOLockLock(lock);
            if (retired) blank[i]=nullptr;
            reserve.released(unsigned(i),retired);
            continue;
        }
        const size_t bytes=size_t(reserve.slots[i].bytes);
        IOLockUnlock(lock);
        // Stay out of the current animation. Only one background fill may
        // run. It never joins the foreground parallel wiring queue.
        IOSleep(60);
        const IOOptionBits options=static_cast<IOOptionBits>(kIODirectionInOut)|
            static_cast<IOOptionBits>(kIOMemoryMapperNone)|kIOMemoryPageable|kIOMapWriteCombineCache;
        IOBufferMemoryDescriptor *entry=safe()?
            IOBufferMemoryDescriptor::inTaskWithOptions(nullptr,options,bytes,4096):nullptr;
        if (entry && entry->prepare()!=kIOReturnSuccess) {entry->release();entry=nullptr;}
        IOLockLock(lock);
        blank[i]=entry;
        reserve.filled(unsigned(i),NativeAdrenoP0bNow(),entry!=nullptr);
        // A concurrent pressure transition makes take() refuse the entry
        // and next() drain it, including one that just finished wiring.
    }
}
}

void startReserve() {
    if (__atomic_load_n(&gate,__ATOMIC_ACQUIRE)) return;
    IOLock *lock=IOLockAlloc();
    if (!lock) return;
    thread_t t=nullptr;
    if (kernel_thread_start(fillWorker,lock,&t)!=KERN_SUCCESS) {IOLockFree(lock);return;}
    thread_deallocate(t);
    // The built-in board probe calls us once after successful publication.
    __atomic_store_n(&gate,lock,__ATOMIC_RELEASE);
}

IOBufferMemoryDescriptor *takeBlank(uint32_t role,size_t bytes,uint64_t now) {
    auto *lock=__atomic_load_n(&gate,__ATOMIC_ACQUIRE);
    if (!lock || !Reserve::eligible(role,bytes) || !IOLockTryLock(lock)) return nullptr;
    const int i=reserve.take(role,bytes,now,safe());
    IOBufferMemoryDescriptor *entry=nullptr;
    if (i>=0) {entry=blank[i];blank[i]=nullptr;}
    IOLockUnlock(lock);
    return entry;
}

void observe(const Timing &t,size_t bytes,uint64_t begin,uint64_t end) {
    trace.append(t,bytes,begin,end);
#if defined(ERHAI_IPADOS27) && !defined(ADRENO830_HOST_TEST)
    if (begin && end>=begin && (bytes>=MiB || end-begin>=4000))
        erhai_diag_bo(begin,uint32_t(bytes>>10),t.descriptor,t.wire,t.cache,t.lock,t.spans,us(begin,end));
#endif
    if (!begin || end<begin || (t.source!=Fresh && end-begin<4000) ||
        !Reserve::eligible(t.role,bytes)) return;
    auto *lock=__atomic_load_n(&gate,__ATOMIC_ACQUIRE);
    if (!lock || !IOLockTryLock(lock)) return;
    if (reserve.requestBlank(t.role,bytes,end,safe())) IOLockWakeup(lock,&reserve,false);
    IOLockUnlock(lock);
}

bool snapshot(Counters &c) {
    auto *lock=__atomic_load_n(&gate,__ATOMIC_ACQUIRE);
    if (!lock || !IOLockTryLock(lock)) return false;
    c={reserve.requests,reserve.hits,reserve.skips,reserve.failures,reserve.drops,uint32_t(reserve.bytes>>10)};
    IOLockUnlock(lock);
    return true;
}
}
