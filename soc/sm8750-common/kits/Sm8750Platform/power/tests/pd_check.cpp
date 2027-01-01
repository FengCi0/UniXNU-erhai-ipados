// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic VCBAUACH C-port and PMIC. No device transport.
#define ERHAI_BASE5V_TRIAL 1
#define ERHAI_PD_EVIDENCE 1
#define ERHAI_BATTERY_FIXTURE 1
#include "test_erhai_battery.cpp"
#include <type_traits>
static_assert(!erhai_pd::kCanSetPower && std::is_same_v<TrialController,erhai_pd::Controller>);
static constexpr uint32_t caps[]={0x0001912c,0x0002d12c,0x0003c12c,0x0004b12c,0x00064145,0xc1a4213c};
enum Case { Fixed, FixedPadded, PPS, Hole, Detached, NoPower, NoContract, Drift, PortBusy, TimeOut,
            Oversize, USBComm, Thermal, BadVoltage, Mixed, LowLimit, Late, Mac, Unknown,
            StatusChange, CciChange, TwoChanges, LateAck, Replug, LostSink, BadRead };
static Case scenario;
static unsigned cmd,stages,lists,resets,sentFrames;
static int receivePpm(const uint8_t *p,unsigned n) {
    assert(erhai_pd::permitted(p,n));
    const unsigned owner=pbat_le32(p),op=pbat_le32(p+8);
    assert(pbat_le32(p+4)==1);
    uint8_t out[544]={};
    memcpy(out,p,12);++sentFrames;
    if (owner==PBM_OWNER) {
        assert(op==ERHAI_READ_PDOS && n==16 && pbat_le32(p+12)==512);
        assert(stages==2*lists+1);++lists;
        if (scenario==TimeOut) return 0;
        for(unsigned j=0;j<6;j++)pbat_put32(out+20+4*j,caps[j]);
        if(scenario==Hole)pbat_put32(out+28,0);
        if(scenario==USBComm)out[23]|=4;
        pbat_put32(out+524,scenario==FixedPadded?512:scenario==Oversize?516:32);
        erhai_battery_receive(out,528);return 0;
    }
    assert(owner==SM8750_CONTRACT_OWNER);
    if (op==SM8750_CONTRACT_WRITE) {
        assert(n==64);cmd=pbat_le32(p+20)&0xff;
        assert(cmd==1 || cmd==4 || cmd==5 || cmd==6 || cmd==0x12);
        if (cmd==1) ++resets;
        erhai_battery_receive(out,16);return 0;
    }
    assert(op==SM8750_CONTRACT_READ && n==12);pbat_put32(out+12,0x110);
    uint32_t cci=0;
    switch(cmd) {
        case 0:if (stages) {assert(scenario==LateAck);cci=1u<<29;}break;
        case 1:cci=1u<<27;break;
        case 4:cci=1u<<29;break;
        case 5:cci=1u<<31;break;
        case 6:cci=(1u<<31)|(16u<<8);out[32]=1;break;
        case 0x12:{
            cci=(1u<<31)|(9u<<8);
            ++stages;
            uint32_t flags=(3u<<16)|(1u<<19)|(1u<<29);
            if (stages==2) {
                if (scenario==StatusChange || scenario==TwoChanges) flags|=512;
                if (scenario==CciChange) cci|=2;
                if (scenario==LostSink) flags&=~(1u<<19);
                if (scenario==BadRead) pbat_put32(out+60,1);
            }
            if (stages==4 && scenario==TwoChanges) flags|=512;
            if (scenario==Detached)flags&=~(1u<<19);
            if (scenario==NoPower)flags|=1u<<20;
            pbat_put32(out+28,flags);
            uint32_t rdo=scenario==PPS?0x6003843cu:0x1004b12cu;
            if(scenario==NoContract)rdo=0;
            if(scenario==LowLimit || (scenario==Drift && stages==2))rdo=0x10064190u;
            if(scenario==Mixed && stages>2)rdo=0x200320c8u;
            pbat_put32(out+32,rdo);break;
        }
    }
    cmd=0;pbat_put32(out+16,cci);erhai_battery_receive(out,64);
    return 0;
}
static void run(Case test) {
    Fixture f;
    cmd=stages=lists=resets=sentFrames=0;scenario=test;controlFrame=receivePpm;
    f.sweep();assert(sentFrames==0);
    usbIdle=scenario!=Mac;
    auto &v=f.b.value;
    v[PbmUsbAdapter]=scenario==Unknown?0:2;v[PbmUsbRealType]=8;
    v[PbmHealth]=1;v[PbmStatus]=1;v[PbmUsbCurrentMax]=3000000;
    v[PbmUsbInputLimit]=2000000;v[PbmUsbVoltage]=4999000;v[PbmCurrent]=1300000;
    v[PbmUsbCurrent]=991000;v[PbmAuth]=1;v[PbmHmac]=1;
    if (scenario==Thermal)sm8750_thermal_state=2;
    if (scenario==BadVoltage)v[PbmUsbVoltage]=9000000;
    if (scenario==Late)f.now+=85000;
    unsigned delay=10;bool sawFirst=false,conflict=false,notified=false;
    for (int j=0;j<6000;j++) {
        if(scenario==PortBusy && stages)usbIdle=false;
        if(f.now>=24500) {v[PbmUsbCurrent]=0;if(scenario!=BadVoltage)v[PbmUsbVoltage]=5190000;}
        delay=f.step(delay);
        assert(delay && f.reader.report.base.requests==0 && dispatch.publishedAicl==0);
        if (f.reader.waiting)f.answer();
        const auto &cur=f.reader.report.pd;
        if (cur.round==1 && cur.discarded) {
            conflict=true;
            assert(!cur.checked && !cur.committed && !cur.count && !cur.rdo && !cur.mv && !cur.ma);
            assert(cur.seen==3 && cur.rawCount==6 && cur.checkCount==1);
            assert(cur.diff==(test==Drift?8u:test==CciChange?1u:2u));
            assert(cur.rdo0==0x1004b12cu && cur.rdo1==(test==Drift?0x10064190u:0x1004b12cu));
            for(unsigned k=0;k<6;k++)assert(cur.list[k]==caps[k]);
            char record[1024];assert(erhai_charge_snapshot(record,sizeof(record))>0);
            assert(strstr(record,"raw=6 seen=3") && strstr(record,"discard=1") &&
                   strstr(record,"r0=1004b12c") && strstr(record,"pdo=0001912c/0002d12c"));
        }
        if ((test==LateAck || test==Replug) && !notified &&
            f.reader.report.base.phase==erhai_base::Sample && f.now>18000) {
            notified=true;
            uint8_t frame[24]={};
            pbat_put32(frame,SM8750_CONTRACT_OWNER);pbat_put32(frame+4,2);
            pbat_put32(frame+8,SM8750_CONTRACT_NOTIFY);
            pbat_put32(frame+12,test==LateAck?(1u<<29):2u);
            erhai_battery_receive(frame,sizeof(frame));
        }
        if(f.reader.report.pd.round==1 && f.reader.report.pd.checked) {
            sawFirst=true;
            if (f.reader.report.pd.beforeMa!=991) {
                std::fprintf(stderr,"case=%u simulated_ms=%llu initial_ma=%d\n",unsigned(test),
                    (unsigned long long)f.now,f.reader.report.pd.beforeMa);
            }
            assert(f.reader.report.pd.beforeMa==991);
        }
        if (f.now>=96000 || f.reader.report.base.phase==erhai_base::End)break;
    }
    const auto &d=f.reader.report.pd;
    if(test==Fixed || test==PPS || test==FixedPadded || test==Mixed || test==LateAck ||
       test==Drift || test==StatusChange || test==CciChange) {
        assert((test==Drift || test==StatusChange || test==CciChange)?conflict:sawFirst);
        assert(d.round==2 && d.checked && d.committed && d.count==6 && d.checkCount==1);
        assert(d.seen==3 && d.rawCount==6 && !d.diff && !d.discarded && d.rdo0==d.rdo1);
        if(test==LateAck) assert(notified && f.reader.base.drained);
        assert(d.beforeMa==0 && d.connected && d.partner==1 && !d.flags && d.positions==6);
        assert(d.mv==(test==PPS || test==Mixed?9000u:5000u));
        assert(d.ma==(test==Mixed?2000u:3000u));
        assert(d.object==(test==PPS?6u:test==Mixed?2u:1u));
        assert(lists==2 && resets==1 && stages==4);
        char info[1024];
        int n=erhai_charge_snapshot(info,sizeof(info));
        assert(n>0 && strstr(info,"[pd-check] round=2 commit=1 checked=1") && strstr(info,"aicl=0"));
        assert(!erhai_charge_snapshot(info,unsigned(n)) && info[0]==0);
    } else if(test==TwoChanges) {
        assert(conflict && d.discarded && !d.checked && !d.committed && d.round==2 && d.diff==2);
        assert(d.rawCount==6 && d.seen==3 && resets==1 && lists==2 && stages==4);
    } else if(test==Replug) {
        assert(notified && d.round==1 && lists==1 && resets==1 && stages==2);
        assert(f.reader.report.base.why==erhai_base::Changed);
    } else {
        assert(!d.checked && resets<=1);
        if(test==LostSink || test==BadRead) {
            assert(!d.discarded && d.rawCount==6 && d.round==1 && stages==2);
            assert(d.seen==(test==BadRead?1u:3u));
        }
        if(test==Oversize || test==Hole)assert(!d.rawCount);
        if(test==Thermal || test==Mac || test==Unknown || test==BadVoltage || test==Late)assert(!sentFrames);
    }
}
int main(){
    batteryCases();
    for (unsigned j=0;j<=unsigned(BadRead);j++) run(Case(j));
    uint8_t p[64]{};
    pbat_put32(p,PBM_OWNER);pbat_put32(p+4,1);
    for (unsigned op=0;op<=255;op++)for(unsigned k=0;k<=255;k++) {
        pbat_put32(p+8,op);pbat_put32(p+16,k);
        assert(!trialPermitted(p,24));
    }
    puts("PASS PD evidence: VCBAUACH C-port pre/post input, 26 full worker cases, 65536 scalar denials, 0 charger writes");
}
