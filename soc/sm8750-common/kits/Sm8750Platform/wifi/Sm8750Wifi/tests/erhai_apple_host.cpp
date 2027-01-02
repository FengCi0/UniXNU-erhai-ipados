// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run with -DERHAI_IPADOS27=1 -std=c++20 -Wall -Wextra -Werror
// -fsanitize=address,undefined -I<generated-board-directory> -I..
#include "ErhaiApple80211.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace sm8750wifi;
using namespace sm8750wifi::a80211;
using erhai::Apple;
using erhai::Event;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr,"failed at line %d\n",__LINE__); std::abort(); } } while (0)

static uint32_t u32(const uint8_t *p) {
    uint32_t n;
    std::memcpy(&n,p,4);
    return n;
}
static void put(uint8_t *p,uint32_t n) { std::memcpy(p,&n,4); }
static bool zeros(const uint8_t *p,size_t n) {
    for (size_t i=0;i<n;++i) if (p[i]) return false;
    return true;
}
using Bytes=std::vector<uint8_t>;

// Exact allocations leave a redzone just beyond the legacy record. The
// fixtures include a non-text SSID and never read data from the host radio.
static Bytes wire(uint32_t bytes,uint32_t auth=0,uint32_t cipher=0,uint32_t key=0) {
    Bytes v(bytes);
    const uint32_t network=bytes==592?12:16;
    put(v.data(),1);
    v[4]=2;
    v[bytes==592?6:8]=1;
    put(v.data()+network-4,auth);
    auto *b=v.data()+network;
    put(b,3);
    b[4]=0x81; b[6]=0x82;
    b[0x24]=2; b[0x29]=1;
    put(b+0x2c,key?1:0);
    put(b+0x30,key);
    put(b+0x34,cipher);
    for (uint32_t i=0;i<key && i<64;++i) b[0x3c+i]=uint8_t(0x31+i%16);
    return v;
}

struct Rig {
    Apple apple;
    Event event{};
    uint64_t ms=100;
    uint32_t n=0;
    int32_t value=0;
    std::array<uint8_t,16385> bytes{};
    Rig() {
        const uint8_t mac[]={2,0,0,0,0,2};
        apple.init(mac);
        CHECK(apple.power && !apple.current(0) && !apple.authorized(0));
    }
    int set(int32_t type,Bytes input={}) {
        n=uint32_t(input.size());
        const int rc=apple.request(true,type,&value,input.data(),&n,ms);
        CHECK(!n);
        if (type==kAssociate || type==kCipherKey || type==kScanReq || type==kScanReqMultiple)
            CHECK(zeros(input.data(),input.size()));
        return rc;
    }
    int get(int32_t type,uint32_t capacity=0,bool privileged=true) {
        bytes.fill(0xa5);
        n=capacity;
        value=-1;
        const int rc=apple.request(false,type,&value,capacity?bytes.data():nullptr,&n,ms,0,privileged);
        CHECK(n<=capacity && bytes[n]==0xa5 && (!rc || !n));
        return rc;
    }
    uint32_t scalar(int32_t type) {
        CHECK(get(type)==0 && !n);
        return uint32_t(value);
    }
    int power(bool on) {
        Bytes p(24);
        p[0]=p[4]=1; p[8]=on;
        return set(kPower,p);
    }
    const uint8_t *next(uint32_t code,uint32_t length) {
        std::memset(&event,0xa5,sizeof event);
        CHECK(apple.pop(event));
        CHECK(event.code==code && event.length==length);
        CHECK(zeros(event.data+length,sizeof(event.data)-length));
        return event.data;
    }
    void empty() { CHECK(!apple.pop(event)); }
    void completed(uint32_t result) {
        const auto *d=next(kEvAssocDone,548);
        CHECK(u32(d+0x214)==result && u32(d+0x218)==1);
        CHECK(zeros(d+6,0x214-6) && zeros(d+0x222,2));
        CHECK(std::memcmp(d,d+0x21c,6)==0);
        if (result==1) CHECK(d[0]==2 && d[5]==1);
        else CHECK(zeros(d,6));
    }
    void changed(uint32_t reason) {
        next(kEvSsidChanged,0);
        const auto *d=next(kEvBssidChanged,28);
        CHECK(zeros(d,24) && u32(d+0x18)==reason);
    }
    void down(bool involuntary) {
        const auto *d=next(kEvLinkChanged,32);
        CHECK(d[0]==1 && d[0x10]==involuntary);
        changed(2);
    }
    uint32_t take(bool protectedNetwork=false,uint32_t keyBytes=0) {
        sm8750_wifi_profile p{};
        uint32_t gen=0;
        CHECK(apple.takeJoin(p,gen) && gen);
        CHECK(apple.current(gen) && !apple.authorized(gen));
        CHECK(!sm8750_wifi_profile_problem(&p,sizeof p));
        CHECK(p.ssid_len==3 && p.ssid[0]==0x81 && !p.ssid[1] && p.ssid[2]==0x82);
        CHECK(p.flags==Sm8750WifiProfileBssid && p.bssid[5]==1);
        CHECK(p.security==(protectedNetwork?Sm8750WifiSecWpa2Psk:Sm8750WifiSecOpen));
        CHECK(p.psk_len==keyBytes);
        if (keyBytes==64) CHECK(p.psk[0]=='3' && p.psk[1]=='1');
        sm8750_wifi_profile_wipe(&p);
        CHECK(!apple.takeJoin(p,gen) && zeros(reinterpret_cast<const uint8_t *>(&p),sizeof p));
        return gen;
    }
};

static Association allowed(bool keyed=false) {
    Association a{};
    a.associated=a.authorized=true;
    a.ssidLength=3;
    a.ssid[0]=0x81; a.ssid[2]=0x82;
    a.bssid[0]=2; a.bssid[5]=1;
    a.channel=36;
    a.frequency=5180;
    a.rate=144;
    a.rssi=-49;
    a.noise=-95;
    a.authType=keyed?SM8750_WIFI_AUTH_WPA2_PSK:SM8750_WIFI_AUTH_OPEN;
    a.cipher=keyed?4:0;
    return a;
}

static void testCopyWidth() {
    struct Probe {
        Bytes v;
        unsigned copied=0;
        static int read(void *ctx,uint64_t addr,void *dst,uint32_t size) {
            auto &p=*static_cast<Probe *>(ctx);
            CHECK(addr==1 && size==p.v.size() && !p.copied);
            std::memcpy(dst,p.v.data(),size);
            p.copied=size;
            return 0;
        }
    };
    for (unsigned bytes:{592u,656u}) {
        Probe probe{wire(bytes,8,10,8)};
        const UserIo io{&probe,Probe::read,nullptr};
        State state{};
        alignas(8) uint8_t scratch[kScratchBytes];
        Req rq{};
        rq.type=kAssociate; rq.length=bytes; rq.data=1;
        auto reply=handle(state,{},true,rq,io,scratch);
        CHECK(reply.associationProfile && !reply.error && probe.copied==bytes);
        sm8750_wifi_profile_wipe(&reply.associationProfileData);
        std::memset(probe.v.data(),0,bytes);
    }
}

static void testPowerAndGet() {
    Rig r;
    CHECK(!r.get(kPower,24) && r.n==24 && u32(r.bytes.data()+8)==1);
    CHECK(!r.get(kDriverVersion,256) && r.n==256 && r.bytes[0]);
    CHECK(!r.get(kHardwareVersion,384) && r.n==384 && r.bytes[0]);
    CHECK(!r.get(kSupportedChannels,4824) && u32(r.bytes.data()+4)>0);
    CHECK(!r.get(kCardCapabilities,23) && r.n==23);
    const auto bit=[&](unsigned k) { return (r.bytes[k/8]>>(k%8))&1; };
    CHECK(bit(kCapTkip) && bit(6) && bit(kCapWpa) && bit(kCapWpa2) &&
          bit(kCapNamedScan) && bit(kCapDualBand) && bit(kCapScanDoneEvent) &&
          !bit(kCapMfp) && !bit(kCapWpa3Sae) && !bit(kCapAwdl));
    // 24A446 RSSI bounds (106): signed dBm {1, -127, 0, -80}.
    CHECK(r.get(erhai::kRssiBounds,15)==kErrInval);
    CHECK(!r.get(erhai::kRssiBounds,16) && r.n==16 &&
          int32_t(u32(r.bytes.data()))==1 && int32_t(u32(r.bytes.data()+4))==-127 &&
          int32_t(u32(r.bytes.data()+8))==0 && int32_t(u32(r.bytes.data()+12))==-80);
    // 24A446 TxPower, PowerSave, DHCP device type allow, ConnectionId, and idempotent SETs.
    CHECK(r.scalar(kTxPower)==15 && r.scalar(kPowerSave)==0);
    Bytes ps(8); put(ps.data(),1); put(ps.data()+4,2);
    CHECK(!r.set(kPowerSave,ps) && r.scalar(kPowerSave)==2);
    put(ps.data()+4,8);
    CHECK(r.set(kPowerSave,ps)==kErrInval && r.scalar(kPowerSave)==2);
    CHECK(r.scalar(erhai::kDeviceTypeInDhcpAllow)==0);
    CHECK(!r.get(erhai::kDeviceTypeInDhcpAllow,4) && r.n==4 && u32(r.bytes.data())==0);
    CHECK(r.scalar(erhai::kConnectionId)==0);
    CHECK(!r.get(erhai::kConnectionId,4) && r.n==4 && u32(r.bytes.data())==0);
    CHECK(!r.set(kAuthType) && !r.set(kLocale) && !r.set(kRsnIe,Bytes(22,0x5a)) &&
          !r.set(erhai::kAbortScan) && !r.set(erhai::kProtocolCleanupComplete));
    const char domain[2]={'C','N'};
    r.apple.setCountry(domain);
    r.apple.setCountry("1Z");
    CHECK(!r.get(kCountryCode,3) && r.n==3 && !std::memcmp(r.bytes.data(),domain,2) && !r.bytes[2]);
    // SET kCountryCode is accepted idempotently while keeping firmware domain intact.
    Bytes cc(8); cc[0]=1; cc[4]='U'; cc[5]='S';
    CHECK(!r.set(kCountryCode,cc));
    CHECK(!r.get(kCountryCode,3) && !std::memcmp(r.bytes.data(),domain,2));
    // Legacy/non-enterprise SET kCipherKey is accepted and wiped; enterprise MSK record is rejected.
    CHECK(!r.set(kCipherKey,Bytes(104,0xaa)));
    Bytes msk(kNativeMskRecordBytes,0xaa);
    put(msk.data(),1); put(msk.data()+4,kNativeMskPrimary);
    CHECK(r.set(kCipherKey,msk)==kErrUnsupported);
    CHECK(r.get(7777,8)==kErrUnsupported && r.set(7777)==kErrUnsupported);
    CHECK(r.apple.diagnostics().lastGetErrType==7777 && r.apple.diagnostics().lastGetErr==kErrUnsupported);
    CHECK(r.apple.diagnostics().lastSetType==7777 && r.apple.diagnostics().lastSetErr==kErrUnsupported);
    CHECK(r.set(kPower,Bytes(23))==kErrInval && r.set(kPower,Bytes(24))==kErrInval);
    CHECK(r.get(kPower,16385)==kErrInval);
    uint32_t n=24;
    CHECK(r.apple.request(true,kPower,nullptr,nullptr,&n,r.ms)==kErrInval && !n);
    CHECK(r.apple.request(false,kPower,nullptr,nullptr,nullptr,r.ms)==kErrInval);
    CHECK(!r.power(true) && !r.power(false) && !r.apple.power);
    CHECK(u32(r.next(kEvPowerChanged,24)+8)==1);
    CHECK(u32(r.next(kEvPowerChanged,24)+8)==0);
    CHECK(r.apple.takeDisconnect() && !r.apple.takeDisconnect());
    CHECK(!r.get(kPower,24) && u32(r.bytes.data()+8)==0);
    CHECK(r.set(kAssociate,wire(656))==kErrPowerOff);
    CHECK(r.set(kScanReq,Bytes(56))==kErrPowerOff);
    CHECK(r.get(kScanResult,2280)==kErrPowerOff);
    CHECK(r.get(erhai::kBeaconScanCache,2280)==kErrPowerOff);
    CHECK(!r.power(true) && r.apple.power);
    r.next(kEvPowerChanged,24);
    r.empty();
}

static void testScan() {
    Rig r;
    ScanListWith<3> list;
    list.count=3;
    for (uint8_t i=0;i<3;++i) {
        auto &e=list.entries[i];
        e.ssidLength=3;
        e.ssidRaw[0]=0x81; e.ssidRaw[2]=0x82;
        e.bssid[0]=2; e.bssid[5]=i+1;
        e.freq=5180; e.channel=36; e.rssi=-49-i;
        e.rates[0]=12; e.rateCount=1;
        e.capability=0x11; e.beaconInterval=102;
    }
    list.entries[2].ssidLength=33;
    Bytes one(56);
    one[0]=1; one[0x34]=1;
    CHECK(!r.set(kScanReq,one) && r.scalar(kState)==kStateScan);
    CHECK(r.apple.takeScan() && !r.apple.takeScan());
    CHECK(r.set(kScanReq,one)==16);
    r.apple.tick(110);
    r.apple.scanned(list,true);
    list.entries[0].ssidRaw[0]=0;
    r.ms=140;
    r.next(kEvScanDone,0);
    CHECK(r.scalar(kState)==kStateInit);
    CHECK(r.get(kScanResult,139)==kErrInval);
    CHECK(!r.get(kScanResult,2280) && r.n==2280);
    const auto *b=r.bytes.data();
    CHECK(b[0x60]==3 && b[0x61]==0x81 && b[0x63]==0x82 && b[0x21]==1);
    CHECK(u32(b+0x84)==30 && u32(b+0x8d0)==110000000u);
    CHECK(u32(b+8)==36 && b[0x16]==uint8_t(-49) && b[0x8a]==8);
    CHECK(!r.get(kScanResult,146) && r.n==146 && b[0x21]==2 && b[0x8a]==5);
    CHECK(r.get(kScanResult,2280)==5);
    CHECK(!r.get(kScanResult,140) && !b[0x8a] && b[0x21]==1);
    // A reused response is still 30 ms old. The live cache, not a replacement
    // firmware list, backs this response. Exactly one scan-done is due.
    CHECK(!r.set(kScanReq,one) && r.apple.takeScan());
    r.apple.completeCachedScan();r.next(kEvScanDone,0);r.empty();
    CHECK(!r.get(kScanResult,2280) && u32(b+0x84)==30 && b[0x21]==1);
    // Independent GET 390 (beacon scan cache) walk and SET 382 (abort scan).
    CHECK(!r.get(erhai::kBeaconScanCache,2280) && r.n==2280 && b[0x21]==1);
    CHECK(!r.get(erhai::kBeaconScanCache,2280) && r.n==2280 && b[0x21]==2);
    CHECK(r.get(erhai::kBeaconScanCache,2280)==5);
    one[0x34]=3;
    CHECK(!r.set(kScanReq,one) && !r.apple.takeScan());
    CHECK(!r.get(kScanResult,1164) && b[0x21]==1);
    r.empty();
    one[0x34]=1;
    CHECK(!r.set(kScanReq,one) && !r.set(erhai::kAbortScan) && !r.apple.takeScan());
    r.next(kEvScanDone,0);
    r.empty();
    Bytes many(0x204);
    many[0]=1; many[8]=1; many[0x10]=33;
    CHECK(r.set(kScanReqMultiple,many)==kErrInval);
    many[0x10]=1; many[8]=11;
    CHECK(r.set(kScanReqMultiple,many)==kErrInval);
    many[8]=1; many[0x200]=3;
    CHECK(!r.set(kScanReqMultiple,many) && !r.apple.takeScan());
    many[0x200]=1;
    CHECK(!r.set(kScanReqMultiple,many) && r.apple.takeScan());
    r.apple.scanned({},false);
    r.next(kEvScanDone,0);
    CHECK(!r.get(kScanResult,2280) && b[0x21]==1);
    CHECK(!r.set(kScanCacheClear) && r.get(kScanResult,2280)==5);
    CHECK(!r.set(kScanReqMultiple,many) && r.apple.takeScan());
    CHECK(!r.power(false));
    r.next(kEvScanDone,0);
    r.next(kEvPowerChanged,24);
    CHECK(!r.power(true));
    r.next(kEvPowerChanged,24);
    r.apple.scanned(list,true); // stale pre-power-off completion
    CHECK(r.get(kScanResult,2280)==5);
    r.empty();
}

static void testAssociation() {
    for (unsigned bytes:{592u,656u}) for (unsigned mode:{0u,8u,0x10u}) {
        Rig r;
        const uint32_t cipher=!mode?0:mode==8?10:6;
        CHECK(!r.set(kAssociate,wire(bytes,mode,cipher,!mode?0:mode==8?8:32)));
        const auto gen=r.take(mode,!mode?0:mode==8?8:64);
        CHECK(r.scalar(kAssociateResult)==0xffff && r.scalar(kState)==kStateAuth);
        auto a=allowed(mode);
        a.authorized=false;
        r.apple.finish(gen,a,1);
        CHECK(!r.apple.authorized(gen) && r.scalar(kAssociateResult)==0xffff);
        CHECK(r.get(kRssi,52)==kErrNotAssociated && r.get(kSsid,32)==kErrNotAssociated);
        a.authorized=true;
        auto mismatch=a;
        mismatch.ssidLength=33;
        r.apple.finish(gen,mismatch,1);
        mismatch=a;
        mismatch.ssid[1]++;
        r.apple.finish(gen,mismatch,1);
        r.apple.finish(gen,allowed(!mode),1);
        CHECK(!r.apple.authorized(gen));
        r.empty();
        r.apple.finish(gen,a,1);
        CHECK(r.apple.authorized(gen) && r.scalar(kAssociateResult)==1 && r.scalar(kState)==kStateRun);
        CHECK(r.scalar(erhai::kConnectionId)==gen);
        CHECK(!r.get(erhai::kConnectionId,4) && r.n==4 && u32(r.bytes.data())==gen);
        CHECK(!r.get(kAuthType,16) && r.n==16 && u32(r.bytes.data())==1 &&
              u32(r.bytes.data()+4)==1 && u32(r.bytes.data()+8)==mode);
        CHECK(!r.get(kAuthType,12) && r.n==12 && u32(r.bytes.data()+8)==mode);
        CHECK(!r.get(kSsid,32) && r.n==3 && !std::memcmp(r.bytes.data(),a.ssid,3));
        CHECK(!r.get(kBssid,32) && r.n==6 && !std::memcmp(r.bytes.data(),a.bssid,6));
        CHECK(!r.get(kRssi,52) && r.n==52 && int32_t(u32(r.bytes.data()+28))==-49);
        CHECK(!r.get(kCurrentNetwork,2280) && r.bytes[0x60]==3);
        CHECK(r.scalar(kRate)==144 && r.scalar(kChannel)==36);
        CHECK(!r.get(kRate,8) && u32(r.bytes.data())==1 && u32(r.bytes.data()+4)==144);
        r.completed(1);
        r.changed(3);
        const auto *link=r.next(kEvLinkChanged,32);
        CHECK(!link[0] && link[8]==46);
        CHECK(!r.get(kLinkChangedEventData,32) && !std::memcmp(link,r.bytes.data(),32));
        r.apple.finish(gen,a,1);
        a.rssi=-51; a.rate=72;
        r.apple.update(gen,a);
        CHECK(r.scalar(kRate)==72);
        r.empty();
        a.rssi=-99;
        r.apple.update(gen+1,a);
        r.empty();
        r.apple.update(gen,a);
        CHECK(r.next(kEvLinkChanged,32)[8]==0);
        if (mode) {
            r.apple.finish(gen,{},2);
            r.down(true);
        } else {
            CHECK(!r.set(kDisassociate) && r.apple.takeDisconnect());
            r.down(false);
        }
        CHECK(!r.apple.current(gen) && !r.apple.authorized(gen));
        CHECK(r.get(kBssid,6)==kErrNotAssociated && r.scalar(kAssociateResult)==2);
        r.apple.finish(gen,a,1);
        r.empty();
    }
}

static void testRejectionAndCancel() {
    Rig r;
    for (const auto length:{4u,591u,593u,655u,657u}) CHECK(r.set(kAssociate,Bytes(length,0xaf))==kErrInval);
    for (auto len:{592u,656u}) {
        auto v=wire(len);
        v[0]=0;
        if (len==592u) CHECK(r.set(kAssociate,v)==kErrInval);
        else {
            // Modern wrapper with version=0 and auth_lower=1 is accepted; version=0,auth_lower=0 rejected.
            v[8]=0;
            CHECK(r.set(kAssociate,v)==kErrInval);
        }
        v=wire(len,8,10,8);
        v[4]=1; // IBSS rejected
        CHECK(r.set(kAssociate,v)==kErrInval);
        v[4]=2;
        v[len==592?6:8]=2; // shared-key WEP rejected
        CHECK(r.set(kAssociate,v)==kErrInval);
        CHECK(r.set(kAssociate,wire(len,0,10,0))==kErrInval);
        CHECK(r.set(kAssociate,wire(len,8,10,7))==kErrInval);
        CHECK(r.set(kAssociate,wire(len,8,6,31))==kErrInval);
        CHECK(r.set(kAssociate,wire(len,8,11,8))==kErrInval);
        CHECK(r.set(kAssociate,wire(len,8,10,65))==kErrInval);
        // Pure WPA3-SAE and Enterprise remain rejected with EOPNOTSUPP.
        CHECK(r.set(kAssociate,wire(len,0x1000u,10,8))==kErrUnsupported);
        CHECK(r.set(kAssociate,wire(len,0x0004u,10,8))==kErrUnsupported);
        CHECK(r.set(kAssociate,wire(len,4))==kErrUnsupported);
        CHECK(r.set(kAssociate,wire(len,0x0800u))==kErrUnsupported);
    }
    CHECK(r.apple.diagnostics().joinCalls>0 && r.apple.diagnostics().joinErrors==r.apple.diagnostics().joinCalls);
    CHECK(r.apple.diagnostics().lastJoinLen==656u && r.apple.diagnostics().lastJoinHdrC==0x0800u &&
          r.apple.diagnostics().lastJoinErr==kErrUnsupported);
    // 24A446 mode=3 (ANY), auth_lower=0, and mixed/transition PSK bitmasks (0x00, 0x02, 0x0a, 0x18, 0x40, 0x400, 0x1008) succeed.
    for (auto pskFlags:{0u,0x02u,0x0au,0x18u,0x40u,0x400u,0x1008u}) {
        Rig m;
        auto v=wire(656,pskFlags,10,8);
        v[4]=3; v[8]=0;
        CHECK(!m.set(kAssociate,v));
        const auto gen=m.take(true,8);
        m.apple.finish(gen,allowed(true),1);
        CHECK(!m.get(kAuthType,16) && u32(m.bytes.data()+8)==0x10u);
    }
    r.empty();
    // Queued unstarted scan is canceled cleanly when SET 20 arrives.
    Bytes scanReq(56); scanReq[0]=1; scanReq[0x34]=1;
    CHECK(!r.set(kScanReq,scanReq));
    CHECK(!r.set(kAssociate,wire(592,8,10,8)));
    r.next(kEvScanDone,0);
    CHECK(!r.set(kDeauth) && r.apple.takeDisconnect());
    r.completed(2);
    CHECK(!r.set(kAssociate,wire(656)));
    const auto old=r.take();
    CHECK(!r.set(kAssociate,wire(592)));
    CHECK(!r.apple.current(old));
    r.completed(2);
    CHECK(r.apple.takeDisconnect());
    const auto newer=r.take();
    CHECK(newer!=old);
    r.apple.finish(old,allowed(),1);
    r.apple.finish(old,{},9);
    r.empty();
    CHECK(!r.apple.tick(30099) && r.apple.tick(30100) && !r.apple.tick(30101));
    CHECK(r.apple.takeDisconnect() && !r.apple.takeDisconnect());
    r.ms=30101;
    CHECK(r.scalar(kAssociateResult)==9 && !r.apple.current(newer));
    r.completed(9);
    r.apple.finish(newer,allowed(),1);
    r.empty();
    CHECK(!r.set(kAssociate,wire(592)));
    const auto next=r.take();
    r.apple.finish(next,{},21);
    r.apple.finish(next,{},21);
    r.completed(21);
    CHECK(r.scalar(kAssociateResult)==21);
    CHECK(!r.set(kAssociate,wire(656)));
    const auto canceled=r.take();
    CHECK(!r.power(false));
    r.completed(2);
    r.next(kEvPowerChanged,24);
    r.apple.finish(canceled,allowed(),1);
    r.empty();
}

static void testKnownNetworkScan() {
    static ScanListWith<128> list;
    list.count=128;
    for (unsigned i=0;i<list.count;++i) {
        auto &b=list.entries[i];
        b.bssid[0]=2; b.bssid[5]=uint8_t(i+1);
        b.ssidLength=4; b.ssidRaw[0]=0xfe; b.ssidRaw[1]=0;
        b.ssidRaw[2]=0x42; b.ssidRaw[3]=uint8_t(i+1);
        b.freq=2412; b.channel=1; b.rssi=-46;
        b.capability=1;
    }
    auto ask=[](uint8_t idx,bool cached) {
        Bytes q(0x1598);
        q[0]=1; q[0x34]=cached?3:1;
        if (idx) {
            q[0x10]=4; q[0x14]=0xfe; q[0x16]=0x42; q[0x17]=idx;
        }
        return q;
    };
    Rig r;
    r.apple.scanned(list,true,6000000000ull);
    r.ms=44000;
    for (auto row:{1u,2u,63u,128u,254u,0u}) {
        const bool hit=row && row<=128;
        for (bool cached:{false,true}) {
            CHECK(!r.set(kScanReq,ask(uint8_t(row),cached)));
            if (!cached) {
                CHECK(r.apple.takeScan());
                CHECK(r.set(kScanReq,ask(3,false))==16);
                r.apple.scanned(list,true,r.ms*1000000ull);
                r.next(kEvScanDone,0);
            }
            CHECK(r.get(kScanResult,139)==kErrInval);
            for (unsigned i=1;i<=128;++i) {
                CHECK(!r.get(kScanResult,2280));
                const auto expected=hit && i<=row ? (i==1?row:i-1) : i;
                CHECK(r.bytes[0x64]==expected);
                CHECK(!r.get(erhai::kBeaconScanCache,2280) && r.bytes[0x64]==i);
            }
            CHECK(r.get(kScanResult,2280)==kErrEndOfResults);
            CHECK(r.get(erhai::kBeaconScanCache,2280)==kErrEndOfResults);
            CHECK(!r.get(kScanResult,2280) && r.bytes[0x64]==1);
            r.empty();
        }
    }
    const auto &d=r.apple.diagnostics();
    CHECK(d.cachedRequests==6 && d.liveRequests==6 && d.namedRequests==10 && d.namedMatches==8);
    CHECK(d.beaconWalks==12 && !d.emptyWalks && !d.expiredWalks);
    // A second client walking either API cannot steal the pending first row.
    CHECK(r.apple.takeScan(65000000000ull));
    CHECK(!r.set(kScanReq,ask(91,true)));
    auto saved=list.entries[90];
    list.entries[90]=list.entries[7]; list.entries[7]=saved;
    r.ms=69000;
    r.apple.scanned(list,true,r.ms*1000000ull);
    for (int i=0;i<3;++i) {
        CHECK(!r.get(kScanResult,2280,false) && r.bytes[0x64]==i+1);
        CHECK(!r.get(erhai::kBeaconScanCache,2280,false) && r.bytes[0x64]==i+1);
    }
    CHECK(!r.get(kScanResult,2280) && r.bytes[0x64]==91);
    CHECK(!r.get(erhai::kBeaconScanCache,2280) && r.bytes[0x64]==1);
    CHECK(d.namedRequests==11 && d.namedMatches==9);
    r.empty();
    CHECK(!r.set(kScanReq,ask(2,false)) && r.apple.takeScan());
    CHECK(!r.set(erhai::kAbortScan));
    r.next(kEvScanDone,0);
    r.apple.scanned(list,true);
    CHECK(!r.get(kScanResult,2280) && r.bytes[0x64]==1);
    CHECK(!r.set(kScanReq,ask(128,false)) && r.apple.takeScan());
    r.apple.completeCachedScan();
    r.next(kEvScanDone,0);
    CHECK(!r.get(kScanResult,2280) && r.bytes[0x64]==128);
    CHECK(!r.set(kScanCacheClear) && r.get(erhai::kBeaconScanCache,2280)==5);
    CHECK(d.emptyWalks==1);
    r.empty();
    std::puts("PASS known-network SET10: byte-exact first match, 128 rows once each, independent GET390, abort/clear");
}

// One startup, one cache-only SET10, then an otherwise silent radio.
// A synchronous completion would race the listener, and retaining only
// the boot survey would leave no entries under the 30 s age limit.
static void testDiscoveryAfterBoot() {
    static ScanListWith<104> list;
    auto ns=[](unsigned s){return s*1000000000ull;};
    for (unsigned count:{57u,71u,104u}) {
        list.count=count;
        for (unsigned i=0;i<count;++i) {
            auto &b=list.entries[i];
            b.bssid[0]=2; b.bssid[5]=uint8_t(i+1);
            b.ssidLength=1; b.ssidRaw[0]='X';
            b.freq=2412; b.channel=1; b.rssi=-46;
        }
        Rig r;
        auto survey=[&](unsigned start) {
            CHECK(r.apple.takeScan(ns(start)));
            r.apple.scanned(list,true,ns(start+4));
        };
        r.apple.scanned(list,true,ns(6));
        survey(24);
        Bytes query(0x1598);
        query[0]=1; query[0x34]=kScanTypeCached;
        uint32_t n=uint32_t(query.size());
        CHECK(!r.apple.request(true,kScanReq,&r.value,query.data(),&n,44000,ns(44),true,37));
        bool held=false;
        CHECK(!r.apple.takeNotice(r.event,held));
        n=0xa08;
        CHECK(r.apple.request(false,erhai::kPowerDebugInfo,&r.value,r.bytes.data(),&n,
                              44001,ns(44)+1000000,true,37)==kErrUnsupported);
        CHECK(r.apple.takeNotice(r.event,held) && held && r.event.code==kEvScanDone && !r.event.length);
        r.apple.endScanNotice(held,true);
        CHECK(!r.apple.takeNotice(r.event,held));
        survey(46);
        survey(68);
        r.ms=78000;
        for (unsigned i=0;i<count;++i) {
            CHECK(!r.get(erhai::kBeaconScanCache,2280));
            CHECK(u32(r.bytes.data()+0x84)==6000);
        }
        CHECK(r.get(erhai::kBeaconScanCache,2280)==kErrEndOfResults);
        const auto &d=r.apple.diagnostics();
        CHECK(d.cachedNotified==1 && d.beaconWalks==1 && !d.emptyWalks && !d.expiredWalks);
        CHECK(!r.apple.takeNotice(r.event,held));
    }
    std::puts("PASS boot cache SET10 + GET115: one confirmed event, 57/71/104 fresh rows at 78 s");
}

static void testEarlyCacheDemand() {
    // Conditional replay: a held-results SET10 at 42-44s, last boot
    // survey at 92-94s, then no further demand before the 156s walk.
    static ScanListWith<1> list;
    list.count=1;
    auto &b=list.entries[0];
    b.bssid[0]=2; b.ssidLength=1; b.ssidRaw[0]='x';
    b.freq=2412; b.channel=1; b.rssi=-48; b.capability=1;
    Bytes q(5528); q[0]=1; q[0x34]=3;
    unsigned cases=0;
    for (int demand:{42,44}) for (int last:{92,93,94})
    for (int a=2;a<=6;++a) for (int btime=2;btime<=6;++btime) {
        Rig r;
        auto ns=[](int t){return uint64_t(t)*1000000000ull;};
        r.apple.scanned(list,true,ns(6));
        CHECK(r.apple.takeScan(ns(24)));
        r.apple.scanned(list,true,ns(28));
        r.ms=uint64_t(demand)*1000;
        CHECK(!r.set(kScanReq,q));
        CHECK(!r.apple.takeScan());
        // Complete the three remaining passive rounds of the startup window.
        for (int t:{50,72,last}) {
            CHECK(r.apple.takeScan(ns(t==last?90:t-4)));
            r.apple.scanned(list,true,ns(t));
        }
        int t=last;
        for (int elapsed:{a,btime}) {
            t+=18;
            CHECK(r.apple.takeScan(ns(t)));
            t+=elapsed;
            r.apple.scanned(list,true,ns(t));
        }
        r.ms=156000;
        CHECK(!r.get(erhai::kBeaconScanCache,2280));
        CHECK(u32(r.bytes.data()+0x84)==(156u-unsigned(t))*1000u);
        CHECK(u32(r.bytes.data()+0x84)<=30000u);
        CHECK(r.get(erhai::kBeaconScanCache,2280)==5);
        CHECK(!r.apple.takeScan(ns(156)));
        CHECK(!r.set(kScanReq,q) && !r.apple.takeScan(ns(160)));
        r.empty();
        ++cases;
    }
    CHECK(cases==150);
    std::puts("PASS 150 early cache request timings: age <=30s, single bounded extension and no unsolicited event");
}

static void testBeaconWindow() {
    static ScanListWith<104> list;
    list.count=104;
    for (uint8_t i=0;i<104;++i) {
        auto &b=list.entries[i];
        b.bssid[0]=2; b.bssid[5]=i+1;
        b.ssidLength=1; b.ssidRaw[0]='X';
        b.freq=2412; b.channel=1; b.rssi=-46;
    }
    Rig r;
    auto walk=[&]() {
        unsigned valid=0,total=0;
        for (;;) {
            int rc=r.get(erhai::kBeaconScanCache,2280);
            if (rc==kErrEndOfResults) break;
            CHECK(!rc && ++total<=104);
            // 24A446 Apple80211GetBeaconCache with a 30-second age limit.
            if (u32(r.bytes.data()+0x84)<=30000) ++valid;
        }
        CHECK(total==104);
        return valid;
    };
    r.apple.scanned(list,true,1000000000ull);
    r.ms=31000;
    CHECK(walk()==104);
    ++r.ms;
    CHECK(walk()==0);
    // Four cache walks 80 s apart. Only caller activity renews the window.
    unsigned surveys=0;
    for (r.ms=31002;r.ms<=351002;r.ms+=100) {
        auto t=r.ms*1000000ull;
        if (r.apple.takeScan(t)) {
            ++surveys;
            ++list.round; list.roundFrames=list.count;
            for (auto &b:list.storage) b.heardRound=list.round;
            r.apple.scanned(list,true,t+3400000000ull);
        }
        if ((r.ms-31002)%80000==0 && r.ms!=31002) {
            CHECK(walk()==104);
            r.apple.noteListRead();
        }
        r.empty();
    }
    CHECK(surveys>8 && surveys<=16);
    r.ms+=100000;
    CHECK(!r.apple.takeScan(r.ms*1000000ull));
    CHECK(walk()==0 && r.apple.noteListRead() && r.apple.takeScan(r.ms*1000000ull));
    r.ms+=21000;
    r.apple.scanned(list,false,r.ms*1000000ull);
    CHECK(!r.apple.takeScan(r.ms*1000000ull) && !r.apple.noteListRead());
    CHECK(walk()==0 && !r.apple.noteListRead());
    r.ms+=18001;
    CHECK(r.apple.takeScan(r.ms*1000000ull));
    list.roundFrames=0;
    r.apple.scanned(list,true,r.ms*1000000ull);
    CHECK(walk()==0); // a deaf round cannot rejuvenate old records
    r.value=0;
    CHECK(!r.set(erhai::kDisplayState));
    r.ms+=20000;
    CHECK(walk()==0 && !r.apple.noteListRead() && !r.apple.takeScan(r.ms*1000000ull));
    r.value=1;
    CHECK(!r.set(erhai::kDisplayState) && r.apple.takeScan(r.ms*1000000ull));
    r.value=2;
    CHECK(r.set(erhai::kDisplayState)==kErrInval);
    r.value=0;
    CHECK(!r.set(erhai::kDisplayState) && r.apple.scanCancelled());
    r.apple.scanned(list,false,r.ms*1000000ull);
    r.empty();
    std::puts("PASS GET390 age cutoff, 104/104 visible over four 80s walks, idle expiry, screen off and timeout backoff");
}

static void testRadioDown() {
    Rig r;
    CHECK(!r.set(kAssociate,wire(656,8,10,63)) && !r.set(kScanReq,Bytes(56)));
    r.apple.radioDown();
    r.completed(2);
    r.next(kEvScanDone,0);
    sm8750_wifi_profile p{};
    uint32_t ignored=0;
    CHECK(r.apple.power && !r.apple.takeJoin(p,ignored) && !r.apple.takeScan());
    CHECK(r.set(kAssociate,wire(656,8,10,63))==16 && r.set(kScanReq,Bytes(56))==16);
    r.apple.radioDown();
    r.empty();
    r.apple.scanned({},true);
    CHECK(!r.set(kAssociate,wire(592)));
    const auto gen=r.take();
    r.apple.finish(gen,allowed(),1);
    r.completed(1);
    r.changed(3);
    r.next(kEvLinkChanged,32);
    CHECK(!r.set(kScanReq,Bytes(56)) && r.apple.takeScan());
    r.apple.radioDown();
    r.down(true);
    r.next(kEvScanDone,0);
    CHECK(!r.apple.current(gen) && !r.apple.authorized(gen));
    r.apple.scanned({},true);
    CHECK(!r.set(kAssociate,wire(656)));
    const auto next=r.take();
    CHECK(gen!=next);
    r.apple.finish(gen,allowed(),1);
    CHECK(!r.apple.authorized(next));
    r.apple.radioDown();
    r.completed(2);
    r.empty();
}

static void testBoundedQueue() {
    Rig r;
    for (unsigned round=0;round<20;++round) {
        if (!r.apple.power) { CHECK(!r.power(true)); r.next(kEvPowerChanged,24); }
        CHECK(!r.set(kAssociate,wire(656)));
        const auto gen=r.take();
        CHECK(!r.set(kScanReq,Bytes(56)) && r.apple.takeScan());
        unsigned count=0;
        while (!r.power(true)) { CHECK(++count<=16); }
        CHECK(r.power(true)==16 && count>0);
        r.apple.finish(gen,allowed(),1);
        CHECK(!r.power(false) && r.apple.takeDisconnect());
        for (unsigned i=0;i<count;++i) r.next(kEvPowerChanged,24);
        r.completed(1);
        r.changed(3);
        r.next(kEvLinkChanged,32);
        r.down(false);
        r.next(kEvScanDone,0);
        r.next(kEvPowerChanged,24);
        r.apple.scanned({},false);
        r.empty();
    }
}

int main() {
    testCopyWidth();
    testPowerAndGet();
    testScan();
    testAssociation();
    testRejectionAndCancel();
    testRadioDown();
    testKnownNetworkScan();
    testDiscoveryAfterBoot();
    testEarlyCacheDemand();
    testBeaconWindow();
    testBoundedQueue();
    std::puts("Erhai Apple80211 host tests passed (592/656 requests, 548/28 events, power, scans, generation, timeout)");
}
