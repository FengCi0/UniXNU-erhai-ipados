// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "WifiChannels.h"

namespace sm8750wifi::erhai {
// Mission EE describes what was booted. Only M0 permits command doorbells.
// Keep one command outstanding. After a lost doorbell, re-advertise the
// SAME descriptor, never submit another START for a possibly running channel.
struct IpcrReceipt {
    unsigned channel=0, state=0, ee=0, completion=0, posted=0, rings=0;
};
template<class Now, class Sleep>
int startIpcr(Ipcr &p,MhiContexts &ctx,const MhiIo &io,uint32_t bhi,
              IpcrReceipt &receipt,Now now,Sleep sleep) {
    receipt={};
    if (!p.chdb || !p.erdb || !ctx.va || !bhi || !p.reglen ||
        uint64_t(p.chdb)+8*(kMhiDevWakeChannel+1)>p.reglen ||
        uint64_t(p.erdb)+8*kMhiEventRings>p.reglen ||
        uint64_t(bhi)+kBhiExecEnv+4>p.reglen) return -510;
    if(!mhiDevWake(io,p.reglen,true)) return -511;
    bool needRing=true, retiring=false;
    unsigned readyPolls=0;
    for(unsigned index=0;index<2;++index) {
        const uint32_t ch=index?kChanIpcrIn:kChanIpcrOut;
        receipt.channel=ch;
        receipt.completion=0;
        const auto waitUntil=now()+kMhiCommandTimeoutMs;
        uint64_t sentAt=0;
        bool sent=false;
        unsigned reissue=0;
        for(;;) {
            bool fatal=false;
            ipcrPoll(p,ctx,io,[&](uint32_t kind,uint32_t,uint32_t code,uint32_t,uint8_t *) {
                if(kind==kIpcrCommand && sent && !p.cmdPending) receipt.completion=code;
                if(kind==kIpcrState && code==kStateM0) needRing=true;
                if((kind==kIpcrState && code==kStateSysErr) || (kind==kIpcrEe && code==kEeRddm)) fatal=true;
            });
            const MhiHealth h=mhiHealth(io,bhi);
            receipt.state=h.state;
            receipt.ee=h.ee;
            if(fatal || h.dead()) return -512;
            if(h.gone || h.ee==0xffffffffu) return -513;
            if(p.commandErrors) return index?-521:-520;
            const auto t=now();
            if(sent && t-sentAt>=kMhiCommandTimeoutMs) return index?-523:-522;
            if(!sent && t>=waitUntil) return index?-525:-524;
            if(h.state!=kStateM0 || (h.ee!=kEeAmss && h.ee!=kEeWfw)) {
                // A power-state event may already have been consumed by the
                // boot ring walk. Reconcile with live MHISTATUS as well.
                if (h.state==kStateM1 && !retiring) {
                    mhiSetState(io,kStateM2);
                    if (!mhiDevWake(io,p.reglen,false) || !mhiDevWake(io,p.reglen,true)) return -511;
                    retiring=true;
                }
                needRing=true;
                readyPolls=0;
                sleep(2);
                continue;
            }
            retiring=false;
            // Do not publish the first START in the same poll in which
            // the endpoint first entered (or returned to) mission M0.
            if (!sent && !readyPolls) {
                readyPolls=1;
                sleep(2);
                continue;
            }
            if(needRing || (sent && ((reissue==0 && t-sentAt>=250) ||
                                     (reissue==1 && t-sentAt>=1000)))) {
                if(!needRing) ++reissue;
                dmaWmb();
                receipt.rings+=ipcrRingAll(p,ctx,io);
                needRing=false;
            }
            if(sent && p.started[index]) break;
            if(!sent) {
                if(!ipcrStart(p,io,ch)) return index?-527:-526;
                sentAt=t;
                sent=true;
            }
            sleep(2);
        }
    }
    ipcrPostRx(p,io);
    receipt.posted=ipcrRxPosted(p);
    return receipt.posted==kIpcrRxBuffers?0:-528;
}
} // namespace sm8750wifi::erhai
