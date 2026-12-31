/* SPDX-License-Identifier: MIT */
/* host-test: A830Dcvs.cpp A830PowerState.cpp A830Recovery.cpp platform/sm8750/Sm8750Tsens.c */
#include "A830PowerFakes.h"
#include "../../../erhai/ErhaiGpuInputs.h"
#include <cstring>
#include <initializer_list>

static const Adreno830Level boardLevels[]=SM8750_GPU_BIN2_LEVELS;
static const uint32_t boardDdr[]=SM8750_GPU_DDR_KBPS;
static const A830DcvsTable bin2={boardLevels,SM8750_GPU_BIN2_COUNT,boardDdr,SM8750_GPU_DDR_KBPS_COUNT};

extern "C" { extern uint32_t erhai_dcvs_inputs, erhai_dcvs_touch_mhz, erhai_deadline_boosts; }

static A830PowerState power;
static A830Recovery recovery;
static A830Dcvs governor;

static void advance(unsigned ms) {
    gEnv.now+=uint64_t(ms)*1000000;
    governor.serviceTick(gEnv.now);
}
static void start(A830DcvsConfig cfg,const A830DcvsTable &table) {
    resetAll();
    gQueuePower=&power;
    CHECK(power.init(A830PowerConfig{},gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    CHECK(recovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&power)==kIOReturnSuccess);
    power.start(cfg.initialLevel,cfg.initialBus);
    CHECK(governor.init(cfg,table,gIo,gPowerEnv,gDcvsOps,&power,&recovery,nullptr)==kIOReturnSuccess);
    CHECK(governor.start()==kIOReturnSuccess);
    for(unsigned i=0;i<100;++i)advance(16);
    CHECK(governor.level()==governor.floorLevel());
}

int main(int argc,char **argv) {
    const bool board=argc==2 && !std::strcmp(argv[1],"--bin2");
    const uint32_t burstMhz=board?967u:900u;
    sm8750_gpu_input_boost(); // no governor has been published yet
    A830DcvsConfig cfg{};
    A830ErhaiInteractive(cfg);
    CHECK(cfg.initialTouchMs==320 && cfg.initialTouchKhz==967000 && cfg.touchHoldMs==350);
    start(cfg,board?bin2:kTable);
#ifdef ERHAI_IPADOS27
    CHECK(governor.khz(governor.ceiling())==160000);
    adreno830_dcvs_set_ceiling(734000);
    advance(1);
    CHECK(governor.khz(governor.ceiling())==342000); // ACD is off
    adreno830_dcvs_set_ceiling(0); // Exercise the independent raw DCVS contract below.
    advance(1);
#endif
    const unsigned wakes=gEnv.wakes;
    sm8750_gpu_input_boost();
    CHECK(gEnv.wakes>wakes);
    advance(1);
    CHECK(erhai_dcvs_inputs==1 && governor.stats().touchBoosts==1);
    std::printf("input transition phase=%u governor=%u kHz acknowledged=%u MHz ceiling=%u failures=%u\n",
                unsigned(power.phase()),governor.khz(governor.level()),erhai_dcvs_touch_mhz,
                unsigned(governor.ceiling()),governor.stats().voteFailures);
    // In the fixture 342 MHz is the highest level without ACD. Verify both
    // that ceiling and the normal board path after the GMU accepts ACD.
    CHECK(governor.level()==governor.ceiling() && erhai_dcvs_touch_mhz==342);
    governor.setAcd(true);
    advance(1);
    CHECK(erhai_dcvs_touch_mhz==burstMhz && governor.khz(governor.level())==burstMhz*1000);
    // The generic table ends at 900 MHz. Bin 2 must select the actual 967 MHz OPP.
    std::printf("burst %u MHz at %u ms\n",erhai_dcvs_touch_mhz,cfg.initialTouchMs);
    advance(178);
    CHECK(erhai_dcvs_touch_mhz==burstMhz);
    advance(140);
    CHECK(erhai_dcvs_touch_mhz==burstMhz);
    advance(2);
    CHECK(erhai_dcvs_touch_mhz==734);
    advance(10);
    sm8750_gpu_input_boost();
    advance(1);
    CHECK(erhai_dcvs_inputs==2 && governor.stats().touchBoosts==1);
    advance(349);
    CHECK(governor.khz(governor.level())==734000);
    advance(2);
    CHECK(governor.level()==governor.floorLevel());
    // A pre-existing temporary cap must still win over the touch request.
    governor.requestBoost(160000,200,500000);
    sm8750_gpu_input_boost();
    advance(1);
    CHECK(governor.level()==governor.ceiling() && governor.khz(governor.level())<=500000);
    CHECK(erhai_dcvs_touch_mhz==governor.khz(governor.level())/1000);
    // The board thermal ceiling is independent of temporary QoS caps.
    advance(350);
    adreno830_dcvs_set_ceiling(342000);
    sm8750_gpu_input_boost();
    advance(1);
    CHECK(governor.externalCeiling() && governor.khz(governor.ceiling())==342000);
    CHECK(erhai_dcvs_touch_mhz==342 && governor.khz(governor.level())==342000);
    adreno830_dcvs_set_ceiling(0);
    advance(1);
    CHECK(!governor.externalCeiling() && erhai_dcvs_touch_mhz==burstMhz);
    advance(351);
    CHECK(governor.level()==governor.floorLevel());
    // Same display fence ahead of a deadline, retired early and late.
    const auto baseline=governor.stats().deadlineBoosts;
    gOps.retired=0;
    adreno830_dcvs_fence_deadline(1,gEnv.now+8333333);
    advance(4);
    CHECK(!governor.deadlineBoostActive(gEnv.now));
    gOps.retired=1;
    advance(5);
    CHECK(governor.stats().deadlineBoosts==baseline);
    adreno830_dcvs_set_ceiling(342000);
    adreno830_dcvs_fence_deadline(2,gEnv.now+8333333);
    advance(5);
    CHECK(!governor.deadlineBoostActive(gEnv.now));
    advance(1);
    CHECK(governor.deadlineBoostActive(gEnv.now));
    CHECK(erhai_deadline_boosts==baseline+1 && governor.khz(governor.level())<=342000);
    gOps.retired=2;
    advance(51);
    CHECK(!governor.deadlineBoostActive(gEnv.now));
    adreno830_dcvs_set_ceiling(0);
#ifdef ERHAI_IPADOS27
    for (unsigned cap : {1100000u, 967000u, 734000u, 525000u, 443000u, 342000u, 160000u}) {
        adreno830_dcvs_set_ceiling(cap);
        sm8750_gpu_input_boost();
        advance(2);
        const auto max = cap > 967000u ? 967000u : cap;
        CHECK(governor.khz(governor.ceiling()) <= max);
        CHECK(governor.khz(governor.level()) <= max);
    }
#endif
    std::puts("PASS: Erhai touch and producer deadline, early completion, 50 ms boost, thermal ceiling and idle");
}
