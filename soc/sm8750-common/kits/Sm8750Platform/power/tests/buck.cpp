// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real worker + simulated GLINK only. Six PDOs and RDO from OPD2413 trial 09.
// Charge enabling, AICL, voltage, pump and all other limits remain forbidden.
#define ERHAI_BASE5V_TRIAL 1
#define ERHAI_BUCK_TRIAL 1
#define ERHAI_BATTERY_FIXTURE 1
#include "test_erhai_battery.cpp"
#include <type_traits>
static_assert(std::is_same_v<TrialController,erhai_buck::Controller>);
static_assert(!erhai_buck::kCanIncreaseLimit && !erhai_buck::kCanRaiseVoltage);
static constexpr uint32_t pdos[]={0x0a01912c,0x0002d12c,0x0003c12c,0x0004b12c,0x00064145,0xc1a4213c};
enum Case { NoEffect, Returns, Net, Refused, Lost, BadAck, StallAfter, Mac, NoFlow, FreshFlow,
            ReducedLimit, BiggerLimit, NoVote, Weak, AuthFailed, HmacFailed, Hot, Cold, Unstable, Pps,
            Suspended, Disabled, Full, WarmCell, OverLimit, Late, Unplug, UsbComm, BadList, Tail, NewRdo,
            NewBit, StillSubscribed, UnplugVerify, StatusChanged, PeerChanged, NoPower, RejectedVersion,
            Unsupported, MissingHeader, SecondChanged, RejectPort, AckConnector, ReturnBeforeSend, IclChanged,
            BeforeHot, BeforeQuiet, CableBack, GenericDrop, GenericRace, LateSend, ChangeGeneration,
            FailedTransport, FinalHot, LateNotice, DspStale, BusyTimeout, NoDispatch, DelayedCompletion,
            NotCharging, Slow, VerySlow, LimitedReason, LateLimit, LastReduced, LastMissing, CancelEpoch,
            OldFirst, NewTypeC, LateAckNotice };
static Case scenario;
static unsigned cmd,stages,lists,resets,requests,enabled,all,txMs;
static void notify(uint32_t code) {
    uint8_t m[16]={};
    pbat_put32(m,PBM_OWNER);pbat_put32(m+4,2);pbat_put32(m+8,PBM_OP_NOTIFY);
    pbat_put32(m+12,code);erhai_battery_receive(m,16);
}
static void intervene() {
    if (scenario==DelayedCompletion && dispatch.bytes==12 && cmd!=0 && cmd!=1) {
        uint8_t hint[24]={};
        pbat_put32(hint,SM8750_CONTRACT_OWNER);pbat_put32(hint+4,2);
        pbat_put32(hint+8,SM8750_CONTRACT_NOTIFY);
        pbat_put32(hint+12,cmd==4?1u<<29:1u<<31);
        erhai_battery_receive(hint,24);
    }
    if (!erhai_buck::sameLimit(dispatch.packet,dispatch.bytes)) return;
    assert(dispatch.gauge && dispatch.authorizedSameLimit);
    switch (scenario) {
        case LateSend:clockMs+=41;break;
        case ChangeGeneration:++usbIdle;break;
        case FailedTransport:++trialHealth.charger_generation;break;
        case FinalHot:sm8750_thermal_state=2;break;
        case LateNotice:notify(0x80);break;
        case DspStale:trialHealth.quiet=1;break;
        case NoDispatch:deferral=6;break;
        case CancelEpoch:responses.open(0);break;
        default:break;
    }
}
static int reply(const uint8_t *p,unsigned n) {
    assert(erhai_buck::permitted(p,n)); ++all;
    uint8_t out[544]{};memcpy(out,p,12);
    const auto owner=pbat_le32(p),op=pbat_le32(p+8);
    if(owner==PBM_OWNER && op==PBM_OP_USB_SET) {
        assert(erhai_buck::sameLimit(p,n) && !requests && lists==2 && stages==4 && enabled==1);
        assert(pbat_le32(p+16)==5 && pbat_le32(p+20)==2000000 && clockMs>60000);
        ++requests; txMs=unsigned(clockMs);
        if(scenario==Lost)return 0;
        pbat_put32(out+12,scenario==BadAck?67:5);
        pbat_put32(out+20,scenario==Refused?5:0);
        erhai_battery_receive(out,24);return 0;
    }
    if(owner==PBM_OWNER) {
        assert(op==ERHAI_READ_PDOS && n==16 && stages==2*lists+1);++lists;
        for(unsigned j=0;j<6;j++)pbat_put32(out+20+4*j,pdos[j]);
        if(scenario==UsbComm)out[23]|=4;
        if(scenario==BadList)out[24]=0,out[25]=0,out[26]=0;
        if(scenario==Tail)out[100]=1;
        if(scenario==SecondChanged && lists==2)out[24]--;
        pbat_put32(out+524,scenario==MissingHeader?0:512);
        erhai_battery_receive(out,528);return 0;
    }
    assert(owner==SM8750_CONTRACT_OWNER);
    if(op==SM8750_CONTRACT_WRITE) {
        assert(n==64);
        const unsigned word=pbat_le32(p+20);
        cmd=word&255;
        assert(cmd==1 || cmd==4 || cmd==5 || cmd==6 || cmd==0x12);
        if(cmd==1)++resets;
        if(cmd==5 && word!=0x80010005 && word!=5) {
            assert(word==0xda050005u);++enabled;
        }
        erhai_battery_receive(out,16);return 0;
    }
    assert(op==SM8750_CONTRACT_READ && n==12);
    pbat_put32(out+12,scenario==RejectedVersion?0x120:0x110);
    uint32_t cci=0;
    switch(cmd) {
        case 1:cci=1u<<27;break;
        case 4:cci=1u<<29;if(stages==4 && scenario==AckConnector)cci|=2;break;
        case 5:cci=1u<<31;break;
        case 6:cci=0x80001000;out[32]=1;if(scenario==Unsupported)out[33]=16;break;
        case 0x12:{
            if(scenario==BusyTimeout){pbat_put32(out+16,0x90000000);erhai_battery_receive(out,64);return 0;}
            ++stages;cci=0x80000900u|(stages==1?2u:0u);
            uint32_t flags=stages==1?0x200b5a44u:0x200b0040u;
            if(scenario==StillSubscribed && stages==2)flags|=0x200;
            if(scenario==NewBit && stages==3)flags&=~0x40u;
            if(scenario==UnplugVerify && stages==4)flags&=~(1u<<19);
            if(scenario==PeerChanged && stages==3)flags|=1u<<21;
            if(scenario==NoPower && stages==2)flags|=1u<<20;
            pbat_put32(out+28,flags);
            pbat_put32(out+32,scenario==NewRdo && stages==4?0x1004b12cu:0x1304b12cu);
            out[36]=1;
            if(scenario==NotCharging)out[36]=0;
            if(scenario==Slow || (scenario==StatusChanged && stages==4))out[36]=2;
            if(scenario==VerySlow)out[36]=3;
            if(scenario==LimitedReason)out[36]=5;
            if(scenario==RejectPort)out[60]=1;
            break;
        }
    }
    cmd=0;pbat_put32(out+16,cci);erhai_battery_receive(out,64);return 0;
}
static void run(Case c) {
    Fixture f;
    scenario=c;cmd=stages=lists=resets=requests=enabled=all=txMs=0;
    controlFrame=reply;beforeDispatch=intervene;
    f.sweep();assert(!all);
    auto &v=f.b.value;
    usbIdle=c!=Mac;
    v[PbmUsbAdapter]=c==Mac?1:2;v[PbmUsbRealType]=c==Mac?1:8;
    v[PbmUsbVoltage]=5010000;v[PbmUsbCurrent]=991000;v[PbmCurrent]=1100000;
    v[PbmUsbInputLimit]=2000000;v[PbmUsbCurrentMax]=3000000;
    v[PbmAuth]=v[PbmHmac]=1;v[PbmChargeLimit]=v[PbmChargeLimitMax]=4500000;
    v[PbmVoltage]=4228000;v[PbmCapacity]=8300;
    unsigned delay=10;bool notified=false,hitFinal=false;
    for(unsigned j=0;j<9000 && f.now<96000;j++) {
        if(c==NoFlow || f.now>=(c==Late?78000:60000)) {
            v[PbmUsbCurrent]=0;v[PbmUsbVoltage]=5196000;v[PbmCurrent]=3693000;
            if (c==GenericDrop && !notified) {notify(0x80);notified=true;}
            if (c==Unplug && !notified) {notify(0x57);notified=true;}
            if (c==NewTypeC && !notified) {
                uint8_t m[24]{};
                pbat_put32(m,SM8750_CONTRACT_OWNER);pbat_put32(m+4,2);
                pbat_put32(m+8,SM8750_CONTRACT_NOTIFY);pbat_put32(m+12,2);
                erhai_battery_receive(m,sizeof(m));notified=true;
            }
            if(c==ReducedLimit)v[PbmUsbInputLimit]=1500000;
            if(c==BiggerLimit)v[PbmUsbInputLimit]=3000000;
            if(c==NoVote)v[PbmUsbInputLimit]=-1;
            if(c==Weak)v[PbmUsbCurrentMax]=1500000;
            if(c==AuthFailed)v[PbmAuth]=0;
            if(c==HmacFailed)v[PbmHmac]=0;
            if(c==Hot)v[PbmTemperature]=4000;
            if(c==Cold)v[PbmTemperature]=900;
            if(c==WarmCell)v[PbmTemperature]=3850;
            if(c==OverLimit)v[PbmVoltage]=4400000;
            if(c==Unstable)v[PbmUsbVoltage]=4500000;
            if(c==Pps)v[PbmUsbPpsStatus]=1;
            if(c==Suspended)v[PbmUsbInputLimit]=0;
            if(c==Disabled)v[PbmChargeEnable]=0;
            if(c==Full)v[PbmCapacity]=9800;
            if(c==FreshFlow && f.now>61000)v[PbmUsbCurrent]=900000;
        }
        if(requests && (c==Returns || c==Net || c==StallAfter)) {
            v[PbmUsbCurrent]=(c==StallAfter && f.now>txMs+4500)?0:1750000;
            v[PbmCurrent]=c==Net?-1000000:240000;
        }
        if(f.reader.base.status.phase==erhai_base::Confirm) {
            if(c==ReturnBeforeSend)v[PbmUsbCurrent]=20000;
            if(c==IclChanged)v[PbmUsbInputLimit]=1000000;
            if(c==BeforeHot)sm8750_thermal_state=2;
            if(c==BeforeQuiet)f.health.quiet=1;
            if(c==CableBack)++usbIdle;
            if(c==GenericRace && !notified) {notify(0x80);notified=true;}
            if(c==OldFirst && !notified) {f.now+=2700;notified=true;}
            if(c==LateAckNotice && !notified) {
                uint8_t m[24]{};
                pbat_put32(m,SM8750_CONTRACT_OWNER);pbat_put32(m+4,2);
                pbat_put32(m+8,SM8750_CONTRACT_NOTIFY);pbat_put32(m+12,1u<<29);
                erhai_battery_receive(m,sizeof(m));notified=true;
            }
            hitFinal=true;
        }
        delay=f.step(delay);
        assert(delay>0);
        assert(requests<=1 && resets<=1 && !dispatch.publishedAicl);
        if(f.reader.waiting) {
            if (f.reader.base.status.phase==erhai_base::Confirm && f.reader.cursor==count-1) {
                if (c==LastReduced)v[PbmUsbInputLimit]=1500000;
                if (c==LateLimit)delay+=40;
                if (c==LastMissing){f.answer(5);continue;}
            }
            f.answer();
        }
        if(f.reader.base.status.phase==erhai_base::End)break;
    }
    const auto &r=f.reader.report;
    const auto &b=r.base;
    const bool allow=c<=StallAfter || c==GenericDrop || c==DelayedCompletion;
    if(allow && (!requests || !dispatch.publishedLimit))
        std::fprintf(stderr,"case=%d phase=%u failed=%u reason=%u err=%u stage=%u op=%u proofs=%u zeroes=%u lists=%u reads=%u\n",
          c,b.phase,b.failedPhase,b.why,b.ppmError,b.stage,b.op,r.buck.proofs,r.buck.zeroes,lists,stages);
    assert(bool(requests)==allow && dispatch.publishedLimit==requests);
    if(c==Mac || c==NoFlow || c==Unplug || c==Late || c==NewTypeC)assert(!all);
    if(c>=LateLimit && c!=NewTypeC)assert(hitFinal);
    if(c>=ReturnBeforeSend && c<=NoDispatch && c!=BusyTimeout)assert(hitFinal);
    if(c==BusyTimeout) assert(!hitFinal && b.ppmError==SM8750_CONTRACT_TIMEOUT);
    if(!allow)return;
    assert(r.buck.proofs==2 && r.buck.zeroes>=4 && enabled==1 && requests==1);
    if(c==Lost || c==BadAck)assert(!b.done && !r.buck.netPositive);
    else if(c==Refused)assert(b.done && b.result==5 && !r.buck.netPositive);
    else {
        assert(b.done && !b.result && r.buck.postSamples>1);
        assert(bool(b.observed)==(c==Returns || c==Net || c==StallAfter));
        assert((r.buck.maxRun>=3)==(c==Net));
        assert(r.buck.limitOk==r.buck.postSamples);
        char row[1024];
        assert(erhai_charge_snapshot(row,sizeof row)>0 && strstr(row,"[buck5]") &&
               strstr(row,"proofs=2") && strstr(row,"sent=1") && strstr(row,"aicl=0"));
    }
}
int main() {
    batteryCases();
    for(unsigned c=0;c<=LateAckNotice;c++)run(Case(c));
    std::printf("PASS buck recovery: %d real-worker cases, two independent source reads, prior current, same limit once, separate ACK/input/net checks\n",LateAckNotice+1);
}
