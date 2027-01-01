// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 / 24926. Read-only boundary shared by the live battery client
// and the charge policy simulator. No MMIO, SET or cable switching here.
#pragma once
#include <stdint.h>
#include "BatteryBattmgr.h"
#include "BatteryText.h"
#include "ChargeFacts.h"
#include "ChargeContract.h"

namespace erhai_input {
// Power-supply USB properties in OnePlusOSS sm8750 cc463675855a,
// vendor/oplus/kernel/charger/v2/charger_ic/oplus_hal_adsp.h:325-405.
// Indexes after PbmFields are private to our read queue, not wire IDs.
enum : unsigned { Subtype=PbmFields, Collapse, UsbIn, Role, Fields };
constexpr unsigned prop(unsigned key) {
    return key==Subtype ? 13 : key==Collapse ? 14 : key==UsbIn ? 50 : key==Role ? 71 : ~0u;
}
constexpr bool dedicated(int type) {
    return type==2 || (type>=0x80 && type<=0x82);
}
// Return only a bounded class or an approved notification id. No raw
// payload/identifier is retained. This is a refresh hint, never a grant.
enum : unsigned { PortNotification=256, TypeCNotification, UnknownNotification };
inline unsigned event(const uint8_t *p,unsigned n) {
    if (!p || n<12 || n>1024 || pbat_le32(p+4)!=PBM_TYPE_NOTIFY) return 0;
    const auto owner=pbat_le32(p),op=pbat_le32(p+8);
    if (owner==0x800c && (op&0xff)==0x16 && n>=16) return PortNotification;
    if (owner==SM8750_CONTRACT_OWNER && op==SM8750_CONTRACT_NOTIFY) return TypeCNotification;
    if (owner!=PBM_OWNER || op!=PBM_OP_NOTIFY || n!=16) return 0;
    switch (const auto code=pbat_le32(p+12)) {
    case 0x30: case 0x32: case 0x50: case 0x51: case 0x55: case 0x56:
    case 0x57: case 0x58: case 0x59: case 0x60: case 0x61: case 0x62:
    case 0x63: case 0x64: case 0x72: case 0x7d: case 0x7e: case 0x80:
        return code;
    default: return UnknownNotification;
    }
}
struct EventCounter {
    uint64_t latest;
    // Only the ADSP worker writes. The reader runs independently.
    void push(unsigned code) {
        if (!code) return;
        const auto seq=(__atomic_load_n(&latest,__ATOMIC_RELAXED)>>32)+1;
        __atomic_store_n(&latest,(seq<<32)|code,__ATOMIC_RELEASE);
    }
    uint64_t read() const {return __atomic_load_n(&latest,__ATOMIC_ACQUIRE);}
};

inline uint32_t age(uint64_t now,uint64_t at) {
    return !at || now<at || now-at>=UINT32_MAX ? UINT32_MAX : uint32_t(now-at);
}
struct Connector {
    int32_t mc;
    uint64_t at;
    bool valid(uint64_t now) const {
        return mc>=-40000 && mc<=125000 && age(now,at)<=3000;
    }
};
enum Block : unsigned {
    Source=1, Input=2, Gauge=4, Thermistors=8, Stale=16, Droop=32, Adapter=64,
    Reverse=128, Thermal=256, Data=512, Contract=1024, Board=2048, PowerState=4096
};
struct Context {
    uint64_t now, started;
    Connector battery, usb;
    // Set only by the owner of each resource, never inferred from VBUS or
    // the CDC session flag. No permissions are granted by default.
    bool boardMatched, dataReleased, thermalAllowed, switchAvailable;
    bool shutdown, sleep, changed;
    const Sm8750ChargeContract *contract;
};
inline bool coherentContract(const Sm8750ChargeContract &c,uint64_t now) {
    if (!c.linked || !c.initialized || c.quarantined || c.last_error ||
        !sm8750_contract_status_fresh(&c,now) || !c.updated_ms || !c.connected ||
        c.connector!=1 || !c.sink || c.in_flight || c.pending_error) return false;
    if (!c.pd) return !c.valid && !c.rdo && !c.pdos && !c.protocol;
    Sm8750ContractDecoded d{};
    return sm8750_contract_fresh(&c,now) && c.pdo_origin && c.pdos && c.pdos<=7 &&
           erhaipower::fixedPdo(c.source_pdo[0],5000) && !(c.source_pdo[0]&(1u<<26)) &&
           sm8750_contract_decode(c.source_pdo,c.pdos,c.rdo,&d) && c.object==d.object &&
           c.protocol==d.protocol && c.mv==d.mv && c.ma==d.ma && c.source_ma==d.source_ma;
}

struct Assessment {
    unsigned blocked;
    int usbMc, batteryMc;
    uint32_t ageMs;
    int collapsed, plug, role, subtype;
    int gaugeVerified;
    bool usable() const {return !blocked;}
};
inline int valid(int32_t n,int32_t max) {return n>=0 && n<=max ? n : -1;}
inline Assessment evaluate(const int32_t (&v)[Fields],const Context &c,erhaipower::Facts &f) {
    f={};
    auto &g=f.guard;
    const auto &b=c.battery;
    const auto &u=c.usb;
    const bool oplus=valid(v[PbmProbe13],15)>=0 && v[PbmTemperature]>=-4000 && v[PbmTemperature]<=9000;
    const int type=v[PbmUsbAdapter],real=v[PbmUsbRealType];
    Assessment a{};
    a.usbMc=u.valid(c.now)?u.mc:INT32_MIN;
    a.batteryMc=b.valid(c.now)?b.mc:INT32_MIN;
    a.ageMs=age(c.now,c.started);
    a.collapsed=oplus?valid(v[Collapse],1):-1;
    a.plug=oplus?valid(v[UsbIn],255):-1;
    a.role=oplus?valid(v[Role],1):-1;
    a.subtype=oplus?valid(v[Subtype],255):-1;
    a.gaugeVerified=oplus && valid(v[PbmAuth],1)>=0 && valid(v[PbmHmac],1)>=0 ?
        int(v[PbmAuth]==1 && v[PbmHmac]==1) : -1;
    if (!c.boardMatched || !oplus) a.blocked|=Board;
    if (c.shutdown || c.sleep) a.blocked|=PowerState;
    if (!c.dataReleased || !c.switchAvailable) a.blocked|=Data;
    if (!c.thermalAllowed) a.blocked|=Thermal;
    if (a.ageMs>1000 || c.changed) a.blocked|=Stale;
    if (a.plug!=1 || v[PbmUsbOnline]!=1 || v[PbmUsbVoltage]<4000000 || v[PbmUsbVoltage]>=11000000 ||
        valid(v[PbmUsbCurrent],10000000)<0 ||
        (v[PbmUsbInputLimit]!=-1 && valid(v[PbmUsbInputLimit],10000000)<0)) a.blocked|=Input;
    if (a.role!=0) a.blocked|=Reverse;
    if (a.collapsed!=0) a.blocked|=Droop;
    if (!b.valid(c.now) || !u.valid(c.now) || b.mc>=80000 || u.mc>=80000) a.blocked|=Thermistors;
    if (v[PbmPresent]!=1 || v[PbmHealth]!=1 || v[PbmChargeEnable]!=1 ||
        valid(v[PbmCapacity],10000)<0 || valid(v[PbmCycles],100000)<0 ||
        v[PbmVoltage]<2500000 || v[PbmVoltage]>=4600000 ||
        v[PbmCurrent]<-30000000 || v[PbmCurrent]>30000000 ||
        v[PbmTemperature]<0 || v[PbmTemperature]>=5100 || a.gaugeVerified!=1 ||
        valid(v[PbmChargeLimit],30000000)<0 || valid(v[PbmChargeLimitMax],30000000)<=0 ||
        v[PbmChargeLimit]>v[PbmChargeLimitMax]) a.blocked|=Gauge;
    if (!c.contract || !coherentContract(*c.contract,c.now)) a.blocked|=Contract;
    if (!dedicated(type) && type!=6 && type!=8) a.blocked|=Source;
    // APSD and USB_REAL_TYPE can disagree. In particular the observed
    // adapter=2 / real=8 pair cannot authorize either a serial or PD session.
    if (real!=type || !c.contract || c.contract->pd!=(type==6 || type==8)) a.blocked|=Adapter;
    f.stop=!!a.blocked;
    if (a.blocked) return a;
    g.boardMatched=g.thermalOk=g.connectorsOk=g.adapterVerified=g.dataReleased=true;
    g.gaugeAgeMs=a.ageMs;
    g.connectorAgeMs=age(c.now,b.at<u.at?b.at:u.at);
    const auto &p=*c.contract;
    f.port.known=f.port.connected=f.port.sink=true;
    f.port.pd=p.pd;f.port.pdos=p.pdos;
    for(unsigned j=0;j<p.pdos;j++) f.port.pdo[j]=p.source_pdo[j];
    f.battery.known=f.battery.qualified=f.battery.enableKnown=true;
    f.battery.enable=1; f.battery.cycles=v[PbmCycles];
    f.battery.mv=v[PbmVoltage]/1000;
    f.battery.ma=-v[PbmCurrent]/1000;
    f.battery.temp=v[PbmTemperature]/10;
    f.battery.capacity=uint32_t(v[PbmCapacity]);
    f.battery.fccKnown=f.battery.fccMaxKnown=true;
    f.battery.fccUA=uint32_t(v[PbmChargeLimit]);f.battery.fccMaxUA=uint32_t(v[PbmChargeLimitMax]);
    f.usb.known=f.usb.online=f.usb.ibusKnown=f.usb.realKnown=true;
    f.usb.ibusUA=v[PbmUsbCurrent];f.usb.vbusUV=uint32_t(v[PbmUsbVoltage]);
    f.usb.adapterType=uint32_t(type);f.usb.realType=uint32_t(real);f.usb.iclUA=uint32_t(v[PbmUsbInputLimit]);
    f.usb.maxKnown=valid(v[PbmUsbCurrentMax],10000000)>0;
    if (f.usb.maxKnown) f.usb.maxUA=uint32_t(v[PbmUsbCurrentMax]);
    f.usb.ppsMaxKnown=valid(v[PbmUsbPpsMax],5000)>0;
    if (f.usb.ppsMaxKnown) f.usb.ppsMaxMa=uint32_t(v[PbmUsbPpsMax]);
    return a;
}
}
