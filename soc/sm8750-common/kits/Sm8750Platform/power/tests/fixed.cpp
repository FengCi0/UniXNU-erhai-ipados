// SPDX-License-Identifier: BSD-2-Clause-Patent
// Simulated original 5 V contract and a serialized, non-retrying power worker.
#define ERHAI_BASE5V_TRIAL 1
#define ERHAI_FIXED_TRIAL 1
#define ERHAI_BATTERY_FIXTURE 1
#include "test_erhai_battery.cpp"
#include <type_traits>
static_assert(std::is_same_v<TrialController,erhai_fixed::Controller>);
static constexpr uint32_t caps[]={0x0a01912c,0x0002d12c,0x0003c12c,0x0004b12c,0x00064145,0xc1a4213c};
enum Case { Unchanged, Positive, Supplied, Cci, WrongAnswer, Refusal, Silent, Usb, NoLoss,
            NoAnchor, Warmer, Expired, StaleEpoch, WrongLimit, UnexpectedHint, OverVoltage,
            NewOffer, NoAck, Role, Weak, Busy, Changed, StaleSource, Unplug, RestoreDelay,
            Mixed, Partial, Full, NoTemperature, Unpowered, Notification, Cold };
static unsigned op,num,queries,reads,poll,lists,limits[3],enable,resets,stage;
static Case scenario;
static void hint(unsigned code) {
    uint8_t p[24]{};
    pbat_put32(p,SM8750_CONTRACT_OWNER);pbat_put32(p+4,2);
    pbat_put32(p+8,SM8750_CONTRACT_NOTIFY);pbat_put32(p+12,code);
    erhai_battery_receive(p,sizeof(p));
}
static void guard() {
    if(!dispatch.action || dispatch.action!=stage)return;
    switch(scenario){
        case NoTemperature:sm8750_thermal_state=2;break;
        case StaleEpoch:++usbIdle;break;
        case Expired:clockMs+=55;break;
        case UnexpectedHint:hint(2);break;
        case Notification:events.push(0x80);break;
        case Unplug:++trialHealth.link_generation;break;
        default:break;
    }
}
static int sendFrame(const uint8_t *p,unsigned n) {
    assert(erhai_fixed::permitted(p,n));++queries;
    const auto owner=pbat_le32(p),opcode=pbat_le32(p+8);
    uint8_t f[544]={};memcpy(f,p,12);
    if(auto k=erhai_fixed::command(p,n)) {
        assert(owner==PBM_OWNER && n==24 && !pbat_le32(p+12));
        assert(unsigned(k)==num+1 && num<3 && dispatch.action==unsigned(k) && dispatch.gauge);
        assert(reads==(k==erhai_fixed::Restore?8u:4u));
        const auto prop=pbat_le32(p+16),value=pbat_le32(p+20);
        assert(prop==(k==erhai_fixed::Reselect?25u:5u));
        assert(value==limits[num] && opcode==(prop==25?0x31u:0x33u));
        ++num;
        if(stage==num && scenario==Silent)return 0;
        if(stage==num && scenario==NoAck)return -1;
        if(num==2 && scenario==Cci)hint(2);
        pbat_put32(f+12,stage==num && scenario==WrongAnswer?6:prop);
        pbat_put32(f+20,stage==num && scenario==Refusal?4:0);
        erhai_battery_receive(f,24);
        return 0;
    }
    assert(!dispatch.action);
    if(owner==PBM_OWNER){
        assert(opcode==ERHAI_READ_PDOS && n==16 && reads==lists*2+1);++lists;
        for(unsigned i=0;i<6;i++)pbat_put32(f+20+i*4,caps[i]);
        if(lists==3 && scenario==NewOffer) f[24]--;
        if(lists==3 && scenario==Partial)f[104]=1;
        pbat_put32(f+524,512);erhai_battery_receive(f,528);return 0;
    }
    assert(owner==SM8750_CONTRACT_OWNER);
    if(opcode==SM8750_CONTRACT_WRITE){
        op=pbat_le32(p+20)&255;
        if(op==1)++resets;
        if(op==5 && pbat_le32(p+20)==0xda050005)++enable;
        erhai_battery_receive(f,16);return 0;
    }
    assert(opcode==SM8750_CONTRACT_READ && n==12);
    pbat_put32(f+12,0x110);
    unsigned cci=0;
    switch(op) {
        case 1:
            if(scenario==Cold && ++poll<48){erhai_battery_receive(f,64);return 0;}
            cci=1u<<27;break;
        case 4:cci=1u<<29;break;
        case 5:cci=1u<<31;break;
        case 6:cci=0x80001000;f[32]=1;break;
        case 0x12:{
            if(scenario==Busy && num==2){pbat_put32(f+16,1u<<28);erhai_battery_receive(f,64);return 0;}
            ++reads;
            const bool event=scenario==Cci && reads==5;
            cci=0x80000900|(reads==1 || event?2:0);
            unsigned flags=reads==1?0x200b5a44:event?0x200b0240:0x200b0040;
            if(reads==5 && scenario==Role)flags|=1u<<20;
            if(reads==5 && scenario==Changed)flags|=1u<<14;
            if(reads==6 && scenario==StaleSource)flags|=1u<<9;
            pbat_put32(f+28,flags);
            pbat_put32(f+32,reads>=5 && scenario==Mixed?0x2304b12cu:0x1304b12cu);
            f[36]=reads>=5 && scenario==Weak?3:1;
            break;
        }
    }
    op=0;pbat_put32(f+16,cci);erhai_battery_receive(f,64);return 0;
}
static void run(Case test,unsigned at,unsigned expected) {
    Fixture f;
    op=num=queries=reads=poll=lists=enable=resets=0;
    limits[0]=500000;limits[1]=5000;limits[2]=2000000;scenario=test;stage=at;
    controlFrame=sendFrame;beforeDispatch=guard;
    f.sweep();assert(!queries);
    auto &v=f.b.value;
    usbIdle=test!=Usb;
    v[PbmUsbAdapter]=test==Usb?1:2;v[PbmUsbRealType]=test==Usb?1:8;
    v[PbmAuth]=v[PbmHmac]=1;v[PbmChargeLimit]=v[PbmChargeLimitMax]=4500000;
    v[PbmUsbCurrentMax]=3000000;v[PbmVoltage]=4200000;v[PbmCapacity]=8300;
    unsigned delay=10;bool delayed=false;
    for(unsigned j=0;j<9000 && f.now<95000;j++){
        const bool zero=(f.now>=60000 && test!=NoLoss) || test==NoAnchor;
        v[PbmUsbVoltage]=zero?5201000:4986000;
        v[PbmCurrent]=zero?3500000:1300000;
        v[PbmUsbCurrent]=zero?0:991000;
        v[PbmUsbInputLimit]=(num==1 || num==2)?500000:2000000;
        if (num==3 && (test==Positive || test==Supplied)) {
            v[PbmUsbCurrent]=1770000;v[PbmUsbVoltage]=5011000;
            v[PbmCurrent]=test==Positive?-830000:1440000;
        }
        if(num==at && test==WrongLimit)v[PbmUsbInputLimit]=1300000;
        if(num==at && test==OverVoltage)v[PbmUsbVoltage]=5420000;
        if(num==at && test==Warmer)v[PbmTemperature]=4600;
        if(num==at && test==Full)v[PbmCapacity]=10000;
        if(num==at && test==Unpowered)v[PbmUsbOnline]=0;
        if(test==RestoreDelay && f.reader.base.fixed.phase==erhai_fixed::BeforeRestore && !delayed) {
            f.now+=3000;delayed=true;
        }
        delay=f.step(delay);
        if (f.reader.waiting)f.answer();
        assert(delay && !dispatch.publishedAicl && num<=3 && resets<=1);
        if(f.reader.report.base.phase==erhai_base::End)break;
    }
    const auto &r=f.reader.report;
    if(num!=expected)
        std::fprintf(stderr,"case=%u at=%u expected=%u got=%u state=%u step=%u reason=%u err=%u seq=%u reads=%u lists=%u t=%llu\n",
            unsigned(test),at,expected,num,r.base.phase,r.fixed.phase,r.base.why,r.base.ppmError,
            r.base.seq,reads,lists,(unsigned long long)f.now);
    assert(num==expected);
    if(test==Usb || test==NoLoss || test==NoAnchor)assert(!queries);
    if(test==Cold)assert(poll==48);
    if(test==Unchanged || test==Positive || test==Supplied || test==Cold || test==Cci) {
        assert(reads==8 && lists==4 && enable==1 && r.base.done && r.fixed.acks==3 && r.fixed.rechecked==2);
        assert(r.fixed.measuredLower && r.fixed.measuredDefault==2 && r.fixed.measuredRestored>3);
        assert((r.fixed.net>0)==(test==Positive) && (r.fixed.best>0)==(test==Positive));
        assert((r.fixed.positive>0)==(test==Positive || test==Supplied));
        char info[1024];assert(erhai_charge_snapshot(info,sizeof(info))>0);
        assert(strstr(info,"[fixed]") && strstr(info,"issued=3 acks=3") && strstr(info,"aicl=0"));
    } else assert(!r.base.done && !r.fixed.net);
}
// Reproduce the 681 ms gap between retained sweep 39 and its 0x80 notice
// on OPD2413. Sweep 40 was not retained. Run both possible sample orders.
static void crossing(unsigned code,int32_t mixed,bool accepted) {
    Fixture f;
    scenario=Unchanged;stage=0;queries=0;num=op=reads=lists=poll=enable=resets=0;
    controlFrame=sendFrame;beforeDispatch=guard;
    f.sweep();usbIdle=1;
    auto &v=f.b.value;
    v[PbmUsbAdapter]=2;v[PbmUsbRealType]=8;
    v[PbmAuth]=v[PbmHmac]=1;v[PbmChargeLimit]=v[PbmChargeLimitMax]=4500000;
    v[PbmUsbCurrentMax]=3000000;v[PbmVoltage]=4210000;v[PbmCapacity]=8300;
    v[PbmUsbInputLimit]=2000000;v[PbmCurrent]=1403000;
    v[PbmUsbCurrent]=991000;v[PbmUsbVoltage]=5003000;
    f.now=58000;f.sweep();
    const auto at=f.reader.base.flowAt;
    assert(at && !queries && !f.reader.base.result.zeroes);
    const auto until=at+681;
    bool notice=false;
    for(unsigned j=0;j<200 && f.reader.base.status.phase==erhai_base::Watch;j++) {
        if(f.now>=until && !notice) {
            uint8_t msg[16]{};
            pbat_put32(msg,PBM_OWNER);pbat_put32(msg+4,PBM_TYPE_NOTIFY);
            pbat_put32(msg+8,PBM_OP_NOTIFY);pbat_put32(msg+12,code);
            erhai_battery_receive(msg,16);notice=true;
            v[PbmUsbCurrent]=mixed;
        }
        assert(f.step(j==0?240:21));
        if(f.reader.waiting)f.answer();
        if(notice && f.reader.report.cycles>=3) {
            if(f.reader.report.cycles==3) {
                assert(!f.reader.base.result.zeroes && !queries);
                if(accepted)assert(f.reader.base.flowAt==at);
            }
            v[PbmUsbCurrent]=0;v[PbmUsbVoltage]=5216000;v[PbmCurrent]=3707000;
        }
    }
    assert(notice && !num && (f.reader.base.status.trips==1)==accepted);
    if(accepted)assert(f.reader.base.result.zeroes==2);
}
int main(){
    batteryCases();
    crossing(0x80,991000,true);crossing(0x80,0,true);crossing(0x80,141000,true);
    crossing(0x80,-1,false);crossing(0x80,2000001,false);
    crossing(0x57,991000,false);crossing(0x55,991000,false);
    puts("PASS 7 mid-sweep notification cases; only clean later samples count");
    unsigned n=0;
    for(auto test:{Unchanged,Positive,Supplied,Cci,Cold}){run(test,0,3);++n;}
    for(auto test:{Usb,NoLoss,NoAnchor}){run(test,0,0);++n;}
    for(auto test:{NewOffer,Role,Weak,Busy,Changed,StaleSource,RestoreDelay,Mixed,Partial}){run(test,0,2);++n;}
    for(unsigned at=1;at<=3;at++) {
        for(auto test:{WrongAnswer,Refusal,Silent,NoAck}){run(test,at,at);++n;}
        for(auto test:{Expired,StaleEpoch,UnexpectedHint,NoTemperature,Notification,Unplug}){run(test,at,at-1);++n;}
        if(at<=2)for(auto test:{WrongLimit,OverVoltage,Warmer,Full,Unpowered}){run(test,at,at);++n;}
    }
    printf("PASS fixed input: %u simulated workers, serialized 500 mA / 5 V / confirm / restore, no higher PDO, no retry\n",n);
}
