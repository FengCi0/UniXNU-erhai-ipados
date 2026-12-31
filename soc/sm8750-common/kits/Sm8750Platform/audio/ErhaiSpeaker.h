// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#ifdef ERHAI_IPADOS27
#include "OutputVolume.h"
#include <stdint.h>
namespace erhai_sound {
// Use the OPD2413 output curve up to unity. Never add gain to the
// electrical calibration loaded by the six AW88261 channel profiles.
constexpr unsigned InitialVolume=56, MaxGain=ERHAI_OUTPUT_VOLUME_Q15_ONE, RampFrames=480;
constexpr int16_t RampNoiseFloor=2; // ignore +/-2 LSB (-84 dBFS) CoreAudio TPDF dither before real onset
// Stock iPadOS 27 (24A446) CoreAudio hardcodes a 24 MHz host clock (500 ticks/frame at 48 kHz),
// while SM8750 runs an unscaled 19.2 MHz counter (400 ticks/frame, -20%). A 4800-frame (100 ms,
// 10 x 480-frame ADSP periods) ring with 1200-frame (25 ms) safety offset and a 3-wrap ZTS startup
// slew steps CoreAudio from 500 -> 470 -> 440 -> 415 -> 400 ticks/frame (every step <= 6.4%,
// never in the future, zero steady-state lag from wrap 3 onward).
constexpr unsigned RingFrames=4800, SafetyOffsetFrames=1200;
constexpr uint64_t SlewDetectThresholdHz=22000000ULL;
static_assert(MaxGain == 32767 && MaxGain <= UINT32_MAX / RampFrames);
inline unsigned gain(unsigned volume, bool mute) {
    if (mute || !volume) return 0;
    return volume >= ERHAI_OUTPUT_VOLUME_STEPS ? MaxGain : unsigned(erhai_output_volume_q15(int(volume)));
}
struct Ramp {
    unsigned current=0, origin=0, goal=0, frame=0;
    unsigned stepFrame(unsigned target, int16_t left, int16_t right) {
        // Silence (or +/-2 LSB CoreAudio dither) may precede real audio by many HAL pulls.
        // Once armed, advance across zero crossings. Mute rearms the fade.
        if (!goal && left>=-RampNoiseFloor && left<=RampNoiseFloor &&
            right>=-RampNoiseFloor && right<=RampNoiseFloor) return 0;
        return step(target);
    }
    unsigned step(unsigned target) {
        if (!target) {
            *this = {};
            return 0;
        }
        if (target>MaxGain) target=MaxGain;
        if (target!=goal) {
            origin=current;
            goal=target;
            frame=0;
        }
        // A full 10 ms fade even at the default level. A new gesture
        // starts at the last applied gain. Mute above is immediate.
        if (frame<RampFrames && current!=goal) {
            ++frame;
            current=(origin*(RampFrames-frame)+goal*frame)/RampFrames;
        }
        return current;
    }
};
// 3-wrap zero-timestamp startup slew for unscaled 19.2 MHz hosts.
// Lag frames {1500, 660, 180} correspond to cumulative advances {840, 1320, 1500}
// over a 4800-frame ring (exact proportional match to {716, 1126, 1280} over 4096).
struct ZtsSlew {
    static constexpr unsigned Steps=3;
    static constexpr unsigned LagFrames[Steps]={1500, 660, 180};
    bool active=false;
    unsigned wrap=0;
    uint64_t lagTicks[Steps]={};
    void configure(uint64_t ticksPerSecond, uint64_t sampleRate) {
        active = ticksPerSecond>0 && sampleRate>0 && ticksPerSecond<SlewDetectThresholdHz;
        wrap = 0;
        for (unsigned i=0; i<Steps; ++i)
            lagTicks[i] = active ? (uint64_t(LagFrames[i])*ticksPerSecond)/sampleRate : 0;
    }
    void reset() { wrap = 0; }
    uint64_t startHost(uint64_t realHost) const {
        if (!active) return realHost;
        return realHost>lagTicks[0] ? realHost-lagTicks[0] : 0;
    }
    uint64_t nextWrapHost(uint64_t realHost) {
        if (wrap<Steps) ++wrap;
        if (!active || wrap>=Steps) return realHost;
        const uint64_t lag=lagTicks[wrap];
        return realHost>lag ? realHost-lag : 0;
    }
};
// The pump starts at slot zero. A later refill completing out of order
// must not stand in for one of the silent buffers from the first batch.
struct PrimeGate {
    unsigned waiting=~0u;
    void begin(unsigned depth) { waiting=(1u<<depth)-1; }
    void returned(unsigned slot) { if(slot<32) waiting &= ~(1u<<slot); }
    bool canRelease(bool active) const { return active && !waiting; }
};
enum Word : unsigned {
    Launch, Family, Published, Firmware, RpmhResult, Handover, Irq, Domain,
    Pmic, PmicRx, Link, Spf, Sequence, SeqError, Handle, Starts, Stops, Submitted,
    Completed, Mixed, Peak, Volume, Mute, Controls, AudClient, OpenError, Opens,
    ClientPid, StatusMemory, RingMemory, StartIO, StopIO, StartRC, UnknownSelector,
    Identified, Configured, Powered, LastError, Muted, OffError, StreamBank,
    ZtsSlewActive, ZtsWraps, Words
};
extern uint32_t metrics[Words];
inline void store(Word w,uint32_t v){__atomic_store_n(metrics+w,v,__ATOMIC_RELAXED);}
inline void store(Word w,int v){store(w,uint32_t(v));}
inline void inc(Word w,uint32_t delta=1){__atomic_fetch_add(metrics+w,delta,__ATOMIC_RELAXED);}
inline uint32_t read(Word w){return __atomic_load_n(metrics+w,__ATOMIC_RELAXED);}
inline void peak(unsigned v){
    // Only the single playback worker produces PCM.
    if(v>read(Peak)) store(Peak,v);
}
// SYSCTRL bits 14/8 mute, bits 1/0 power down the amplifier and chip.
inline bool parked(unsigned ctrl){return (ctrl & 0x4103u)==0x4103u;}
inline unsigned mask(unsigned n){return (1u<<n)-1u;}
inline bool enabled(unsigned adsp,unsigned audio){return adsp==2 && audio==12;}
}
#endif
