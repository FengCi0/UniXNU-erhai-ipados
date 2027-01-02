// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 Apple80211 ioctl state. The caller serializes all methods, stages
// user buffers outside its lock, and posts dequeued events after unlocking.
// No IOKit objects, user addresses, or logging cross this boundary.
#pragma once
#include "WifiApple80211.h"
#include "WifiWmi.h"

namespace sm8750wifi::erhai {

// 24A446 __dispatchAsyncAssocEvent (0x286339c10..14, 0x286339c58..60,
// 0x286339ee0) reads ten 52-byte records, valid and result. The final eight
// bytes and BSSID change reason follow the newer Sheng compatibility format.
// Only the 540-byte common prefix is evidenced by the 24A446 consumer.
struct AssocDone {
    uint8_t attempts[10][52];
    uint32_t ret, ieee, reason, result, valid;
    uint8_t joined[6], pad[2];
};
struct BssidChanged { uint32_t reserved[6], reason; };
static_assert(sizeof(AssocDone)==548 && offsetof(AssocDone,result)==0x214 &&
              offsetof(AssocDone,valid)==0x218 && offsetof(AssocDone,joined)==0x21c);
static_assert(sizeof(BssidChanged)==28 && offsetof(BssidChanged,reason)==0x18);
struct Event { uint32_t code, length; uint8_t data[sizeof(AssocDone)]; };

enum : int32_t {
    kRssiBounds = 106,
    kPowerDebugInfo = 115,
    kDisplayState = 365,
    kAbortScan = 382,
    kBeaconScanCache = 390,
    kDeviceTypeInDhcpAllow = 552,
    kProtocolCleanupComplete = 560,
    kConnectionId = 563,
};

struct AppleDiag {
    uint32_t getTotal, getErrors, setTotal, setErrors;
    int32_t lastGetErrType, lastGetErr, lastSetType, lastSetErr;
    uint32_t joinCalls, joinErrors;
    uint32_t lastJoinLen, lastJoinHdr0, lastJoinHdr4, lastJoinHdr8, lastJoinHdrC;
    uint32_t lastJoinKeyLen, lastJoinCipher;
    int32_t lastJoinErr;
    // Aggregate counts only. No network identifiers, request bytes or
    // credential contents are part of the scan summary.
    uint32_t cachedRequests, liveRequests, namedRequests, namedMatches;
    uint32_t beaconWalks, expiredWalks, emptyWalks;
    uint32_t cachedArmed, cachedConfirmed, cachedNotified, cachedCancelled;
};

// Keep this object in static or heap storage. GET replies reuse the shared
// portable formatter's scratch area. Each queued notice keeps only the fields
// it needs, expanded into a fully initialized wire record at pop().
class Apple final : private a80211::State {
    static constexpr uint32_t kQueue = 16;
    static constexpr int kBusy = 16; // Darwin EBUSY
    // 24A446 0x28633a038..58: fallback GET21 polls req_val while it is 0xffff.
    static constexpr uint32_t kPending = 0xffff;
    struct Notice {
        uint32_t code;
        uint8_t bytes[sizeof(a80211::LinkEvent)];
    };
    Notice notices[kQueue];
    uint32_t head, queued, serial;
    uint32_t beaconCursor, powerSaveMode, requestedAuthUpper;
    bool joinWanted, disconnectWanted, scanWanted, scanning, discardScan, suspended;
    bool restartable, warming, refreshOnly, displayOff;
    bool cachedWindowUsed;
    uint8_t pendingName[kSsidMax], pendingLength;
    uint32_t firstResult, readerCursor[2];
    bool orderedWalk;
    // 24A446 wifid uses Apple80211ScanAsync, which registers the waiter
    // only AFTER SET10 returns. Synchronous cache readers owe no event.
    uint64_t heldCaller, heldAt;
    bool heldConfirmed, postingScan;
    uint64_t startMs, clockMs, sampleNs, scanNs, refreshAfterNs, browseUntilNs;
    // wifid filters GET390 at 30 s and may only walk the list every
    // 70-80 s. Leave enough time for the passive survey itself (~4 s).
    static constexpr uint64_t kRefreshNs=18000000000ull;
    static constexpr uint64_t kBrowseNs=95000000000ull;
    sm8750_wifi_profile profile;
    AppleDiag diag;
    alignas(8) uint8_t scratch[a80211::kScratchBytes];

    // The req_data field is solely a presence marker here. No padding or
    // pointer supplied by an ioctl caller selects a kernel copy path.
    struct Staged {
        uint8_t *data;
        uint32_t capacity;
        static int read(void *ctx,uint64_t from,void *dst,uint32_t n) {
            auto &b=*static_cast<Staged *>(ctx);
            if (from!=1 || !b.data || n>b.capacity) return a80211::kErrFault;
            __builtin_memcpy(dst,b.data,n);
            return 0;
        }
        static int write(void *ctx,const void *src,uint64_t to,uint32_t n) {
            auto &b=*static_cast<Staged *>(ctx);
            if (to!=1 || !b.data || n>b.capacity) return a80211::kErrFault;
            __builtin_memcpy(b.data,src,n);
            return 0;
        }
    };
    static uint32_t word(const uint8_t *p) {
        uint32_t v;
        __builtin_memcpy(&v,p,sizeof v);
        return v;
    }
    static void wipe(void *p,uint32_t n) {
        a80211::detail::wipe(static_cast<volatile uint8_t *>(p),n);
    }
    static int answerScalar(a80211::Req &rq,Staged &b,uint32_t &length,uint32_t v) {
        if (!b.capacity) {
            rq.value=int32_t(v);
            length=0;
            return 0;
        }
        const uint32_t w[2]={1u,v};
        length=a80211::detail::clip(b.capacity,sizeof w);
        __builtin_memcpy(b.data,w,length);
        return 0;
    }

    bool pending() const { return association.result==kPending; }
    // Reserve every possible completion before accepting work. A join can
    // produce four up notices then three down notices. Power off and a scan
    // completion must still fit even if the caller has not drained the ring.
    uint32_t owed() const {
        return (pending()?7u:association.authorized?3u:0u) +
               (scanWanted || (scanning && !discardScan)) + unsigned(power);
    }
    Notice &pushNotice(uint32_t code) {
        auto &n=notices[(head+queued++)%kQueue];
        n.code=code;
        __builtin_memset(n.bytes,0,sizeof n.bytes);
        return n;
    }
    void completion(uint32_t result) {
        auto &n=pushNotice(a80211::kEvAssocDone);
        __builtin_memcpy(n.bytes,&result,sizeof result);
        if (result==1) __builtin_memcpy(n.bytes+4,association.bssid,6);
    }
    void link(bool up,bool involuntary=false) {
        linkEvent={};
        if (up) {
            linkEvent.rssi=association.rssi;
            linkEvent.noise=uint16_t(association.noise);
            const int64_t snr=int64_t(association.rssi)-association.noise;
            linkEvent.snr=uint16_t(snr<0?0:snr>65535?65535:snr);
        } else {
            linkEvent.down=1;
            linkEvent.involuntary=involuntary;
        }
        __builtin_memcpy(pushNotice(a80211::kEvLinkChanged).bytes,&linkEvent,sizeof linkEvent);
    }
    void changed(bool up) {
        pushNotice(a80211::kEvSsidChanged);
        pushNotice(a80211::kEvBssidChanged).bytes[0]=up?3:2;
    }
    void stop(uint32_t result,bool local) {
        if (pending()) completion(result);
        if (association.authorized) {
            link(false,!local);
            changed(false);
        }
        joinWanted=false;
        requestedAuthUpper=0;
        sm8750_wifi_profile_wipe(&profile);
        wipe(&association,sizeof association);
        association=a80211::Association{};
        association.result=result;
    }
    void clearTarget() {
        wipe(pendingName,sizeof pendingName);
        pendingLength=0;
    }
    // The 24A446 user-forced join callback compares the first entry.
    // Select a view for a single GET11 walk, never reorder the shared
    // snapshot, truncate a wildcard list, or direct a probe over the air.
    void orderResults(const uint8_t *name,uint32_t length,bool recordMatch=true) {
        cursor=firstResult=0;
        orderedWalk=false;
        if (!length) return;
        if (recordMatch) ++diag.namedRequests;
        for (uint32_t i=0;i<scan.count;++i) {
            const auto &b=scan.bss[i];
            if (b.hidden || b.ssidLength!=length || __builtin_memcmp(b.ssid,name,length)) continue;
            firstResult=i;
            orderedWalk=true;
            if (recordMatch) ++diag.namedMatches;
            break;
        }
    }
    void finishLiveScan() {
        orderResults(pendingName,pendingLength);
        clearTarget();
        pushNotice(a80211::kEvScanDone);
    }
    void forgetHeld() {
        if (heldCaller) ++diag.cachedCancelled;
        heldCaller=heldAt=0;
        heldConfirmed=false;
    }
    void cancelScan(bool keepTarget=false,bool keepReceipt=false) {
        if (!keepReceipt) forgetHeld();
        if (!keepTarget) clearTarget();
        orderedWalk=false;
        firstResult=cursor=0;
        browseUntilNs=0;
        if (scanning && !discardScan) {
            discardScan=true;
            if (!refreshOnly) pushNotice(a80211::kEvScanDone);
        }
        if (scanWanted) {
            scanWanted=false;
            if (!refreshOnly) pushNotice(a80211::kEvScanDone);
        }
        refreshOnly=false;
    }
    void clearScan(bool keepTarget=false,bool keepReceipt=false) {
        cancelScan(keepTarget,keepReceipt);
        wipe(&scan,sizeof scan);
        readerCursor[0]=readerCursor[1]=0;
        cursor=beaconCursor=0;
        scanNs=refreshAfterNs=0;
        cacheCleared=true;
    }
    int startScan(const a80211::Req &rq,const Staged &b) {
        using namespace a80211;
        if (!power) return kErrPowerOff;
        // During an explicit OFF -> ON the owner's first passive survey
        // can satisfy a live request. A failed/stopped worker cannot.
        if (suspended && !warming) return kBusy;
        const bool many=rq.type==kScanReqMultiple;
        const uint32_t at=many?kScanMultiTypeAt:kScanReqTypeAt;
        if (!b.data || b.capacity<at+4) return kErrInval;
        if (many) {
            const uint32_t names=word(b.data+kScanMultiCountAt);
            if (names>kScanMultiEntriesMax) return kErrInval;
            for (uint32_t i=0;i<names;++i)
                if (word(b.data+kScanMultiEntriesAt+i*kScanMultiEntryBytes+4)>kSsidMax) return kErrInval;
        } else if (word(b.data+kScanReqSsidLengthAt)>kSsidMax) return kErrInval;
        const auto length=many?0u:word(b.data+kScanReqSsidLengthAt);
        const auto *name=b.data+kScanReqSsidAt;
        if (word(b.data+at)==kScanTypeCached) {
            ++diag.cachedRequests;
            orderResults(name,length);
            beaconCursor=0;
            // SET10/86 is privileged. Its first cache-only request may
            // arrive well after boot and be the last request before the
            // user opens Settings. Allow one extension per power/wake.
            // Never fabricate a completion or reset the age of a row.
            if (!cachedWindowUsed && extendBrowseWindow()) cachedWindowUsed=true;
            return 0;
        }
        if (refreshOnly) {
            // Upgrade the existing passive round. Its reserved notice now
            // belongs to the explicit SCAN_REQ.
            refreshOnly=false;
        } else {
            if (scanWanted || (scanning && !discardScan) || queued+owed()>=kQueue) return kBusy;
            scanWanted=true;
        }
        ++diag.liveRequests;
        orderedWalk=false;
        cursor=firstResult=0;
        clearTarget();
        if (length) __builtin_memcpy(pendingName,name,length);
        pendingLength=uint8_t(length);
        return 0;
    }
    int join(const a80211::Req &rq,const a80211::UserIo &io) {
        using namespace a80211;
        ++diag.joinCalls;
        diag.lastJoinLen=rq.length;
        diag.lastJoinHdr0=diag.lastJoinHdr4=diag.lastJoinHdr8=diag.lastJoinHdrC=0;
        diag.lastJoinKeyLen=diag.lastJoinCipher=0;
        auto finishJoin=[&](int err) {
            diag.lastJoinErr=err;
            if (err) ++diag.joinErrors;
            return err;
        };
        if (!power) return finishJoin(kErrPowerOff);
        if (suspended) return finishJoin(kBusy);
        if (rq.length!=sizeof(AssociateRequestLegacy) && rq.length!=sizeof(AssociateRequest27))
            return finishJoin(kErrInval);
        union {
            AssociateRequestLegacy legacy;
            AssociateRequest27 modern;
        } wire{};
        if (a80211::detail::copyIn(rq,io,&wire,rq.length)) {
            wipe(&wire,sizeof wire);
            return finishJoin(kErrFault);
        }
        const bool modern=rq.length==sizeof(AssociateRequest27);
        const auto *raw=reinterpret_cast<const uint8_t *>(&wire);
        diag.lastJoinHdr0=word(raw);
        diag.lastJoinHdr4=word(raw+4);
        diag.lastJoinHdr8=word(raw+8);
        diag.lastJoinHdrC=word(raw+12);
        const uint32_t version=modern?wire.modern.version:wire.legacy.version;
        const uint32_t mode=modern?wire.modern.mode:wire.legacy.mode;
        const uint32_t lower=modern?wire.modern.auth_lower:uint32_t(wire.legacy.auth_lower);
        const uint32_t upper=modern?wire.modern.auth_upper:uint32_t(wire.legacy.auth_upper);
        const auto &net=modern?wire.modern.network:wire.legacy.network;
        diag.lastJoinKeyLen=net.key_length;
        diag.lastJoinCipher=net.key_cipher;

        // 24A446 __performAssociation uses 592B/656B layouts, open-system auth
        // (0 or 1), mode 0/2/3 (unknown/infra/any), and RSN PSK flags (0x08,
        // 0x10, or mixed WPA/WPA2/transition bitmasks). Station security still
        // enforces the AP's real beacon RSN IE (CCMP pairwise, CCMP/TKIP group,
        // AKM 2 PSK, no mandatory MFP).
        const bool versionOk=version==1u || (modern && version==0u && lower==1u);
        const bool modeOk=mode==0u || mode==2u || mode==3u;
        const bool lowerOk=lower<=1u;
        const bool ssidOk=net.ssid_length>=1u && net.ssid_length<=kSsidMax;
        const bool keyRangeOk=net.key_length<=sizeof(net.key);
        constexpr uint32_t kPskBits=0x02u | 0x08u | 0x10u | 0x40u | 0x0400u;

        sm8750_wifi_profile p{};
        int err=0;
        bool wpa2=false;
        if (!versionOk || !modeOk || !lowerOk || !ssidOk || !keyRangeOk) {
            err=kErrInval;
        } else if (!net.key_length) {
            if (upper) err=kErrUnsupported;
            else if (net.key_cipher) err=kErrInval;
        } else {
            if (upper && !(upper & kPskBits)) {
                err=kErrUnsupported;
            } else if (!((net.key_cipher==6u && net.key_length==32u) ||
                         (net.key_cipher==10u && net.key_length>=8u && net.key_length<=63u))) {
                err=kErrInval;
            } else {
                wpa2=true;
            }
        }
        if (!err) {
            p.magic=SM8750_WIFI_PROFILE_MAGIC;
            p.version=SM8750_WIFI_PROFILE_VERSION;
            p.security=wpa2?Sm8750WifiSecWpa2Psk:Sm8750WifiSecOpen;
            p.ssid_len=uint8_t(net.ssid_length);
            __builtin_memcpy(p.ssid,net.ssid,net.ssid_length);
            bool hasBssid=false;
            for (unsigned i=0;i<6u;++i) {
                p.bssid[i]=net.bssid[i];
                hasBssid=hasBssid || net.bssid[i]!=0;
            }
            if (hasBssid) p.flags|=Sm8750WifiProfileBssid;
            if (wpa2 && net.key_cipher==6u && net.key_length==32u) {
                static const char hex[]="0123456789abcdef";
                p.psk_len=64u;
                for (uint32_t i=0;i<32u;++i) {
                    p.psk[2u*i]=uint8_t(hex[net.key[i]>>4]);
                    p.psk[2u*i+1u]=uint8_t(hex[net.key[i]&0xfu]);
                }
            } else if (wpa2) {
                p.psk_len=uint8_t(net.key_length);
                __builtin_memcpy(p.psk,net.key,net.key_length);
            }
            if (sm8750_wifi_profile_problem(&p,sizeof p)) err=kErrInval;
        }
        if (!err && queued+owed()+7>kQueue) err=kBusy;
        if (!err) {
            browseUntilNs=0;
            if (pending() || association.authorized) {
                disconnectWanted=true;
                stop(2,true);
            }
            if (scanWanted || refreshOnly) cancelScan();
            if (!++serial) ++serial;
            profile=p;
            joinWanted=true;
            startMs=clockMs;
            requestedAuthUpper=wpa2?((upper==0x08u || upper==0x10u)?upper:0x10u):0u;
            association.ssidLength=p.ssid_len;
            __builtin_memcpy(association.ssid,p.ssid,p.ssid_len);
            association.authType=wpa2?SM8750_WIFI_AUTH_WPA2_PSK:SM8750_WIFI_AUTH_OPEN;
            association.cipher=wpa2?kRsnCipherCcmp:0;
            association.result=kPending;
            association.state=kStateAuth;
        }
        sm8750_wifi_profile_wipe(&p);
        wipe(&wire,sizeof wire);
        return finishJoin(err);
    }
    int setRequest(const a80211::Req &rq,const a80211::UserIo &io,const Staged &b) {
        using namespace a80211;
        switch (rq.type) {
        case kAssociate: return join(rq,io);
        case kScanReq: case kScanReqMultiple: return startScan(rq,b);
        case kScanCacheClear: clearScan(); return 0;
        case kAbortScan:
            cancelScan();
            return 0;
        case kDisplayState:
            // 24A446 wifid passes this hint as a scalar. Do not change
            // display power, station power or user-requested scans.
            if (rq.length || (rq.value!=0 && rq.value!=1)) return kErrInval;
            if (displayOff && rq.value) cachedWindowUsed=false;
            displayOff=!rq.value;
            if (displayOff) {
                browseUntilNs=0;
                // A screen hint cancels background RF, not a client's
                // separately confirmed read of the existing cache.
                if (refreshOnly) {
                    if (scanning) discardScan=true;
                    scanWanted=refreshOnly=false;
                }
            } else noteListRead();
            return 0;
        case kPowerSave: {
            uint32_t mode=0;
            if (b.capacity>=8 && b.data) mode=word(b.data+4);
            else if (b.capacity>=4 && b.data) mode=word(b.data);
            else mode=uint32_t(rq.value);
            if (mode>7u) return kErrInval;
            powerSaveMode=mode;
            return 0;
        }
        case kCipherKey:
            // Reject 802.1X enterprise MSK records; accept legacy/non-enterprise bind idempotently.
            if (rq.length==kNativeMskRecordBytes && b.data && word(b.data)==1u &&
                (word(b.data+4)==kNativeMskPrimary || word(b.data+4)==kNativeMskPreauth))
                return kErrUnsupported;
            return 0;
        case kAuthType: case kLocale: case kRsnIe: case kCountryCode: case kProtocolCleanupComplete:
            return 0;
        case kPower: {
            Power p{};
            if (rq.length!=sizeof p || a80211::detail::copyIn(rq,io,&p,sizeof p) ||
                p.version!=1 || p.radios!=1 || p.state[0]>1) return kErrInval;
            const bool on=p.state[0]!=0;
            if (queued+owed()+1+unsigned(on && !power)>kQueue && (on || !power)) return kBusy;
            if (!on && power) {
                cachedWindowUsed=false;
                disconnectWanted=true;
                stop(2,true);
                clearScan();
            }
            if (!on) warming=false;
            else if (!power && suspended && restartable) warming=true;
            power=on;
            pushNotice(kEvPowerChanged).bytes[0]=uint8_t(power);
            return 0;
        }
        case kDeauth: case kDisassociate:
            if (rq.length) {
                if (rq.length<(rq.type==kDeauth?16u:12u) || word(b.data)!=1) return kErrInval;
                if (rq.type==kDisassociate && word(b.data+8)) clearScan();
            }
            disconnectWanted=true;
            stop(2,true);
            return 0;
        default: return kErrUnsupported;
        }
    }
    int getRequest(a80211::Req &rq,const a80211::UserIo &io,Staged &b,uint32_t &length,
                   bool privilegedWalk) {
        using namespace a80211;
        const bool beaconCache=rq.type==kBeaconScanCache;
        switch (rq.type) {
        case kCardCapabilities: {
            // TKIP group, AES/CCMP, power mgmt, short slots/preamble, WPA/WPA2,
            // WME, short GI, named scan, dual band, live scan completion.
            // Keep MFP (48), WPA3-SAE (75) and AWDL (32) clear.
            uint8_t caps[kCapBytes]={};
            constexpr uint8_t bits[]={kCapTkip,2,3,6,9,10,kCapWpa,kCapWpa2,17,19,
                                      kCapNamedScan,kCapDualBand,kCapScanDoneEvent};
            for (const auto bit:bits) caps[bit/8]|=uint8_t(1u<<(bit%8));
            if (!b.capacity) return kErrInval;
            length=a80211::detail::clip(b.capacity,sizeof caps);
            __builtin_memcpy(b.data,caps,length);
            return 0;
        }
        case kAuthType: {
            if (!b.capacity) return kErrInval;
            const uint32_t upper=association.authType==SM8750_WIFI_AUTH_WPA2_PSK
                ? (requestedAuthUpper?requestedAuthUpper:0x10u) : 0u;
            const uint32_t w[4]={1u,1u,upper,0u};
            length=a80211::detail::clip(b.capacity,sizeof w);
            __builtin_memcpy(b.data,w,length);
            return 0;
        }
        case kPowerSave:
            return answerScalar(rq,b,length,powerSaveMode);
        case kTxPower:
            return answerScalar(rq,b,length,15u);
        case kRssiBounds: {
            // 24A446 wifid defaults its RSSI threshold to +7 dBm unless GET 106
            // supplies signed dBm bounds {version=1, min=-127, max=0, threshold=-80}.
            if (b.capacity<16u) return kErrInval;
            const int32_t bounds[4]={1,-127,0,-80};
            length=sizeof bounds;
            __builtin_memcpy(b.data,bounds,sizeof bounds);
            return 0;
        }
        case kDeviceTypeInDhcpAllow:
            if (!b.capacity) { rq.value=0; length=0; return 0; }
            if (b.capacity<4u) return kErrInval;
            { const uint32_t allow=0u; length=sizeof allow; __builtin_memcpy(b.data,&allow,sizeof allow); }
            return 0;
        case kConnectionId: {
            const uint32_t id=association.authorized?serial:0u;
            if (!b.capacity) { rq.value=int32_t(id); length=0; return 0; }
            if (b.capacity<4u) return kErrInval;
            length=sizeof id;
            __builtin_memcpy(b.data,&id,sizeof id);
            return 0;
        }
        case kScanResult: case kBeaconScanCache: case kCurrentNetwork:
            if (b.capacity<offsetof(ScanResult,elements)) return kErrInval;
            nowNs=(rq.type==kScanResult || beaconCache) && scanNs?scanNs:sampleNs;
            break;
        case kState:
            association.state=association.authorized?kStateRun:pending()?kStateAuth:
                              scanWanted || (scanning && !discardScan)?kStateScan:kStateInit;
            break;
        case kDriverVersion: case kHardwareVersion: case kStatusDevName:
        case kSupportedChannels: case kHwSupportedChannels: case kChannelsInfo:
        case kPower: case kOpMode: case kPhyMode: case kChannel: case kCountryCode:
        case kRssi: case kNoise: case kRate: case kMcs: case kNss: case kGuardInterval:
        case kAssociateResult: case kSsid: case kBssid: case kLinkChangedEventData:
            break;
        default: return kErrUnsupported;
        }
        const Identity identity={"Sm8750Wifi","WCN7860","en0"};
        a80211::Req query=rq;
        uint32_t savedCursor=cursor;
        // Readers without SET authority keep the ordinary enumeration.
        // They cannot see or consume the service's preferred first row.
        const bool reader=!privilegedWalk && (rq.type==kScanResult || beaconCache);
        if (reader) {
            query.type=kScanResult;
            cursor=readerCursor[unsigned(beaconCache)];
        } else if (beaconCache) {
            query.type=kScanResult;
            cursor=beaconCursor;
        } else if (rq.type==kScanResult && firstResult && cursor<=firstResult) {
            cursor=cursor?cursor-1:firstResult;
        }
        const auto reply=handle(*this,identity,false,query,io,scratch);
        if (reader) {
            readerCursor[unsigned(beaconCache)]=cursor;
            cursor=savedCursor;
        } else if (beaconCache) {
            beaconCursor=cursor;
            cursor=savedCursor;
            if (reply.error==kErrEndOfResults) {
                ++diag.beaconWalks;
                if (!scan.count || cacheCleared) ++diag.emptyWalks;
                else if (sampleNs>scanNs && (sampleNs-scanNs)/1000000ull>30000)
                    ++diag.expiredWalks;
            }
        } else if (rq.type==kScanResult && orderedWalk) {
            if (reply.error==kErrEndOfResults) { firstResult=0; orderedWalk=false; }
            else cursor=savedCursor+unsigned(!reply.error);
        }
        rq.value=query.value;
        if (reply.error) return reply.error;
        length=reply.wrote;
        if (rq.type==kScanResult || beaconCache || rq.type==kCurrentNetwork) {
            // The caller can supply just the common prefix. Only report whole
            // IEs in that prefix and keep the age of the actual cached scan.
            uint16_t used=0;
            const uint32_t room=length-offsetof(ScanResult,elements);
            const auto *ies=b.data+offsetof(ScanResult,elements);
            uint16_t total;
            __builtin_memcpy(&total,b.data+offsetof(ScanResult,elementsLength),2);
            while (used+2u<=room && used+2u<=total) {
                const uint32_t end=used+2u+ies[used+1];
                if (end>room || end>total) break;
                used=uint16_t(end);
            }
            __builtin_memcpy(b.data+offsetof(ScanResult,elementsLength),&used,2);
            if ((rq.type==kScanResult || beaconCache) && scanNs && sampleNs>scanNs) {
                const uint64_t elapsed=(sampleNs-scanNs)/1000000ull;
                const uint32_t age=elapsed>UINT32_MAX?UINT32_MAX:uint32_t(elapsed);
                __builtin_memcpy(b.data+offsetof(ScanResult,ageMs),&age,4);
            }
        }
        return 0;
    }

public:
    using a80211::State::power;
    const AppleDiag &diagnostics() const { return diag; }
    void init(const uint8_t address[6]) {
        wipe(this,sizeof *this);
        a80211::reset(*this);
        accept=0;
        association=a80211::Association{};
        if (address) __builtin_memcpy(mac,address,6);
    }
    void setCountry(const char two[2]) {
        if (two && two[0]>='A' && two[0]<='Z' && two[1]>='A' && two[1]<='Z') {
            country[0]=two[0]; country[1]=two[1];
        }
    }
    // The hardware thread calls this after quiescing the old radio. A request
    // not yet taken by the worker also requires a terminal response. Keep the
    // desired power and generation counter across the next hardware start.
    void radioDown(bool mayRestart=false) {
        // OFF already cancelled work from the previous generation. If ON
        // raced parking, keep the request and any cache receipt that
        // followed that new ON. Neither belongs to the old radio.
        const bool carry=mayRestart && power && scanWanted && !refreshOnly;
        if (carry) scanWanted=false;
        if (pending() || association.authorized) stop(2,false);
        clearScan(carry,mayRestart && power);
        scanning=discardScan=disconnectWanted=false;
        suspended=true;
        restartable=mayRestart;
        warming=mayRestart && power;
        scanWanted=carry;
        setCountry("XX");
    }
    void allowRestartAfterOff() { restartable=true; warming=power; }
    // The caller owns the staged kernel allocation. SET20 consumes and wipes
    // it even on refusal. Output length counts bytes actually written.
    int request(bool set,int32_t type,int32_t *value,uint8_t *buffer,uint32_t *length,
                uint64_t nowMs,uint64_t continuousNs=0,bool privilegedWalk=false,
                uint64_t serviceThread=0) {
        using namespace a80211;
        if (!length) return kErrInval;
        const uint32_t n=*length;
        *length=0;
        if (n>16384 || (n && !buffer) || (!set && !n && !value)) return kErrInval;
        tick(nowMs);
        sampleNs=continuousNs?continuousNs:nowMs*1000000ull;
        Staged b{buffer,n};
        const UserIo io{&b,Staged::read,Staged::write};
        Req rq{};
        rq.type=type;
        rq.value=value?*value:0;
        rq.length=n;
        rq.data=n?1:0;
        if (set) {
            const bool asks=type==kScanReq || type==kScanReqMultiple;
            const int err=postingScan && asks?kBusy:setRequest(rq,io,b);
            if (!err && (asks || type==kAssociate || type==kDisassociate || type==kDeauth))
                forgetHeld();
            if (!err && serviceThread && type==kScanReq && n==0x1598 &&
                word(buffer+kScanReqTypeAt)==kScanTypeCached &&
                (refreshOnly || ((!scanning || discardScan) && !scanWanted))) {
                heldCaller=serviceThread;
                heldAt=nowMs;
                ++diag.cachedArmed;
            }
            ++diag.setTotal;
            diag.lastSetType=type;
            diag.lastSetErr=err;
            if (err) ++diag.setErrors;
            if (type==kAssociate || type==kCipherKey || type==kRsnIe || type==kScanReq || type==kScanReqMultiple)
                wipe(buffer,n);
            return err;
        }
        if (heldCaller && serviceThread==heldCaller) {
            // Physical wifid: 0x100014af4 ScanAsync -> 0x100014b30
            // CopyValue(115) on the same thread. The synchronous API reads
            // GET11 directly. Keep the ordinary GET115 result unchanged.
            if (type==kPowerDebugInfo && n==0xa08 && !heldConfirmed) {
                heldConfirmed=true;
                ++diag.cachedConfirmed;
            }
        }
        if (privilegedWalk && type==kScanResult && heldCaller) {
            // A different root reader cannot cancel the service's callback
            // or consume its preferred first result while delivery is pending.
            if (serviceThread==heldCaller) forgetHeld();
            else privilegedWalk=false;
        }
        const int err=getRequest(rq,io,b,*length,privilegedWalk);
        ++diag.getTotal;
        if (err) {
            const bool endOfWalk=(type==kScanResult || type==kBeaconScanCache) && err==kErrEndOfResults;
            const bool unassociated=err==kErrNotAssociated &&
                (type==kSsid || type==kBssid || type==kChannel || type==kRssi || type==kRate || type==kCurrentNetwork);
            if (!endOfWalk && !unassociated) {
                ++diag.getErrors;
                diag.lastGetErrType=type;
                diag.lastGetErr=err;
            }
        }
        if (!err && value && !*length) *value=rq.value;
        wipe(scratch,sizeof scratch);
        return err;
    }
    bool current(uint32_t generation) const {
        return generation && serial==generation && power && !disconnectWanted &&
               (pending() || association.authorized);
    }
    bool authorized(uint32_t generation) const {
        return current(generation) && association.authorized;
    }
    // Call under stationLock. The radio can have a recent result even
    // after the client has explicitly discarded its own cache by SET 90.
    bool cacheAvailable() const {
        return power && !suspended && !discardScan && !cacheCleared && scanNs!=0;
    }
    bool recentScan(uint64_t now) const {
        return cacheAvailable() && now>=scanNs && now-scanNs<1500000000ull;
    }
    // Only explicit demand can extend the window. Passive completions
    // cannot keep it alive, and a failed scan retains its cooldown.
    bool extendBrowseWindow() {
        if (displayOff || !cacheAvailable() || pending() || association.authorized || disconnectWanted)
            return false;
        browseUntilNs=sampleNs+kBrowseNs;
        return true;
    }
    bool noteListRead() {
        return extendBrowseWindow() && !scanning && !scanWanted && sampleNs>=refreshAfterNs;
    }
    bool scanCancelled() const { return discardScan; }
    bool takeScan(uint64_t continuousNs=0) {
        if (!displayOff && !scanWanted && !scanning && continuousNs && continuousNs<browseUntilNs &&
            continuousNs>=refreshAfterNs && cacheAvailable() && !pending() &&
            !association.authorized && !disconnectWanted && queued+owed()<kQueue) {
            refreshAfterNs=continuousNs+kRefreshNs;
            scanWanted=refreshOnly=true;
        }
        if (!scanWanted || scanning || !power || suspended) return false;
        scanWanted=false;
        scanning=true;
        return true;
    }
    bool takeDisconnect() {
        const bool needed=disconnectWanted;
        disconnectWanted=false;
        return needed;
    }
    bool takeJoin(sm8750_wifi_profile &out,uint32_t &generation) {
        if (!joinWanted || disconnectWanted || !power) return false;
        out=profile;
        generation=serial;
        sm8750_wifi_profile_wipe(&profile);
        joinWanted=false;
        return true;
    }
    // The coalesced result is not fresh RF data. A cache replay must not
    // reset the reported age or resurrect entries invalidated by a clear.
    void completeCachedScan() {
        const bool report=scanning && !discardScan && !refreshOnly;
        scanning=discardScan=refreshOnly=false;
        if (report) {
            beaconCursor=0;
            finishLiveScan();
        }
    }
    void scanned(const ScanList &list,bool success,uint64_t completedNs=0) {
        const bool wake=warming && power;
        const bool report=(scanning && !discardScan) || (wake && scanWanted);
        if (wake) scanWanted=false;
        const bool publish=power && !discardScan && success && list.count<=list.capacity &&
                           (!list.count || list.entries) && (!list.round || list.roundFrames);
        const uint64_t observed=completedNs?completedNs:clockMs*1000000ull;
        if (refreshOnly && !publish) {
            // A failed firmware survey can exceed the refresh interval.
            // Require new demand and a full cooldown after its completion.
            browseUntilNs=0;
            refreshAfterNs=observed+kRefreshNs;
        }
        if (publish) {
            // A cache-only SET can race an outstanding maintenance survey.
            // Recompute the first row against the new snapshot, never carry
            // the old index, timestamp or a vanished network across rounds.
            uint8_t previous[kSsidMax]{};
            uint32_t keep=0;
            if (refreshOnly && orderedWalk && !cursor && firstResult<scan.count) {
                const auto &old=scan.bss[firstResult];
                keep=old.ssidLength;
                __builtin_memcpy(previous,old.ssid,keep);
            }
            suspended=warming=restartable=false;
            wipe(&scan,sizeof scan);
            readerCursor[0]=readerCursor[1]=0;
            orderedWalk=false;
            cursor=firstResult=0;
            beaconCursor=0;
            scanNs=observed;
            refreshAfterNs=scanNs+kRefreshNs;
            if (!displayOff && !refreshOnly && !pending() && !association.authorized)
                browseUntilNs=scanNs+kBrowseNs;
            cacheCleared=false;
            const uint32_t entries=a80211::detail::clip(list.count,kScanEntriesMax);
            for (uint32_t i=0;i<entries;++i) {
                const auto &e=list.entries[i];
                // The station selector keeps an extra round of candidates.
                // Only entries heard this round have the new timestamp.
                if (list.round && e.heardRound!=list.round) continue;
                if (!wmiMacUsable(e.bssid) || e.rssi>0 || e.rssi<-128 || e.ssidLength>kSsidMax ||
                    e.rateCount>sizeof e.rates || e.rsnElementLength>sizeof e.rsnElement)
                    continue;
                auto &b=scan.bss[scan.count++];
                __builtin_memcpy(b.bssid,e.bssid,6);
                __builtin_memcpy(b.ssid,e.ssidRaw,e.ssidLength);
                b.ssidLength=e.ssidLength;
                b.hidden=e.hidden;
                b.channel=e.channel;
                b.freq=e.freq;
                b.rssi=e.rssi;
                b.capability=e.capability;
                b.beaconInterval=e.beaconInterval;
                __builtin_memcpy(b.rates,e.rates,e.rateCount);
                b.rateCount=e.rateCount;
                __builtin_memcpy(b.rsn,e.rsnElement,e.rsnElementLength);
                b.rsnLength=e.rsnElementLength;
                if (!e.rsnxeMalformed && e.rsnxeLength<=sizeof b.rsnxe) {
                    __builtin_memcpy(b.rsnxe,e.rsnxe,e.rsnxeLength);
                    b.rsnxeLength=e.rsnxeLength;
                }
            }
            if (keep) orderResults(previous,keep,false);
            wipe(previous,sizeof previous);
        }
        // The live request owns this notice. Cached async handoff is
        // separately confirmed by the service before it can be dispatched.
        if (report && !refreshOnly) finishLiveScan();
        // 24A446 wifid interprets event 15 as a PNO indication. Neither
        // cache maintenance nor a power-on survey is a PNO match.
        scanning=discardScan=refreshOnly=false;
    }
    void finish(uint32_t generation,const a80211::Association &a,uint32_t result) {
        if (!current(generation) || joinWanted) return;
        if (!pending()) {
            if (association.authorized && result!=1) stop(2,false);
            else if (result==1) update(generation,a);
            return;
        }
        if (result!=1) { stop(result==9 || result==21?result:2,false); return; }
        // BSSID is a candidate preference. The requested SSID and security
        // must match even when the radio picked another AP of the same ESS.
        if (!a.associated || !a.authorized || !wmiMacUsable(a.bssid) ||
            a.ssidLength!=association.ssidLength || a.authType!=association.authType ||
            a.cipher!=association.cipher || __builtin_memcmp(a.ssid,association.ssid,a.ssidLength)) return;
        association=a;
        if (association.rssi>0 || association.rssi<-128) association.rssi=kNoiseFloorDbm;
        association.generation=generation;
        association.state=a80211::kStateRun;
        association.result=1;
        completion(1);
        changed(true);
        link(true);
    }
    void update(uint32_t generation,const a80211::Association &a) {
        if (!authorized(generation) ||
            !a.associated || !a.authorized || a.ssidLength!=association.ssidLength ||
            a.authType!=association.authType || a.cipher!=association.cipher ||
            a.rssi>0 || a.rssi<-128 ||
            __builtin_memcmp(a.bssid,association.bssid,6) ||
            __builtin_memcmp(a.ssid,association.ssid,a.ssidLength)) return;
        association=a;
        association.generation=generation;
        association.state=a80211::kStateRun;
        association.result=1;
        const int64_t delta=int64_t(a.rssi)-linkEvent.rssi;
        if ((delta>=3 || delta<=-3) && queued+owed()<kQueue) link(true);
    }
    bool tick(uint64_t nowMs) {
        clockMs=nowMs;
        if (heldCaller && !heldConfirmed && (nowMs<heldAt || nowMs-heldAt>1500))
            forgetHeld();
        if (!scanNs && scan.count) scanNs=nowMs*1000000ull;
        if (!pending() || nowMs<startMs || nowMs-startMs<30000) return false;
        disconnectWanted=true;
        stop(9,true);
        return true;
    }
    // Pull the confirmed receipt directly on the owner thread. It is
    // never queued behind a later scan. Do not hold stationLock across KEV.
    bool takeNotice(Event &e,bool &held) {
        held=false;
        if (postingScan) return false;
        if (pop(e)) {
            if (e.code==a80211::kEvScanDone) {
                // All listeners on en0 see the same event, with no ID.
                // Do not follow a queued completion with a second one.
                if (heldConfirmed) forgetHeld();
                postingScan=true;
            }
            return true;
        }
        if (!heldConfirmed || !power || suspended) return false;
        heldCaller=heldAt=0;
        heldConfirmed=false;
        postingScan=held=true;
        __builtin_memset(&e,0,sizeof e);
        e.code=a80211::kEvScanDone;
        return true;
    }
    void endScanNotice(bool held,bool sent) {
        if (held && sent) ++diag.cachedNotified;
        postingScan=false;
    }
    bool pop(Event &e) {
        using namespace a80211;
        if (!queued) return false;
        auto &n=notices[head];
        __builtin_memset(&e,0,sizeof e);
        e.code=n.code;
        switch (e.code) {
        case kEvAssocDone:
            e.length=sizeof(AssocDone);
            __builtin_memcpy(e.data+offsetof(AssocDone,result),n.bytes,4);
            e.data[offsetof(AssocDone,valid)]=1;
            __builtin_memcpy(e.data,n.bytes+4,6);
            __builtin_memcpy(e.data+offsetof(AssocDone,joined),n.bytes+4,6);
            break;
        case kEvBssidChanged:
            e.length=sizeof(BssidChanged);
            e.data[offsetof(BssidChanged,reason)]=n.bytes[0];
            break;
        case kEvLinkChanged:
            e.length=sizeof(LinkEvent);
            __builtin_memcpy(e.data,n.bytes,e.length);
            break;
        case kEvPowerChanged: {
            const Power p{1,1,{n.bytes[0]}};
            e.length=sizeof p;
            __builtin_memcpy(e.data,&p,e.length);
            break;
        }
        }
        wipe(&n,sizeof n);
        head=(head+1)%kQueue;
        --queued;
        return true;
    }
};
static_assert(sizeof(Apple)<=32768,"store the Apple80211 state outside the kernel stack");
} // namespace sm8750wifi::erhai
