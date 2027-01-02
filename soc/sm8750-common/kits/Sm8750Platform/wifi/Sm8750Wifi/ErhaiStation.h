// SPDX-License-Identifier: BSD-2-Clause-Patent
// Single-owner station state. Only the ioctl snapshot and outbound queue
// cross threads. The WPA2 state never crosses that boundary.
#pragma once
#ifdef ERHAI_IPADOS27
#include "WifiProfile.h"
#include "WifiNet.h"
#include "WifiSta.h"
#include "WifiDp.h"
#include "WifiLink.h"
#include "ErhaiWpa2.h"
#include "ErhaiApple80211.h"

namespace sm8750wifi::erhai {
struct Refresh {
    bool active=false, complete=false, ok=false, stopSent=false;
    uint32_t serial=0;
    uint64_t deadline=0;
    WmiScanRequest request;
    void begin(Link &link,uint64_t now) {
        active=true;
        complete=ok=stopSent=false;
        request=link.request;
        serial=serial%0x7ff+1;
        request.scanId=kWmiScanId+0x800+serial;
        request.ssids=nullptr;
        request.ssidCount=0;
        request.passive=true;
        deadline=now+request.maxScanTimeMs+1000;
        scanRoundBegin(link.scan);
    }
    bool event(const uint8_t *payload,uint32_t length) {
        WmiScanEvent e;
        if (!active || !wmiParseScanEvent(e,payload,length) || e.scanId!=request.scanId) return false;
        if (e.type&(kWmiScanEvCompleted|kWmiScanEvDequeued|kWmiScanEvStartFailed)) {
            complete=true;
            ok=scanCompleted(e);
        }
        return true;
    }
    void end(Link &link,const uint8_t *keep) {
        if (ok) scanExpire(link.scan,2,nullptr,keep);
        else scanRoundAbort(link.scan);
        active=false;
    }
};

inline bool reuseScan(uint64_t now, uint64_t last, bool online, uint64_t connected, bool ipReady) {
    if (last && now>=last && now-last<1500) return true;
    if (!online || now<connected) return false;
    return now-connected < (ipReady?6000u:30000u);
}

inline a80211::Association snapshot(const Sta &s) {
    a80211::Association a{};
    if (!s.authorized || !s.vdevUp || s.step!=kStaAssociated || s.disconnect) return a;
    a.associated=a.authorized=true;
    a.state=a80211::kStateRun;
    a.result=1;
    a.ssidLength=s.ssidLength;
    __builtin_memcpy(a.ssid,s.ssid,sizeof a.ssid);
    __builtin_memcpy(a.bssid,s.bssid,sizeof a.bssid);
    a.rssi=s.choice.net.rssi;
    a.channel=uint16_t(s.choice.channel);
    a.frequency=s.choice.freq;
    a.authType=s.rsn?SM8750_WIFI_AUTH_WPA2_PSK:SM8750_WIFI_AUTH_OPEN;
    a.cipher=s.rsn?kRsnCipherCcmp:0;
    const PhyMetrics metrics=phyMetrics(s.phy,s.choice.net);
    a.rate=metrics.rateMbps;
    a.bandwidthMhz=metrics.bandwidthMhz;
    a.phyKind=uint8_t(s.phy.kind);
    a.nss=metrics.nss;
    a.mcs=metrics.mcs;
    a.ht40Above=s.phy.ht40Above;
    a.guardIntervalNs=metrics.guardIntervalNs;
    return a;
}

struct Port {
    NetKeys keys;
    ErhaiWpa2 wpa;
    uint8_t pmk[32]{};
    uint8_t command[kStaOutBytes]{};
    uint32_t generation=0;
    uint64_t deadline=0, progressDeadline=0;
    bool protectedLink=false, armed=false, failed=false;
    unsigned received=0, sent=0;

    void reset() {
        netKeysReset(keys);
        wpa.reset();
        netdetail::wipe(pmk,sizeof pmk);
        netdetail::wipe(command,sizeof command);
        generation=0;
        deadline=progressDeadline=0;
        protectedLink=armed=failed=false;
    }
    bool prepare(uint32_t serial,const sm8750_wifi_profile &p) {
        reset();
        if (!serial || keys.completionUncertain || sm8750_wifi_profile_problem(&p,sizeof p)) return false;
        protectedLink=p.security==Sm8750WifiSecWpa2Psk;
        if (protectedLink) {
            if (!ErhaiWpa2::derivePmk(p.ssid,p.ssid_len,p.psk,p.psk_len,pmk)) return false;
        } else if (p.security!=Sm8750WifiSecOpen) return false;
        generation=serial;
        return true;
    }
    bool arm(const Sta &s,const uint8_t *mac,uint64_t now) {
        if (armed || !generation || !s.assocAnswered || s.assocStatus!=kDot11StatusSuccess ||
            s.disconnect || s.rsn!=protectedLink) return false;
        if (!s.rsn) return armed=true;
        sm8750_wifi_8021x_link link{};
        link.version=SM8750_WIFI_8021X_VERSION;
        link.state=SM8750_WIFI_8021X_STATE_ASSOCIATED;
        link.generation=generation;
        link.security=Sm8750WifiSecWpa2Psk;
        link.aid=uint16_t(s.aid);
        link.freq=uint16_t(s.choice.freq);
        link.pairwise=s.pairwise;
        link.group=s.groupCipher;
        link.akm=s.akm;
        __builtin_memcpy(link.own,mac,6);
        __builtin_memcpy(link.bssid,s.bssid,6);
        link.ap_rsn_len=s.choice.net.rsnElementLength;
        if (!link.ap_rsn_len || link.ap_rsn_len>sizeof link.ap_rsn) return false;
        __builtin_memcpy(link.ap_rsn,s.choice.net.rsnElement,link.ap_rsn_len);
        link.own_rsn_len=uint8_t(netRsnElement(link.own_rsn,sizeof link.own_rsn,link.group,
                                              link.pairwise,link.akm,staOwnRsnCaps(s)));
        armed=wpa.begin(link,pmk);
        netdetail::wipe(pmk,sizeof pmk);
        deadline=now+12000;
        return armed;
    }
    void eapol(const uint8_t *frame,uint32_t length,const uint8_t *mac) {
        if (!armed || !protectedLink || failed || length<18 || !netIsEapol(frame) ||
            __builtin_memcmp(frame,mac,6)) return;
        unsigned n=4u+(unsigned(frame[16])<<8)+frame[17];
        if (n>length-14) return;
        ++received;
        if (wpa.rx(generation,frame+6,frame+14,n)<0) failed=true;
    }
    void keyEvent(const uint8_t *payload,uint32_t length) {
        KeyComplete k{};
        if (!armed || !protectedLink || !assocParseKeyComplete(k,payload,length) ||
            !netKeysMatches(keys,k.vdevId,k.index,k.flags,k.peer,k.hasStatus)) return;
        netKeysDone(keys,k.status==0);
        if (k.status) failed=true;
    }
    // Retry only when no descriptor was accepted. A sent key remains
    // outstanding until an exact WMI completion, never implicitly successful.
    template<class SendData,class SendCommand>
    bool drive(Sta &s,const uint8_t *mac,uint64_t now,SendData data,SendCommand send) {
        if (!armed || failed || keys.completionUncertain) return false;
        if (!protectedLink) return !s.rsn;
        if (keys.inFlight && now-keys.inFlightAt>=2000) {
            netKeysDone(keys,false,true);
            return false;
        }
        if ((!s.authorized && now>=deadline) || keys.keyFailed) return false;
        // Backpressure cannot leave even an authorized rekey pending forever.
        if (wpa.txLen || keys.inFlight || keys.pairwiseWaiting || keys.groupWaiting) {
            if (!progressDeadline) progressDeadline=now+6000;
            if (now>=progressDeadline) return false;
        } else progressDeadline=0;
        if (wpa.txLen) {
            const auto n=netEapolFrame(command,sizeof command,mac,s.bssid,wpa.tx,wpa.txLen);
            bool queued=n && data(command,n);
            netdetail::wipe(command,sizeof command);
            if (!queued) return n!=0;
            ++sent;
            if (!wpa.sent(keys)) return false;
        }
        if (s.outLength || keys.inFlight) return true;
        uint32_t seq=0;
        if (const auto *next=netKeysNext(keys,&seq)) {
            const bool ccmp=next->cipher==kRsnCipherCcmp && next->key_len==16;
            const bool tkipGroup=next->group && next->cipher==kRsnCipherTkip && next->key_len==32;
            if (!ccmp && !tkipGroup) return false;
            uint8_t keyBytes[32]{};
            __builtin_memcpy(keyBytes,next->key,next->key_len);
            if (tkipGroup) {
                // GTK KDE carries authenticator TX then RX Michael key;
                // firmware expects station TX then RX, swapping both 8-byte halves.
                for (unsigned i=0;i<8;++i) {
                    keyBytes[16+i]=next->key[24+i];
                    keyBytes[24+i]=next->key[16+i];
                }
            }
            KeyInstall k;
            k.vdevId=s.options.vdevId;
            k.index=next->index;
            k.cipher=tkipGroup?kWmiCipherTkip:kWmiCipherCcmp;
            k.group=next->group!=0;
            k.rsc=next->rsc&0xffffffffffffull;
            k.key=keyBytes;
            k.keyBytes=next->key_len;
            __builtin_memcpy(k.peer,s.bssid,6);
            WmiWriter w;
            unsigned n=assocBuildInstallKey(w,command,sizeof command,k);
            int rc=n?send(command,n):-1;
            netdetail::wipe(keyBytes,sizeof keyBytes);
            netdetail::wipe(command,sizeof command);
            if (rc==1) netKeysSent(keys,k.group,now,k.vdevId,k.peer);
            return rc>=0;
        }
        if (!s.authorized && netKeysReady(keys,false)) {
            WmiWriter w;
            const auto n=assocBuildPeerSetParam(w,command,sizeof command,s.options.vdevId,
                                                 s.bssid,kWmiPeerParamAuthorize,1);
            int rc=n?send(command,n):-1;
            if (rc<0) return false;
            if (rc==1) s.authorized=true;
        }
        return true;
    }
};
} // namespace sm8750wifi::erhai
#endif
