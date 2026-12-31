// SPDX-License-Identifier: BSD-2-Clause-Patent
// Replay the v15 compact temperature telemetry, without synthesizing skin readings.
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <cstdint>
#include "ThermalEnvelope.h"
#include "Governor.h"
#include <algorithm>

using namespace sm8750thermal;
using namespace sm8750thermal::envelope;

constexpr uint32_t perf[] = {384000,556800,748800,960000,1152000,1363200,1555200,1785600,
    1996800,2227200,2400000,2745600,2918400,3072000,3321600,3532800};
constexpr uint32_t prime[] = {1017600,1209600,1401600,1689600,1958400,2246400,2438400,2649600,
    2841600,3072000,3283200,3513600,3801600,4089600,4204800,4320000};
constexpr uint32_t bin2[] = {160000,222000,342000,389000,443000,525000,607000,
    660000,734000,832000,900000,967000,1050000,1100000};

static scmi::Domain domain(const uint32_t (&khz)[16]) {
    scmi::Domain dom{};
    dom.canSet=true;
    dom.count=16;
    for (unsigned i=0;i<16;i++) {
        dom.levels[i].khz=khz[i];
        dom.levels[i].key=i;
    }
    return dom;
}

struct Snapshot { int ms, perf, prime, gpu, xo; };
// Log 0000000081137938, t=boot log seconds, all temperatures in mC.
// Executable fixtures contain no system identifiers or raw log contents.
static constexpr Snapshot history[] = {
    {133,54400,55400,52100,48294},
    {60961,104200,105800,86900,59708},
    {121906,89900,103900,86900,63179},
    {182863,102700,98100,91500,66606},
    {243774,103500,102700,91100,67839},
    {304673,90700,104300,92600,64444},
    {365688,80300,78300,80300,68168},
    {426610,81400,78700,81400,67878},
    {487514,69500,68200,70200,61783},
    {548419,78700,91100,69900,60660},
    {609324,89900,103100,73700,59110}
};

static void expect(Limits v, Stage stage, uint32_t p, uint32_t q, uint32_t g) {
    auto d0=domain(perf), d1=domain(prime);
    assert(v.stage==stage && v.cpu[0]==p && v.cpu[1]==q && v.gpu==g);
    assert(perf[v.cpuLevel(0,d0)]==p && prime[v.cpuLevel(1,d1)]==q);
    assert(v.gpuKhz(bin2,14)==g && v.gpuKhz(nullptr,0)==g);
    assert(v.gpuKhz(bin2,3)<=342000 && v.gpuKhz(bin2,3)<=g);
    // A pending touch or scheduler rise must recheck the live ceiling
    // at the MMIO commit, even if the hot poll came after the request.
    for (unsigned i=0;i<2;i++) {
        auto &dom=i?d1:d0;
        governor::SchedutilDomain ds{};
        ds.maxLevel=v.cpuLevel(i,dom);
        ds.nextLevel=15;
        ds.lastUpdate=40;
        ds.downRateLimitAbs=5000;
        uint32_t word=15;
        scmi::FastChannel fc{}; fc.chan=&word;
        int result=ds.commitFast(fc,dom,15,[]{return 41;},governor::FastRequest::Clamp);
        assert(result==int(ds.maxLevel) && word==ds.maxLevel);
        assert(ds.commitFast(fc,dom,15,[]{return 6000;},governor::FastRequest::RiseOnly)<0);
        assert(word==ds.maxLevel);
    }
}

static void replay() {
    Zones continuous;
    int i=0;
    for (auto s:history) {
        Zones single;
        auto apply=[&](Zones &zone) {
            zone.board(s.ms,s.xo,Zones::missing);
            return zone.update(s.ms,s.perf,s.prime,s.gpu,false,false,true);
        };
        auto v=apply(single), held=apply(continuous);
        // v15 did not report the skin channel. Row 0 is Fair due to
        // this absent input, not due to the 48.294 C XO observation.
        if (i==0 || i==8) expect(v,Stage::Fair,2400000,2438400,734000);
        else if (i==6) expect(v,Stage::Serious,960000,1209600,342000);
        else if (i==7 || i==9) expect(v,Stage::Serious,1363200,1689600,443000);
        else expect(v,Stage::Critical,384000,1017600,160000);
        if (i) expect(held,Stage::Critical,384000,1017600,160000);
        assert(v.stage!=Stage::Nominal);
        std::printf("%d,%d,%d,%d,%d,%u,%u,%u,%u,%u\n",s.ms,s.perf,s.prime,s.gpu,s.xo,
                    v.cpu[0],v.cpu[1],v.gpu,unsigned(v.stage),unsigned(held.stage));
        ++i;
    }
    assert(i==11);
}

// v16: 18 temperature observations, 87 two-second frequency log slots.
// The latter do not contain 87 independent ADC conversions.
struct BoardSample { unsigned ms; int c0, c1, gpu, xo, skin; };
static constexpr BoardSample normal[] = {
    {128,47100,46500,46300,42394,42903},
    {10274,52500,54600,52500,44192,45429},
    {15338,53200,55800,52900,44789,46063},
    {20403,52900,54600,53200,45179,46362},
    {30542,53600,55400,53600,45606,46819},
    {40693,56700,58900,55600,46377,47793},
    {50845,56300,57000,55600,46798,48225},
    {60996,57100,59700,56300,47007,48667},
    {71136,57900,60100,57100,47272,48986},
    {81292,57100,59700,56300,47370,48963},
    {91444,57100,59300,56700,47459,48971},
    {101595,62100,62000,62500,47948,49810},
    {111748,59800,60500,59000,48263,49996},
    {121900,61000,61600,61000,48638,50375},
    {132048,61400,62000,61400,48797,50440},
    {142189,61000,61200,60600,49129,50769},
    {152342,60200,61200,59400,49325,50944},
    {162495,60600,61200,60600,49302,50832},
};

static void replayNormal() {
    static_assert(sizeof(normal)/sizeof(*normal)==18);
    Zones direct{}, aligned{};
    BoardSample peak{};
    auto check=[](Zones &zone, unsigned ms, BoardSample t) {
        zone.board(ms,t.xo,t.skin);
        expect(zone.update(ms,t.c0,t.c1,t.gpu,false,false,false),
               Stage::Nominal,2918400,3072000,967000);
        expect(zone.update(ms,t.c0,t.c1,t.gpu,false,false,true),
               Stage::Nominal,2918400,3513600,967000);
    };
    for (const auto &t:normal) {
        check(direct,t.ms,t);
        peak.c0=std::max(peak.c0,t.c0);
        peak.c1=std::max(peak.c1,t.c1);
        peak.gpu=std::max(peak.gpu,t.gpu);
        peak.xo=std::max(peak.xo,t.xo);
        peak.skin=std::max(peak.skin,t.skin);
    }
    check(direct,normal[17].ms,peak);
    // Explicit hold-last replay, seeded by the first reading at 128 ms.
    // These are test inputs only. Production rejects stale ADC data.
    unsigned j=0;
    for (unsigned i=0;i<87;i++) {
        const unsigned ms=i?2000*i:normal[0].ms;
        while (j+1<18 && normal[j+1].ms<=ms) ++j;
        check(aligned,ms,normal[j]);
    }
    assert(j==17);
    std::fputs("v16 Nominal: 18/18 direct, 87/87 aligned slots, independent peak envelope OK\n",stderr);
}

static void steps() {
    using S=Stage;
    // Every threshold, exact release boundary and strict crossing below it.
    constexpr int trips[4][4]={{80000,86000,90000,93000},{76000,82000,86000,89000},
                               {58000,62000,66000,68000},{58000,62000,65000,68000}};
    constexpr int hyst[4][4]={{6000,6000,6000,6000},{5000,5000,5000,5000},
                              {4000,5000,5000,5000},{4000,4000,4000,4000}};
    constexpr Limits target[]={{{2918400,3513600},967000,S::Nominal},
        {{2400000,2438400},734000,S::Fair},{{1996800,1958400},525000,S::Serious},
        {{1363200,1689600},443000,S::Serious},{{960000,1209600},342000,S::Serious}};
    for (unsigned d=0;d<4;d++) {
        Zones zone{};
        auto step=[&](int t,unsigned band) {
            int mc[4]={55000,48000,46000,47000};
            mc[d]=t;
            zone.board(100,mc[2],mc[3]);
            const auto v=zone.update(100,55000,mc[0],mc[1],false,false,true);
            const auto &e=target[band];
            expect(v,e.stage,e.cpu[0],e.cpu[1],e.gpu);
        };
        for (unsigned b=0;b<4;b++) {
            step(trips[d][b]-1,b);
            step(trips[d][b],b+1);
        }
        for (int b=3;b>=0;b--) {
            int release=trips[d][b]-hyst[d][b];
            step(release,b+1);
            step(release-1,b);
        }
    }
    Zones z{};
    auto sample=[&](int cpu=55000,int gpu=48000,int xo=36000,int skin=32000,bool burst=false) {
        z.board(100,xo,skin);
        return z.update(100,55000,cpu,gpu,false,false,burst);
    };
    expect(sample(75000,50000,50000,51000),S::Nominal,2918400,3072000,967000);
    expect(sample(80000,50000,55000,51000,true),S::Fair,2400000,2438400,734000);
    expect(sample(90000),S::Serious,1363200,1689600,443000);
    expect(sample(55000,52000,36000,90000),S::Serious,960000,1209600,342000);
    expect(sample(55000,52000,36000,Zones::missing),S::Serious,960000,1209600,342000);
    expect(sample(55000,52000,Zones::missing,32000),S::Serious,1996800,1958400,525000);
    expect(sample(55000,52000,Zones::missing,Zones::missing),S::Serious,384000,1017600,160000);
    sample();
    expect(z.update(2601,55000,55000,48000,false,false,true),S::Serious,384000,1017600,160000);
    sample();
    expect(z.update(200,55000,55000,48000,true,false,true),S::Serious,384000,1017600,160000);
    expect(sample(Zones::missing),S::Serious,384000,1017600,160000);
    expect(sample(95999,91999,71999),S::Serious,960000,1209600,342000);
    expect(sample(96000),S::Critical,384000,1017600,160000);
    assert(sample().stage==S::Critical);
    z={}; assert(sample(55000,92000).stage==S::Critical);
    z={}; assert(sample(55000,52000,72000).stage==S::Critical);
    z={}; sample(); assert(z.update(100,55000,55000,52000,false,true,true).stage==S::Critical);
    z={}; sample(); assert(z.update(100,96000,55000,52000,false,false,true).stage==S::Critical);
}

int main() {
    steps();
    replayNormal();
    std::puts("ms,cpu0_mc,cpu1_mc,gpu_mc,xo_mc,perf_khz,prime_khz,gpu_khz,stage,latched");
    replay();
}
