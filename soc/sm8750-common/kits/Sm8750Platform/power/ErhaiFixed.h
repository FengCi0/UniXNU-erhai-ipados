// SPDX-License-Identifier: BSD-2-Clause-Patent
// 24926: bounded same-voltage recovery through the firmware, never pump/boost.
// OnePlusOSS cc463675... oplus_hal_adsp.c:9075 and :9560. See also
// qcom_battmgr_pd_stop in linux-sm8750 e8702034. The SET_PDO endpoint is in
// the battery namespace, but addresses an external source, not the cell.
#pragma once
#include "ErhaiBuck.h"

namespace erhai_fixed {
using erhai_base::Queue;
using erhai_base::Window;
using erhai_buck::Source;
constexpr bool kCanRaiseVoltage=false,kPump=false,kCellWrites=false;
constexpr unsigned standby=500000,original=erhai_buck::kIcl,defaultMv=5000;
static_assert(PBM_OP_BATTERY_SET==0x31 && PbmPropOplusSetPdo==25 && original==2000000);
enum Operation:unsigned { None=0, Reduce=1, Reselect=2, Restore=3 };
inline Operation command(const uint8_t *p,unsigned n) {
    if(!p || n!=24 || pbat_le32(p)!=PBM_OWNER || pbat_le32(p+4)!=PBM_TYPE_REQUEST ||
       pbat_le32(p+12))return None;
    auto op=pbat_le32(p+8),prop=pbat_le32(p+16),v=pbat_le32(p+20);
    if(op==PBM_OP_USB_SET && prop==PbmPropUsbInputLimit)
        return v==standby?Reduce:v==original?Restore:None;
    return op==PBM_OP_BATTERY_SET && prop==PbmPropOplusSetPdo && v==defaultMv?Reselect:None;
}
inline bool permitted(const uint8_t *p,unsigned n) {
    return command(p,n)!=None || (n!=24 && erhai_buck::permitted(p,n));
}
inline bool nextAllowed(unsigned previous,unsigned action) {
    return action>=Reduce && action<=Restore && action==previous+1;
}
enum Phase:unsigned { Check, WaitLower, CheckLower, WaitDefault, Settle,
                       FirstRead, Between, SecondRead, BeforeRestore, WaitRestore, ObserveInput };
struct Receipt {
    uint32_t phase,acks,measuredLower,measuredDefault,rechecked,measuredRestored,positive,net,run,best;
};

// The first two observations and final zero-IBUS sample use exactly the
// buck eligibility checks. Only the fixed controller can produce SETs.
struct Controller: erhai_buck::Admission {
    using Gate=erhai_buck::Admission;
    Receipt fixed{};
    Source after{};
    uint64_t completed=0;
    bool ready=false;
    uint64_t proofExpiry() const {
        return (fixed.phase==WaitRestore?after.at:initial.at)+3500;
    }
    bool authorized(unsigned op,const int32_t (&v)[erhai_input::Fields],uint64_t now) const {
        using namespace erhai_base;
        return status.phase==Ack && !status.done && status.requests==op &&
            nextAllowed(fixed.acks,op) && now<proofExpiry() && !port.pending() &&
            !port.stopped() && result.proofs==2 && result.zeroes>=4 &&
            ((op==Reduce && fixed.phase==WaitLower && v[PbmUsbInputLimit]==int(original) &&
              !v[PbmUsbCurrent]) ||
             (op==Reselect && fixed.phase==WaitDefault && fixed.measuredLower &&
              v[PbmUsbInputLimit]==int(standby)) ||
             (op==Restore && fixed.phase==WaitRestore && fixed.rechecked==2 &&
              v[PbmUsbInputLimit]==int(standby)));
    }
    void sample(Queue &q,const int32_t (&v)[erhai_input::Fields],const Window &a,bool changed) {
        using namespace erhai_base;
        if(status.phase==End)return;
        if(fixed.phase==Check) {
            const bool wasWatch=status.phase==Watch;
            Gate::sample(q,v,a,changed);
            if(wasWatch && status.phase==First && !port.enableFixedObservation())
                finish(q,Interface);
            return;
        }
        if(owns())return;
        if(fixed.phase==ObserveInput) {
            if (changed || !a.idle || a.quiet || v[Role] || v[UsbIn]!=1 ||
                v[PbmUsbOnline]!=1 || v[PbmUsbAdapter]!=2 || v[PbmUsbRealType]!=8 ||
                v[PbmUsbCurrent]<0 || v[PbmUsbCurrent]>int(original) ||
                v[PbmUsbVoltage]<4750000 || v[PbmUsbVoltage]>5250000 ||
                v[PbmUsbInputLimit]!=int(original) || age(a.now,a.start)>1000 ||
                v[PbmHealth]!=1 || v[Collapse]!=0) {finish(q,Changed);return;}
            ++fixed.measuredRestored;
            if(v[PbmUsbCurrent]>0)++fixed.positive;
            if(v[PbmUsbCurrent]>0 && v[PbmCurrent]<0 && v[PbmStatus]==1) {
                ++fixed.net;
                if(++fixed.run>fixed.best)fixed.best=fixed.run;
            } else fixed.run=0;
            return;
        }
        const auto why=safe(v,a);
        // No synthetic limit or source type, including on the restore path.
        if(!protectedWindow(a) || q.failed() || (why!=Ok && why!=Current) ||
           v[PbmUsbInputLimit]!=int(standby) || v[PbmUsbCurrentMax]!=3000000 ||
           v[PbmUsbCurrent]<0 || v[PbmUsbCurrent]>int(standby) || v[PbmUsbRealType]!=8 ||
           v[PbmChargeLimit]<=0 || v[PbmChargeLimit]>v[PbmChargeLimitMax] ||
           v[PbmChargeLimitMax]>4500000 || v[PbmVoltage]>=4300000 ||
           v[PbmTemperature]<1500 || v[PbmTemperature]>=3800 ||
           v[PbmStatus]!=1 || v[PbmCurrent]<-6000000 || v[PbmCurrent]>6000000 ||
           a.now<last || a.now-last>3200) {
            finish(q,why==Ok||why==Current?Validity:why);return;
        }
        if (a.start<last || a.battery.at<=first.battery.at || a.usb.at<=first.usb.at)return;
        if(changed || q.front()) {
            if(fixed.phase==Settle)return; // next CCI drain, then a complete new sweep
            finish(q,Changed);return;
        }
        first=a;
        if(fixed.phase==CheckLower) {
            if(a.now-completed<100 || !live(a.now,latest)) {finish(q,Validity);return;}
            fixed.measuredLower=1;ready=true;return;
        }
        if(fixed.phase==Settle || fixed.phase==Between) {
            if(fixed.phase==Settle && (a.now-completed<500 || a.start<completed+100))return;
            if(fixed.phase==Between && !live(a.now,after)){finish(q,Changed);return;}
            if(!port.refreshFixed(a.now)){finish(q,PortFailed);return;}
            fixed.measuredDefault++;
            fixed.phase=fixed.phase==Settle?FirstRead:SecondRead;
            status.phase=Verify;last=a.now;return;
        }
        if(fixed.phase==BeforeRestore && fixed.rechecked==2 && live(a.now,latest)) {
            ready=true;return;
        }
        finish(q,Validity);
    }
    bool live(uint64_t now,const Source &prior) const {
        Source fresh{};
        return port.buckReport(now,fresh) && erhai_buck::same(prior,fresh) &&
            fresh.seq==prior.seq && fresh.at==prior.at;
    }
    unsigned set(Queue &q,const Window &a,uint8_t (&out)[SM8750_CONTRACT_REQUEST_MAX],Operation kind) {
        using namespace erhai_base;
        if (!nextAllowed(fixed.acks,kind) || !protectedWindow(a) || !live(a.now,latest) ||
            age(a.now,first.start)>1000 || q.failed() || q.front() || status.done ||
            a.now>=proofExpiry()) {finish(q,Validity);return 0;}
        ready=false;sent=a.now;status.phase=Ack;status.requests=kind;
        pbat_zero(out,24);pbat_put32(out,PBM_OWNER);pbat_put32(out+4,PBM_TYPE_REQUEST);
        pbat_put32(out+8,kind==Reselect?PBM_OP_BATTERY_SET:PBM_OP_USB_SET);
        pbat_put32(out+16,kind==Reselect?PbmPropOplusSetPdo:PbmPropUsbInputLimit);
        pbat_put32(out+20,kind==Reselect?defaultMv:kind==Restore?original:standby);
        return 24;
    }
    unsigned step(Queue &q,const Window &a,uint8_t (&out)[SM8750_CONTRACT_REQUEST_MAX]) {
        using namespace erhai_base;
        if (status.phase==End || status.phase==Observe || status.phase==Watch)return 0;
        if (fixed.phase==Check) {
            bool admitted=false;
            auto n=Gate::checkInput(admitted,q,a,out);
            if (!admitted)return n;
            fixed.phase=WaitLower;
            return set(q,a,out,Reduce);
        }
        if (q.failed() || !protectedWindow(a)) {finish(q,Changed);return 0;}
        while (auto f=q.front()) {
            if(f->epoch!=epoch){finish(q,Changed);return 0;}
            const auto *p=f->data;
            const auto op=pbat_le32(p+8);
            status.op=op<=255?op:256;status.len=f->bytes;
            if(op==SM8750_CONTRACT_NOTIFY && (fixed.phase==WaitDefault || fixed.phase==Settle)) {
                if(port.receive(epoch,a.now,p,f->bytes)<=0){finish(q,Changed);return 0;}
                q.pop();continue;
            }
            if(status.phase==Ack) {
                const bool pdo=fixed.phase==WaitDefault;
                if(!nextAllowed(fixed.acks,status.requests) || a.now<sent || a.now-sent>=1500 ||
                   f->bytes!=24 || pbat_le32(p)!=PBM_OWNER || pbat_le32(p+4)!=PBM_TYPE_REQUEST ||
                   op!=(pdo?PBM_OP_BATTERY_SET:PBM_OP_USB_SET) ||
                   pbat_le32(p+12)!=(pdo?PbmPropOplusSetPdo:PbmPropUsbInputLimit)) {
                    finish(q,Transport);return 0;
                }
                status.result=int32_t(pbat_le32(p+20));q.pop();
                if(status.result) {finish(q,Rejected);return 0;}
                ++fixed.acks;completed=last=a.now;
                if(fixed.phase==WaitRestore) {
                    if (q.front()) {finish(q,Changed);return 0;}
                    fixed.phase=ObserveInput;status.done=1;status.phase=Observe;q.open(0);port.detach();return 0;
                }
                fixed.phase=pdo?Settle:CheckLower;status.phase=Sample;
            } else {
                if(status.phase!=Verify || port.receive(epoch,a.now,p,f->bytes)<=0) {
                    finish(q,PortFailed);return 0;
                }
                q.pop();
            }
        }
        if(status.phase==Ack) {
            if(a.now<sent || a.now-sent>=1500) finish(q,Late);
            return 0;
        }
        if (status.phase!=Verify) {
            if(a.now<last || a.now-last>3200){finish(q,Late);return 0;}
            if(!ready)return 0;
            if(fixed.phase==CheckLower){fixed.phase=WaitDefault;return set(q,a,out,Reselect);}
            if(fixed.phase==BeforeRestore){fixed.phase=WaitRestore;return set(q,a,out,Restore);}
            finish(q,Validity);return 0;
        }
        snapshot();
        if(port.stopped() || port.state().resets!=1){finish(q,PortFailed);return 0;}
        if(!port.pending()) {
            Source r{};
            if(!port.buckReport(a.now,r) || !erhai_buck::dedicated5(r) ||
               r.generation!=initial.generation || r.rdo!=initial.rdo ||
               r.seq!=3+fixed.rechecked || r.at<=completed ||
               (fixed.phase==SecondRead && (!erhai_buck::same(r,after) || r.at<=after.at))) {
                finish(q,erhai_base::Source);return 0;
            }
            latest=r;status.seq=r.seq;last=a.now;++fixed.rechecked;
            if(fixed.phase==FirstRead){after=r;fixed.phase=Between;status.phase=Sample;}
            else {fixed.phase=BeforeRestore;status.phase=Confirm;}
            return 0;
        }
        const auto n=port.next(a.now,false,out);
        if(n && (!permitted(out,n) || command(out,n)!=None || port.state().resets!=1)) {
            finish(q,PortFailed);return 0;
        }
        if(n)++status.query;
        return n;
    }
};
}
