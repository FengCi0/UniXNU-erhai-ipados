// SPDX-License-Identifier: BSD-2-Clause-Patent
// No hardware I/O. Exercise the incoming PMIC/Type-C evidence boundary.
#include "ErhaiChargeInput.h"
#include "ChargeModel.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>
using namespace erhai_input;
namespace power=erhaipower;

struct Test {
    int32_t v[Fields]{};
    Sm8750ChargeContract port{};
    Context ctx{};
    power::Facts f{};
    Test() {
        ctx={9000,8350,{32400,8800},{33000,8780},true,true,true,true,false,false,false,&port};
        port.linked=port.initialized=port.status_valid=port.connected=port.sink=port.connector=1;
        port.updated_ms=8700;
        v[PbmTemperature]=3200;v[PbmProbe13]=2;
        v[PbmUsbOnline]=1;v[UsbIn]=1;
        v[PbmUsbAdapter]=v[PbmUsbRealType]=2;v[PbmUsbVoltage]=5000000;
        v[PbmUsbCurrent]=941000;v[PbmUsbInputLimit]=2000000;v[PbmUsbCurrentMax]=3000000;
        v[PbmPresent]=v[PbmChargeEnable]=v[PbmHealth]=v[PbmAuth]=v[PbmHmac]=1;
        v[PbmCycles]=25;v[PbmCapacity]=4500;
        v[PbmVoltage]=3950000;v[PbmCurrent]=1234000;
        v[PbmChargeLimit]=3000000;v[PbmChargeLimitMax]=6000000;
    }
    Assessment observe() {return evaluate(v,ctx,f);}
    void reject(unsigned required) {
        auto a=observe();
        assert((a.blocked&required)==required && !a.usable());
        power::ChargeModel model;
        assert(f.stop && !model.decide(f,ctx.now).valid && !model.pumpWant.session);
    }
    void pd() {
        port.valid=port.pd=1;port.pdos=3;port.pdo_origin=SM8750_CONTRACT_PDO_FIRMWARE;
        port.source_pdo[0]=(100u<<10)|300u;
        port.source_pdo[1]=(180u<<10)|200u;
        port.source_pdo[2]=(3u<<30)|(110u<<17)|(33u<<8)|60u;
        port.protocol=SM8750_CONTRACT_FIXED;port.object=1;
        port.mv=5000;port.ma=1500;port.source_ma=3000;
        port.rdo=(1u<<28)|(150u<<10)|150u;
        v[PbmUsbAdapter]=v[PbmUsbRealType]=8;v[PbmUsbPpsMax]=3000;
    }
};
static void events() {
    uint8_t unaligned[33]={};
    auto p=unaligned+1;
    pbat_put32(p,PBM_OWNER);pbat_put32(p+4,2);pbat_put32(p+8,7);pbat_put32(p+12,0x61);
    for(unsigned i=0;i<32;i++) assert(event(p,i)==(i==16?0x61u:0u));
    pbat_put32(p+12,~0u);assert(event(p,16)==UnknownNotification);
    pbat_put32(p,0x800c);pbat_put32(p+8,0x16);assert(event(p,16)==PortNotification);
    pbat_put32(p,0x800b);pbat_put32(p+8,0x13);assert(event(p,16)==TypeCNotification);
    pbat_put32(p+4,1); assert(!event(p,16));
    EventCounter q{};q.push(0);q.push(0x60);q.push(0x61);
    assert((q.read()>>32)==2 && uint32_t(q.read())==0x61);
}
int main() {
    events();
    Test wall;
    assert(wall.observe().usable() && wall.f.battery.ma==-1234);
    // Observed on both wall trials. Never infer a session from property 11.
    wall.v[PbmUsbRealType]=8;
    wall.reject(Adapter);
    wall.v[PbmUsbCurrent]=0;wall.v[PbmUsbVoltage]=5190000;
    wall.reject(Adapter);
    Test pc;
    pc.v[PbmUsbAdapter]=pc.v[PbmUsbRealType]=1;pc.ctx.dataReleased=false;
    pc.reject(Data|Source);
    for (unsigned i=0;i<28;++i) {
        Test t;
        t.pd();
        assert(t.observe().usable() && power::classify(t.f,9000).ppsMa==3000);
        unsigned why=Contract;
        switch(i) {
        case 0:t.ctx.contract=nullptr;break;
        case 1:t.port.pdos=8;break;
        case 2:t.port.valid=false;break;
        case 3:t.port.rdo=0;break;
        case 4:t.port.notify_pending=1;break;
        case 5:t.port.quarantined=1;break;
        case 6:t.port.updated_ms=t.ctx.now+1;break;
        case 7:t.port.sink=0;break;
        case 8:t.port.source_pdo[0]|=1u<<26;break;
        case 9:t.port.ma=1550;break;
        case 10:t.port.source_ma=0;break;
        case 11:t.ctx.started-=351;why=Stale;break;
        case 12:t.ctx.usb.at=t.ctx.now-3001;why=Thermistors;break;
        case 13:t.ctx.battery.at=0;why=Thermistors;break;
        case 14:t.ctx.usb.mc=80000;why=Thermistors;break;
        case 15:t.ctx.changed=true;why=Stale;break;
        case 16:t.ctx.shutdown=true;why=PowerState;break;
        case 17:t.ctx.sleep=true;why=PowerState;break;
        case 18:t.ctx.dataReleased=false;why=Data;break;
        case 19:t.ctx.switchAvailable=false;why=Data;break;
        case 20:t.v[PbmAuth]=0;why=Gauge;break;
        case 21:t.v[PbmHmac]=INT32_MIN;why=Gauge;break;
        case 22:t.v[PbmCurrent]=INT32_MIN;why=Gauge;break;
        case 23:t.v[Collapse]=1;why=Droop;break;
        case 24:t.v[Role]=1;why=Reverse;break;
        case 25:t.v[UsbIn]=0;why=Input;break;
        case 26:t.ctx.thermalAllowed=false;why=Thermal;break;
        case 27:t.ctx.boardMatched=false;why=Board;break;
        }
        t.reject(why);
    }
    puts("PASS charge observation: 28 blockers, contract verification, real 2/8 conflicts, data role, thermal and gauge loss");
}
