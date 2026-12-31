// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <thread>
#include "ErhaiWarmFixture.h"
#include "prepared-memory.cpp"

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) {*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *,size_t,NativeAdrenoCacheOperation){std::abort();}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *,size_t,bool){std::abort();}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *,size_t,uint32_t *){std::abort();}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t,size_t,NativeAdrenoCacheOperation){std::abort();}

static uint64_t now=1000;
static uint64_t clockUs(){return now++;}
static void step() {
    assert(worker);
    try {worker(context,0);assert(false);} catch(Slept&) {}
}
int main() {
    using namespace erhai_bo;
    native_adreno_p0b_now_us=clockUs;
    fixture.mode=ScatterUnlessContiguous;
    failStart=true; startReserve();assert(!worker);
    failStart=false;startReserve();
    Timing t{Compositor,63};
    auto ask=[&](size_t n){observe(t,n,now,now+5400);now+=5400;step();};
    Counters stats{};
    ask(32*MiB);
    assert(snapshot(stats)&&stats.requests==1&&stats.kib==32768);
    assert(!takeBlank(Home,16*MiB,now));
    assert(!takeBlank(Other,32*MiB,now));
    assert(!takeBlank(Icons,32*MiB,now));
    assert(fixture.prepared==1 && fixture.live.size()==1);
    NativeAdrenoMemory m;
    volatile uint32_t cancel=1;m.setCancel(&cancel);
    assert(m.allocateUser(32*MiB,40,32*MiB,true,&t)==kIOReturnAborted);
    assert(snapshot(stats) && stats.hits==0);
    m.setCancel(nullptr);
    for(unsigned i=0;i<5;i++) {
        if(i)ask(32*MiB);
        const auto before=fixture.prepared;
        const auto start=std::chrono::steady_clock::now();
        assert(!m.allocateUser(32*MiB,40,32*MiB,true,&t));
        const auto elapsed=std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now()-start).count();
        assert(t.source==Fresh && !t.wire && t.spans==8192 && fixture.prepared==before);
        assert(m.partCount()==1 && m.writeCombined() && m.unmapped() && m.bytes()==32*MiB);
        auto *entry=m.retainVmCpuDescriptor();
        assert(entry && entry->write_combined && entry->vm_object);
        auto *d=reinterpret_cast<unsigned char *>(entry->raw);
        for(size_t off=0;off<32*MiB;off+=4096)assert(d[off]==0);
        d[0]=0xa5; entry->release();
        assert(!takeBlank(Compositor,32*MiB,now));
        assert(!m.release() && fixture.live.empty() && fixture.metadata.empty());
        printf("fresh 32 MiB %lld us, no prepare in caller, 8192 verified pages\n",(long long)elapsed);
    }
    ask(64*MiB); ask(32*MiB); ask(16*MiB);
    assert(snapshot(stats) && stats.kib==96*1024 && fixture.live.size()==2);
    memorystatus_vm_pressure_level=1;
    assert(!takeBlank(Home,32*MiB,now));
    step();assert(snapshot(stats) && !stats.kib && stats.drops==2 && fixture.live.empty());
    memorystatus_vm_pressure_level=0;
    memorystatus_available_pages=32768;
    ask(32*MiB);assert(fixture.live.empty());memorystatus_available_pages=600000;
    ask(32*MiB);now+=LifetimeUs+1;step();assert(fixture.live.empty());
    fixture.prepare_fail=true;ask(32*MiB);
    assert(snapshot(stats)&&stats.failed==1&&!stats.kib&&fixture.live.empty());
    fixture.prepare_fail=false;
    // Recheck PA and metadata even after an off-thread prepare.
    ask(32*MiB);fixture.mode=HighPhysical;
    assert(m.allocateUser(32*MiB,40,32*MiB,true,&t)!=kIOReturnSuccess);
    assert(fixture.live.empty());fixture.mode=ScatterUnlessContiguous;
    ask(32*MiB);fixture.metadata_fail=true;
    assert(m.allocateUser(32*MiB,40,32*MiB,true,&t)!=kIOReturnSuccess);
    assert(fixture.live.empty());fixture.metadata_fail=false;
    native_adreno_wire_workers=3;
    Timing split{Home,30};
    assert(!m.allocateUser(4*MiB,40,4*MiB,true,&split));
    assert(split.source==Split && split.parts==4 && m.partsView() && split.spans==1024);
    assert(!m.release() && fixture.multi_live==0 && fixture.live.empty());
    fixture.prepare_fail=true;
    assert(m.allocateUser(4*MiB,40,4*MiB,true,&split)!=kIOReturnSuccess);
    assert(!m.backed() && fixture.live.empty());
    fixture.prepare_fail=false;
    // No two owners can take the same unpublished entry.
    ask(16*MiB);IOBufferMemoryDescriptor *got[12]{};
    std::thread threads[12];
    for(unsigned j=0;j<12;j++)threads[j]=std::thread([&,j]{got[j]=takeBlank(Home,16*MiB,now);});
    for(auto &th:threads)th.join();
    unsigned owners=0;
    for(auto *p:got)if(p){++owners;assert(!p->complete());p->release();}
    assert(owners==1&&fixture.live.empty());
    const auto totals=NativeAdrenoMemory::backingTotals();
    assert(!totals.unmapped && totals.allocs==totals.frees);
    puts("PASS parallel, one-shot ownership, pressure, expiry, cancellation, PA and failure checks");
}
