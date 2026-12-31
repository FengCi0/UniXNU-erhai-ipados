// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <cstring>
#include "ErhaiGpuBoard.h"
#include "NativeAdrenoFirmware.h"
#include "NativeAdrenoABI.h"
#include "ErhaiMetalTrace.h"
#include "ErhaiRendererAccess.h"

namespace {
const char *requested;
uint32_t stop;
bool readArg(const char *name, uint32_t *v) {
    if (requested && !strcmp(name, requested)) {
        *v = stop;
        return true;
    }
    return false;
}
}

int main() {
    {
        using namespace ErhaiRendererAccess;
        for(uint32_t type=0;type<65536;++type) {
            const bool expected=type==0x4147 || type==0x4148;
            assert(decide("backboardd",true,"com.apple.backboardd",true,type)==
                   (expected?Decision::Renderer:Decision::Deny));
            assert(decide("backboardd",false,identity,true,type)==Decision::Deny);
            assert(decide("backboardd",true,"com.apple.backboardd.extra",true,type)==Decision::Deny);
            assert(decide("backboardd",true,"com.apple.SpringBoard",true,type)==Decision::Deny);
            assert(decide("backboardd",true,nullptr,true,type)==Decision::Deny);
            assert(decide("backboardd",true,identity,false,type)==Decision::Deny);
            const auto ordinary=type==gpu ? Decision::Standard : Decision::Deny;
            assert(decide("SpringBoard",true,"com.apple.SpringBoard",true,type)==ordinary);
            assert(decide("backboarddX",true,identity,true,type)==ordinary);
            assert(decide("Example",false,"org.example.app",true,type)==ordinary);
            assert(decide("widget",false,nullptr,true,type)==Decision::Deny);
            assert(decide("Example",false,"org.example.app",false,type)==Decision::Deny);
        }
        assert(decide(nullptr,true,identity,true,gpu)==Decision::Deny);
        assert(decide(process,true,identity,true,0x10004147)==Decision::Deny);
        assert(decide(process,true,identity,true,0x10004148)==Decision::Deny);
        puts("PASS A830 service: 65536 types, signed app rendering, task ownership and compositor-only scanout");
    }
    ErhaiMetalTrace trace{};
    assert(!trace.lookup(11, "backboardd", true, false));
    trace.enabled=1;
    for(unsigned i=2; i<ErhaiMetalTrace::count; ++i)
        assert(trace.lookup(20+i,"client",false,false)==&trace.rows[i]);
    assert(!trace.lookup(85,"overflow",false,false));
    auto *sb=trace.lookup(90,"SpringBoard",false,true);
    auto *bb=trace.lookup(11,"backboardd",true,false);
    assert(sb==&trace.rows[1] && bb==&trace.rows[0]);
    assert(trace.lookup(11,"backboardd",true,false)==bb);
    assert(!trace.lookup(91,"backboardd",false,false));
    assert(bb->published && bb->renderer && !sb->renderer);
    bb->marker(3);
    bb->marker(0x10e0);
    bb->marker(0x2000);
    sb->marker(5);
    sb->method(3,0);
    bb->marker(0x32c2);
    assert(!bb->failure);
    bb->marker(0x4101);
    bb->method(1,1);
    assert(bb->failure==0x101e00002c2ULL && bb->stage==3);
    assert(sb->stage==5 && sb->calls==1 && sb->selector==3 && !sb->failure);
    sb->method(19,0xe00002bc);
    sb->method(8,0);
    assert(sb->failure==0x413e00002bcULL && sb->selector==8 && sb->calls==3);
    puts("PASS isolated Metal progress and first errors, renderer reservation and disabled trace");
    ErhaiMetalTrace denied{};
    denied.enabled=1;
    // The label can match even when the process fails the platform predicate.
    auto *notPlatform=denied.lookup(99,"backboardd",false,false,
        {true,false,true,"com.apple.backboardd"});
    assert(notPlatform==denied.rows && notPlatform->match && !notPlatform->platform);
    assert(!notPlatform->renderer && !strcmp(notPlatform->identifier,"com.apple.backboardd"));
    assert(!notPlatform->gpu.user && !notPlatform->handoff.user);
    notPlatform->marker(13);
    notPlatform->gpu.verdict(2,0,0);
    notPlatform->marker(14);
    notPlatform->marker(0x5101);
    notPlatform->method(3,0);
    notPlatform->marker(0x500d);
    notPlatform->marker(0x5102);
    assert(notPlatform->gpu.user==2 && notPlatform->afterMap==13 && notPlatform->methods==8);
    assert(notPlatform->statusMap==1 && notPlatform->cpuMap==1);
    notPlatform->fail(0x111,0xe00002c2);
    notPlatform->marker(6);
    assert(notPlatform->handoff.user==1 && notPlatform->handoff.driver==0);
    notPlatform->handoff.verdict(5,0,0xfeedfeed);
    notPlatform->fail(0x301,0xe00002c1);
    assert(notPlatform->handoff.user==3 && notPlatform->handoff.driver==5);
    assert(notPlatform->handoff.result==0xe00002c1 && notPlatform->handoff.resolver==0xfeedfeed);
    assert(notPlatform->ioError==0x111e00002c2ULL && notPlatform->handoffError==0x301e00002c1ULL);
    bb->marker(6);
    bb->handoff.verdict(2,0,0);
    bb->marker(7);
    bb->marker(30);
    assert(bb->handoff.user==2 && bb->handoff.driver==2 && !bb->handoff.result && bb->stage==30);
    puts("PASS independent platform and ID flags, first post-map call, 4147 and 4148 outcomes");
    ErhaiMetalRow hint{},hold{},badPriority{};
    hint.method(NativeAdrenoMethodSetPriority,0xe00002c7,8);
    assert(!hint.failure && hint.priorityHint==0xe00002c7 && hint.calls==1);
    hint.method(19,0xe00002c2,4080);
    assert(hint.failure==0x413e00002c2ULL && hint.calls==2);
    hold.method(17,0xe00002c7,16);
    assert(hold.failure==0x411e00002c7ULL && !hold.priorityHint);
    badPriority.method(NativeAdrenoMethodSetPriority,0xe00002c2,8);
    assert(badPriority.failure==0x411e00002c2ULL && !badPriority.priorityHint);
    puts("PASS unsupported FIFO priority hint preserved separately, DisplayHold and invalid requests still reported");
    bb->marker(0x5103);
    sb->marker(0x5104);
    assert(bb->queueMode==2 && sb->queueMode==1 && bb->stage==30 && sb->stage==5);
    ErhaiFrameStats timings{};
    timings.record(0,0,100);
    timings.record(0,110,100);
    assert(!timings.summary().n);
    timings.record(0,500,1500);
    auto summary=timings.summary();
    assert(summary.n==1 && !summary.gaps && summary.service95==1);
    for(unsigned i=1;i<=120;++i) {
        // Insert in descending order. Exactly six samples exceed the p95.
        uint64_t finish=1000000ull*i;
        timings.record(finish-uint64_t(121-i)*1000,finish-(i<7?21000u:4000u),finish);
    }
    summary=timings.summary();
    assert(summary.n==120 && summary.gaps==120 && summary.gap95==114 && summary.maxGap==120);
    assert(summary.service95==4 && summary.over33==87);
    for(unsigned i=0;i<120;++i)timings.record(1,32000,33001);
    summary=timings.summary();
    assert(summary.n==120 && summary.gap95==33 && !summary.over33 && summary.service95==2);
    timings.record(1,99999999,100000000);
    assert(timings.summary().maxGap==65535 && timings.summary().over33==1);
    assert(ErhaiFrameStats::milliseconds(UINT64_MAX)==65535u);
    puts("PASS queue marker, 120-frame rollover, p95, first gap, 33 ms boundary and idle gap saturation");
    using namespace erhai_gpu;
    Adreno830Board b{};
    fillBoard(&b, 16ULL << 30);
    assert(b.magic==Adreno830BoardMagic && b.version==Adreno830BoardVersion);
    assert(b.chip_id==0x44050001 && supportedSoc(618) && supportedSoc(639) && !supportedSoc(0));
    assert(b.gpu.phys==0x3d00000 && b.smmu.phys==0x3da0000 && b.gmu.phys==0x3d37000);
    assert(b.irq_gpu==332 && b.irq_hfi==336 && b.irq_gmu==337);
    assert(b.sid_gpu==0 && b.sid_lpac==1 && b.sid_gmu==5);
    assert(b.cb_gpu==0 && b.cb_gmu==2 && b.smmu_actlr==0x32b);
    assert(b.highest_bank_bit==16 && b.ubwc_mode==5 && b.min_access_length==32);
    assert(b.pool_mib==1536 && poolMiB(6ULL<<30)==1024 && poolMiB(3ULL<<30)==512);
    assert(b.ddr_levels==12 && b.cnoc_levels[1]==100 && b.gmu_khz[1]==650000);
    const unsigned counts[]={11,14,14,14,14,15};
    for(unsigned i=0; i<6; ++i) {
        assert(b.level_count[i]==counts[i] && b.initial_level[i]<counts[i]);
        for(unsigned j=1;j<counts[i];++j) {
            // C.34 bin 0xdd repeats its last 1050 MHz OPP. Sm8750GpuLevelsSelect
            // collapses this exact pair when producing the GMU table.
            if (i==1 && j==13) {
                assert(b.levels[i][j].khz==1050000 && b.levels[i][j].vlvl==0x1a0);
                assert(!memcmp(&b.levels[i][j-1], &b.levels[i][j], sizeof(Adreno830Level)));
            } else assert(b.levels[i][j-1].khz<b.levels[i][j].khz);
        }
    }
    const unsigned sizes[]={88896,111892,25340,12088};
    for(unsigned i=0;i<4;++i) {
        Adreno830Firmware f{};
        const auto *pin=NativeAdrenoFirmware::pin(i);
        assert(pin && !strcmp(kFiles[i].name,pin->name) && pin->bytes==sizes[i]);
        assert(!bindImage(f,i,nullptr,sizes[i]));
        assert(!bindImage(f,i,pin->sha256,sizes[i]-1));
        assert(bindImage(f,i,pin->sha256,sizes[i]) && f.length==sizes[i]);
        assert(!memcmp(f.sha256,pin->sha256,sizeof f.sha256));
    }
    Arguments args{1,readArg};
    requested="sm8750-gpu-stop";stop=9;
    Adreno830ParseKnobs(&b,knob,&args);
    assert(b.knobs.stop==0);
    args.level=5;
    for (stop=0;stop<=10;++stop) {
        Adreno830ParseKnobs(&b,knob,&args);
        assert(b.knobs.stop==stop);
    }
    requested=nullptr;
    Adreno830ParseKnobs(&b,knob,&args);
    assert(b.knobs.stop==Adreno830StopNever && b.knobs.irq && b.knobs.acd && b.knobs.speedbin);
    requested="gpu-dcvs";stop=0;
    Adreno830ParseKnobs(&b,knob,&args);
    assert(!b.knobs.dcvs);
    requested="sm8750-gpu-trace";stop=1;
    Adreno830ParseKnobs(&b,knob,&args);
    assert(b.knobs.trace==1);
    requested="sm8750-gpu-pool";stop=256;
    Adreno830ParseKnobs(&b,knob,&args);
    assert(b.pool_mib==256 && (b.flags&Adreno830BoardFlagPool) && b.knobs.va==16);
    puts("PASS 256 MiB diagnostic BO pool leaves the GPU aperture unchanged");
    std::puts("PASS Erhai Stage 3B: OPD2413 windows, 6 bins, IRQ/SID, BO limits, 4 firmware pins, S0..10 switches");
}
