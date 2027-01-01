// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 5 V recovery trial. This policy has no PD selector, ICL/FCC,
// charger-enable, OTG, GPIO or charge-pump command. Only the PMIC's own
// input detection action is permitted once, after proving a non-PD sink.
// OnePlusOSS sm8750 cc463675855a oplus_hal_adsp.c:8699-8718;
// linux-sm8750 923afcd8b90b qcom_battmgr.c:2672-2682.
#pragma once
#include "ErhaiPortContract.h"
namespace erhai_base {
using namespace erhai_input;
constexpr unsigned kPacket=SM8750_CONTRACT_REQUEST_MAX;
struct Frame { unsigned bytes; uint64_t epoch; uint8_t data[kPacket]; };
// The GLINK callback is the only producer. No allocation, sleeping, parsing
// of unsolicited payloads or battery transactions from this thread.
struct Queue {
    Frame ring[8];
    uint32_t r,w,overflow;
    uint64_t epoch;
    void open(uint64_t e) {__atomic_store_n(&epoch,e,__ATOMIC_RELEASE);}
    void push(const uint8_t *p,unsigned len) {
        const auto e=__atomic_load_n(&epoch,__ATOMIC_ACQUIRE);
        if (!e || !p || len<12) return;
        const auto owner=pbat_le32(p),op=pbat_le32(p+8);
        if (owner!=SM8750_CONTRACT_OWNER) {
            if (owner!=PBM_OWNER) return;
#ifdef ERHAI_FIXED_TRIAL
            if (op!=ERHAI_READ_PDOS && op!=PBM_OP_USB_SET && op!=PBM_OP_BATTERY_SET) return;
#else
            if (op!=ERHAI_READ_PDOS && op!=PBM_OP_USB_SET) return;
#endif
        }
        const auto tail=__atomic_load_n(&w,__ATOMIC_RELAXED);
        if (len>kPacket || tail-__atomic_load_n(&r,__ATOMIC_ACQUIRE)>=8) {
            __atomic_store_n(&overflow,1u,__ATOMIC_RELEASE);return;
        }
        auto &f=ring[tail%8];f.epoch=e;f.bytes=len;
        __builtin_memcpy(f.data,p,len);
        __atomic_store_n(&w,tail+1u,__ATOMIC_RELEASE);
    }
    bool failed() const {return __atomic_load_n(&overflow,__ATOMIC_ACQUIRE)!=0;}
    const Frame *front() const {
        const auto head=__atomic_load_n(&r,__ATOMIC_RELAXED);
        return head==__atomic_load_n(&w,__ATOMIC_ACQUIRE)?nullptr:&ring[head%8];
    }
    void pop() {__atomic_add_fetch(&r,1u,__ATOMIC_RELEASE);}
    // Called by the producer at the final handoff. The consumer cannot
    // pop frames while Dispatch::Taken. Completion indications can
    // precede the CCI read itself. They must still be consumed in order.
    bool completionOnly(uint64_t e) const {
        const unsigned head=__atomic_load_n(&r,__ATOMIC_ACQUIRE);
        const unsigned tail=__atomic_load_n(&w,__ATOMIC_ACQUIRE);
        if (head==tail || tail-head>8 || !e) return false;
        for (auto at=head;at!=tail;++at) {
            const Frame &f=ring[at%8];
            if (f.epoch!=e || f.bytes!=24 || pbat_le32(f.data)!=SM8750_CONTRACT_OWNER ||
                pbat_le32(f.data+4)!=PBM_TYPE_NOTIFY || pbat_le32(f.data+8)!=SM8750_CONTRACT_NOTIFY ||
                pbat_le32(f.data+16)) return false;
            const auto cci=pbat_le32(f.data+12);
            if (cci!=(1u<<29) && cci!=(1u<<27) && (cci&~0xff00u)!=(1u<<31)) return false;
        }
        return true;
    }
};
struct Status {
    unsigned phase,why,trips,seq,mode,dir,peer,pd,ppmError,query,requests,done,observed;
    int result;
    unsigned stage,cmd,op,len,layer,failedPhase,queued;
};
enum Phase : unsigned { Watch=0, First=1, Sample=2, Verify=3, Confirm=4, Ack=5, Observe=6, End=7 };
enum Reason : unsigned { Ok=0, Signal, Duration, Changed, Late, Temperature, Unsafe, Current,
                         Interface, PortFailed, Source, Busy, Rejected, Transport, Validity };
struct Window {
    uint64_t now,start;
    uint64_t events;
    Connector battery,usb;
    int thermal;
    bool idle,quiet;
};
inline bool validTemperature(const Connector &c,uint64_t now) {
    return c.valid(now) && c.mc>=10000 && c.mc<40000;
}
inline bool close(const Connector &a,const Connector &b) {
    return a.mc-b.mc<=5000 && b.mc-a.mc<=5000;
}
inline Reason safe(const int32_t (&v)[Fields],const Window &a) {
    if (!a.idle || a.quiet) return Signal;
    if (age(a.now,a.start)>1000) return Late;
    if (a.thermal<0 || a.thermal>1 || !validTemperature(a.battery,a.now) ||
        !validTemperature(a.usb,a.now) || v[PbmTemperature]<1000 || v[PbmTemperature]>=4000) return Temperature;
    if (valid(v[PbmProbe13],15)<0 || v[PbmPresent]!=1 || v[PbmHealth]!=1 ||
        v[PbmAuth]!=1 || v[PbmHmac]!=1 || v[PbmChargeEnable]!=1 ||
        v[PbmCapacity]<1000 || v[PbmCapacity]>=9000 ||
        v[PbmVoltage]<3300000 || v[PbmVoltage]>=4350000 ||
        v[PbmUsbOnline]!=1 || v[UsbIn]!=1 || v[Role]!=0 || v[Collapse]!=0 ||
        v[PbmUsbVoltage]<4750000 || v[PbmUsbVoltage]>5250000 ||
        v[PbmUsbInputLimit]<=0 || v[PbmUsbInputLimit]>2000000 ||
        v[PbmUsbCurrentMax]<v[PbmUsbInputLimit] || v[PbmUsbCurrentMax]>3000000 ||
        v[PbmUsbAdapter]!=2 || (v[PbmUsbRealType]!=2 && v[PbmUsbRealType]!=8) ||
        v[Subtype]!=0 || v[PbmUsbFastType]!=0 || v[PbmUsbPpsStatus]!=0 ||
        (v[PbmStatus]!=1 && v[PbmStatus]!=2)) return Unsafe;
    if (v[PbmUsbCurrent]!=0 || v[PbmCurrent]<=0 || v[PbmCurrent]>6000000) return Current;
    return Ok;
}
// A property-11 value alone is ambiguous. For the observed 2/8 pair,
// require affirmative BC mode twice, not merely "no PD data available".
// No path through this predicate grants permission to raise voltage.
inline bool nonPd(const Sm8750ChargeContract &p,uint64_t now,int real) {
    const uint32_t flags=p.status_flags>>16;
    const unsigned mode=flags&7,peer=flags>>13;
    return coherentContract(p,now) && !p.connector_event && !p.pd && p.version==0x0110 &&
           p.cap_connectors==1 && p.status_bytes>=9 && age(now,p.updated_ms)<=3500 &&
           (flags&8) && !(flags&16) && !(flags&0x1fe0u) && (peer==0 || peer==1) &&
           (mode==2 || (mode==1 && real==2));
}
inline bool isDetection(const uint8_t *p,unsigned n) {
    return n==24 && pbat_le32(p)==PBM_OWNER && pbat_le32(p+4)==PBM_TYPE_REQUEST &&
           pbat_le32(p+8)==PBM_OP_USB_SET && !pbat_le32(p+12) &&
           pbat_le32(p+16)==PbmPropOplusRerunAicl && !pbat_le32(p+20);
}
inline bool permitted(const uint8_t *p,unsigned n) {
    if (n<12 || pbat_le32(p+4)!=PBM_TYPE_REQUEST) return false;
    const auto owner=pbat_le32(p),op=pbat_le32(p+8);
    if (owner==PBM_OWNER) return isDetection(p,n);
    if (owner!=SM8750_CONTRACT_OWNER) return false;
    if (op==SM8750_CONTRACT_READ) return n==12;
    if (op!=SM8750_CONTRACT_WRITE || n!=64) return false;
    for (unsigned j=12;j<n;j++) if ((j<20 || j>=28) && p[j]) return false;
    const uint64_t cmd=pbat_le32(p+20)|(uint64_t(pbat_le32(p+24))<<32);
    // UCSI 1.1 command allowlist. There is no connector reset or role swap.
    return cmd==1 || cmd==0x20004 || cmd==0x30004 || cmd==5 ||
           cmd==0x80010005ull || (cmd&~0x00e20000ull)==0xd8050005ull ||
           cmd==6 || cmd==0x10012;
}
struct Controller {
    PortContract port;
    Status status{};
    Window first{};
    uint64_t boot=0, since=0, last=0, witness=0, epoch=0, sent=0;
    uint32_t fingerprint=0,generation=0;
    int real=0;
    bool armed=false;

    void finish(Queue &q,unsigned why) {
        if (status.phase==End) return;
        status.failedPhase=status.phase;
        snapshot();
        q.open(0);port.detach();status.phase=End;status.why=why;
    }
    bool owns() const {
        return status.phase==First || status.phase==Verify || status.phase==Ack;
    }
    void snapshot() {
        const auto &p=port.state();
        status.seq=p.seq;status.mode=(p.status_flags>>16)&7u;
        status.dir=p.sink;status.peer=p.status_flags>>21;status.pd=p.pd;
        status.ppmError=unsigned(p.last_error);
        status.stage=unsigned(p.stage);status.cmd=unsigned(p.command&255u);
        status.layer=unsigned(p.timeout_layer);
    }
    // Scalar replies and UCSI work are never outstanding at the same time.
    void sample(Queue &q,const int32_t (&v)[Fields],const Window &a,bool changed) {
        if (!boot) boot=a.now;
        if (status.phase==End || owns()) return;
        if (status.phase==Observe) {
            if (!a.idle || changed || a.quiet || a.thermal<0 || a.thermal>1 ||
                age(a.now,a.start)>1000 || !validTemperature(a.battery,a.now) ||
                !validTemperature(a.usb,a.now) || v[Role]!=0 || v[UsbIn]!=1 ||
                v[PbmUsbOnline]!=1 || v[PbmUsbAdapter]!=2 || v[Collapse]!=0 ||
                v[PbmUsbCurrent]<0 || v[PbmUsbCurrent]>2000000 ||
                v[PbmHealth]!=1 || v[PbmTemperature]<1000 || v[PbmTemperature]>=4000) {
                finish(q,Changed);return;
            }
            if (v[PbmUsbCurrent]>0 && v[PbmUsbVoltage]>=4750000 && v[PbmUsbVoltage]<=5250000)
                ++status.observed;
            return;
        }
        const auto why=safe(v,a);
        if (changed || why || a.now<boot || a.now-boot>=80000) {
            unsigned reason=why?why:changed?Changed:Duration;
            if (status.phase!=Watch) {finish(q,reason);return;}
            first={};status.why=reason;return;
        }
        if (status.phase==Watch) {
            if (!first.now || a.events!=first.events || v[PbmUsbRealType]!=real || a.now<=first.now ||
                a.now-first.now>2800 || !close(first.usb,a.usb) || !close(first.battery,a.battery)) {
                first=a;real=v[PbmUsbRealType];status.why=Temperature;return;
            }
            if (a.now-first.now<1200 || a.usb.at<=first.usb.at || a.battery.at<=first.battery.at) return;
            if (a.now-boot<10000) return;
            epoch=1;
            if (!port.link(epoch,true)) {finish(q,Interface);return;}
            q.open(epoch);
            witness=a.events;
            status.phase=First;status.trips++;status.why=Ok;since=last=a.now;
            first=a;
            return;
        }
        if (a.events!=witness || v[PbmUsbRealType]!=real || a.now<last || a.now-last>3500 ||
            !close(first.battery,a.battery) || !close(first.usb,a.usb)) {finish(q,Changed);return;}
        const auto *p=port.snapshot(a.now);
        if (!p || !nonPd(*p,a.now,real) || p->generation!=generation ||
            (p->status_flags>>16)!=fingerprint) {finish(q,Source);return;}
        if (status.phase==Sample) {
            if (a.battery.at<=first.battery.at || a.usb.at<=first.usb.at) return;
            first=a;
            status.phase=Verify;port.refresh();last=a.now;return;
        }
        if (status.phase==Confirm && a.now>=last && a.usb.at>first.usb.at &&
            a.battery.at>first.battery.at && status.seq>=2 && !status.requests) {
            first=a;armed=true;last=a.now;
        }
    }
    void abort(Queue &q) {
        if (status.phase!=Watch && status.phase!=End) finish(q,Transport);
        first={};
    }
    // Return only an allowed frame. Caller sends it once and calls abort
    // on any queue error. There is deliberately no repeat after timeout.
    unsigned step(Queue &q,const Window &a,uint8_t (&out)[SM8750_CONTRACT_REQUEST_MAX]) {
        if (status.phase==Watch || status.phase==End || status.phase==Observe) return 0;
        if (a.now<boot || a.now-boot>=83000 || a.now<since || a.now-since>9500 ||
            !a.idle || a.quiet || a.thermal<0 || a.thermal>1 || !validTemperature(a.battery,a.now) ||
            !validTemperature(a.usb,a.now) || !close(first.battery,a.battery) ||
            !close(first.usb,a.usb) || a.events!=witness || q.failed()) {
            finish(q,Changed);return 0;
        }
        while (auto f=q.front()) {
            bool invalid=f->epoch!=epoch;
            const auto op=pbat_le32(f->data+8);
            status.op=op<=255?unsigned(op):256u;
            status.len=f->bytes;
            if (status.phase==Ack) {
                const auto *p=f->data;
                invalid|=a.now<sent || a.now-sent>=1500 || f->bytes!=24 ||
                    pbat_le32(p)!=PBM_OWNER || pbat_le32(p+4)!=PBM_TYPE_REQUEST ||
                    pbat_le32(p+8)!=PBM_OP_USB_SET || pbat_le32(p+12)!=PbmPropOplusRerunAicl;
                if (!invalid) status.result=int32_t(pbat_le32(p+20));
            } else {
                invalid|=port.receive(f->epoch,a.now,f->data,f->bytes)<=0;
            }
            q.pop();
            if (invalid) {finish(q,port.stopped()?PortFailed:Transport);return 0;}
            if (status.phase==Ack) {
                status.done=1;
                if (status.result || q.front()) finish(q,Rejected);
                else {status.phase=Observe;q.open(0);}
                return 0;
            }
        }
        if (status.phase==Ack) {
            if (a.now<sent || a.now-sent>=1500) finish(q,Late);
            return 0;
        }
        snapshot();
        if (port.stopped() || (port.state().version && port.state().version!=0x0110) ||
            port.state().resets>1) {finish(q,PortFailed);return 0;}
        if (status.phase==Sample || status.phase==Confirm) {
            if (!port.snapshot(a.now) || port.pending()) {finish(q,Changed);return 0;}
            if (!armed) return 0;
            const auto *p=port.snapshot(a.now);
            if (status.phase!=Confirm || status.requests || !p || !nonPd(*p,a.now,real) ||
                p->generation!=generation || (p->status_flags>>16)!=fingerprint ||
                age(a.now,first.start)>1000 || q.front() || q.failed()) {
                finish(q,Validity);return 0;
            }
            armed=false;status.phase=Ack;status.requests=1;sent=a.now;
            pbat_zero(out,24);pbat_put32(out,PBM_OWNER);pbat_put32(out+4,PBM_TYPE_REQUEST);
            pbat_put32(out+8,PBM_OP_USB_SET);pbat_put32(out+16,PbmPropOplusRerunAicl);
            return 24;
        }
        if (!port.pending()) {
            const auto *p=port.snapshot(a.now);
            if (!p || !nonPd(*p,a.now,real)) {finish(q,Source);return 0;}
            if (status.phase==First) {
                generation=p->generation;fingerprint=p->status_flags>>16;
                status.phase=Sample;
            } else if (generation==p->generation && fingerprint==(p->status_flags>>16)) status.phase=Confirm;
            else {finish(q,Changed);return 0;}
            last=a.now;
            return 0;
        }
        unsigned n=port.next(a.now,false,out);
        if (n && (!permitted(out,n) || port.state().resets>1 || pbat_le32(out+8)==PBM_OP_USB_SET)) {
            finish(q,PortFailed);return 0;
        }
        if (n) ++status.query;
        return n;
    }
};
}
