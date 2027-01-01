// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "ErhaiUsbProtocol.h"
#if defined(ERHAI_USB_REMOTE)
namespace erhai_usb {
// Only the existing USB owner services this state. No display lock may
// survive capture(), and a second frame never queues behind the first.
struct Preview {
    FramePermit permit;
    unsigned scale, bytes, offset, attempts;
    uint64_t deadline, earliest, quietSince, retryAt;
    uint32_t observedGeneration;
    bool touching;
    uint32_t frames, gestures, aborted, unstable;
    bool busy() const { return scale || touching || offset<bytes; }

    template<class IO> void stop(IO &io) {
        io.enableInput(false);
        if (touching) io.cancel();
        if (busy()) ++aborted;
        touching=false;
        scale=bytes=offset=attempts=0;
        deadline=earliest=quietSince=retryAt=0;
        observedGeneration=0;
        permit.revoke();
        io.dispose();
    }
    template<class IO> bool start(IO &io,const RemoteRequest &r,uint64_t now) {
        if (busy() || !io.visible()) return false;
        if (r.scale) {
            permit.revoke();
            if (!bodyBytes(r.scale)) return false;
            scale=r.scale;
            deadline=now+2400;
            earliest=now;
            attempts=0;
            return true;
        }
        const Gesture &g=r.gesture;
        if (!permit.consume(g.token,now,io.reports()) || !io.idle()) return false;
        io.enableInput(true);
        if (!io.touch(g)) {io.enableInput(false);return false;}
        touching=true;
        deadline=now+g.ms+750;
        return true;
    }
    template<class IO> void run(IO &io,Session &session,uint64_t now) {
        if (!busy()) {
            if (permit.value && (!io.visible() || now<permit.when || now-permit.when>=frameLifetimeMs))
                permit.revoke();
            return;
        }
        if (!io.visible() || now>=deadline) {
            stop(io);session.fail(now);return;
        }
        if (touching) {
            const int state=io.touchState();
            if (state>0) return;
            if (state<0) {stop(io);session.fail(now);return;}
            touching=false;io.enableInput(false);
            ++gestures;
            session.text("EH1 OK TOUCH 20\n[touch] completed=1\n");
            return;
        }
        if (!scale || now<earliest) return;
        // The flip counter is only a pacing hint. scanoutRead still checks
        // the actual surface and generation before we accept any pixels.
        // While a transition runs, poll from the USB loop without sleeping
        // or holding up presentation. Retry occasionally even during motion.
        if (attempts>=3 && now<retryAt) {
            const uint32_t generation=io.displayGeneration();
            if (generation!=observedGeneration) {
                observedGeneration=generation;
                quietSince=now;
            }
            if (now-quietSince<32) {earliest=now+4;return;}
        }
        const uint32_t n=bodyBytes(scale);
        auto *buffer=io.allocate(n);
        if (!buffer) {stop(io);session.fail(now);return;}
        const auto reports=io.reports();
        const auto captured=io.capture(buffer,n,scale);
        if (captured>0) {
            ++unstable;
            io.scrub(n);
            if (++attempts<18) {
                earliest=now+2;
                if (attempts>=3) {
                    observedGeneration=io.displayGeneration();
                    quietSince=now;
                    retryAt=now+200;
                }
                return;
            }
        }
        uint32_t token=0;
        if (captured!=0 || !io.visible() || !io.random(reinterpret_cast<uint8_t *>(&token),4) ||
            !sealFrame(buffer,n,scale,token)) {
            stop(io);session.fail(now);return;
        }
        permit.issue(token,now,reports);
        scale=offset=0;bytes=n;
        deadline=now+7000;
        session.text("EH1 OK FRAME ");
        unsigned divisor=1000000;
        while (divisor>bytes) divisor/=10;
        for (;divisor;divisor/=10)
            session.response[session.remaining++]=uint8_t('0'+bytes/divisor%10);
        session.text("\n");
    }
    template<class IO> unsigned transmit(IO &io,Session &session,uint8_t *out,unsigned limit) {
        unsigned sent=session.take(out,limit);
        if (sent<limit && offset<bytes) {
            const unsigned n=bytes-offset<limit-sent?bytes-offset:limit-sent;
            io.copyChunk(out+sent,offset,n);
            offset+=n;sent+=n;
            if (offset==bytes) {
                ++frames;offset=bytes=0;io.dispose();
            }
        }
        return sent;
    }
};
} // namespace erhai_usb
#endif
