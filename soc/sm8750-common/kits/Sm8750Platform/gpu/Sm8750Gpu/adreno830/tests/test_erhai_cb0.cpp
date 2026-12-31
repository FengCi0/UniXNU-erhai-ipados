/* SPDX-License-Identifier: MIT */
/* Erhai CB0 startup under a simulated limit on physically contiguous memory.
 * host-test: A830Smmu.cpp NativeAdrenoSmmuContext.cpp NativeAdrenoGmuContext.cpp NativeAdrenoGpuContext.cpp NativeAdrenoVm.cpp NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp */
#include "XnuMemoryFixture.h"
#include "A830SmmuModel.h"
#include "NativeAdrenoGpuContext.h"
#include <cassert>
#include <cstring>

extern "C" { extern volatile uint32_t erhai_cb0_step, erhai_cb0_pages; }
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *state) {
    assert(state);
    *state={};
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMaintainOwnedPages(void *p,size_t n,NativeAdrenoCacheOperation) {
    return p && n?kIOReturnSuccess:kIOReturnBadArgument;
}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *s,size_t n,bool) {
    return s && n?kIOReturnSuccess:kIOReturnBadArgument;
}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *s,size_t n,uint32_t *reset) {
    return s && n && reset?kIOReturnSuccess:kIOReturnBadArgument;
}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t p,size_t n,NativeAdrenoCacheOperation) {
    return p && n?kIOReturnSuccess:kIOReturnBadArgument;
}

static A830SmmuModel model;
static std::vector<size_t> requests;
static constexpr size_t MiB=1u<<20;
// Optional large comparison, same scattered pages and IOVAs in both modes.
// This reproduces a possible v2 refusal. The device did not log its subreason.
static void pressure(NativeAdrenoGpuContext &gpu) {
    constexpr unsigned n=63;
    constexpr size_t bytes=16*MiB;
    fixture.mode=ScatterUnlessContiguous;
    std::vector<NativeAdrenoMemory> bo(n);
    uint64_t handles[n]{};
    unsigned accepted=0;
    for(unsigned i=0;i<n;++i) {
        assert(bo[i].allocate(bytes,36,false,bytes)==kIOReturnSuccess);
        assert(bo[i].spanCount()==bytes/4096);
        NativeAdrenoVmRefusal r{};
        const uint64_t va=0x10000000ull+uint64_t(i%9)*128*MiB+(i/9)*bytes;
        const auto status=gpu.vm()->mapClient(&bo[i],va,3,0,2,&handles[i],
            NativeAdrenoVmRenderReserveObjects,NativeAdrenoVmRenderReserveSpans,&r);
        if(status) {
            assert(!gpu.paged() && i==55 && status==kIOReturnNoResources);
            assert(r.why==NativeAdrenoVmWhyReserveSpans && !handles[i] && !bo[i].deviceReferences());
            assert(!bo[i].release());
            break;
        }
        ++accepted;
    }
    assert(accepted==(gpu.paged()?n:55u));
    assert(!gpu.vm()->poisoned());
    while(accepted) {
        --accepted;
        assert(!gpu.vm()->unmap(handles[accepted]));
        assert(!bo[accepted].release());
    }
    assert(gpu.vm()->objectCount()==GpuBufferCount);
    fixture.mode=Contiguous;
}
static void run(unsigned limit,bool success,bool paged=false,bool stress=false) {
    Adreno830Status status{};
    A830SmmuHostPlatform host;
    model.boot(639);
    A830Smmu smmu;
    assert(smmu.init(A830SmmuBoardConfig(model,host,&status))==kIOReturnSuccess);
    assert(smmu.survey(nullptr)==kIOReturnSuccess && smmu.releaseCacheLock()==kIOReturnSuccess);
    assert(smmu.clearGlobalFault()==kIOReturnSuccess && smmu.resetBank(0)==kIOReturnSuccess);
    NativeAdrenoGpuContext gpu;
    NativeAdrenoGmuContextReport report{};
    NativeAdrenoGpuContextConfig config{smmu.programmer(),0,1,smmu.gpuStream().slot,
        smmu.lpacStream().slot,0,1,0,16,256,true};
    config.paged=paged;
    if(paged) {config.cap_bytes=4096ull*MiB;config.reserve_bytes=1536ull*MiB;}
    requests.clear();
    fixture.contiguous_limit=limit*MiB;
    fixture.allocation_hook=[](unsigned options,size_t bytes) {
        if(options&kIOMemoryPhysicallyContiguous)requests.push_back(bytes);
    };
    auto result=gpu.bringUp(config,nullptr,&report);
    if(stress) {assert(!result && gpu.vm());pressure(gpu);}
    if(paged) {
        assert(!result && gpu.ready() && gpu.vm() && !gpu.poolMib());
        assert(report.streams==2 && erhai_cb0_step==12);
        assert(std::find(requests.begin(),requests.end(),256*MiB)==requests.end());
        NativeAdrenoVmPagedStats s{};
        gpu.vm()->pagedStats(&s);
        assert(s.paged && !s.poisoned && s.table_pages && s.table_cap==32833);
        assert(s.cap==4096ull*MiB && s.reserve==1536ull*MiB && s.records==GpuBufferCount);
        assert(!model.aborts && !model.violations && smmu.releaseAll()==kIOReturnSuccess);
        return;
    }
    assert(requests.size()>=2 && requests[0]==8209*4096 && requests[1]==2053*4096);
    if(!success) {
        assert(requests.size()==2 && result==kIOReturnNoMemory && !gpu.ready());
        assert(report.step==NativeAdrenoGpuContext::Allocate && erhai_cb0_step==3 && erhai_cb0_pages==2053);
    } else {
        assert(result==kIOReturnSuccess && gpu.ready() && report.table_pages==2053);
        assert(gpu.apertureBytes()==GpuApertureBytes && erhai_cb0_step==12);
        const auto firstPool=std::find(requests.begin(),requests.end(),256*MiB);
        assert(firstPool!=requests.end() && firstPool-requests.begin()>=3+GpuBufferCount);
        assert(requests.back()==16*MiB && gpu.poolMib()==16);
    }
    assert(!model.aborts && !model.violations && smmu.releaseAll()==kIOReturnSuccess);
}

int main(int argc,char **argv) {
    if(argc==2 && !std::strcmp(argv[1],"--pressure")) {
        run(16,true,true,true);
        run(16,true,false,true);
        std::puts("PASS: nine VA regions of seven scattered BOs, static ReserveSpans on #56, paged accepted 63/63 and released all");
        return 0;
    }
    run(4,false);
    run(16,true,true);
    run(16,true);
    std::puts("PASS: Erhai CB0 paged mode with no pool, mandatory table failure, 16-to-4 GiB aperture fallback, CP buffers before optional BO pool");
}
