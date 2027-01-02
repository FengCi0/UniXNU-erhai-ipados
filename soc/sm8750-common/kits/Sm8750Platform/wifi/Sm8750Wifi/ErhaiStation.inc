// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included in the static radio's owner namespace. There is one hardware
// thread. The DLIL callbacks below never touch PCIe, SPMI or the DMA arena.
bool stationMode, netStarted, windowReady, radioOnline, attachedPeer;
IOLock *stationLock;
policy::Apple apple;
policy::Port port;
policy::Refresh refresh;
Dp dp;
Sta station;
StaEnv environment;
StaDma reorders[2];
NetQueue outbound;
ScanEntry networks[kScanEntriesMax];
NetFrame pendingFrames[128];
uint8_t stationMac[6], wmiScratch[1536];
uint32_t joinSerial, reoqIndex, httSelection;
uint64_t stopLimit, nextSnapshot;
bool stopping, scanRequested, wakeStation;
uint32_t txSerial;
uint64_t scanLimit, lastScan, connectedAt;
uint32_t ipReady, addressBaseline;
uint64_t checkAddressAt;

// CWFScanResult compares the 0x8d0 timestamp with CLOCK_MONOTONIC_RAW.
// Leave firmware, authentication and address deadlines on the awake clock.
uint64_t scanClockNs() {
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_continuous_time(),&ns);
    return ns;
}

void signalStation() {
    wakeStation=true;
    IOLockWakeup(stationLock,&wakeStation,true);
}

int requestApple(bool set,int32_t type,int32_t *value,uint8_t *buf,uint32_t *size) {
    if (!stationLock || !size || !value || *size>16384 || (*size && !buf)) return EINVAL;
    const bool privilegedWalk=!set && (type==a80211::kScanResult || type==policy::kBeaconScanCache)
                              && !proc_suser(current_proc());
    uint64_t serviceThread=0;
    // GET11 can consume a synchronous cache request only on the thread
    // that issued it. The TID is for comparison, never a grant of privilege.
    if (privilegedWalk && type==a80211::kScanResult) {
        serviceThread=thread_tid(current_thread());
    } else if (((set && type==a80211::kScanReq && *size==0x1598) ||
         (!set && type==policy::kPowerDebugInfo && *size==0xa08)) && !proc_suser(current_proc())) {
        char process[17]{};
        proc_selfname(process,sizeof process);
        if (!__builtin_memcmp(process,"wifid",6)) serviceThread=thread_tid(current_thread());
    }
    IOLockLock(stationLock);
    const int rc=apple.request(set,type,value,buf,size,nowMs(),scanClockNs(),privilegedWalk,serviceThread);
    if (serviceThread && !set && type==policy::kPowerDebugInfo) signalStation();
    if (privilegedWalk && rc==a80211::kErrEndOfResults && apple.noteListRead())
        signalStation();
    publishAppleDiag(apple.diagnostics());
    if (!rc && set) {
        if (!apple.authorized(txSerial)) {
            txSerial=0;
            netQueueClear(outbound);
        }
        signalStation();
    }
    IOLockUnlock(stationLock);
    return rc;
}

int queueEthernet(const uint8_t *frame,uint32_t length) {
    if (!stationLock || !frame || length<14 || length>SM8750_WIFI_NET_FRAME_MAX) return EINVAL;
    // Only the local supplicant may send 802.1X on this port.
    if (netIsEapol(frame)) return EACCES;
    IOLockLock(stationLock);
    int rc=ENETDOWN;
    if (txSerial && apple.authorized(txSerial)) {
        rc=netQueuePut(outbound,frame,length,false)?0:ENOBUFS;
        if (!rc) signalStation();
    }
    IOLockUnlock(stationLock);
    return rc;
}

// Do not post KEV or change interface state with the ioctl lock held.
__attribute__((noinline)) void events() {
    policy::Event e;
    for (unsigned i=0;i<16;++i) {
        IOLockLock(stationLock);
        bool held=false;
        const bool next=apple.takeNotice(e,held);
        IOLockUnlock(stationLock);
        if (!next) break;
        const int rc=erhai_wifi_net_event(e.code,e.data,e.length);
        if (rc) increment(EventErrors);
        if (e.code==a80211::kEvScanDone) {
            IOLockLock(stationLock);
            apple.endScanNotice(held,!rc);
            publishAppleDiag(apple.diagnostics());
            IOLockUnlock(stationLock);
        }
        netdetail::wipe(e.data,sizeof e.data);
    }
}
void sleepStation(unsigned ms) {
    IOLockLock(stationLock);
    if (!wakeStation) {
        uint64_t deadline;
        clock_interval_to_deadline(ms,kMillisecondScale,&deadline);
        IOLockSleepDeadline(stationLock,&wakeStation,deadline,THREAD_UNINT);
    }
    wakeStation=false;
    IOLockUnlock(stationLock);
}
bool desiredPower() {
    IOLockLock(stationLock);
    const bool up=apple.power;
    IOLockUnlock(stationLock);
    return up;
}

void closePort(uint32_t result) {
    IOLockLock(stationLock);
    const bool wasLive=radioOnline;
    radioOnline=false;
    txSerial=0;
    netQueueClear(outbound);
    if (joinSerial) apple.finish(joinSerial,{},result<=1?2:result);
    IOLockUnlock(stationLock);
    __atomic_store_n(&ipReady,0u,__ATOMIC_RELEASE);
    checkAddressAt=0;
    if (wasLive) erhai_wifi_net_link(false,0);
    dpTxStop(dp);
    port.reset();
    attachedPeer=false;
    publish(Assoc,0);
}
void cancelJoin(uint64_t now,uint32_t result) {
    if (!joinSerial || stopping) return;
    closePort(result);
    staStop(station,now,300);
    stopLimit=now+2000;
    stopping=true;
}

__attribute__((noinline)) bool stationEvent(void *,uint32_t id,const uint8_t *payload,
                                             uint32_t length,uint64_t now) {
    if (id==kWmiEvtVdevInstallKeyComplete) {
        port.keyEvent(payload,length);
        return true;
    }
    if (id==kWmiEvtScan && refresh.event(payload,length)) return true;
    if (!joinSerial) return false;
    if (id==kWmiEvtMgmtRx && radioOnline) {
        WmiMgmtRx rx;
        if (wmiParseMgmtRx(rx,payload,length) && !(rx.status & kWmiRxStatusBad) &&
            rx.bytes>=kDot11HeaderBytes+kDot11BeaconFixedBytes &&
            (rx.frame[0]&kDot11FcSubtypeMask)==kDot11SubtypeBeacon &&
            !__builtin_memcmp(rx.frame+16,station.bssid,6))
            station.choice.net.rssi=rx.signalDbm;
    }
    return staOnEvent(station,id,payload,length,now);
}

__attribute__((noinline)) int prepareStation() {
    if (!dpPlan(dp,gArena,&scanRx)) return -610;
    renew(environment);
    for (auto &frame:environment.frame) {
        frame.bytes=kAssocFrameBytes;
        frame.va=arenaAlloc(gArena,frame.bytes,&frame.bus);
        if (!frame.va) return -611;
    }
    // Do not immediately give the next peer the previous reorder queues.
    for (auto &q:reorders) {
        q.bytes=stadetail::kStaReoqBytes;
        q.va=arenaAlloc(gArena,q.bytes,&q.bus);
        if (!q.va) return -612;
    }
    dpProgram(dp,gChipIo);
    return dp.programmed?0:-613;
}

void supplyScan(bool ok,bool fresh=true) {
    auto &list=scanLink.scan;
    IOLockLock(stationLock);
    apple.setCountry(scanLink.reg.alpha2);
    if (ok && !fresh) apple.completeCachedScan();
    else apple.scanned(list,ok,scanClockNs());
    publishAppleDiag(apple.diagnostics());
    IOLockUnlock(stationLock);
    if (ok && fresh) {
        lastScan=nowMs();
        publish(Count,int(list.count));
        publish(Overflow,list.evicted || list.dropped);
        increment(Scans);
    }
    scanRequested=false;
}

// A new passive survey owns a separate scan ID. Cache-only requests are
// answered from Apple's private snapshot and never reach this path.
void scanTurn(uint64_t now) {
    if (!scanRequested) return;
    IOLockLock(stationLock);
    const bool cancelled=apple.scanCancelled();
    const bool cached=apple.cacheAvailable();
    const bool recent=apple.recentScan(scanClockNs());
    IOLockUnlock(stationLock);
    if (refresh.active) {
        // Drain the old scan ID before reusing the radio. Neither a late
        // completion nor its rows may satisfy a replacement request.
        if (cancelled && !refresh.complete && !refresh.stopSent) {
            WmiWriter w;
            const auto n=wmiBuildStopScan(w,wmiScratch,sizeof wmiScratch,refresh.request);
            if (n && linkSendWmi(scanLink,wmiScratch,n)==1) {
                refresh.stopSent=true;
                if (refresh.deadline>now+1000) refresh.deadline=now+1000;
            }
        }
        if (!refresh.complete && now<refresh.deadline) return;
        if (!refresh.complete && !refresh.stopSent) {
            WmiWriter w;
            const auto n=wmiBuildStopScan(w,wmiScratch,sizeof wmiScratch,refresh.request);
            if (n) (void)linkSendWmi(scanLink,wmiScratch,n);
        }
        if (cancelled) refresh.ok=false;
        refresh.end(scanLink,radioOnline?station.bssid:nullptr);
        supplyScan(refresh.ok);
        return;
    }
    if (cancelled) { supplyScan(false); return; }
    if (joinSerial && !radioOnline) return;
    // Coalesce only if Apple still has a cache. An explicit clear followed
    // by a live request while detached must submit a new passive survey.
    // A cleared cache cannot satisfy a live scan. Keep the request until
    // the IP hold expires, then give firmware its normal admission window.
    if (policy::reuseScan(now,recent?lastScan:0,radioOnline,connectedAt,
                          __atomic_load_n(&ipReady,__ATOMIC_ACQUIRE) != 0)) {
        if (!cached) { scanLimit=now+2000; return; }
        supplyScan(true,false);
        return;
    }
    refresh.begin(scanLink,now);
    WmiWriter w;
    const auto n=wmiBuildStartScan(w,wmiScratch,sizeof wmiScratch,refresh.request);
    const int sent=n?linkSendWmi(scanLink,wmiScratch,n):-1;
    if (sent==1) return;
    refresh.end(scanLink,nullptr);
    if (sent<0 || now>=scanLimit) supplyScan(false);
}

__attribute__((noinline)) void beginJoin(uint64_t now) {
    sm8750_wifi_profile profile{};
    IOLockLock(stationLock);
    const bool start=apple.takeJoin(profile,joinSerial);
    IOLockUnlock(stationLock);
    if (!start) return;
    increment(Joins);
    bool ok=port.prepare(joinSerial,profile);
    renew(station);
    if (ok) ok=staSetProfile(station,profile.ssid,profile.ssid_len,profile.security,
                             (profile.flags&Sm8750WifiProfileBssid)?profile.bssid:nullptr);
    sm8750_wifi_profile_wipe(&profile);
    IOLockLock(stationLock);
    ok=ok && apple.current(joinSerial);
    IOLockUnlock(stationLock);
    if (!ok) {
        publish(JoinError,-630);
        closePort(2);
        joinSerial=0;
        return;
    }
    StaOptions opts;
    opts.vdevId=scanLink.options.vdevId;
    opts.openOrCcmpPsk=true;
    opts.holdMs=0;
    opts.chains=linkdetail::chainCountOf(scanLink.caps.rfChains);
    opts.rescans=1;
    opts.flags &= ~(kStaFlagDirected|kStaFlagNextAp);
    opts.maxCandidates=1;
    opts.kickoutEnds=true;
    environment.ownMac=scanLink.vdevMac;
    environment.scan=&scanLink.scan;
    environment.reg=&scanLink.reg;
    environment.heRadio=&scanLink.caps.heRadio;
    environment.svc11ax=scanLink.caps.he;
    environment.fwVhtCaps=scanLink.caps.heRadio.vht5?scanLink.caps.heRadio.vht5:scanLink.caps.vhtCaps;
    environment.chanList=&scanLink.chanList;
    environment.htt=&scanRx;
    environment.reoq=reorders[reoqIndex++&1u];
    bzero(environment.reoq.va,environment.reoq.bytes);
    staBegin(station,opts,environment,now);
    publish(Level,7);
}

__attribute__((noinline)) int advanceJoin(uint64_t now) {
    if (!joinSerial) return 0;
    const int step=staRun(station,now);
    publish(StaPhase,step);
    if (step==kStaTeardown && !stopping) cancelJoin(now,staAppleAssociateResult(station));
    if (stopping && now>stopLimit) return -714;
    if (station.outLength) {
        const int rc=linkSendWmi(scanLink,station.out,station.outLength);
        if (rc==1) staSent(station,now);
        else if (rc<0) return -715;
    }
    if (staFinished(station)) {
        if (!stopping) closePort(staAppleAssociateResult(station));
        publish(JoinError,station.error);
        const bool uncertain=port.keys.completionUncertain ||
            (station.stopSent && !station.vdevStopped) || (station.peerDeleteSent && !station.peerDeleted);
        joinSerial=0;
        stopping=false;
        renew(station);
        publish(Level,6);
        return uncertain?-716:0;
    }
    if (stopping) return 0;
    if (!attachedPeer && station.assocAnswered && station.assocStatus==kDot11StatusSuccess &&
        (step==kStaPeerAssoc || step==kStaVdevUp || step==kStaAuthorize || step==kStaAssociated)) {
        if (!port.arm(station,scanLink.vdevMac,now)) {
            cancelJoin(now,2);
            return 0;
        }
        attachedPeer=true;
    }
    if (attachedPeer && station.vdevUp && !dp.txReady) {
        const auto *peer=httPeerMapOf(scanRx,station.options.vdevId,station.bssid);
        dpTxSetupPeer(dp,gChipIo,station.options.vdevId,kDpPdevSingle,peer);
    }
    return 0;
}

void publishPeer(uint64_t now) {
    if (radioOnline && now<nextSnapshot) return;
    const auto a=policy::snapshot(station);
    if (!a.authorized) return;
    nextSnapshot=now+1000;
    IOLockLock(stationLock);
    if (radioOnline) apple.update(joinSerial,a);
    else apple.finish(joinSerial,a,1);
    const bool ok=apple.authorized(joinSerial);
    const bool announce=ok && !radioOnline;
    if (announce) { txSerial=joinSerial; radioOnline=true; }
    IOLockUnlock(stationLock);
    if (!ok) { cancelJoin(now,2); return; }
    if (announce) {
        // DLIL can retain a previous service's address across a new join.
        // Observe the sequence before link-up, which can configure en0
        // synchronously. Never carry the previous peer's ready bit forward.
        addressBaseline=erhai_wifi_net_ipv4();
        connectedAt=now;
        publish(Assoc,1);
        publish(Level,8);
        erhai_wifi_net_link(true,uint64_t(a.rate)*1000000u);
    }
}

__attribute__((noinline)) void deliver(DpRxKind kind,const DpRxMeta &meta,
                                       const uint8_t *frame,uint32_t length) {
    if (!attachedPeer || !frame || length<14 || length>kDpFrameMax) return;
    if (!dpAllowEn0Frame(kind,meta,true,station.rsn,station.bssid,scanLink.vdevMac,true)) return;
    if (kind==kDpRxEapol) {
        port.eapol(frame,length,scanLink.vdevMac);
        return;
    }
    if (!radioOnline || !station.authorized || kind!=kDpRxEthernet) return;
    IOLockLock(stationLock);
    const bool open=txSerial==joinSerial && apple.authorized(joinSerial);
    IOLockUnlock(stationLock);
    if (open) { increment(Received); erhai_wifi_net_input(frame,length); }
}

__attribute__((noinline)) void transportTurn(uint64_t now) {
    dpPollEx(dp,gChipIo,deliver,false);
    if (!attachedPeer || stopping || !dp.txReady) return;
    const bool ok=port.drive(station,scanLink.vdevMac,now,
        [](const uint8_t *f,uint32_t n) {
            if (!dpStageTx(dp,f,n)) return false;
            dpFlushTx(dp,gChipIo);
            return true;
        },
        [](const uint8_t *m,uint32_t n){return linkSendWmi(scanLink,m,n);});
    publish(EapRx,int(port.received));
    publish(EapTx,int(port.sent));
    publish(Installed,int(port.keys.installed));
    if (!ok) { cancelJoin(now,port.failed?21:2); return; }
    publishPeer(now);
    if (!radioOnline) return;
    if (now>=checkAddressAt) {
        checkAddressAt=now+2000;
        // SIOCSIFADDR is also used for removals and alias changes. Require
        // both a new notification and a stable, usable AF_INET snapshot.
        // This governs scan coalescing only. Never block DHCP or static IP.
        const uint32_t sample=erhai_wifi_net_ipv4();
        const bool ready=sample!=addressBaseline && erhai_wifi_net_configured() &&
                         sample==erhai_wifi_net_ipv4();
        __atomic_store_n(&ipReady,unsigned(ready),__ATOMIC_RELEASE);
    }
    unsigned n=0;
    IOLockLock(stationLock);
    while (n<32 && txSerial==joinSerial) {
        const NetFrame *f=netQueuePeek(outbound);
        if (!f || !dpStageTx(dp,f->bytes,f->length)) break;
        ++n;
        netQueuePop(outbound,true);
    }
    IOLockUnlock(stationLock);
    if (n) { dpFlushTx(dp,gChipIo); increment(Transmitted,n); }
}

__attribute__((noinline)) int serveStation() {
    if (!wmiMacUsable(scanLink.vdevMac)) return -620;
    if (!netStarted) {
        stationLock=IOLockAlloc();
        if (!stationLock) return -621;
        outbound.slot=pendingFrames;
        outbound.slots=sizeof pendingFrames/sizeof *pendingFrames;
        apple.init(scanLink.vdevMac);
        int error=erhai_wifi_net_start(scanLink.vdevMac);
        publish(IfError,error);
        if (error) return -622;
        netStarted=true;
        publish(Attached,1);
    }
    netKeysRadioReset(port.keys); // only reached after the firmware was loaded
    scanLink.hook=stationEvent;
    scanLink.hookCtx=nullptr;
    supplyScan(true);
    publish(Finished,1);
    const uint64_t setupUntil=nowMs()+2000;
    for (;;) {
        IOLockLock(stationLock);
        // Compare the receipt's deadline with a timestamp taken after
        // any SET10 that acquired this lock first.
        const uint64_t now=nowMs();
        apple.tick(now);
        bool leave=apple.takeDisconnect();
        const bool powered=apple.power;
        if (powered && !scanRequested && apple.takeScan(scanClockNs())) {
            scanRequested=true;
            scanLimit=now+2000;
        }
        IOLockUnlock(stationLock);
        if (leave || !powered) cancelJoin(now,2);
        events();
        if (!powered && !joinSerial) break;
        bool fatal=false;
        pump(fatal);
        if (fatal || mhiHealth(gMhiIo,gBoot.bhi).gone) {
            captureCrash(80);
            return -623;
        }
        if (linkRun(scanLink,now)!=kLinkHandOff) return -624;
        if (httSelection<kRxRadios) {
            if (now>setupUntil) return -625;
            uint8_t msg[kHttRxSelectionWords*4];
            const auto n=httBuildRxSelection(msg,sizeof msg,httSelection);
            const int sent=n?linkSendHtt(scanLink,msg,n):-1;
            if (sent<0) return -626;
            if (sent==1) ++httSelection;
        } else if (powered) {
            if (!joinSerial && !refresh.active) beginJoin(now);
            scanTurn(now);
        }
        if (const int rc=advanceJoin(now)) return rc;
        transportTurn(now);
        events();
        if (port.keys.completionUncertain) return -716;
        sleepStation(stopping || (joinSerial && !radioOnline) || refresh.active ||
                     httSelection<kRxRadios ? 2 : radioOnline ? 4 : 12);
    }
    if (refresh.active) {
        WmiWriter w;
        const auto n=wmiBuildStopScan(w,wmiScratch,sizeof wmiScratch,refresh.request);
        if(n) (void)linkSendWmi(scanLink,wmiScratch,n);
    }
    const uint64_t end=nowMs()+800;
    while (!linkStopRequest(scanLink,nowMs())) {
        if (nowMs()>=end) return -627;
        IOSleep(5);
    }
    linkDisable(scanLink);
    return 0;
}

void stationDown(bool retryAllowed=false) {
    if (!netStarted) return;
    closePort(2);
    if (scanRequested) supplyScan(false);
    IOLockLock(stationLock);
    if (retryAllowed) apple.radioDown(true);
    else apple.radioDown();
    IOLockUnlock(stationLock);
    events();
    joinSerial=0;
    stopping=false;
    refresh={};
    httSelection=0;
    bzero(networks,sizeof networks);
    bzero(pendingFrames,sizeof pendingFrames);
    bzero(wmiScratch,sizeof wmiScratch);
    renew(station);
}
