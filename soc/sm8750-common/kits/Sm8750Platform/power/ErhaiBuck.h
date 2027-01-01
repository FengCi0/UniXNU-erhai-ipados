// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413. Independently gated, timed 5 V input recovery. No high power
// authorization is inferred from an adapter type or a pending change bit.
// OnePlusOSS cc463675855a oplus_hal_adsp.c:9560 (USB ICL is in uA).
// linux-sm8750 e87020348141 qcom_battmgr.c:2869 (verified fixed 5 V path).
#pragma once
#include "ErhaiBaseSupply.h"

namespace erhai_buck {
using erhai_base::Queue;
using erhai_base::Window;
using erhai_input::PortContract;
using Source = PortContract::BuckReport;
constexpr bool kCanRaiseVoltage=false,kCanIncreaseLimit=false;
constexpr uint32_t kIcl=2000000; // only reassert this exact existing vote
static_assert(PbmPropUsbInputLimit==5 && PBM_OP_USB_SET==0x33 && PBM_OWNER==0x800a);

inline bool sameLimit(const uint8_t *p,unsigned n) {
    return p && n==24 && pbat_le32(p)==PBM_OWNER && pbat_le32(p+4)==PBM_TYPE_REQUEST &&
        pbat_le32(p+8)==PBM_OP_USB_SET && !pbat_le32(p+12) &&
        pbat_le32(p+16)==PbmPropUsbInputLimit && pbat_le32(p+20)==kIcl;
}
inline bool permitted(const uint8_t *p,unsigned n) {
    if (!p || n<12 || pbat_le32(p+4)!=PBM_TYPE_REQUEST) return false;
    const uint32_t owner=pbat_le32(p),op=pbat_le32(p+8);
    if (owner==PBM_OWNER)
        return sameLimit(p,n) || (op==ERHAI_READ_PDOS && n==16 && pbat_le32(p+12)==512);
    if (owner!=SM8750_CONTRACT_OWNER) return false;
    if (op==SM8750_CONTRACT_READ) return n==12;
    if (op!=SM8750_CONTRACT_WRITE || n!=64) return false;
    for(unsigned j=12;j<n;j++) if ((j<20 || j>=28) && p[j]) return false;
    const uint64_t cmd=pbat_le32(p+20)|(uint64_t(pbat_le32(p+24))<<32);
    return cmd==1 || cmd==0x20004 || cmd==0x30004 || cmd==5 || cmd==0x80010005ull ||
        (cmd&~0x00820000ull)==0xda050005ull || cmd==6 || cmd==0x10012;
}

// Keep the ambiguous APSD=2 / REAL_TYPE=8 pair out of the general charge
// model. The only exception is the already observed dedicated 5 V input,
// with no data, source, PPS, pump, boost, release, or battery-side writes.
inline bool dedicated5(const Source &r) {
    if (r.count!=6 || !r.at || !r.seq || !r.generation ||
        (r.flags>>16)!=0x200bu || (r.flags&0xffffu)!=r.residual ||
        (r.residual&~0x40u) || r.bc!=1 || r.rdo!=0x1304b12cu) return false;
    // Two observations of the exact C-port capability table captured on
    // this board. This limits scope; the table is NOT adapter identity.
    constexpr uint32_t captured[]={0x0a01912cu,0x2d12cu,0x3c12cu,0x4b12cu,0x64145u,0xc1a4213cu};
    for(unsigned j=0;j<6;j++)if(r.pdo[j]!=captured[j])return false;
    Sm8750ContractDecoded d{};
    return !r.pdo[6] && !(r.pdo[0]&(1u<<26)) &&
        sm8750_contract_decode(r.pdo,r.count,r.rdo,&d) && d.object==1 &&
        d.protocol==SM8750_CONTRACT_FIXED && d.mv==5000 && d.ma==3000 && d.source_ma==3000;
}
inline bool same(const Source &a,const Source &b) {
    return dedicated5(a) && dedicated5(b) && a.generation==b.generation &&
           a.flags==b.flags && a.bc==b.bc && a.rdo==b.rdo;
}
struct Result {
    uint32_t previouslyMa,zeroes,proofs,history,bc,postSamples,limitOk,netPositive;
    uint32_t maxRun,run;
};
// Common eligibility only. No scalar SET can be constructed in this layer.
struct Admission {
    PortContract port;
    erhai_base::Status status{};
    Result result{};
    Window first{};
    Source initial{},latest{};
    uint64_t boot=0,epoch=0,witness=0,since=0,sent=0,last=0,flowAt=0,flowEvents=0;
    bool armed=false;

    bool owns() const {
        using namespace erhai_base;
        return status.phase==First || status.phase==Verify || status.phase==Ack;
    }
    void clearAnchor() {
        first={};flowAt=0;flowEvents=0;result.previouslyMa=result.zeroes=0;
    }
    void snapshot() {
        const auto &p=port.state();
        status.ppmError=unsigned(p.last_error);status.layer=p.timeout_layer;
        status.stage=unsigned(p.stage);status.cmd=unsigned(p.command&255u);
    }
    void finish(Queue &q,unsigned why) {
        if(status.phase==erhai_base::End)return;
        armed=false;
        status.failedPhase=status.phase;
        snapshot();q.open(0);port.detach();
        status.phase=erhai_base::End;status.why=why;
    }
    void abort(Queue &q) {
        if(status.phase!=erhai_base::Watch)finish(q,erhai_base::Transport);
        else clearAnchor();
    }
    static bool scalar(const int32_t (&v)[erhai_input::Fields]) {
        using namespace erhai_input;
        return v[PbmUsbAdapter]==2 && v[PbmUsbRealType]==8 &&
            v[PbmUsbInputLimit]==int(kIcl) && v[PbmUsbCurrentMax]==3000000 &&
            v[PbmChargeLimit]>0 && v[PbmChargeLimit]<=v[PbmChargeLimitMax] &&
            v[PbmChargeLimitMax]<=4500000 && v[PbmCycles]>=0 &&
            v[PbmStatus]==1 && v[PbmVoltage]<4300000 &&
            v[PbmTemperature]>=1500 && v[PbmTemperature]<3800;
    }
    bool protectedWindow(const Window &a) const {
        using namespace erhai_base;
        return a.idle && !a.quiet && a.thermal>=0 && a.thermal<=1 &&
            a.now>=since && a.now-since<9500 && a.now>=boot && a.now-boot<82000 &&
            validTemperature(a.battery,a.now) && validTemperature(a.usb,a.now) &&
            close(first.battery,a.battery) && close(first.usb,a.usb) && a.events==witness;
    }
    // Watch for a real loss, not a never-attached source or a transient
    // sample. A single generic status notification may coincide with loss.
    // It invalidates the sample; it never counts as a check or a grant.
    void watch(Queue &q,const int32_t (&v)[erhai_input::Fields],const Window &a,bool changed) {
        using namespace erhai_base;
        auto why=safe(v,a);
        if (a.now<boot || a.now-boot>=72000) {finish(q,Duration);return;}
        if ((why!=Ok && why!=Current) || !scalar(v)) {
            clearAnchor();status.why=why==Ok||why==Current?Validity:why;return;
        }
        if (v[PbmUsbCurrent]>0 && v[PbmUsbCurrent]<=int(kIcl) && !changed) {
            first={};result.zeroes=0;
            result.previouslyMa=unsigned(v[PbmUsbCurrent]/1000);
            flowAt=a.now;flowEvents=a.events;status.why=Current;return;
        }
        const bool generic=uint32_t(a.events)==0x80 && (a.events>>32)==(flowEvents>>32)+1;
        // A generic battery refresh can land between the last good input
        // reading and the first zero. Ignore the entire mixed sweep in
        // either order. Do not promote it, renew the old anchor, carry any
        // zero credit, or let it survive a second notice or a cable change.
        if (changed && generic && flowAt && a.now>flowAt && a.now-flowAt<=6500 &&
            v[PbmUsbCurrent]>=0 && v[PbmUsbCurrent]<=int(kIcl) &&
            v[PbmCurrent]>0 && v[PbmCurrent]<=6000000 && result.previouslyMa>=300) {
            first={};result.zeroes=0;status.why=Changed;return;
        }
        if (why!=Ok || !flowAt || a.now<=flowAt || a.now-flowAt>6500 ||
            result.previouslyMa<300 || (flowEvents!=a.events && !generic)) {
            clearAnchor();status.why=Current;return;
        }
        if (changed) {first={};result.zeroes=0;status.why=Changed;return;}
        if (!first.now || a.events!=first.events || a.now<=first.now || a.now-first.now>2800 ||
            !close(first.usb,a.usb) || !close(first.battery,a.battery)) {
            first=a;status.why=Temperature;result.zeroes=1;return;
        }
        if (a.now-first.now<1200 || a.usb.at<=first.usb.at || a.battery.at<=first.battery.at ||
            a.now-boot<10000) return;
        if (q.failed() || q.front()) {finish(q,Transport);return;}
        epoch=1;
        if (!port.observeBuck(epoch)) {finish(q,Interface);return;}
        q.open(epoch);witness=a.events;first=a;last=since=a.now;
        ++result.zeroes;status.phase=First;status.why=Ok;++status.trips;
    }
    void sample(Queue &q,const int32_t (&v)[erhai_input::Fields],const Window &a,bool changed) {
        using namespace erhai_base;
        if (!boot)boot=a.now;
        if (status.phase==End || owns()) return;
        if (status.phase==Watch) {watch(q,v,a,changed);return;}
        const auto why=safe(v,a);
        if (status.phase==Observe) {
            if (changed || (why!=Current && why!=Ok) || !scalar(v) ||
                v[PbmUsbCurrent]<0 || v[PbmUsbCurrent]>int(kIcl)) {
                result.run=0;finish(q,Changed);return;
            }
            ++result.postSamples;
            if (v[PbmUsbInputLimit]==int(kIcl))++result.limitOk;
            if (v[PbmUsbCurrent]>0) {
                ++status.observed;
                if (v[PbmCurrent]<0) {
                    ++result.netPositive;
                    if (++result.run>result.maxRun)result.maxRun=result.run;
                } else result.run=0;
            } else result.run=0;
            return;
        }
        if (changed || why!=Ok || !scalar(v) || !protectedWindow(a) || q.failed() ||
            q.front() || a.now<last || a.now-last>3500 || port.pending()) {
            finish(q,why==Ok?Changed:why);return;
        }
        if (a.start<last || a.battery.at<=first.battery.at || a.usb.at<=first.usb.at)return;
        Source current{};
        if (!port.buckReport(a.now,current) || !same(current,latest) ||
            current.seq!=latest.seq || current.at!=latest.at) {finish(q,erhai_base::Source);return;}
        first=a;++result.zeroes;
        if (status.phase==Sample) {
            status.phase=Verify;port.refresh();last=a.now;
        } else if (status.phase==Confirm && status.seq==2 && !status.requests) {
            armed=true;last=a.now;
        } else finish(q,erhai_base::Source);
    }
    unsigned checkInput(bool &admitted,Queue &q,const Window &a,uint8_t (&out)[SM8750_CONTRACT_REQUEST_MAX]) {
        using namespace erhai_base;
        admitted=false;
        if (status.phase==Watch || status.phase==Observe || status.phase==End)return 0;
        if (q.failed() || !protectedWindow(a)) {finish(q,Changed);return 0;}
        while(auto f=q.front()) {
            const auto *p=f->data;
            if (f->epoch!=epoch) {finish(q,Changed);return 0;}
            auto op=pbat_le32(p+8);
            status.op=op>255?256:op;status.len=f->bytes;
            if (!owns() || port.receive(f->epoch,a.now,p,f->bytes)<=0) {
                finish(q,port.stopped()?PortFailed:Transport);return 0;
            }
            q.pop();
        }
        snapshot();
        if (port.stopped() || (port.state().version && port.state().version!=0x110) ||
            port.state().resets>1) {finish(q,PortFailed);return 0;}
        if (status.phase==Sample || status.phase==Confirm) {
            if (a.now<last || a.now-last>3500 || port.pending()) {finish(q,Late);return 0;}
            if (!armed)return 0;
            Source current{};
            if (status.phase!=Confirm || status.requests || result.zeroes<4 || result.proofs!=2 ||
                age(a.now,initial.at)>=3500 || age(a.now,latest.at)>=3500 ||
                !port.buckReport(a.now,current) || !same(initial,current) || !same(latest,current) ||
                current.seq!=2 || current.at!=latest.at || age(a.now,first.start)>1000 ||
                q.front() || q.failed()) {finish(q,Validity);return 0;}
            armed=false;
            admitted=true;
            return 0;
        }
        if (!port.pending()) {
            Source next{};
            if (!port.buckReport(a.now,next)) {finish(q,erhai_base::Source);return 0;}
            result.history=next.residual;result.bc=next.bc;
            if (!dedicated5(next) || next.seq!=result.proofs+1 ||
                (status.phase==Verify && (!same(initial,next) || next.at<=initial.at))) {
                finish(q,erhai_base::Source);return 0;
            }
            ++result.proofs;latest=next;
            status.seq=next.seq;status.mode=3;status.dir=1;status.pd=1;status.peer=next.flags>>21;
            if (status.phase==First) {initial=next;status.phase=Sample;}
            else status.phase=Confirm;
            last=a.now;return 0;
        }
        const unsigned n=port.next(a.now,false,out);
        if (n && (!permitted(out,n) || sameLimit(out,n) || port.state().resets>1)) {
            finish(q,PortFailed);return 0;
        }
        if (n)++status.query;
        return n;
    }
};

// The older same-limit controller is the sole owner of this transaction.
// The fixed fallback uses Admission directly and cannot generate this SET.
struct Controller: Admission {
    unsigned step(Queue &q,const Window &a,uint8_t (&out)[SM8750_CONTRACT_REQUEST_MAX]) {
        using namespace erhai_base;
        if(status.phase==Ack) {
            if(q.failed() || !protectedWindow(a)){finish(q,Changed);return 0;}
            if(a.now<sent || a.now-sent>=1500){finish(q,Late);return 0;}
            const auto *f=q.front();
            if(!f)return 0;
            if(f->epoch!=epoch){finish(q,Changed);return 0;}
            const auto *p=f->data;
            auto op=pbat_le32(p+8);
            status.op=op>255?256:op;status.len=f->bytes;
            if (f->bytes!=24 || pbat_le32(p)!=PBM_OWNER || pbat_le32(p+4)!=PBM_TYPE_REQUEST ||
                op!=PBM_OP_USB_SET || pbat_le32(p+12)!=PbmPropUsbInputLimit) {
                finish(q,Transport);return 0;
            }
            status.result=int32_t(pbat_le32(p+20));q.pop();status.done=1;
            if(status.result || q.front())finish(q,Rejected);
            else {status.phase=Observe;q.open(0);port.detach();}
            return 0;
        }
        bool admitted=false;
        const auto n=checkInput(admitted,q,a,out);
        if (!admitted)return n;
        sent=a.now;status.phase=Ack;++status.requests;
        pbat_zero(out,24);pbat_put32(out,PBM_OWNER);pbat_put32(out+4,PBM_TYPE_REQUEST);
        pbat_put32(out+8,PBM_OP_USB_SET);pbat_put32(out+16,PbmPropUsbInputLimit);
        pbat_put32(out+20,kIcl);
        return 24;
    }
};
}
