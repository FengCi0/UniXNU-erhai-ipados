// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compile the production callbacks and poller with in-memory transport and
// registry objects. All replies are synthetic. No platform or firmware access.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include "PowerSourceMap.h"

#define ERHAI_BATTERY_HOST 1
#define OSDeclareDefaultStructors(t)
#define OSDefineMetaClassAndStructors(t, s)
#define OSTypeAlloc(t) new t()
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p)=nullptr; } while (0)

struct OSSymbol {
    const char *name;
    static const OSSymbol *withCString(const char *s) { return new OSSymbol{s}; }
    void release() const { delete this; }
};
struct OSNumber {
    uint64_t raw;
    static OSNumber *withNumber(uint64_t n,unsigned bits) {
        assert(bits==32); return new OSNumber{n};
    }
    void release() const { delete this; }
};
struct OSBoolean { bool value; };
static OSBoolean yes{true},no{false};
static auto *const kOSBooleanTrue=&yes;
static auto *const kOSBooleanFalse=&no;
struct IOService {
    static IOService *getPlatform() { static IOService platform; return &platform; }
};
struct IOPMPowerSource : IOService {
    bool registered=false;
    int updates=0;
    std::map<std::string,int32_t> numbers;
    std::map<std::string,bool> flags;
    bool init() { return true; }
    bool attach(IOService *s) { return s==getPlatform(); }
    void setPSProperty(const OSSymbol *key,OSNumber *v) { numbers[key->name]=int32_t(v->raw); }
    void setPSProperty(const OSSymbol *key,OSBoolean *v) {
        assert(v==kOSBooleanTrue || v==kOSBooleanFalse);
        flags[key->name]=v->value;
    }
    void setBatteryInstalled(bool b) { flags["BatteryInstalled"]=b; }
    void setIsCharging(bool b) { flags["IsCharging"]=b; }
    void setExternalConnected(bool b) { flags["ExternalConnected"]=b; }
    void setExternalChargeCapable(bool b) { flags["ExternalChargeCapable"]=b; }
    void setAtWarnLevel(bool b) { flags["AtWarnLevel"]=b; }
    void setAtCriticalLevel(bool b) { flags["AtCriticalLevel"]=b; }
    void setTimeRemaining(int n) { numbers["TimeRemaining"]=n; }
    void setCurrentCapacity(unsigned n) { numbers["CurrentCapacity"]=int(n); }
    void setMaxCapacity(unsigned n) { numbers["MaxCapacity"]=int(n); }
    void setVoltage(unsigned n) { numbers["Voltage"]=int(n); }
    void setAmperage(int n) { numbers["Amperage"]=n; }
    void updateStatus() { ++updates; }
    void registerService() {
        assert(!registered && updates==1 && flags.at("BatteryInstalled"));
        assert(numbers.at("MaxCapacity")==100 && numbers.at("CurrentCapacity")<=100);
        registered=true;
    }
    virtual ~IOPMPowerSource()=default;
    void release() { delete this; }
};
#include "ErhaiBattery.cpp"

using namespace erhai_battery;
struct Sm8750AdspChannel {};
static Sm8750AdspChannel pmic;
static uint8_t request[24];
static int sendError;
static unsigned sends;
static uint64_t clockMs;
#if defined(ERHAI_BASE5V_TRIAL)
static int usbIdle;
static int (*controlFrame)(const uint8_t *,unsigned);
extern "C" int erhai_usb_charge_idle(void) {return int(usbIdle);}
extern "C" uint64_t sm8750_adsp_now_ms(void) {return clockMs;}
extern "C" {volatile int32_t sm8750_thermal_state=0;}
static Sm8750AdspHealth trialHealth;
static int deferral;
static void (*beforeDispatch)();
extern "C" void sm8750_adsp_health(Sm8750AdspHealth *h) {*h=trialHealth;}
static int publishOnce(Sm8750AdspChannel *channel,const void *data,unsigned n) {
    assert(channel==&pmic && usbIdle && controlFrame);
    return controlFrame(static_cast<const uint8_t *>(data),n);
}
extern "C" void sm8750_adsp_wake(void) {
    if (beforeDispatch) beforeDispatch();
    if (deferral==1) clockMs+=41;
    if (deferral==2) ++usbIdle;
    if (deferral==3) ++trialHealth.link_generation;
    if (deferral==4) sm8750_thermal_state=2;
    if (deferral==5) events.push(0x57);
    if (deferral!=6) erhai_battery_control_pump(publishOnce);
}
#endif
extern "C" int sm8750_thermal_connector(const char *name,int32_t *mc,uint64_t *at) {
    assert(!strcmp(name,"battery-connector") || !strcmp(name,"usb-connector"));
    *mc=!strcmp(name,"usb-connector")?35000:33000;
    *at=clockMs-25;
    return 0;
}
constexpr unsigned baseCount=19;

extern "C" int sm8750_adsp_send(Sm8750AdspChannel *ch,const void *data,uint32_t n) {
    assert(ch==&pmic && n==24);
    memcpy(request,data,n);
    assert(pbat_le32(request)==PBM_OWNER && pbat_le32(request+4)==PBM_TYPE_REQUEST);
    assert(pbat_le32(request+8)==PBM_OP_BATTERY_GET || pbat_le32(request+8)==PBM_OP_USB_GET);
    assert(!pbat_le32(request+12) && !pbat_le32(request+20));
    ++sends;
    return sendError;
}

struct Fixture {
    Sm8750AdspHealth health{};
    PbmState b{};
    Reader reader{};
    uint64_t now=25;
    Fixture() {
        linkUp=lost=sequence=sends=0; inbox={}; published={}; sendError=0;events={};
#if defined(ERHAI_BASE5V_TRIAL)
        usbIdle=false;controlFrame=nullptr;sm8750_thermal_state=0;
        responses={};routeEvents={};dispatch={};deferral=0;beforeDispatch=nullptr;
#endif
        health.version=SM8750_ADSP_HEALTH_VERSION;
        health.dsp_up=health.charger_generation=1;
        health.charger_pd=pdUp;
        reader.channel=&pmic;
        erhai_battery_init(&b);
        for (auto field : fields) if(field.index<PbmFields) b.valid|=pagani_bm_bit(field.index);
        auto *v=b.value;
        v[PbmPresent]=v[PbmUsbOnline]=v[PbmStatus]=1;
        v[PbmCapacity]=8250; v[PbmVoltage]=3911000; v[PbmCurrent]=-1567000;
        v[PbmTemperature]=3149; v[PbmChargeCounter]=9900000;
        v[PbmFull]=12000000; v[PbmDesign]=12140000;
        v[PbmHealth]=1; v[PbmProbe13]=2; v[PbmChargeEnable]=1;
        v[PbmUsbVoltage]=5123456; v[PbmUsbCurrent]=460011;
        v[PbmUsbCurrentMax]=500000; v[PbmUsbInputLimit]=-1;
        v[PbmUsbAdapter]=1; v[PbmUsbRealType]=1;
        erhai_battery_link(1);
    }
    ~Fixture() { OSSafeReleaseNULL(reader.service); }
    unsigned step(unsigned elapsed=20) {
        clockMs=now+=elapsed;
#if defined(ERHAI_BASE5V_TRIAL)
        trialHealth=health;
#endif
        const auto wait=reader.step(now,health);
        record(reader.report);
        return wait;
    }
    void answer(uint32_t error=0) {
        const auto field=fields[reader.cursor];
        assert(pbat_le32(request+8)==field.opcode);
        assert(field.property==(field.index<PbmFields?pagani_bm_property(&b,int(field.index)):erhai_input::prop(field.index)));
        assert(pbat_le32(request+16)==field.property);
        uint8_t packet[25]={};
        auto data=packet+1;
        memcpy(data,request,12);
        pbat_put32(data+12,field.property);
        pbat_put32(data+16,field.index<PbmFields?uint32_t(b.value[field.index]):unsigned(field.index==erhai_input::UsbIn));
        pbat_put32(data+20,error);
        erhai_battery_receive(data,24);
    }
    void sweep(bool good=true) {
        const unsigned before=sends,cycles=reader.report.cycles;
        assert(step(5000)>0);
        for (unsigned i=0;i<count && reader.waiting;i++) {
            assert(reader.cursor>=i && reader.cursor<count && sends==before+i+1);
            if (!cycles) assert(!reader.service);
            answer();
            assert(step()>0);
        }
        assert(!reader.waiting && reader.report.cycles==cycles+unsigned(good));
        if (!good) return;
        assert(reader.service && reader.service->registered);
        const auto ref=erhaipower::mapPower(b,{}, {},now);
        const auto &n=reader.service->numbers;
        const auto &f=reader.service->flags;
        assert(ref.valid && n.at("CurrentCapacity")==ref.percent && n.at("Voltage")==ref.voltageMv);
        assert(n.at("Amperage")==ref.amperageMa && n.at("InstantAmperage")==ref.amperageMa);
        assert(n.at("Temperature")==b.value[PbmTemperature]);
        assert(n.at("AppleRawCurrentCapacity")==ref.rawMah && n.at("AppleRawMaxCapacity")==ref.fullMah);
        assert(n.at("DesignCapacity")==ref.designMah && n.at("TimeRemaining")==65535);
        assert(f.at("ExternalConnected")==ref.online && f.at("AppleRawExternalConnected")==ref.online);
        assert(f.at("FullyCharged")==ref.full && f.at("IsCharging")==ref.charging);
        assert(f.at("TelemetryValid") && f.at("BatteryInstalled"));
    }
};

static void normal() {
    Fixture f;
    erhai_battery_link(0);
    assert(!f.step() && !sends);
    Fixture g;
    g.health.charger_pd=0;
    assert(g.step() && !sends);
    g.health.charger_pd=pdUp;
    g.health.quiet=1;
    assert(g.step() && !sends);
    g.health.quiet=0;
    g.sweep();
    char row[512];
    const int n=erhai_battery_snapshot(row,sizeof row);
    assert(n>0 && size_t(n)==strlen(row));
    assert(strstr(row,"stage=3 ready=1 pct=83 mv=3911 ma=1567 temp=3149 usb=1 charging=1 full=0 "));
    assert(strstr(row,"status=1 capable=1 vbus_mv=5123 ibus_ma=460 in_mw=2356 max_ma=500 icl_ma=-2 adapter=1 real=1 enabled=1 health=1\n"));
    assert(!erhai_battery_snapshot(nullptr,64));
    for (int i=1;i<=n;i++) {
        memset(row,'x',sizeof row);
        assert(!erhai_battery_snapshot(row,unsigned(i)) && !row[0] && row[i]=='x');
    }
    g.b.value[PbmCurrent]=854000;
    g.b.value[PbmStatus]=2;
    g.b.value[PbmUsbOnline]=0;
    g.b.value[PbmCapacity]=200;
    g.sweep();
    assert(g.reader.service->flags.at("AtCriticalLevel") && g.reader.service->flags.at("AtWarnLevel"));
    assert(g.reader.report.input.mw==-1 && g.reader.report.input.maximum==-1 &&
           !g.reader.service->flags.at("ExternalChargeCapable"));
    g.b.value[PbmUsbOnline]=1;
    g.b.value[PbmCapacity]=10000;
    g.b.value[PbmStatus]=4;
    g.sweep();
    assert(g.reader.service->updates==3 && !g.reader.service->flags.at("IsCharging"));
    puts("PASS OPLUS GET packets, single PMIC owner, signed current, capacity, temperature and powerd booleans");
}

static void power() {
    Fixture f;
    auto *v=f.b.value;
    v[PbmStatus]=2; v[PbmCurrent]=1447000;
    f.sweep();
    const auto &p=f.reader.report.input;
    const auto &flags=f.reader.service->flags;
    assert(p.mw==2356 && p.capable && flags.at("ExternalChargeCapable"));
    assert(!flags.at("IsCharging") && f.reader.report.ma==-1447);
    v[PbmUsbCurrent]=v[PbmUsbInputLimit]=v[PbmUsbCurrentMax]=0;
    f.sweep();
    assert(p.mw==0 && p.limit==0 && !p.capable && erhai_battery_external()==1);
    v[PbmUsbVoltage]=11000000;v[PbmUsbCurrent]=6100000;v[PbmUsbCurrentMax]=6100000;
    v[PbmStatus]=1;v[PbmCurrent]=-5000000;
    f.sweep();
    assert(p.mw==67100 && flags.at("IsCharging"));
    v[PbmUsbVoltage]=22000001;v[PbmUsbCurrent]=INT32_MIN;
    v[PbmUsbInputLimit]=INT32_MAX;v[PbmUsbAdapter]=256;
    f.sweep();
    assert(p.mw==-1 && p.ibus==-1 && p.limit==-1 && p.adapter==-1);
    assert(p.maximum==6100 && p.capable);
    v[PbmProbe13]=3100;
    const auto before=sends;
    f.sweep();
    assert(sends==before+baseCount-1 && p.enabled==-1);
    puts("PASS USB source capability, measured input, discharge, release, offline and OPLUS probe");
}

static void chargerHandoff() {
    Fixture f;
    auto *v=f.b.value;
    assert(!erhai_battery_data_allowed());
    auto check=[](bool powered,bool data) {
        assert(erhai_battery_external()==int(powered));
        assert(erhai_battery_data_allowed()==int(data));
    };
    // OPD2413 readback: computer -> unplug -> dedicated charger. The
    // charger reported "charging" even during sustained net discharge.
    v[PbmStatus]=2;v[PbmCurrent]=141000;v[PbmUsbVoltage]=4850000;
    v[PbmUsbCurrent]=1437000; v[PbmUsbInputLimit]=1500000;
    f.sweep();check(true,true);
    v[PbmUsbOnline]=0;
    f.sweep();check(false,false);
    v[PbmUsbOnline]=1;v[PbmUsbAdapter]=2;v[PbmUsbRealType]=8;
    v[PbmStatus]=1;v[PbmCurrent]=1347000;v[PbmUsbVoltage]=5003000;
    v[PbmUsbCurrent]=941000;v[PbmUsbInputLimit]=2000000;v[PbmUsbCurrentMax]=3000000;
    f.sweep();check(true,false);
    assert(f.reader.report.input.mw==4707 && !f.reader.report.charging);
    v[PbmUsbCurrent]=0;v[PbmCurrent]=4261000;v[PbmUsbVoltage]=5190000;
    f.sweep();check(true,false);
    assert(!f.reader.report.charging && f.reader.report.input.mw==0);
    for (int type:{-1,0,9,0x80,0x81,0x82}) {
        v[PbmUsbAdapter]=type;
        f.sweep();check(true,false);
    }
    for (int type:{1,3,17}) {
        v[PbmUsbAdapter]=type;
        f.sweep();check(true,true);
        v[PbmUsbAdapter]=2;
        f.sweep();check(true,false);
    }
    v[PbmUsbOnline]=0;
    f.sweep();check(false,false);
    v[PbmUsbAdapter]=0;v[PbmUsbOnline]=1;
    f.sweep();check(true,true);
    erhai_battery_transport_lost();
    assert(!erhai_battery_data_allowed());
    puts("PASS Mac to DCP to Mac, online independent of data session, uncertain source and transport loss");
}

static void partial() {
    for (unsigned mode=0;mode<4;mode++) {
        Fixture f;
        f.sweep();
        assert(f.step(5000));
        while (fields[f.reader.cursor].index!=PbmUsbCurrent) { f.answer();assert(f.step()); }
        const auto i=f.reader.cursor;
        uint8_t stale[24]={};
        memcpy(stale,request,12);pbat_put32(stale+12,3);pbat_put32(stale+16,9000000);
        if (mode==0) { f.answer(5);assert(f.step()); }
        if (mode==1) assert(f.step(1000));
        if (mode==2) { f.answer();assert(f.step(1000)); }
        if (mode==3) {
            inbox.arm(Mailbox::Writing);
            assert(f.step(1000) && f.reader.cursor==i);
            inbox.arm(Mailbox::Ready);
            assert(f.step());
        }
        assert(f.reader.cursor==i+1);
        erhai_battery_receive(stale,24);
        assert(!inbox.ready());
        while (f.reader.waiting) { f.answer(); assert(f.step()); }
        const auto &p=f.reader.report.input;
        assert(f.reader.report.stage==3 && erhai_battery_external()==1 && p.ibus==-1 && p.mw==-1);
        assert(p.vbus==5123 && p.maximum==500 && f.reader.report.timeout==unsigned(mode!=0));
        auto before=sends;
        f.sweep();
        assert(sends==before+baseCount-unsigned(mode!=0));
        assert(p.ibus==(mode?-1:460));
    }
    puts("PASS optional error, timed out field quarantine, concurrent writer, late reply and USB continuity");
}

static void rejects() {
    Fixture g;
    g.step();
    uint8_t bad[32]={};
    erhai_battery_receive(nullptr,24);
    for (unsigned i=0;i<32;i++) erhai_battery_receive(bad,i);
    for (unsigned off : {0u,4u,8u,12u}) {
        memcpy(bad,request,12); pbat_put32(bad+12,2);
        pbat_put32(bad+off,~0u); erhai_battery_receive(bad,24);
    }
    for (auto op : {PBM_OP_USB_GET,PBM_OP_BATTERY_SET,PBM_OP_USB_SET,PBM_OP_SET_NOTIFY,PBM_OP_NOTIFY}) {
        memcpy(bad,request,12);pbat_put32(bad+8,op);erhai_battery_receive(bad,24);
    }
    assert(!inbox.ready() && sends==1);
    g.answer(5);
    g.answer();
    assert(g.step() && g.reader.report.error==5 && !g.reader.service);
    g.sweep();
    g.step(5000);
    assert(g.step(1000) && g.reader.expired && g.reader.report.timeout==1);
    assert(!g.reader.service->flags.at("BatteryInstalled") && !g.reader.service->flags.at("TelemetryValid"));
    const auto sent=sends;
    g.step(20000);
    assert(sends==sent);
    g.answer();
    assert(g.step() && !g.reader.waiting && g.reader.report.cycles==1);
    g.sweep();
    sendError=-1;
    assert(g.step(5000) && !g.reader.waiting && g.reader.report.error==-1);
    puts("PASS malformed, unrelated, duplicate, DSP-error and late replies, timeout drain, queue backpressure");
}

static void eventAndDrop() {
    Fixture f;
    f.sweep();
    assert(sends==baseCount && f.reader.due==f.now+5000);
    uint8_t notif[16]={};
    pbat_put32(notif,PBM_OWNER);pbat_put32(notif+4,PBM_TYPE_NOTIFY);
    pbat_put32(notif+8,PBM_OP_NOTIFY);pbat_put32(notif+12,0x57);
    erhai_battery_receive(notif,16);
    auto *v=f.b.value;
    v[PbmUsbAdapter]=2;v[PbmUsbRealType]=8;
    v[PbmStatus]=1;v[PbmCurrent]=1347000;v[PbmUsbVoltage]=5003000;
    v[PbmUsbCurrent]=941000;v[PbmUsbInputLimit]=2000000;v[PbmUsbCurrentMax]=3000000;
    assert(f.step(500) && f.reader.waiting);
    for(unsigned k=0;k<count;++k){ f.answer();assert(f.step()); }
    assert(sends==baseCount+count && f.reader.due==f.now+240);
    assert(f.reader.report.input.mw==4707 && f.reader.report.observation.usbMc==35000);
    v[PbmUsbCurrent]=0;v[PbmUsbVoltage]=5190000;v[PbmCurrent]=4261000;
    f.sweep();
    f.sweep();
    assert(f.reader.report.losses==1 && !f.reader.report.recoveries);
    assert(f.reader.report.observation.blocked & erhai_input::Adapter);
    assert(!erhai_battery_data_allowed());
    char row[1024];
    int n=erhai_charge_snapshot(row,sizeof row);
    assert(n>0 && strstr(row,"events=1 kind=87 ") && strstr(row,"loss=1 back=0"));
    assert(!erhai_charge_snapshot(row,unsigned(n)) && !row[0]);
    v[PbmUsbCurrent]=991000;
    f.sweep();
    assert(f.reader.report.recoveries==1 && !f.reader.report.charging);
    assert(f.step(240));
    erhai_battery_receive(notif,16);
    assert(!inbox.ready());
    for(unsigned k=0;k<count;++k){ f.answer();assert(f.step()); }
    assert(f.reader.report.observation.blocked & erhai_input::Stale);
    assert(f.reader.report.chargeOnly);
    erhai_battery_transport_lost();
    assert(!erhai_charge_snapshot(row,sizeof row));
    puts("PASS DCP transition, timed refresh, input loss, no false charging, asynchronous PMIC event");
}

static void batteryCases() {
    normal();rejects();power();partial();chargerHandoff();eventAndDrop();
    for (auto field : fields) {
        if (field.optional) continue;
        Fixture f;
        f.b.value[field.index]=INT32_MIN;
        f.sweep(false);
        assert(!f.reader.service);
        f.b.value[field.index]=INT32_MAX;
        f.sweep(false);
        assert(!f.reader.service);
    }
    for (int fault=0;fault<7;fault++) {
        Fixture f;
        f.sweep();
        if (fault==0) ++f.health.link_generation;
        if (fault==1) ++f.health.charger_generation;
        if (fault==2) f.health.fatal=1;
        if (fault==3) f.health.crash[0]=1;
        if (fault==4) erhai_battery_transport_lost();
        if (fault==5) erhai_battery_link(0);
        if (fault==6) f.health.charger_pd=0;
        assert(!f.step(5000) && sends==baseCount && !f.reader.service->flags.at("BatteryInstalled"));
    }
    puts("PASS no publication on invalid data, no PMIC traffic after ADSP loss or generation change");
}
#ifndef ERHAI_BATTERY_FIXTURE
int main() {batteryCases();}
#endif
