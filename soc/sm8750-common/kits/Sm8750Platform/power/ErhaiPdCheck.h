// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 diagnostic, separate from the BC input recovery trial. One
// initialization, two bounded observations. No policy or power setter.
#pragma once
#include "ErhaiBaseSupply.h"

namespace erhai_pd {
using erhai_base::Queue;
using erhai_base::Window;
using erhai_input::PortContract;
constexpr bool kCanSetPower=false;

// An independent exhaustive dispatch fence. The only command sent to the
// battery owner is a read of its current list of source objects. The UCSI
// management writes initialize the PPM and query/acknowledge status only.
inline bool permitted(const uint8_t *p,unsigned n) {
    if (!p || n<12 || pbat_le32(p+4)!=PBM_TYPE_REQUEST) return false;
    const uint32_t owner=pbat_le32(p),op=pbat_le32(p+8);
    if (owner==PBM_OWNER) return n==16 && op==ERHAI_READ_PDOS && pbat_le32(p+12)==512;
    if (owner!=SM8750_CONTRACT_OWNER) return false;
    if (op==SM8750_CONTRACT_READ) return n==12;
    if (op!=SM8750_CONTRACT_WRITE || n!=64) return false;
    for(unsigned j=12;j<n;j++) if ((j<20 || j>=28) && p[j]) return false;
    const uint64_t cmd=pbat_le32(p+20)|(uint64_t(pbat_le32(p+24))<<32);
    return cmd==1 || cmd==0x20004 || cmd==0x30004 || cmd==5 ||
        cmd==0x80010005ull || (cmd&~0x00e20000ull)==0xd8050005ull ||
        cmd==6 || cmd==0x10012 || cmd==0x700810010ull || cmd==0x604810010ull;
}

struct Result {
    uint32_t round,committed,checked,connected,flags,partner,origin,gen,rdo,count,object,proto,mv,ma,maxMa;
    uint32_t bytes,positions,padded,hole,extra,checkCount;
    // Uncommitted, bounded observations for the host. These fields cannot
    // qualify a source or make a previous request fresh.
    uint32_t rawCount,seen,diff,discarded;
    uint32_t cci0,cci1,flags0,flags1,rdo0,rdo1;
    uint32_t list[7];
    int beforeMa,beforeMv,fcc,fccMax,ppsMax;
    void mailbox(const uint8_t *p,unsigned n) {
        if (n!=528 || pbat_le32(p)!=PBM_OWNER || pbat_le32(p+4)!=PBM_TYPE_REQUEST ||
            pbat_le32(p+8)!=ERHAI_READ_PDOS) return;
        bytes=pbat_le32(p+524);
        if (bytes<12 || bytes>512 || (bytes&3)) return;
        const unsigned words=bytes/4-2;
        bool zero=false;
        for(unsigned j=0;j<126;j++) {
            const uint32_t word=pbat_le32(p+20+4*j);
            if (j>=words || j>=7) { if(word) extra=1;continue; }
            if (!word) {zero=true;padded++;continue;}
            if (zero) hole=1;
            positions++;
        }
        if (!positions || hole || extra || !erhaipower::fixedPdo(pbat_le32(p+20),5000)) return;
        rawCount=positions;
        for (unsigned j=0;j<rawCount;j++)list[j]=pbat_le32(p+20+4*j);
    }
    void response(const Sm8750ChargeContract &s,const uint8_t *p,unsigned n) {
        if (n!=64 || s.in_flight!=SM8750_CONTRACT_READ || s.wire!=2 ||
            s.command!=0x10012 || s.version!=0x110 ||
            pbat_le32(p)!=SM8750_CONTRACT_OWNER || pbat_le32(p+4)!=PBM_TYPE_REQUEST ||
            pbat_le32(p+8)!=SM8750_CONTRACT_READ || p[12]!=0x10 || p[13]!=1 ||
            pbat_le32(p+60)) return;
        const auto cci=pbat_le32(p+16),size=(cci>>8)&255u;
        if (!(cci&(1u<<31)) || (cci&~0x8000ff02u) || size<9 || size>16) return;
        if (s.stage==Sm8750ContractStatus) {
            cci0=cci;flags0=pbat_le32(p+28);rdo0=pbat_le32(p+32);seen|=1;
        } else if (s.stage==Sm8750ContractVerify) {
            cci1=cci;flags1=pbat_le32(p+28);rdo1=pbat_le32(p+32);seen|=2;
            ++checkCount;
            diff=unsigned((cci1&2u)!=0) | (unsigned((flags1&65535u)!=0)<<1) |
                 (unsigned((flags1>>16)!=(flags0>>16))<<2) | (unsigned(rdo1!=rdo0)<<3) |
                 (unsigned((cci0&0xff00u)!=(cci1&0xff00u))<<4);
        }
    }
};
struct Controller {
    PortContract port;
    erhai_base::Status status{};
    Window first{};
    uint64_t boot=0,since=0,witness=0,epoch=0;
    uint64_t sampled=0;
    Result result{};
    unsigned zeroes=0;
    int real=0;
    bool draining=false,drained=false;
    bool owns() const {return status.phase==erhai_base::First || status.phase==erhai_base::Verify ||
                              (status.phase==erhai_base::Sample && draining);}
    void snapshot() {
        const auto &p=port.state();
        status.seq=p.seq;status.mode=(p.status_flags>>16)&7u;
        status.dir=p.sink;status.peer=p.status_flags>>21;status.pd=p.pd;
        status.ppmError=unsigned(p.last_error);status.stage=unsigned(p.stage);
        status.cmd=unsigned(p.command&255u);status.layer=unsigned(p.timeout_layer);
    }
    void finish(Queue &q,unsigned reason) {
        if(status.phase==erhai_base::End)return;
        status.failedPhase=status.phase;
        snapshot();
        q.open(0);port.detach();status.phase=erhai_base::End;status.why=reason;
    }
    void abort(Queue &q) {
        if(status.phase!=erhai_base::Watch)finish(q,erhai_base::Transport);
        first={};
    }
    void collect(uint64_t now) {
        const auto &p=port.state();
        if (port.pending() || !p.status_valid || !p.seq || !p.initialized ||
            !sm8750_contract_status_fresh(&p,now)) return;
        result.committed=1;result.connected=p.connected;
        result.gen=p.generation;
        result.flags=(p.status_flags>>21)&255u;result.partner=p.status_flags>>29;
        result.rdo=p.rdo;result.origin=p.pdo_origin;
        if (p.pdos<=7) {
            result.count=p.pdos;
            for(unsigned j=0;j<p.pdos;j++)result.list[j]=p.source_pdo[j];
        }
        // A plausible-looking RDO, an advertisement or the label on a
        // charger is not evidence of a negotiated profile by itself.
        PortContract::Evidence proof{};
        if (result.extra || result.hole || !port.evidence(now,proof)) return;
        result.checked=1;result.object=proof.object;result.proto=proof.protocol;
        result.mv=proof.mv;result.ma=proof.ma;result.maxMa=proof.sourceMa;
    }
    void sample(Queue &q,const int32_t (&v)[erhai_input::Fields],const Window &a,bool changed) {
        using namespace erhai_base;
        if (!boot) boot=a.now;
        if (status.phase==End || owns()) return;
        const auto why=erhai_base::safe(v,a);
        const bool qualified=(why==Ok || why==Current) &&
            v[PbmUsbCurrent]>=0 && v[PbmUsbCurrent]<=v[PbmUsbInputLimit] &&
            v[PbmCurrent]>=-6000000 && v[PbmCurrent]<=6000000;
        if (!qualified || a.now<boot || a.now-boot>=79500) {
            if (status.phase!=Watch) {finish(q,why==Ok || why==Current?Validity:why);return;}
            first={};status.why=qualified?Duration:why;return;
        }
        if (status.phase==Watch) {
            if (changed) {first={};return;}
            if (!first.now || a.events!=first.events || v[PbmUsbRealType]!=real || a.now<=first.now ||
                a.now-first.now>2800 || !close(first.usb,a.usb) || !close(first.battery,a.battery)) {
                first=a;real=v[PbmUsbRealType];status.why=Temperature;return;
            }
            if (a.now-first.now<1200 || a.usb.at<=first.usb.at || a.battery.at<=first.battery.at ||
                a.now-boot<10000) return;
            epoch=1;
            if (!port.observe(epoch,true)) {finish(q,Interface);return;}
            q.open(epoch);
            status.phase=First;status.trips++;result.round=1;
        } else {
            if (status.phase!=Sample || a.now<sampled || v[PbmUsbRealType]!=real) {
                finish(q,Changed);return;
            }
            if (changed) {zeroes=0;return;}
            zeroes=v[PbmUsbCurrent]==0 ? zeroes+1 : 0;
            if (a.now-sampled<4000 || (zeroes<2 && a.now-boot<72000))return;
            if (q.failed()) {finish(q,Changed);return;}
            if (q.front()) return; // step() must account for the queued frame first
            port.refresh();
            result={};result.round=2;
            status.phase=Verify;
        }
        first=a;witness=a.events;since=a.now;status.why=Ok;
        result.beforeMa=v[PbmUsbCurrent]/1000;result.beforeMv=v[PbmUsbVoltage]/1000;
        result.fcc=boundedMa(v[PbmChargeLimit]);result.fccMax=boundedMa(v[PbmChargeLimitMax]);
        result.ppsMax=erhai_input::valid(v[PbmUsbPpsMax],5000);
    }
    static int boundedMa(int32_t n){return n>=0 && n<=30000000?n/1000:-1;}
    unsigned step(Queue &q,const Window &a,uint8_t (&out)[SM8750_CONTRACT_REQUEST_MAX]) {
        using namespace erhai_base;
        if (!owns()) {
            if (status.phase!=Sample) return 0;
            if (q.failed() || !a.idle || a.quiet) {finish(q,Changed);return 0;}
            if (!q.front()) return 0;
            // A delayed completion hint after the last ACK can only cause
            // one read of CCI. Never infer a stable connector from a hint.
            if (drained || !q.completionOnly(epoch) || a.events!=witness) {
                finish(q,Changed);return 0;
            }
            draining=drained=true;since=a.now;
        }
        if (a.now<boot || a.now-boot>=82000 || a.now<since || a.now-since>9000 ||
            !a.idle || a.quiet || a.thermal<0 || a.thermal>1 || !validTemperature(a.battery,a.now) ||
            !validTemperature(a.usb,a.now) || !close(first.battery,a.battery) ||
            !close(first.usb,a.usb) || a.events!=witness || q.failed()) {
            finish(q,Changed);return 0;
        }
        while (auto f=q.front()) {
            const uint32_t op=pbat_le32(f->data+8);
            status.op=op<=255?unsigned(op):256u;
            status.len=f->bytes;
            if(f->epoch!=epoch){finish(q,Changed);return 0;}
            const auto &state=port.state();
            if (draining) {
                if (op==SM8750_CONTRACT_NOTIFY) {
                    if (!q.completionOnly(epoch)) {finish(q,Changed);return 0;}
                } else if (op!=SM8750_CONTRACT_READ || f->bytes!=64 ||
                    state.stage!=Sm8750ContractNotifyRead || (pbat_le32(f->data+16)!=0 &&
                    pbat_le32(f->data+16)!=(1u<<29))) {finish(q,Changed);return 0;}
            } else result.response(state,f->data,f->bytes);
            const auto rc=port.receive(f->epoch,a.now,f->data,f->bytes);
            if (rc>0 && op==ERHAI_READ_PDOS) result.mailbox(f->data,f->bytes);
            q.pop();
            if (rc<=0) {finish(q,port.stopped()?PortFailed:Transport);return 0;}
        }
        snapshot();
        if (port.stopped() || (port.state().version && port.state().version!=0x0110) ||
            port.state().resets>1) {finish(q,PortFailed);return 0;}
        if (!port.pending()) {
            if (draining) {draining=false;return 0;}
            result.discarded=port.conflict();
            if (!result.discarded) collect(a.now);
            if (result.seen!=3 || result.checkCount!=1 || !result.rawCount ||
                (!result.discarded && (!result.committed || !result.checked))) {
                result.checked=0;finish(q,erhai_base::Source);return 0;
            }
            if (result.round==1) {
                sampled=a.now;status.phase=Sample;
            } else finish(q,result.discarded?Changed:Ok);
            return 0;
        }
        const unsigned n=port.next(a.now,false,out);
        if (n && (!erhai_pd::permitted(out,n) || port.state().resets>1 ||
            (draining && (n!=12 || pbat_le32(out+8)!=SM8750_CONTRACT_READ)))) {
            finish(q,PortFailed);return 0;
        }
        if (n)++status.query;
        return n;
    }
};
}
