// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only regression for the domestic 24926 profile. Both SC8547A devices,
// adapter and PMIC are models. No USB, register or GLINK access.
#ifndef ERHAI_IPADOS27
#error Build with -DERHAI_IPADOS27=1
#endif
#define ERHAI_SESSION_FIXTURE_ONLY 1
#include "../pump/tests/session.cpp"
#include "ChargeModel.h"

static void curves(bool dump) {
    using namespace erhaipower::envelope;
    int steps[2]={};
    for (int k=0;k<2;k++) {
        unsigned i=0;
        for (int soc:{20,35,55,75,85,90}) for (int temp:{0,50,120,160,210,350,440}) {
            const auto *c=k?selectPps(soc,temp):select(soc,temp);
            assert(c && c->count && c->steps[c->count-1].last);
            if (dump) printf("%s %u [", k?"pps":"svooc",i);
            for (unsigned j=0;j<c->count;j++) {
                const auto &s=c->steps[j];
                assert(s.ma>0 && s.ma<=(k?3000:6100));
                assert(s.last==(j+1==c->count));
                if (dump) printf("%s[%u,%u,%u]",j?",":"",s.mv,s.ma,unsigned(s.last));
                steps[k]++;
            }
            if (dump) puts("]");
            i++;
        }
        assert(i==42);
    }
    assert(steps[0]==260 && steps[1]==162);
}
static void role() {
    namespace ep=erhaipower;
    ep::Facts f;
    f.battery.known=f.battery.qualified=true;
    f.battery.capacity=4500; f.battery.mv=3900; f.battery.temp=250;
    f.battery.fccKnown=f.battery.fccMaxKnown=f.battery.enableKnown=true;
    f.battery.fccUA=4000000;f.battery.fccMaxUA=6000000;f.battery.enable=1;
    f.port.known=f.port.sink=f.port.connected=true;
    f.usb.known=f.usb.online=true;
    f.usb.vbusUV=5000000;f.usb.iclUA=1500000;
    f.usb.adapterType=2;
    assert(!ep::qualifiedSupply(f));
    f.guard={true,true,true,true,true,1000,3000};
    assert(ep::qualifiedSupply(f));
    auto iterate=[](ep::ChargeModel &model,ep::Facts &facts,unsigned i) {
        const unsigned now=1000+200*i;
        facts.pump.seen=model.pumpWant.sequence;
        const auto w=model.decide(facts,now);
        if (w.valid) {
            assert(w.lever!=ep::PpsMa || w.value<=3000);
            model.ack(0,now);
            if (w.lever==ep::Icl) facts.usb.iclUA=w.value;
            if (w.lever==ep::Fcc) facts.battery.fccUA=w.value;
            if (w.lever==ep::ChgEn) facts.battery.enable=w.value;
        }
    };
    for(int n=0;n<13;n++) {
        auto bad=f;
        switch(n) {
            case 0:bad.guard.boardMatched=false;break;
            case 1:bad.guard.dataReleased=false;break;
            case 2:bad.guard.thermalOk=false;break;
            case 3:bad.guard.connectorsOk=false;break;
            case 4:bad.guard.adapterVerified=false;break;
            case 5:bad.guard.gaugeAgeMs++;break;
            case 6:bad.guard.connectorAgeMs++;break;
            case 7:bad.battery.qualified=false;break;
            case 8:bad.port.sink=false;break;
            case 9:bad.port.known=false;break;
            case 10:bad.usb.adapterType=1;break;
            case 11:bad.usb.adapterType=3;break;
            case 12:bad.usb.online=false;break;
        }
        assert(!ep::qualifiedSupply(bad));
        ep::ChargeModel model;
        bad.pump.ready=bad.pump.ppsReady=true;
        for (unsigned i=0;i<100;i++) {
            iterate(model,bad,i);
            assert(!model.pumpWant.session && !model.supply.raisedPath());
        }
    }
    // Even when a known adapter is present, hand back to the data path on
    // losing exclusive ownership. A computer must never enter the pump path.
    for (unsigned type:{0u,1u,2u,3u,5u,9u}) {
        auto source=f;
        source.usb.adapterType=type;
        source.pump.ready=true;
        ep::ChargeModel model;
        for (unsigned i=0;i<100 && !model.pumpWant.session;i++) iterate(model,source,i);
        assert(model.pumpWant.session==(type==2));
        if (type==2) {
            source.guard.dataReleased=false;
            iterate(model,source,101);
            assert(!model.pumpWant.session);
        }
    }
    for (auto ua:{500000u,2000000u,3000000u}) {
        ep::Supply pd,qc;
        ep::Source s;
        s.fixedUA=ua;s.online=s.portKnown=s.pd=true;
        pd.update(f,s,true,3000000,1);
        assert(pd.path==ep::Supply::Fixed9 && pd.lockedUA==(ua<2000000u?ua:2000000u));
        s.fixedUA=0;s.pd=false;s.hvdcp=true;
        f.usb.maxUA=ua;f.usb.maxKnown=true;
        qc.update(f,s,true,3000000,1);
        assert(qc.path==ep::Supply::Qc9 && qc.lockedUA==pd.lockedUA);
    }
    f.port.pd=true;f.port.pdos=2;
    f.port.pdo[0]=(100u<<10)|300u;
    f.port.pdo[1]=(3u<<30)|(110u<<17)|(33u<<8)|100u;
    assert(ep::classify(f,9000).ppsMa==3000);
    f.usb.ppsMaxKnown=true;f.usb.ppsMaxMa=1750;
    assert(ep::classify(f,9000).ppsMa==1750);
}
namespace guardTests {
namespace ep = erhaipower;
constexpr uint32_t kFixed = (180u<<10) | 300u;
constexpr uint32_t kPps = (3u<<30) | (110u<<17) | (33u<<8) | 100u;
struct Fixture {
    ep::ChargeModel model;
    ep::Facts f;
    uint64_t now=100;
    Fixture() {
        f.guard={true,true,true,true,true,20,20};
        f.battery.known=f.battery.qualified=true;
        f.battery.temp=250; f.battery.mv=3900; f.battery.capacity=4400;
        f.battery.fccKnown=f.battery.fccMaxKnown=f.battery.enableKnown=true;
        f.battery.fccUA=4000000; f.battery.fccMaxUA=6000000; f.battery.enable=1;
        f.usb.known=f.usb.online=f.usb.maxKnown=f.usb.ppsMaxKnown=true;
        f.usb.adapterType=8; f.usb.vbusUV=5000000; f.usb.maxUA=3000000;
        f.usb.iclUA=1500000; f.usb.ppsMaxMa=3000;
        f.port.known=f.port.connected=f.port.sink=f.port.pd=true;
        f.port.pdos=3; f.port.pdo[0]=(100u<<10)|300u;
        f.port.pdo[1]=kFixed; f.port.pdo[2]=kPps;
        f.pump.ppsReady=true;
    }
    ep::Write decide() { return model.decide(f,now+=20); }
    void ack(int result=0) {
        assert(model.levers.inFlight);
        const auto w=model.levers.pending;
        model.ack(result,now);
        if (result) return;
        if (w.lever==ep::ChgEn) f.battery.enable=w.value;
        if (w.lever==ep::Fcc) f.battery.fccUA=w.value;
        if (w.lever==ep::Icl) f.usb.iclUA=w.value;
    }
    // Build real model state via its public decisions and acknowledgements.
    // Stop with the requested step actually sent and awaiting the reply.
    void pending(ep::ChargeModel::PpsScript kind,unsigned index) {
        for (int tick=0;tick<100;++tick) {
            f.pump.seen=model.pumpWant.sequence;
            if (model.pumpWant.session) {
                f.pump.end=PumpStatus::Running;
                f.pump.needsBuckOff=true;
                f.pump.ppsTargetMa=f.pump.ppsCellMa=3000;
                f.pump.ppsWantMv=model.pumpWant.ppsEntered?8500:8400;
                f.pump.ppsWantMa=model.pumpWant.ppsEntered?1200:1000;
            }
            const auto w=decide();
            if (!w.valid) continue;
            if (model.ppsScript==kind && model.levers.script.at==index) {
                assert(model.levers.scripted && model.pumpWant.session);
                return;
            }
            ack();
        }
        assert(false);
    }
    void fixed(bool qc) {
        f.pump.ppsReady=false;
        f.port.pd=!qc; f.port.pdos=qc?0:2;
        f.usb.adapterType=qc?0x80:6;
    }
    static void safe(ep::Write w) {
        if (!w.valid) return;
        if (w.lever==ep::PpsMv || w.lever==ep::Pdo || w.lever==ep::Qc)
            assert(w.value==5000);
        else assert(!w.value && (w.lever==ep::ChgEn || w.lever==ep::Mos ||
                                 w.lever==ep::FastAllow || w.lever==ep::PpsEn));
    }
    void drain(bool pps) {
        f.pump.seen=model.pumpWant.sequence;
        f.pump.end=PumpStatus::Idle;
        f.pump.delivering=false;
        bool mosOff=false,ppsOff=false,returned=false;
        for (int tick=0;tick<30;++tick) {
            const auto w=decide();
            assert(!model.pumpWant.session && !model.supply.raisedPath());
            safe(w);
            if (!w.valid) continue;
            mosOff|=w.lever==ep::Mos;
            ppsOff|=w.lever==ep::PpsEn;
            returned|=w.lever==ep::Pdo || w.lever==ep::Qc;
            ack();
        }
        assert(returned && (!pps || (mosOff && ppsOff)));
    }
};
static void revoke(Fixture &t, unsigned reason) {
    switch(reason) {
        case 0: t.f.guard.dataReleased=false; break;
        case 1: t.f.guard.thermalOk=false; break;
        case 2: t.f.guard.connectorsOk=false; break;
        case 3: t.f.guard.adapterVerified=false; break;
        case 4: t.f.guard.gaugeAgeMs=1001; break;
        case 5: t.f.guard.connectorAgeMs=3001; break;
        case 6: t.f.battery.qualified=false; break;
        case 7: t.f.port.known=false; break;
        case 8: t.f.port.sink=false; break;
        case 9: t.f.port.connected=false; break;
        case 10: t.f.usb.known=false; break;
        case 11: t.f.usb.online=false; break;
        case 12: t.f.usb.adapterType=17; break;
        case 13: t.f.usb.adapterType=9; break;
        case 14: t.f.usb.vbusUV=0; break;
        case 15: t.f.usb.vbusUV=11000000; break;
        case 16: t.f.guard.boardMatched=false; break;
        case 17: t.f.stop=true; break;
        case 18: t.f.inputSuspend=true; break;
        case 19: t.f.battery.known=false; break;
        case 20: t.f.pump.faulted=true; break;
        case 21: t.f.pump.blocked=true; break;
        case 22: t.f.port.pdo[0]|=1u<<26; break; // USB communication
        case 23: t.f.port.pdos=0; break;
        case 24: t.f.usb.ppsMaxKnown=false; break;
        case 25: t.f.usb.ppsMaxMa=0; break;
        case 26: t.f.usb.ppsMaxMa=500; break;
        case 27: t.f.port.pdo[2]=0; break;
        case 28: t.f.pump.ppsReady=false; break;
        case 29: t.f.pump.seen--; break;
        case 30: t.f.pump.end=PumpStatus::Failed; break;
        case 31: t.f.pump.ppsWantMa=0; break;
        case 32: t.f.pump.ppsWantMv=0; break;
        case 33: t.f.battery.fccMaxKnown=false; break;
        case 34: t.f.usb.ppsMaxMa=5001; break;
        case 35: t.f.pump.ppsCellMa=3001; break;
        case 36: t.f.pump.ppsTargetMa=3001; break;
        case 37: t.f.pump.ppsWantMv=10501; break;
        case 38: t.f.pump.ppsWantMa=3001; break;
        case 39: t.f.battery.temp=510; break;
        default: assert(false);
    }
}
static void scripts() {
    using Script = ep::ChargeModel::PpsScript;
    for (auto kind:{Script::Entry,Script::Request})
        for (unsigned i=0;i<(kind==Script::Entry?9u:2u);++i) {
            Fixture base;
            base.pending(kind,i);
            for (unsigned why=0;why<40;++why) for (bool inFlight:{true,false}) {
                Fixture t=base;
                if (!inFlight) t.ack();
                const auto before=t.f;
                revoke(t,why);
                const auto seq=t.model.pumpWant.sequence;
                assert(!t.decide().valid && !t.model.pumpWant.session);
                assert(t.model.pumpWant.sequence!=seq && !t.model.pumpWant.ppsEntered);
                assert(!t.model.pumpWant.buckSampled && !t.model.pumpWant.ppsLimitMa);
                assert(t.model.levers.inFlight==inFlight);
                t.f=before;  // guard restored before the previous write returns
                assert(!t.decide().valid);
                if (inFlight) t.ack(why%2 ? 0 : -60);
                const auto first=t.model.levers.script.at;
                t.model.ack(0,t.now);  // an ACK with nothing outstanding cannot advance shutdown
                assert(first==0 && !t.model.levers.script.at);
                t.now+=10000;
                assert(!t.decide().valid); // time alone cannot confirm a pump stop
                t.drain(true);
            }
        }
}
static void fixed() {
    for (bool qc:{false,true}) for (bool standby:{false,true}) {
        Fixture base;
        base.fixed(qc);
        const auto raise=qc?ep::Qc:ep::Pdo;
        for (unsigned i=0;i<30;++i) {
            const auto w=base.decide();
            if (!w.valid) continue;
            if (standby ? (w.lever==ep::Icl && w.value==500000) : (w.lever==raise && w.value==9000)) break;
            base.ack();
        }
        assert(base.model.levers.inFlight && base.model.levers.pending.lever==(standby?ep::Icl:raise));
        for (unsigned why=0;why<(qc?22u:24u);++why) for (bool inFlight:{true,false}) {
            Fixture t=base;
            if (!inFlight) t.ack();
            revoke(t,why);
            const auto w=t.decide();
            assert(!t.model.supply.raisedPath());
            Fixture::safe(w);
            if (inFlight) { assert(!w.valid); t.ack(); }
            else if (w.valid) t.ack();
            t.f=base.f;
            t.drain(false);
        }
        for (bool lost:{false,true}) {
            Fixture t=base;
            t.ack();
            if (qc) {
                t.f.usb.maxKnown=!lost;
                t.f.usb.maxUA=lost?0:900000;
            } else t.f.port.pdo[1]=lost?0:((180u<<10)|90u);
            Fixture::safe(t.decide());
            assert(!t.model.supply.raisedPath());
        }
    }
}
static void interrupted() {
    using Script=ep::ChargeModel::PpsScript;
    for (int reset=0;reset<3;++reset) {
        Fixture t;
        t.pending(Script::Entry,3);
        switch (reset) {
            case 0: t.model.transportReset();break;
            case 1: t.model.wake();break;
            case 2: t.model.firmwareReset();break;
        }
        assert(!t.model.pumpWant.session && !t.model.levers.inFlight);
        t.model.ack(0,t.now);
        t.drain(true);
    }
    // A source resembled a DCP earlier. As soon as the evidence is
    // ambiguous, the adapter cannot retake the data lines or request AICL.
    for (unsigned type:{0u,1u,3u,5u,9u,17u}) {
        Fixture t;
        t.fixed(true);t.f.usb.adapterType=2;t.f.pump.ready=true;
        for (int i=0;i<50 && !t.model.pumpWant.session;++i) {
            t.f.pump.seen=t.model.pumpWant.sequence;
            if (t.decide().valid) t.ack();
        }
        assert(t.model.pumpWant.session && t.model.pumpWant.kind==ep::PumpWant::Svooc);
        t.f.pump.seen=t.model.pumpWant.sequence;
        t.f.pump.responded=true;t.f.pump.end=PumpStatus::Running;
        if (t.decide().valid) t.ack();
        assert(t.model.supply.pump.evidence);
        t.f.usb.adapterType=type;
        assert(!t.decide().valid && !t.model.pumpWant.session && !t.model.supply.pump.evidence);
        t.f.pump.seen=t.model.pumpWant.sequence;t.f.pump.end=PumpStatus::Idle;
        for (int i=0;i<10;++i) {
            const auto w=t.decide();
            Fixture::safe(w);
            if (w.valid) t.ack();
        }
    }
}
static void detach() {
    for (bool refuse:{true,false}) {
        Fixture t;
        const auto original=t.f;
        t.pending(ep::ChargeModel::PpsScript::Request,1);
        t.ack();
        t.f.guard.adapterVerified=false;
        assert(!t.decide().valid && !t.model.pumpWant.session);
        t.f.pump.seen=t.model.pumpWant.sequence;t.f.pump.end=PumpStatus::Idle;
        for (int n=0;n<20;++n) {
            const auto w=t.decide();
            Fixture::safe(w);
            if (w.valid) t.ack(refuse && w.lever==ep::Mos ? -60 : 0);
        }
        const auto id=t.model.pumpWant.attachment;
        t.f.usb.online=false;t.f.usb.vbusUV=0;
        assert(!t.decide().valid && t.model.pumpWant.attachment==id); // still plugged
        t.f.port.connected=false;t.f.guard.connectorAgeMs=3001;
        assert(!t.decide().valid && t.model.pumpWant.attachment==id); // stale
        t.f.guard.connectorAgeMs=0;
        assert(!t.decide().valid && t.model.pumpWant.attachment==id+unsigned(!refuse));
        t.f=original;
        if (!refuse) t.pending(ep::ChargeModel::PpsScript::Entry,0);
        else assert(!t.decide().valid && !t.model.pumpWant.session);
    }
}
static void cold() {
    for (unsigned why=0;why<24;++why) {
        Fixture t;
        revoke(t,why);
        for (int i=0;i<30;++i) assert(!t.decide().valid && !t.model.pumpWant.session);
    }
}
} // namespace guardTests

int main(int argc,char **argv) {
    const bool dump=argc==2 && !strcmp(argv[1],"curves");
    curves(dump);
    if (dump) return 0;
    role();
    guardTests::cold();
    guardTests::scripts();
    guardTests::fixed();
    guardTests::interrupted();
    guardTests::detach();
    puts("PASS 880 PPS guard cuts, 184 fixed/QC guard cuts, lower grants, role change, transport loss, stop ACK and detach");
    assert(entryCode(0x2b)==60);
    const auto reference=ladder(0x6c,61);
    for (auto id:{0x6c,0x4b,0x65,0x3b,0x69,0x32,0x51}) {
        assert(entryCode(id)==61 && ladder(id,61)==reference);
        assert(entryCode(id,56,250)==30);
    }
    for (int ma : {13600,13601}) {
        Sim sim;
        sim.deliver();
        sim.in.gauge.ma=ma;
        sim.flow(700);
        assert((sim.out.status.end!=PumpStatus::Running)==(ma>13600));
        if (ma>13600) assert(!sim.routed && !sim.pump[0].on() && !sim.pump[1].on());
    }
    for (int ma:{7400,7401}) {
        Bench b;
        b.open(5000);b.run(5000);
        assert(b.sim.out.status.delivering);
        b.sim.in.gauge.ma=ma;b.run(10000);
        assert(!b.requests.empty());
        for (const auto &q:b.requests) assert(q.second<=3000 && q.first<=11000);
        assert((b.sim.out.status.end!=PumpStatus::Running)==(ma>7400));
        if (ma>7400) assert(!strcmp(b.sim.s.lastExit,"battery-overcurrent"));
    }
    protections();unplug();staleGauge();config();fence();
    puts("PASS 24926 67W model, PPS 33W and fixed PD/QC 18W limits, data role, thermal, cutoff, unplug and sensor loss");
}
