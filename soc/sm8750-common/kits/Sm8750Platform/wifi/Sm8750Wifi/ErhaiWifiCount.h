// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#ifdef ERHAI_IPADOS27
#include "WifiLink.h"
#include "WifiSha256.h"
namespace sm8750wifi::erhai {
inline LinkOptions passiveOptions(HttRx &rx) {
    LinkOptions opts;
    opts.passive=true;
    opts.with5GHz=true;
    opts.pre=kPreDefault & ~kPreDiag;
    opts.primeRxBeforeScan=true;
    opts.handOff=false;
    opts.noScan=false;
    opts.htt=&rx;
    return opts;
}

// Consume RX before the station list parser. Do not parse names or retain
// addresses. Keep only temporary deduplication tags during this one scan.
struct PassiveCount {
    uint64_t tags[kScanEntriesMax]{};
    unsigned count=0;
    bool full=false;
    static bool consume(void *ctx,uint32_t event,const uint8_t *payload,uint32_t bytes,uint64_t) {
        if (event!=kWmiEvtMgmtRx) return false;
        WmiMgmtRx rx;
        if (wmiParseMgmtRx(rx,payload,bytes)) static_cast<PassiveCount *>(ctx)->add(rx);
        return true;
    }
    void add(const WmiMgmtRx &rx) {
        if (!rx.frame || (rx.status & kWmiRxStatusBad) ||
            rx.bytes<kDot11HeaderBytes+kDot11BeaconFixedBytes) return;
        const unsigned fc=rx.frame[0], kind=fc & kDot11FcSubtypeMask;
        if ((fc & kDot11FcTypeMask)!=kDot11FcTypeManagement ||
            (kind!=kDot11SubtypeBeacon && kind!=kDot11SubtypeProbeResponse)) return;
        const auto *addr=rx.frame+16;
        if ((addr[0]&1u) || !(addr[0]|addr[1]|addr[2]|addr[3]|addr[4]|addr[5])) return;
        uint8_t digest[32];
        Sha256 state;
        sha256Update(state,addr,6);
        sha256Final(state,digest);
        uint64_t tag;
        __builtin_memcpy(&tag,digest,sizeof(tag));
        for (unsigned i=0;i<count;++i) if (tags[i]==tag) return;
        if (count<kScanEntriesMax) tags[count++]=tag;
        else full=true;
    }
    void attach(Link &link) {
        link.hook=consume;
        link.hookCtx=this;
    }
};

// Derive a stable locally-administered unicast MAC for MobileGestalt
// (/chosen/mac-address-wifi0), /arm-io/wlan/local-mac-address, WMI vdev,
// and en0. Reuse a valid existing /chosen/mac-address-wifi0 if present;
// otherwise hash /chosen/unique-chip-id with 64-bit FNV-1a (matching
// UniXNU-sheng/package/WifiProbe.cpp). Returns false if neither is usable.
inline bool resolveStationMac(const uint8_t *existing, uint32_t existingLen,
                              const uint8_t *chipId, uint32_t chipIdLen,
                              uint8_t out[6]) {
    if (!out) return false;
    if (existing && existingLen==6u && wmiMacUsable(existing)) {
        __builtin_memcpy(out,existing,6);
        return true;
    }
    if (!chipId || chipIdLen<8u) return false;
    const uint32_t take=chipIdLen<64u ? chipIdLen : 64u;
    bool nonzero=false;
    for (uint32_t i=0;i<take;++i) nonzero|=chipId[i]!=0;
    if (!nonzero) return false;
    uint64_t h=0xcbf29ce484222325ull;
    for (uint32_t i=0;i<take;++i) h=(h^chipId[i])*0x100000001b3ull;
    for (unsigned i=0;i<6u;++i) out[i]=uint8_t(h>>(8u*i));
    out[0]=uint8_t((out[0]&0xfcu)|2u);
    return wmiMacUsable(out);
}
} // namespace sm8750wifi::erhai
#endif
