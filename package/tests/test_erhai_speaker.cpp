// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build with the real output curve, and the audio host's IOKit test doubles.
#include <cassert>
#include <initializer_list>
#include <cstdint>
#include "ErhaiSpeaker.h"
#include "AudioDriverHost.h"
#include "AudioControl.h"
#include "AudioSequence.h"

static void testShutdown() {
    // Exercise the production reverse plan with a delayed I2C completion.
    for(int held:{0,1}) {
        unsigned count=0, calls=0;
        ArSpeakerPlan plan{};
        ar_speaker_defaults(&plan);
        plan.owner=&calls;
        plan.amps_off=[](void *ctx)->int {
            return ++*static_cast<unsigned *>(ctx)==1 ? ArLocalPending : 0;
        };
        const auto *steps=ar_speaker_steps_held(held,held,&count);
        ArSeq seq{};
        ar_seq_init(&seq,steps,count,AR_PORT_APM,AR_PORT_PRM,0x1000,&plan);
        seq.done=count;
        seq.state=ArSeqUp;
        uint8_t pkt[1024]{};
        ar_seq_stop(&seq);
        assert(!ar_seq_next(&seq,pkt,sizeof pkt) && calls==1 && seq.state==ArSeqUnwinding);
        assert(ar_seq_next(&seq,pkt,sizeof pkt) && calls==2 && seq.pending_opcode==AR_OP_GRAPH_STOP);
    }
}

static void testZtsSlew() {
    using namespace erhai_sound;
    static_assert(RingFrames == 4800 && SafetyOffsetFrames == 1200);
    static_assert(RingFrames % 480 == 0 && RingFrames * 3 / 8 >= 1024);

    // 24 MHz host (scaled timebase): slew must stay inactive.
    ZtsSlew host24{};
    host24.configure(24000000ULL, 48000ULL);
    assert(!host24.active);
    const uint64_t t0 = 500000000ULL;
    assert(host24.startHost(t0) == t0);
    for (unsigned w = 1; w <= 6; ++w)
        assert(host24.nextWrapHost(t0 + uint64_t(w) * RingFrames * 500ULL) ==
               t0 + uint64_t(w) * RingFrames * 500ULL);

    // 19.2 MHz SM8750 host (400 ticks/frame vs CoreAudio's 500 ticks/frame).
    ZtsSlew host19{};
    host19.configure(19200000ULL, 48000ULL);
    assert(host19.active);
    assert(host19.startHost(100ULL) == 0ULL); // underflow guard
    for (unsigned session = 0; session < 2; ++session) {
        host19.reset();
        uint64_t prev = host19.startHost(t0);
        assert(prev == t0 - 1500ULL * 400ULL && prev < t0);
        const uint64_t expectedTpf[] = {470ULL, 440ULL, 415ULL, 400ULL, 400ULL};
        uint64_t prevTpf = 500ULL;
        for (unsigned w = 1; w <= 5; ++w) {
            const uint64_t realHost = t0 + uint64_t(w) * RingFrames * 400ULL;
            const uint64_t pub = host19.nextWrapHost(realHost);
            assert(pub <= realHost); // never publish a future ZTS
            if (w >= ZtsSlew::Steps) assert(pub == realHost);
            const uint64_t delta = pub - prev;
            assert(delta % RingFrames == 0);
            const uint64_t tpf = delta / RingFrames;
            assert(tpf == expectedTpf[w - 1]);
            // Every per-wrap rate step stays strictly under 7% (well inside CoreAudio's ZTS gate).
            assert((prevTpf - tpf) * 100ULL < prevTpf * 7ULL);
            prev = pub;
            prevTpf = tpf;
        }
    }

    // Replay a 24 MHz CoreAudio HAL client against a 19.2 MHz ADSP consumer across IO sizes.
    auto replay = [](unsigned ringFrames, unsigned safety, bool enableSlew, unsigned ioFrames) -> bool {
        ZtsSlew s{};
        if (enableSlew) s.configure(19200000ULL, 48000ULL);
        const uint64_t base = 10000000ULL;
        uint64_t prevZtsS = 0, prevZtsH = s.startHost(base);
        uint64_t halZtsS = prevZtsS, halZtsH = prevZtsH;
        uint64_t halTpf = 500ULL; // CoreAudio hardcoded 24 MHz / 48 kHz
        uint64_t halWake = base + 3ULL * 19200ULL;
        uint64_t halNow0 = halZtsS + (halWake - halZtsH) / halTpf;
        uint64_t halCursor = halNow0 + safety;
        const uint64_t firstAudio = halCursor;
        uint64_t writtenEnd = halCursor;
        for (unsigned p = 1; p <= 150; ++p) {
            const uint64_t tP = base + uint64_t(p) * 480ULL * 400ULL;
            const uint64_t pacedNow = uint64_t(p - 1) * 480ULL;
            while (halWake <= tP) {
                if (halCursor < pacedNow) return false;
                if (halCursor + ioFrames - pacedNow > ringFrames) return false;
                halCursor += ioFrames;
                if (halCursor > writtenEnd) writtenEnd = halCursor;
                const uint64_t nextWakeSample = halCursor - safety;
                const uint64_t target = halZtsH + (nextWakeSample - halZtsS) * halTpf;
                halWake = target > halWake + 1920ULL ? target : halWake + 1920ULL;
            }
            const uint64_t readEnd = uint64_t(p) * 480ULL;
            if (readEnd > firstAudio && readEnd > writtenEnd) return false;
            if (pacedNow / ringFrames != readEnd / ringFrames) {
                const uint64_t newS = (readEnd / ringFrames) * ringFrames;
                const uint64_t realH = base + newS * 400ULL;
                const uint64_t newH = s.nextWrapHost(realH);
                const uint64_t measTpf = (newH - prevZtsH) / (newS - prevZtsS);
                prevZtsS = newS; prevZtsH = newH;
                const uint64_t diff = measTpf > halTpf ? measTpf - halTpf : halTpf - measTpf;
                if (diff * 100ULL > halTpf * 10ULL) return false;
                halTpf = measTpf;
                halZtsS = newS; halZtsH = newH;
            }
        }
        return halTpf == 400ULL;
    };
    for (unsigned io : {256u, 512u, 1024u}) {
        assert(replay(RingFrames, SafetyOffsetFrames, true, io));
        assert(!replay(7680u, 480u, false, io)); // old un-slewed 19.2 MHz contract fails
    }
}

int main() {
    using namespace erhai_sound;
    static_assert(InitialVolume==56 && RampFrames==480 && MaxGain==32767);
    static_assert(MaxGain==ERHAI_OUTPUT_VOLUME_Q15_ONE);
    assert(gain(InitialVolume,false)==1568);
    for (unsigned a=0;a<4;a++) for (unsigned b=0;b<32;b++)
        assert(enabled(a,b)==(a==2 && b==12));
    unsigned last=0;
    for(unsigned i=0; i<=100; ++i){
        unsigned v=gain(i,false);
        assert((v==0)==(i==0) && v<=MaxGain && gain(i,true)==0);
        assert(!i || v>last);
        assert(v==unsigned(erhai_output_volume_q15(int(i))));
        // Exhaust the S16 domain against a wider reference at every HAL level.
        for(int pcm=INT16_MIN;pcm<=INT16_MAX;++pcm) {
            const int64_t expected=int64_t(pcm)*v/MaxGain;
            assert(erhai_output_scale_sample(int16_t(pcm),int32_t(v))==expected);
        }
        assert(sm8750_audio_control_decode(0,1,i)==int(i));
        assert(sm8750_audio_control_decode(0,2,i)==(i<=1?int(i):-1));
        last=v;
    }
    assert(gain(100,false)==MaxGain && gain(UINT32_MAX,false)==MaxGain);
    assert(sm8750_audio_control_decode(0,1,101)==-1);
    assert(sm8750_audio_control_decode(0,1,UINT64_MAX)==-1);
    for(int i=INT16_MIN;i<=INT16_MAX;++i) {
        assert(erhai_output_scale_sample(int16_t(i),MaxGain)==i);
        assert(erhai_output_scale_sample(int16_t(i),INT32_MAX)==i);
        assert(erhai_output_scale_sample(int16_t(i),INT32_MIN)==0);
        assert(erhai_output_scale_sample(int16_t(i),gain(100,true))==0);
    }
    testShutdown();
    testZtsSlew();
    PrimeGate gate{};
    assert(!gate.canRelease(true));
    for(int channel:{0,1}) {
        gate.begin(4);
        for(unsigned slot:{1u,0u,2u,2u,4u,19u}) {
            gate.returned(slot);
            assert(!gate.canRelease(true));
        }
        gate.returned(3);
        assert(!gate.canRelease(false) && gate.canRelease(true));
        Ramp cold{};
        for(unsigned i=0;i<960;++i) {
            const int16_t dither=int16_t((int(i%5))-2); // -2..+2 LSB CoreAudio TPDF dither
            assert(!cold.stepFrame(MaxGain,dither,int16_t(-dither)));
            assert(!cold.current && !cold.frame && !cold.goal);
        }
        for(unsigned i=1;i<=RampFrames;++i) {
            int16_t sample=i==17?0:(i==18?1:(channel?INT16_MIN:INT16_MAX));
            const unsigned q=cold.stepFrame(MaxGain,channel?0:sample,channel?sample:0);
            assert(q==MaxGain*i/RampFrames && (i==480)==(q==MaxGain));
        }
        assert(!cold.stepFrame(0,INT16_MAX,0));
        assert(!cold.stepFrame(MaxGain,0,0) && !cold.goal);
    }
    Ramp r;
    constexpr unsigned limit=(MaxGain+RampFrames-1)/RampFrames;
    auto fade=[&](unsigned request,unsigned target) {
        const auto origin=r.current;
        for(unsigned n=1;n<=RampFrames;++n) {
            const auto prev=r.current;
            const auto next=r.step(request);
            const auto expected=(uint64_t(origin)*(RampFrames-n)+uint64_t(target)*n)/RampFrames;
            assert(next==expected && next<=MaxGain);
            assert(next<=prev+limit && prev<=next+limit);
        }
        assert(r.current==target && r.step(request)==target);
    };
    const auto initial=gain(InitialVolume,false);
    fade(initial,initial);
    fade(UINT32_MAX,MaxGain);
    fade(initial,initial);
    for(unsigned n=0;n<120;++n) r.step(MaxGain);
    fade(gain(1,false),gain(1,false));
    assert(r.step(0)==0);
    fade(MaxGain,MaxGain);
    assert(r.step(gain(100,true))==0);
    fade(MaxGain,MaxGain);
    r={};
    fade(MaxGain,MaxGain);
    assert(mask(6)==63 && parked(0x4103) && parked(0x6103));
    for(auto flag:{1u,2u,0x100u,0x4000u}) assert(!parked(0x4103u ^ flag));
    for (auto kind:{DriverHost::Absent,DriverHost::False,DriverHost::True,DriverHost::String}) {
        for (auto platform:{false,true}) {
            MockTask task{kind,platform};
            assert(audioDriverHost(&task).allowed()==(kind==DriverHost::True && platform));
        }
    }
    assert(!gOutstanding);
}
