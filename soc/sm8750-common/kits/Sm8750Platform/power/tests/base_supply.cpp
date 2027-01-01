// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the real battery worker against a simulated UCSI PPM and PMIC.
#define ERHAI_BASE5V_TRIAL 1
#define ERHAI_BATTERY_FIXTURE 1
#include "test_erhai_battery.cpp"
using erhai_base::permitted;
using erhai_base::End;
using erhai_base::Observe;
enum Case { Accept, NoEffect, Reject, Lost, Unsupported, Hot, Pc, Disconnected,
            Pd, Default, Data, ReversePower, CciError, Stale, Warm, Notify,
            BadAck, Overrun, QueueFull, InvalidChange, InUse, HotAtAck, Timer,
            CurrentReturned, Ambiguous, StartFail, Disabled, DataAlt, Low, High,
            Unqualified, OtherAdapter, NoProbe, Pps, Quiet, Health, Failed,
            LateTx, UsbChange, LinkLoss, Heat, Race, NeverSent,
            DelayedHint, DelayedPlug, WriteHint, PdWithList, ColdNotify, BadStatus };
static Case scenario;
static unsigned cmd,ask,wireCount,statusCount,resetReads,hints;
static void hint(unsigned cci) {
    uint8_t bytes[24]{};
    pbat_put32(bytes,SM8750_CONTRACT_OWNER);pbat_put32(bytes+4,2);
    pbat_put32(bytes+8,SM8750_CONTRACT_NOTIFY);pbat_put32(bytes+12,cci);
    erhai_battery_receive(bytes,24);
    hints++;
}
static void interleave() {
    if (scenario==WriteHint && erhai_base::isDetection(dispatch.packet,dispatch.bytes)) {
        hint(1u<<29);return;
    }
    if (dispatch.bytes!=12 || !cmd) return;
    if (scenario==DelayedPlug && cmd==0x12) hint((1u<<31)|2);
    if (scenario==DelayedHint && cmd!=1) hint(cmd==4?1u<<29:1u<<31);
    if (scenario==ColdNotify && ((cmd==1 && resetReads==47) || cmd!=1))
        hint(cmd==1?1u<<27:cmd==4?1u<<29:1u<<31);
}
static bool restoring;
static int respond(const uint8_t *in,unsigned len) {
    const auto owner=pbat_le32(in),op=pbat_le32(in+8);
    assert(permitted(in,len));
    uint8_t reply[544]{};
    ++wireCount;
    if(scenario==StartFail) return -1;
    pbat_put32(reply,owner);pbat_put32(reply+4,1);pbat_put32(reply+8,op);
    if (owner==PBM_OWNER && op==PBM_OP_USB_SET) {
        assert(statusCount==2 && !ask && len==24 && !pbat_le32(in+12));
        assert(pbat_le32(in+16)==67 && pbat_le32(in+20)==0);
        ++ask;
        if(scenario==Lost)return 0;
        if(scenario==QueueFull)return -1;
        pbat_put32(reply+12,scenario==BadAck?5:67);
        pbat_put32(reply+20,scenario==Reject?5:0);
        erhai_battery_receive(reply,24);
        if(scenario==HotAtAck)sm8750_thermal_state=3;
        if(scenario==Accept)restoring=true;
    } else if (owner==PBM_OWNER) {
        assert(false && "no firmware source-list transaction in BC-only mode");
    } else if (op==SM8750_CONTRACT_WRITE) {
        assert(len==64 && owner==SM8750_CONTRACT_OWNER);
        cmd=pbat_le32(in+20)&0xff;
        assert(cmd==1 || cmd==4 || cmd==5 || cmd==6 || cmd==0x12);
        erhai_battery_receive(reply,16);
    } else {
        assert(len==12 && op==SM8750_CONTRACT_READ && owner==SM8750_CONTRACT_OWNER);
        if(scenario==Stale)return 0;
        pbat_put32(reply+12,scenario==Unsupported?0x120:0x110);
        uint32_t cci=0;
        switch(cmd) {
            case 1:
                if (scenario==ColdNotify && ++resetReads<48) {erhai_battery_receive(reply,64);return 0;}
                cci=1u<<27;break;
            case 4: cci=1u<<29; break;
            case 5: cci=1u<<31; break;
            case 6: cci=(1u<<31)|(16u<<8); reply[32]=1;
                if (scenario==PdWithList) reply[33]=16;
                break;
            case 0x12: {
                ++statusCount;cci=(1u<<31)|(9u<<8);
                unsigned mode=scenario==Default?1:(scenario==Pd || scenario==PdWithList)?3:2;
                if (scenario==InvalidChange && statusCount==2)mode=1;
                unsigned flags=(mode<<16)|(1u<<19);
                if (scenario==ReversePower) flags|=1u<<20;
                if (scenario==Data) flags|=1u<<21;
                if (scenario==DataAlt) flags|=1u<<22;
                if (scenario==Disconnected)flags&=~(1u<<19);
                pbat_put32(reply+28,flags);
                if(scenario==Pd)pbat_put32(reply+32,(1u<<28)|(150u<<10)|150);
                if(scenario==CciError)cci|=1u<<30;
                if(scenario==BadStatus)cci=(1u<<31)|(8u<<8);
                break;
            }
            default:break;
        }
        pbat_put32(reply+16,cci);
        cmd=0;
        for (int k=0;k<(scenario==Overrun?9:1);k++) erhai_battery_receive(reply,64);
        if (scenario==Notify && statusCount) {
            pbat_put32(reply,PBM_OWNER);pbat_put32(reply+4,2);pbat_put32(reply+8,7);
            pbat_put32(reply+12,0x57);erhai_battery_receive(reply,16);
        }
    }
    return 0;
}
static void trial(Case test) {
    Fixture f;
    scenario=test;cmd=ask=wireCount=statusCount=resetReads=hints=0;restoring=false;
    beforeDispatch=interleave;
    controlFrame=respond;
    f.sweep();
    assert(!wireCount && !ask && sends==19);
    usbIdle=scenario!=Pc;
    auto &b=f.b.value;
    b[PbmUsbAdapter]=scenario==OtherAdapter?3:2;
    b[PbmUsbRealType]=scenario==Ambiguous?9:8;
    b[PbmHealth]=scenario==Health?0:1;
    b[PbmStatus]=1;
    b[PbmChargeEnable]=scenario==Disabled?0:1;
    b[PbmUsbCurrentMax]=3000000;
    b[PbmUsbInputLimit]=2000000;
    b[PbmUsbPpsStatus]=scenario==Pps?0x015000:0;
    b[PbmUsbVoltage]=scenario==Low?4749999:scenario==High?5250001:5195000;
    b[PbmCurrent]=3737000;
    b[PbmUsbCurrent]=0;
    b[PbmAuth]=1;b[PbmHmac]=scenario==Unqualified?0:1;
    if(scenario==NoProbe)b[PbmProbe13]=INT32_MIN;
    if(scenario==Warm)b[PbmTemperature]=4000;
    if(scenario==Hot)sm8750_thermal_state=2;
    if(scenario==Quiet)f.health.quiet=1;
    unsigned delay=1;
    for(int j=0;j<2300;j++){
        if(scenario==InUse && statusCount)usbIdle=false;
        if(scenario>=LateTx && scenario<=NeverSent && f.reader.base.status.phase==erhai_base::Confirm) deferral=1+int(scenario-LateTx);
        if(scenario==CurrentReturned && statusCount)b[PbmUsbCurrent]=10000;
        if(restoring)b[PbmUsbCurrent]=1000000;
        if(scenario==Timer && statusCount)delay+=90000;
        if(scenario==Failed && statusCount) {
            f.health.fatal=1;assert(!f.step());break;
        }
        const auto n=f.step(delay);
        if(f.reader.waiting)f.answer();
        delay=n;
        if(f.reader.report.cycles>30 || f.reader.report.base.phase==End)break;
    }
    const auto &r=f.reader.report.base;
    if (scenario>=DelayedHint) {
        if (scenario==DelayedHint || scenario==ColdNotify) {
            assert(ask==1 && r.phase==Observe && statusCount==2 && hints>=8);
            if (scenario==ColdNotify) assert(resetReads==48);
        } else {
            assert(!ask && r.phase==End);
            if (scenario==BadStatus) assert(r.ppmError==SM8750_CONTRACT_PAYLOAD);
            if (scenario==PdWithList) assert(r.pd && r.why==erhai_base::Source);
        }
        return;
    }
    if (scenario>=LateTx) {
        assert(r.phase==End && r.requests==1 && !ask);
        erhai_battery_control_pump(publishOnce);
        assert(!ask);
    }
    if(scenario==Accept || scenario==NoEffect || scenario==Reject || scenario==Lost ||
       scenario==BadAck || scenario==QueueFull || scenario==HotAtAck) {
        if(ask!=1)std::fprintf(stderr,"case=%d phase=%u why=%u seq=%u mode=%u trips=%u wire=%u\n",int(test),r.phase,r.why,r.seq,r.mode,r.trips,wireCount);
        assert(ask==1 && r.requests==1);
        if(scenario==Accept || scenario==NoEffect) {
            assert(r.done==1 && !r.result && r.phase==Observe && (r.observed>0)==(scenario==Accept));
            assert(!f.reader.report.charging); // Even recovered input is not necessarily net charge.
        } else {
            assert(r.phase==End);
            if(scenario==Reject) assert(r.result==5 && r.done==1);
        }
    } else {
        assert(!ask && r.requests==unsigned(scenario>=LateTx));
        if(scenario==Pc || scenario==Disabled || scenario==Warm || scenario==Hot || scenario==Health ||
           scenario==Unqualified || scenario==NoProbe || scenario==Low || scenario==High ||
           scenario==Pps || scenario==OtherAdapter || scenario==Ambiguous || scenario==Quiet) assert(!wireCount);
    }
    assert(r.trips<=1);
}
int main(){
    batteryCases();
    for(int i=0;i<=int(BadStatus);++i)trial(Case(i));
    uint8_t msg[24]={};
    pbat_put32(msg,PBM_OWNER);pbat_put32(msg+4,1);
    for(unsigned op : {0x30,0x31,0x32,0x33}) for(unsigned prop=0;prop<256;++prop) for(unsigned value:{0u,1u,0xffffffffu}) {
        pbat_put32(msg+8,op);pbat_put32(msg+16,prop);pbat_put32(msg+20,value);
        assert(permitted(msg,24)==(op==0x33 && prop==67 && !value));
    }
    std::printf("PASS base supply: %u full worker cases, 3072 scalar command restrictions, no charge target or role swap\n",unsigned(BadStatus)+1);
}
