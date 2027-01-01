// SPDX-License-Identifier: BSD-2-Clause-Patent
// Simulated mailbox only. No link to an actual USB, PMIC or ADSP transport.
#include "ErhaiPortContract.h"
#include "ErhaiBaseSupply.h"
#include "ChargeModel.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

enum class Mode { Normal, NoPd, Pps, Late, Gone, Change, Notify, Truncate, Invalid, Oversize, Fail, Host };
// Label-derived VCBAUACH fixture, not a capture or permission to select a PDO.
constexpr uint32_t vcba[] = {
    (100u<<10)|300, (180u<<10)|300, (240u<<10)|300, (300u<<10)|300, (400u<<10)|325,
    (3u<<30)|(210u<<17)|(33u<<8)|60
};
struct Port {
    erhai_input::PortContract owner{};
    uint64_t now=10;
    uint32_t flags=(1u<<19)|(3u<<16), rdo=(2u<<28)|(160u<<10)|160u;
    unsigned cmd=0,reads=0,lists=0,stage=0;
    unsigned version=0x110, statusBytes=9;
    bool sinkPath=false;
    uint8_t out[544]{};
    Mode mode;
    bool observeOnly=false;
    unsigned padded=0;
    unsigned vcbaSize=0;
    uint32_t duringList=0;
    unsigned batteryStatus=0,features=0,connectors=1;
    bool buck=false, malformedLast=false, changedList=false;
    bool extraWord=false;
    uint8_t hint[24]{};
    int notify(uint32_t cci,uint64_t epoch=1) {
        pbat_put32(hint,SM8750_CONTRACT_OWNER);pbat_put32(hint+4,2);
        pbat_put32(hint+8,SM8750_CONTRACT_NOTIFY);pbat_put32(hint+12,cci);
        return owner.receive(epoch,now,hint,sizeof hint);
    }
    explicit Port(Mode m,bool observation=false,bool record=false,bool buckOnly=false,bool fixedOnly=false):
        mode(m),observeOnly(observation),buck(buckOnly) {
        assert(fixedOnly?owner.observeFixed(1):buckOnly?owner.observeBuck(1):
               observation?owner.observe(1,record):owner.link(1));
        if (buckOnly) {
            vcbaSize=512;flags=0x200b5a44;rdo=0x1304b12c;batteryStatus=2;
        }
        if (m==Mode::NoPd) {flags=(1u<<19)|(1u<<16);rdo=0;}
        if (m==Mode::Pps) rdo=(3u<<28)|(450u<<9)|40u;
    }
    void send(unsigned extraCci=0,unsigned delay=0) {
        assert(!owner.next(now,true,out)); // scalar owner busy
        unsigned bytes=owner.next(now,false,out);
        if (!bytes) return;
        ++reads;
        assert(!owner.snapshot(now) && !owner.next(now,false,out));
        uint32_t op=pbat_le32(out+8),receiver=pbat_le32(out);
        assert(pbat_le32(out+4)==1);
        uint8_t reply[544]={};
        pbat_put32(reply,receiver);pbat_put32(reply+4,1);pbat_put32(reply+8,op);
        unsigned len=0;
        if (receiver==PBM_OWNER) {
            assert(op==ERHAI_READ_PDOS && bytes==16 && pbat_le32(out+12)==512 && stage==2*lists+1);
            ++lists;
            if (mode==Mode::Fail) {owner.sendFailed();return;}
            if (mode==Mode::Gone) {owner.detach();return;}
            if (mode==Mode::Notify) {
                pbat_put32(reply,SM8750_CONTRACT_OWNER);pbat_put32(reply+4,2);
                pbat_put32(reply+8,SM8750_CONTRACT_NOTIFY);
                assert(owner.receive(1,now,reply,24)==-1);return;
            }
            len=mode==Mode::Truncate?527:528;
            pbat_put32(reply+20,(100u<<10)|300u|(mode==Mode::Host?(1u<<26):0));
            pbat_put32(reply+24,(180u<<10)|200u);
            pbat_put32(reply+28,(3u<<30)|(110u<<17)|(33u<<8)|60u);
            pbat_put32(reply+524,mode==Mode::Oversize?40:20);
            if (padded) {
                pbat_put32(reply+524,512);
                if (padded==2) pbat_put32(reply+24,0);
                if (padded==3) pbat_put32(reply+48,0x1234);
                if (padded==4) pbat_put32(reply+524,516);
            }
            if (mode==Mode::Late) now+=1000;
            if (mode==Mode::Invalid) pbat_put32(reply+20,0);
            if (vcbaSize) {
                pbat_put32(reply+12,3000); pbat_put32(reply+16,21000);
                for (unsigned i=0;i<6;++i) pbat_put32(reply+20+i*4,vcba[i]);
                if (buck) pbat_put32(reply+20,0x0a01912c);
                if (changedList) pbat_put32(reply+24,vcba[1]-1); // valid PDO, different source
                if (malformedLast) pbat_put32(reply+40,0xffffffffu);
                if (mode==Mode::Host) pbat_put32(reply+20,vcba[0]|(1u<<26));
                if (extraWord) pbat_put32(reply+520,1);
                pbat_put32(reply+524,vcbaSize);
            }
            if (duringList) {
                const auto rc=notify(duringList);
                assert(!owner.next(now,false,out));
                if (rc<0) return;
                assert(rc==1 && owner.busy());
            }
        } else {
            assert(receiver==SM8750_CONTRACT_OWNER);
            if (op==SM8750_CONTRACT_WRITE) {
                assert(bytes==(version>=0x200?544u:64u));
                cmd=pbat_le32(out+20)&0xff;
                assert(cmd==1 || cmd==4 || cmd==5 || cmd==6 || cmd==0x12);
                if (buck && owner.state().stage==Sm8750ContractEnableEvents) {
                    const uint32_t expected=0xda050005u|((features&64)?0x20000u:0u)|((features&128)?0x800000u:0u);
                    assert(pbat_le32(out+20)==expected && owner.state().command==expected);
                }
                len=16;
            } else {
                assert(op==SM8750_CONTRACT_READ && bytes==12);
                len=version>=0x200?544u:64u;
                pbat_put32(reply+12,version);
                uint32_t cci=0;
                switch(cmd) {
                    case 1:cci=1u<<27;break;
                    case 4:cci=1u<<29;break;
                    case 5:cci=1u<<31;break;
                    case 6:cci=(1u<<31)|(16u<<8);reply[32]=uint8_t(connectors);reply[33]=uint8_t(features);break;
                    case 0x12:
                        cci=(1u<<31)|(statusBytes<<8);
                        ++stage;
                        pbat_put32(reply+28,flags);
                        pbat_put32(reply+32,(mode==Mode::Change && stage==2)?0:rdo);
                        reply[36]=uint8_t(batteryStatus);
                        if (sinkPath) reply[38]=0x80;
                        break;
                }
                pbat_put32(reply+16,cci|extraCci);
                cmd=0;
            }
        }
        now+=delay;
        assert(owner.receive(99,now,reply,len)==0);
        owner.receive(1,now,reply,len);
    }
    void beforeList() {
        for (int i=0;i<100;++i) {
            if (owner.state().stage==Sm8750ContractVerify && !owner.state().wire) {
                assert(owner.pending() && !owner.busy() && stage==1 && !lists);
                return;
            }
            send();now+=20;
        }
        assert(false);
    }
    void buckStatus(uint32_t event=2) {
        const unsigned before=stage;
        for (int i=0;i<100 && owner.pending();i++) {
            auto &s=owner.state();
            if (s.stage==Sm8750ContractVerify && !s.wire) {
                assert(stage==before+1 && !owner.busy());
                return;
            }
            send(s.stage==Sm8750ContractStatus && s.wire==2 ? event : 0);
            now+=20;
        }
        assert(false);
    }
    void runToFinalAck() {
        for (int i=0;i<100;++i) {
            const auto &s=owner.state();
            assert(owner.pending() && !owner.busy());
            if (s.stage==Sm8750ContractAck && s.next_stage==Sm8750ContractCommit && s.wire==2) {
                assert(cmd==4);
                return;
            }
            send();now+=20;
        }
        assert(false);
    }
    void batteryGuard() {
        using namespace erhai_input;
        int32_t v[Fields]{};
        v[PbmTemperature]=3000;v[PbmProbe13]=2;
        v[PbmUsbOnline]=v[UsbIn]=v[PbmHealth]=v[PbmPresent]=1;
        v[PbmChargeEnable]=v[PbmAuth]=v[PbmHmac]=1;
        v[PbmVoltage]=4150000;v[PbmCapacity]=8300;
        v[PbmUsbCurrentMax]=3000000;v[PbmUsbInputLimit]=2000000;
        v[PbmChargeLimit]=1000000;v[PbmChargeLimitMax]=6000000;
        v[PbmUsbVoltage]=5202000;v[PbmCurrent]=3737000;
        v[PbmUsbAdapter]=2;v[PbmUsbRealType]=8;
        Context ctx{now,now-100,{66502,now},{32631,now},true,true,true,true,false,false,false,nullptr};
        erhaipower::Facts facts{};
        erhaipower::ChargeModel model;
        auto take=[&](){return owner.sample(v,ctx,facts);};
        auto initial=take();
        assert((initial.blocked&Thermal) && (initial.blocked&Adapter));
        assert(take().blocked&Thermal);
        ctx.now+=2000;ctx.started+=2000;ctx.usb={32775,ctx.now};ctx.battery={31983,ctx.now};
        assert(take().blocked&Thermal);
        ctx.now+=1000;ctx.started+=1000;ctx.usb={32900,ctx.now};ctx.battery={31974,ctx.now};
        assert(take().blocked==(Adapter|Thermal) && !model.decide(facts,ctx.now).valid);
        v[PbmUsbRealType]=2;
        auto waitForFreshPair=[&](){
            // Neither the last rejected temperatures nor one newer pair is
            // enough. Re-reading the same timestamps must not warm the gate.
            assert(take().blocked==Thermal && facts.stop && !erhaipower::qualifiedSupply(facts));
            ctx.now+=200;ctx.started+=200;ctx.usb.at=ctx.now;
            assert(take().blocked==Thermal);
            ctx.battery.at=ctx.now;
            assert(take().blocked==Thermal && facts.stop);
            assert(take().blocked==Thermal && !facts.guard.thermalOk);
            ctx.now+=200;ctx.started+=200;ctx.battery.at=ctx.now;
            assert(take().blocked==Thermal);
            ctx.usb.at=ctx.now;
            assert(take().usable() && !facts.stop && erhaipower::qualifiedSupply(facts));
        };
        waitForFreshPair();
        ctx.dataReleased=false;
        assert(take().blocked&Data);
        ctx.dataReleased=true;
        waitForFreshPair();
        ctx.switchAvailable=false;assert(take().blocked&Data);
        ctx.switchAvailable=true;waitForFreshPair();
        v[Role]=1;assert(take().blocked&Reverse);
        v[Role]=0;waitForFreshPair();
        v[UsbIn]=0;assert(take().blocked&Input);
        v[UsbIn]=1;waitForFreshPair();
        v[Collapse]=1;assert(take().blocked&Droop);
        v[Collapse]=0;waitForFreshPair();
        v[PbmHmac]=0;assert(take().blocked&Gauge);
        v[PbmHmac]=1;waitForFreshPair();
        ctx.changed=true;assert(take().blocked&Stale);
        ctx.changed=false;waitForFreshPair();
        ctx.started=ctx.now-1001;assert(take().blocked&Stale);
        ctx.started=ctx.now-100;waitForFreshPair();
        ctx.shutdown=true;assert(take().blocked&PowerState);
        ctx.shutdown=false;waitForFreshPair();
        ctx.sleep=true;assert(take().blocked&PowerState);
        ctx.sleep=false;waitForFreshPair();
        // Even a second, independently valid APSD classification with
        // unchanged UCSI generation must not inherit a warm gate.
        v[PbmUsbAdapter]=v[PbmUsbRealType]=0x80;
        waitForFreshPair();
        v[Subtype]=1;
        waitForFreshPair();
        // A sudden change of temperature restarts the two-sample test.
        ctx.now+=200;ctx.started+=200;ctx.usb={41400,ctx.now};ctx.battery.at=ctx.now;
        assert(take().blocked==Thermal && facts.stop);
        ctx.now+=200;ctx.started+=200;ctx.battery.at=ctx.usb.at=ctx.now;
        assert(take().usable());
        ctx.battery={80000,ctx.now};
        assert(take().blocked&Thermal);
        ctx.battery={32100,ctx.now};
        waitForFreshPair();
        owner.detach();
        assert(take().blocked&Contract);
    }
    void check() {
        for (unsigned j=0;j<200 && !owner.stopped() && !owner.snapshot(now);j++,now+=20)send();
        const auto *c=owner.snapshot(now);
        assert(reads<200 && lists==unsigned(mode!=Mode::NoPd));
        assert(!owner.link(1));
        if (mode==Mode::Normal || mode==Mode::Pps) {
            assert(c && c->valid && stage==2 && c->pdo_origin==SM8750_CONTRACT_PDO_FIRMWARE);
            assert(c->mv==9000 && c->ma==(mode==Mode::Pps?2000:1600));
            assert(!owner.snapshot(now+16000));
            owner.refresh();
            assert(!owner.snapshot(now));
        } else if (mode==Mode::NoPd) {
            assert(c && !c->pd && c->sink && !c->valid && stage==1);
            batteryGuard();
        } else assert(!c);
        owner.detach();
        assert(!owner.snapshot(now) && owner.link(2));
        assert(!owner.snapshot(now));
    }
};
static void timeouts() {
    for (bool write:{false,true}) for (unsigned delay:{1499u,1500u}) {
        Port p(Mode::NoPd);
        if (write) p.send();
        p.send(0,delay); // no call to next() before the transport reply
        assert(p.owner.stopped()==(delay==1500));
        assert(p.owner.pending()==(delay<1500));
        if (delay==1500) assert(p.owner.state().timeout_layer==1 && !p.owner.busy());
    }
    for (auto delay:{1499u,1500u}) {
        Port p(Mode::Normal);
        p.runToFinalAck();
        p.send(0,delay);
        assert((p.owner.snapshot(p.now)!=nullptr)==(delay<1500));
        assert(!p.owner.pending() && p.owner.stopped()==(delay==1500));
    }
    Port p(Mode::NoPd);
    p.runToFinalAck();
    p.now=p.owner.state().command_ms+4000;
    p.send(0,1000);
    assert(p.owner.stopped() && !p.owner.state().seq && p.owner.state().timeout_layer==2);
    for (auto t:{0u,10u}) {
        Port q(Mode::NoPd);
        q.now=t;q.send();q.send();
        q.now=t+9000;q.send(0,1000);
        assert(q.owner.stopped() && q.owner.state().timeout_layer==4);
    }
}
static void epoch() {
    Port p(Mode::Normal);
    assert(p.owner.next(p.now,false,p.out)==12 && p.owner.busy());
    uint8_t reply[64]{};
    pbat_put32(reply,SM8750_CONTRACT_OWNER);pbat_put32(reply+4,1);
    pbat_put32(reply+8,SM8750_CONTRACT_READ);pbat_put32(reply+12,0x110);
    assert(p.owner.receive(1,p.now-1,reply,sizeof(reply))==-1);
    assert(p.owner.stopped() && !p.owner.pending() && !p.owner.busy());
    const auto generation=p.owner.state().generation;
    assert(!p.owner.link(2)); // the old channel has not drained
    p.owner.detach();
    assert(!p.owner.link(0) && !p.owner.link(1) && p.owner.link(2));
    assert(p.owner.state().generation!=generation);
    assert(p.owner.next(p.now,false,p.out)==12);
    assert(p.owner.receive(1,p.now+9999,reply,sizeof(reply))==0);
    assert(p.owner.busy() && !p.owner.stopped()); // old epoch cannot poison a new one
    assert(p.owner.receive(2,p.now,reply,sizeof(reply))==1);
    assert(!p.owner.busy() && p.owner.pending());
    pbat_put32(reply+8,0); // idle opcode 0 is never a reply
    assert(p.owner.receive(2,p.now,reply,sizeof(reply))==0);
    assert(p.owner.next(p.now,false,p.out)==64);
    assert(!p.owner.next(p.now+1500,true,p.out) && p.owner.stopped());
}
static void hotplug() {
    for (auto mode:{Mode::NoPd,Mode::Normal,Mode::Pps}) {
        Port p(mode);
        p.runToFinalAck();
        p.send(2); // connector 1 + ACK_COMPLETE on the last read
        assert(p.owner.pending() && !p.owner.busy() && !p.owner.snapshot(p.now));
        assert(!p.owner.state().seq && !p.owner.state().valid && !p.owner.state().status_valid);
        assert(p.owner.state().stage==Sm8750ContractStatus);
        p.flags=(1u<<19)|(2u<<16);p.rdo=0; // new non-PD connection
        p.runToFinalAck();
        assert(!p.owner.snapshot(p.now));
        p.send();
        const auto *s=p.owner.snapshot(p.now);
        assert(s && s->seq==1 && !s->pd && !s->pdos && !s->valid && !p.owner.pending());
        p.owner.refresh();
        assert(p.owner.pending() && !p.owner.busy() && !p.owner.snapshot(p.now));
    }
    Port p(Mode::NoPd);
    p.runToFinalAck();
    p.send(2);
    const auto first=p.now;
    p.now+=1000;p.runToFinalAck();p.send(2); // must not extend the deadline
    assert(p.owner.pending() && !p.owner.stopped());
    assert(!p.owner.next(first+5000,true,p.out));
    assert(p.owner.stopped() && !p.owner.state().seq && p.owner.state().timeout_layer==3);
    Port q(Mode::NoPd);
    q.runToFinalAck();q.send();
    uint8_t notify[24]{};
    pbat_put32(notify,SM8750_CONTRACT_OWNER);pbat_put32(notify+4,2);
    pbat_put32(notify+8,SM8750_CONTRACT_NOTIFY);
    assert(q.owner.receive(1,q.now,notify,24)==1 && q.owner.pending());
    assert(!q.owner.snapshot(q.now));
    assert(q.owner.receive(1,q.now+4999,notify,24)==1);
    assert(q.owner.receive(1,q.now+5000,notify,24)==-1);
    assert(!q.owner.pending() && q.owner.state().timeout_layer==3);
}
static void dataRole() {
    for (unsigned mask:{1u<<15,1u<<20,1u<<21,1u<<22,1u<<29,2u<<29,5u<<29,6u<<29}) {
        Port p(Mode::NoPd);
        p.flags|=mask;
        p.runToFinalAck();p.send();
        assert(p.owner.state().status_valid && !p.owner.snapshot(p.now));
    }
    for (unsigned opmode:{0u,6u,7u}) {
        Port p(Mode::NoPd);
        p.flags=(1u<<19)|(opmode<<16);
        p.runToFinalAck();p.send();
        assert(p.owner.state().status_valid && !p.owner.snapshot(p.now));
    }
    for (unsigned version:{0x200u,0x210u}) for (unsigned n:{9u,10u,11u}) for (bool enabled:{false,true}) {
        Port p(Mode::NoPd);
        p.version=version;p.statusBytes=n;p.sinkPath=enabled;
        p.runToFinalAck();p.send();
        assert(p.owner.state().status_valid);
        assert((p.owner.snapshot(p.now)!=nullptr)==(n>=11 && enabled));
    }
}
static void inspectPd() {
    for (auto m:{Mode::Pps,Mode::Normal,Mode::Host,Mode::Change,Mode::Truncate,Mode::Notify})
    for (unsigned padding=0;padding<=4; padding++) {
        Port p(m,true);p.flags|=1u<<29;
        p.padded=padding;
        erhai_input::PortContract::Evidence proof{};
        for(unsigned i=0;i<250 && p.owner.pending();++i) {
            assert(!p.owner.evidence(p.now,proof));
            p.send();p.now+=20;
        }
        const bool verified=p.owner.evidence(p.now,proof);
        assert(verified==((m==Mode::Pps || m==Mode::Normal) && padding<=1));
        assert(!p.owner.snapshot(p.now));
        if (verified) {
            assert(proof.partnerType==1 && !proof.partnerFlags && proof.mode==3 && proof.count==3);
            assert(proof.object==(m==Mode::Pps?3:2) && proof.mv==9000);
            assert(proof.ma==(m==Mode::Pps?2000:1600) && p.stage==2);
            assert(proof.source==SM8750_CONTRACT_PDO_FIRMWARE);
            assert(!p.owner.evidence(p.now+16000,proof) && !proof.count && !proof.mv);
        }
    }
    puts("PASS 30 observation-only PD cases: DFP without USB flags, padded list, invalid holes, ACK, stale evidence and isolation");
}
static void vcbaObservation() {
    using Proof=erhai_input::PortContract::Evidence;
    constexpr uint32_t ack=1u<<29, complete=(1u<<31)|(9u<<8);
    struct Selection {uint32_t rdo,mv,ma;};
    constexpr Selection grants[]={
        {0x1004b12c,5000,3000},{0x200320c8,9000,2000},{0x3004b12c,12000,3000},
        {0x4004b12c,15000,3000},{0x50051545,20000,3250},
        {0x6003843c,9000,3000},{0x6008343c,21000,3000}
    };
    for (auto size:{32u,36u,512u}) for (auto grant:grants) for (auto indication:{ack,complete}) {
        Port p(Mode::Normal,true);
        p.flags|=1u<<29;p.vcbaSize=size;p.rdo=grant.rdo;
        p.beforeList();
        Proof proof{};
        assert(p.notify(indication,2)==0); // stale epoch does not consume a message
        assert(p.notify(indication)==1 && !p.owner.evidence(p.now,proof));
        p.send(ack); // matching CCI drain before the PDO request
        assert(!p.lists && p.stage==1 && !p.owner.evidence(p.now,proof));
        p.duringList=indication;
        p.send();
        assert(p.lists==1 && !p.owner.busy() && !p.owner.evidence(p.now,proof));
        p.send(); // idle CCI after the late indication
        assert(p.lists==1 && p.stage==1 && !p.owner.evidence(p.now,proof));
        assert(p.notify(indication)==1);
        p.send(ack); // between list delivery and Verify
        p.runToFinalAck();
        assert(p.stage==2 && p.lists==1 && !p.owner.evidence(p.now,proof));
        assert(p.notify(indication)==1 && !p.owner.evidence(p.now,proof));
        p.send();
        assert(p.owner.evidence(p.now,proof) && !p.owner.snapshot(p.now));
        assert(proof.object==grant.rdo>>28 && proof.ma==grant.ma && proof.mv==grant.mv);
        assert(proof.count==6 && proof.partnerType==1 && !proof.partnerFlags && proof.pdo[6]==0);
        for (unsigned j=0;j<6;++j) assert(proof.pdo[j]==vcba[j]);
        assert(!p.owner.busy() && !p.owner.pending() && p.owner.state().seq==1);
    }
    Proof proof{};
    for (auto size:{24u,32u,36u,512u}) {
        Port p(Mode::Host,true);p.vcbaSize=size;p.flags|=1u<<29;
        for(int i=0;i<100 && p.owner.pending();i++) {p.send();p.now+=20;}
        assert(!p.owner.evidence(p.now,proof) && !p.owner.snapshot(p.now));
        if(size==24) assert(p.owner.stopped()); // declared length omits two real objects
        else assert(p.owner.state().valid && p.owner.state().pdos==6);
    }
    for(auto cci:{ack|2u,ack|1u,(1u<<30),(1u<<28),complete|2u,complete|(1u<<27)}) {
        Port p(Mode::Normal,true);p.vcbaSize=512;p.beforeList();
        p.duringList=cci;p.send();
        assert(p.owner.stopped() && !p.owner.evidence(p.now,proof));
        Port q(Mode::Pps,true);q.beforeList();
        assert(q.notify(ack)==1);q.send(cci);
        assert(q.owner.stopped() && !q.owner.evidence(q.now,proof));
    }
    Port extra(Mode::Normal,true);extra.vcbaSize=512;extra.extraWord=true;
    extra.beforeList();extra.send();assert(extra.owner.stopped());
    for (unsigned dirty:{1u,2u,1u<<16,1u<<24}) {
        Port p(Mode::Normal,true);p.runToFinalAck();
        p.send(dirty);
        assert(p.owner.stopped() && !p.owner.evidence(p.now,proof) && !p.owner.state().seq);
    }
    Port changed(Mode::Normal,true);changed.beforeList();changed.send();
    changed.flags|=1u<<14;changed.send();changed.send();
    assert(changed.owner.stopped() && !changed.owner.evidence(changed.now,proof));
    Port storm(Mode::Normal,true);storm.beforeList();
    for(int i=0;i<5;i++) {
        assert(storm.notify(ack)==1);storm.send();storm.now+=1000;
    }
    assert(storm.notify(ack)==-1 && storm.owner.stopped() && storm.owner.state().timeout_layer==3);
    Port late(Mode::Normal,true);late.beforeList();late.duringList=ack;late.send(0,1000);
    assert(late.owner.stopped() && !late.owner.evidence(late.now,proof));
    Port old(Mode::Normal);old.beforeList();old.duringList=ack;old.send();
    assert(old.owner.stopped() && !old.owner.snapshot(old.now)); // strict non-observer is unchanged
    puts("PASS VCBAUACH six-object observation, three completion windows, physical CCI, no charge grants");
}
static void verifyConflicts() {
    constexpr uint32_t busy=1u<<28,ack=1u<<29;
    auto prepared=[] {
        Port p(Mode::Normal,true,true);
        p.vcbaSize=512;p.flags|=1u<<29;
        p.beforeList();p.send();p.send();
        assert(p.owner.state().stage==Sm8750ContractVerify && p.owner.state().wire==2);
        return p;
    };
    using Proof=erhai_input::PortContract::Evidence;
    Proof proof{};
    for (int change=0;change<4;++change) {
        Port p=prepared();
        if (change==1) p.flags|=1u<<9; // battery status changed
        if (change==2) p.flags&=~(1u<<29);
        if (change==3) p.rdo=0x1004b12c;
        p.send(change==0?2:0);
        assert(p.owner.pending() && !p.owner.stopped() && !p.owner.conflict());
        assert(!p.owner.evidence(p.now,proof) && !p.owner.snapshot(p.now));
        assert(p.owner.state().stage==Sm8750ContractAck && !p.owner.state().valid);
        p.owner.refresh(); // no queued retry across this conflict
        p.send();
        assert(pbat_le32(p.out+20)==(change==0?0x30004u:0x20004u));
        assert(!p.owner.conflict() && p.owner.pending()); // transport ACK alone
        p.send();
        const auto &s=p.owner.state();
        assert(!p.owner.pending() && !p.owner.stopped() && p.owner.conflict());
        assert(s.last_error==SM8750_CONTRACT_CHANGED && s.stage==Sm8750ContractIdle && !s.seq);
        assert(!s.valid && !s.status_valid && !s.stage_pdos && !s.pdos && !s.rdo && !s.stage_rdo);
        assert(!p.owner.evidence(p.now,proof) && !p.owner.snapshot(p.now));
        assert(!p.owner.next(p.now,false,p.out) && p.lists==1);
        // Explicitly initiate a second, independent round.
        p.flags=(1u<<29)|(1u<<19)|(3u<<16);
        p.owner.refresh();
        assert(!p.owner.conflict() && p.owner.pending());
        p.send();assert(p.cmd==0x12);
        p.runToFinalAck();
        assert(!p.owner.evidence(p.now,proof));
        p.send();
        assert(s.seq==1 && p.lists==2 && p.stage==4 && s.resets==1);
        assert(p.owner.evidence(p.now,proof) && !p.owner.snapshot(p.now));
    }
    for (unsigned bad:{1u,4u,1u<<16,ack,1u<<30,1u<<25,1u<<26,1u<<27}) {
        Port p=prepared();p.send(bad);
        assert(p.owner.stopped() && !p.owner.conflict() && !p.owner.evidence(p.now,proof));
    }
    for (unsigned mask:{1u<<15,1u<<19,1u<<20,1u<<21,1u<<22,2u<<29}) {
        Port p=prepared();p.flags^=mask;p.send(2);
        assert(p.owner.stopped() && !p.owner.conflict() && !p.owner.evidence(p.now,proof));
    }
    for (auto actual:{0u,2u}) {
        Port p=prepared();
        assert(p.notify(0x80000902u)==1 && !p.owner.conflict());
        assert(p.owner.state().stage==Sm8750ContractVerify);
        p.send(actual);
        if (actual) {
            assert(!p.owner.conflict() && p.owner.pending());
            p.send();p.send();
            assert(p.owner.conflict() && !p.owner.stopped());
        } else assert(p.owner.stopped() && !p.owner.conflict());
        assert(!p.owner.evidence(p.now,proof));
    }
    for (unsigned bad:{0u,1u<<30,2u}) {
        Port p=prepared();p.flags|=1u<<9;p.send();p.send();
        p.send(bad,bad?0:1500);
        assert(p.owner.stopped() && !p.owner.conflict() && !p.owner.evidence(p.now,proof));
    }
    Port p=prepared();
    p.send(busy|0x01ff00ffu); // stale low bits and MessageIn during BUSY
    assert(p.owner.pending() && !p.owner.stopped() && !p.owner.conflict() && !p.owner.state().seq);
    p.now+=200;p.cmd=0x12;p.send(); // the same command, no extra write
    assert(p.owner.state().stage==Sm8750ContractAck && p.owner.state().next_stage==Sm8750ContractCommit);
    p.send();p.send();
    assert(p.owner.evidence(p.now,proof) && !p.owner.snapshot(p.now));
    puts("PASS Verify conflict discard only after physical ACK, fresh round, BUSY and failed confirmations");
}
static void buckObservation() {
    using Report=erhai_input::PortContract::BuckReport;
    using Evidence=erhai_input::PortContract::Evidence;
    constexpr auto make=[] {return Port(Mode::Normal,true,true,true);};
    auto unavailable=[](const Port &p) {
        Report r{};Evidence e{};
        r.count=r.rdo=1;
        assert(!p.owner.buckReport(p.now,r) && !r.count && !r.rdo);
        assert(!p.owner.evidence(p.now,e) && !p.owner.snapshot(p.now));
    };
    auto finish=[&](Port &p) {
        for (int i=0;i<100 && p.owner.pending();i++) {
            unavailable(p);
            p.send();p.now+=20;
        }
        assert(!p.owner.pending());
    };
    for (unsigned residual:{0u,0x40u}) for (unsigned bc:{0u,1u,2u,3u}) {
        auto p=make();
        p.batteryStatus=bc;p.features=bc<<6;
        p.buckStatus();
        assert((p.owner.state().enabled>>16)==(0xda05u|(bc&1?2u:0u)|(bc&2?128u:0u)));
        p.flags=0x200b0000|residual;
        assert(p.notify(0)==1);
        p.send();assert(!p.lists); // empty notification drained via READ
        p.send();assert(p.lists==1);
        assert(p.notify(0)==1);
        p.send(1u<<29); // late pure hint, physical ACK
        p.send();p.send();
        assert(p.owner.state().stage==Sm8750ContractAck &&
               p.owner.state().next_stage==Sm8750ContractIdle);
        unavailable(p);p.send();unavailable(p); // no receipt on transport ACK
        p.send();
        Report first{};
        assert(p.owner.buckReport(p.now,first) && !p.owner.conflict());
        assert(first.count==6 && first.pdo[0]==0x0a01912c && !first.pdo[6] &&
               first.rdo==p.rdo && first.flags==p.flags && first.residual==residual && first.bc==bc &&
               first.generation==p.owner.state().generation && first.seq==1 && first.at==p.now);
        for (unsigned j=1;j<6;++j) assert(first.pdo[j]==vcba[j]);
        Evidence e{};Report next{};
        assert(!p.owner.evidence(p.now,e) && !p.owner.snapshot(p.now) && !p.owner.state().valid &&
               !p.owner.state().status_valid && !p.owner.state().seq && !p.owner.state().pdos);
        assert(p.owner.buckReport(first.at+3500,next) && !p.owner.buckReport(first.at+3501,next));
        assert(!p.owner.buckReport(first.at-1,next));
        p.owner.refresh();unavailable(p);
        p.buckStatus(0);finish(p);
        assert(p.owner.buckReport(p.now,next) && next.seq==2 && next.at>first.at &&
               next.generation==first.generation && p.stage==4 && p.lists==2);
        assert(p.notify(0)==1);unavailable(p);
        p.send(2);unavailable(p); // actual connector event invalidates the receipt
        p.owner.detach();unavailable(p);
    }
    // Same physical UCSI 1.1 sample as the first trial. With battery
    // notifications enabled, a retained bit 9 can no longer qualify.
    for (unsigned dirty:{0x240u,0x200u,0x4u,0x20u,0x2000u,0x4000u,0x8000u}) {
        auto p=make();p.buckStatus();p.flags=0x200b0000|dirty;
        finish(p);unavailable(p);
    }
    for (unsigned fail=0;fail<19;++fail) {
        auto p=make();
        if (fail==0) p.features=16;
        if (fail==1) p.connectors=2;
        if (fail==2) p.version=0x120;
        if (fail==3) p.statusBytes=10;
        if (fail==4) p.batteryStatus=6; // provider capability limitation
        if (fail==5) p.batteryStatus=0x82;
        if (fail<=5) {finish(p);unavailable(p);continue;}
        if (fail==6) p.flags&=~0x40u;
        p.buckStatus();
        p.flags=0x200b0040;
        if (fail==7) p.batteryStatus=1;
        if (fail==8) p.batteryStatus=6;
        if (fail==9) p.rdo=0x1304ad2b;
        if (fail==10) p.flags^=1u<<20;
        if (fail==11) p.flags|=1u<<21;
        if (fail==12) p.flags&=~(1u<<19);
        if (fail==13) p.extraWord=true;
        if (fail==14) p.vcbaSize=32;
        if (fail==15) {p.send();p.send();p.send(2);} // connector indication during Verify
        if (fail==16) {p.send();p.send();p.send();p.send();p.send(0,1500);} // final ACK late
        if (fail==17) p.malformedLast=true;
        if (fail==18) {
            p.send();p.send();p.send(0x10000000u|0x01ff00ffu);
            unavailable(p);
            assert(p.owner.pending() && !p.owner.stopped());
            p.now+=200;p.cmd=0x12;p.flags|=1u<<21; // real status is a data peer
        }
        finish(p);unavailable(p);
    }
    Port old(Mode::Normal,true,true);
    old.runToFinalAck();old.send();
    Report r{};
    assert(!old.owner.buckReport(old.now,r) && !r.count);
    puts("PASS isolated 24926 buck observations, battery notification mask, residuals, ninth byte, two rounds, ACK and expiry");
}
static void fixedObservation() {
    using Owner=erhai_input::PortContract;
    using Report=Owner::BuckReport;
    constexpr uint32_t ack=1u<<29;
    auto noReceipt=[](const Port &p) {
        Report r{};Owner::Evidence proof{};
        assert(!p.owner.buckReport(p.now,r) && !r.count && !r.at);
        assert(!p.owner.evidence(p.now,proof) && !p.owner.snapshot(p.now));
    };
    auto finish=[&](Port &p) {
        for (int i=0;i<100 && p.owner.pending();++i) {
            noReceipt(p);
            p.send();p.now+=20;
        }
        assert(!p.owner.pending());
    };
    auto ready=[&](bool direct) {
        Port p(Mode::Normal,true,true,true,direct);
        if (!direct) assert(p.owner.enableFixedObservation());
        assert(!p.owner.enableFixedObservation() && !p.owner.refreshFixed(p.now));
        p.buckStatus();p.flags=0x200b0040;finish(p);
        Report r{};
        assert(p.owner.buckReport(p.now,r) && r.seq==1);
        assert(!p.owner.refreshFixed(p.now));
        p.owner.refresh();p.buckStatus(0);finish(p);
        assert(p.owner.buckReport(p.now,r) && r.seq==2);
        return p;
    };
    Port old(Mode::Normal,true,true,true);
    old.send();
    assert(!old.owner.enableFixedObservation() && !old.owner.refreshFixed(old.now));
    Port strict(Mode::Normal,true,true);
    assert(!strict.owner.enableFixedObservation());
    for (bool direct:{true,false}) {
        Port p=ready(direct);
        Report first{},next{};
        assert(p.owner.buckReport(p.now,first));
        for (unsigned hint:{0u,2u,ack,ack|2u,0x80000000u,0x80000902u}) {
            assert(p.notify(hint)==1);
            noReceipt(p);
            assert(!p.owner.next(p.now,false,p.out));
            assert(p.owner.refreshFixed(p.now) && !p.owner.refreshFixed(p.now));
            assert(p.notify(2)==1);
            p.flags=0x200b0240;p.buckStatus(2);noReceipt(p);
            p.flags=0x200b0040;finish(p);
            assert(p.owner.buckReport(p.now,next));
            assert(next.seq==first.seq+1 && next.rdo==first.rdo && next.generation==first.generation);
            assert(next.at>first.at && p.lists==next.seq && p.stage==2*p.lists);
            assert(p.owner.state().resets==1 && !p.owner.state().valid && !p.owner.state().status_valid);
            first=next;
        }
        p.owner.detach();noReceipt(p);
        assert(!p.owner.refreshFixed(p.now));
    }
    const auto baseline=ready(true);
    for (bool event:{true,false}) {
        auto p=baseline;
        Report oldReport{},fresh{};
        assert(p.owner.buckReport(p.now,oldReport) && p.owner.refreshFixed(p.now));
        noReceipt(p);
        p.flags=0x200b0040;
        p.buckStatus(event?2:0);finish(p);
        assert(p.owner.buckReport(p.now,fresh) && fresh.seq==3 && oldReport.generation==fresh.generation);
        assert(p.owner.state().generation==oldReport.generation+unsigned(event));
    }
    for (unsigned dirty:{4u,1u,1u<<25,1u<<26,1u<<27,1u<<28,1u<<30,0x80001102u}) {
        auto p=baseline;
        assert(p.notify(dirty)<0 && !p.owner.refreshFixed(p.now));
        noReceipt(p);
    }
    for (unsigned failure=0;failure<17;failure++) {
        auto p=baseline;
        assert(p.notify(2)==1 && p.owner.refreshFixed(p.now));
        p.flags=0x200b0240;
        switch (failure) {
            case 0:p.flags|=1u<<14;break; // plug
            case 1:p.flags|=1u<<11;break; // partner
            case 2:p.flags|=1u<<12;break; // direction
            case 3:p.flags|=1u<<7;break;  // reset
            case 4:p.flags|=1u<<5;break;  // source list
            case 5:p.flags^=1u<<19;break;
            case 6:p.flags|=1u<<20;break;
            case 7:p.flags|=1u<<21;break;
            case 8:p.flags|=1u<<22;break;
            case 9:p.flags|=1u<<2;break;
            case 10:p.flags=0x200b0040;p.rdo=0x230320c8;break; // different object
            case 11:p.flags=0x200b0040;p.rdo=0x130320c8;break; // same object, different current
            case 12:p.flags=0x200b0040;p.vcbaSize=36;break;
            case 13:p.flags=0x200b0040;p.malformedLast=true;break;
            case 14:break; // battery change bit on Verify
            case 15:p.flags=0x200b0040;p.changedList=true;break;
            case 16:p.flags=0x200b0040;p.rdo=0x6003843c;break; // no PPS
        }
        finish(p);
        noReceipt(p);
        assert(!p.owner.refreshFixed(p.now));
    }
    auto late=baseline;
    assert(late.notify(ack)==1 && !late.owner.refreshFixed(late.now+5000));
    noReceipt(late);
    erhai_base::Queue q{};
    q.open(4);
    uint8_t bytes[24]{};
    pbat_put32(bytes,PBM_OWNER);pbat_put32(bytes+4,PBM_TYPE_REQUEST);
    pbat_put32(bytes+8,PBM_OP_BATTERY_SET);
    q.push(bytes,sizeof bytes);
#ifdef ERHAI_FIXED_TRIAL
    assert(q.front() && q.front()->epoch==4 && q.front()->bytes==24);
    q.pop();
#endif
    assert(!q.front());
    puts("PASS fixed 5 V re-observation, ACK isolation, same attachment, strict RDO and battery ACK routing");
}
int main() {
    fixedObservation();
    buckObservation();
    verifyConflicts();
    vcbaObservation();
    inspectPd();
    for(auto m:{Mode::Normal,Mode::NoPd,Mode::Pps,Mode::Late,Mode::Gone,Mode::Change,Mode::Notify,
                Mode::Truncate,Mode::Invalid,Mode::Oversize,Mode::Fail,Mode::Host}) Port(m).check();
    puts("PASS 12 UCSI 1.1 and firmware PDO scenarios: fixed/PPS/DCP, serialized battery access, changed RDO, hotplug, stale and invalid replies");
    puts("PASS rejected samples, ownership changes and replacement sources require two independent fresh NTC pairs");
    timeouts();epoch();hotplug();dataRole();
    puts("PASS late replies, epoch isolation, command/notification/reset deadlines, final ACK hotplug and data roles");
}
