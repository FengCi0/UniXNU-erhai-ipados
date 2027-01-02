// SPDX-License-Identifier: BSD-2-Clause-Patent
// One OPD2413 hardware owner. Level 6 parks after a passive survey.
// Level 8 hands the running station to en0 only after that survey succeeds.
namespace policy = sm8750wifi::erhai;
enum Metric { Level, LinkUp, Mission, Qmi, Wmi, Count, Overflow, LastResult, Files, OdmFiles, Off, Finished, Channel, MhiReportedState, ChannelStatus, RxPosted, ExecEnv, Doorbells, Dropped,
              Attached, IfError, Joins, StaPhase, JoinError, Assoc, EapRx, EapTx, Installed,
              Scans, Received, Transmitted, EventErrors, Metrics };
uint32_t counters[Metrics];
uint32_t appleDiag[29];
uint32_t once;
void publish(Metric m,int v) { __atomic_store_n(counters+m,uint32_t(v),__ATOMIC_RELEASE); }
unsigned metric(Metric m) { return __atomic_load_n(counters+m,__ATOMIC_ACQUIRE); }
void publishAppleDiag(const policy::AppleDiag &d) {
    const uint32_t v[]={
        d.getTotal,d.getErrors,d.setTotal,d.setErrors,
        uint32_t(d.lastGetErrType),uint32_t(d.lastGetErr),
        uint32_t(d.lastSetType),uint32_t(d.lastSetErr),
        d.joinCalls,d.joinErrors,
        d.lastJoinLen,d.lastJoinHdr0,d.lastJoinHdr4,d.lastJoinHdr8,d.lastJoinHdrC,
        d.lastJoinKeyLen,d.lastJoinCipher,uint32_t(d.lastJoinErr),
        d.cachedRequests,d.liveRequests,d.namedRequests,d.namedMatches,
        d.beaconWalks,d.expiredWalks,d.emptyWalks,
        d.cachedArmed,d.cachedConfirmed,d.cachedNotified,d.cachedCancelled,
    };
    static_assert(sizeof v==sizeof appleDiag);
    for (unsigned i=0;i<sizeof v/sizeof v[0];++i) __atomic_store_n(appleDiag+i,v[i],__ATOMIC_RELAXED);
}
uint32_t loadAppleDiag(unsigned i) { return __atomic_load_n(appleDiag+i,__ATOMIC_RELAXED); }
PowerState powerState;
LinkState pci;
Ce scanCe;
HttRx scanRx;
Link scanLink;
policy::PassiveCount heard;
bool pciAttempted;
void increment(Metric m,unsigned delta=1) { __atomic_fetch_add(counters+m,delta,__ATOMIC_RELAXED); }
#include "ErhaiStation.inc"

int verifyFiles() {
    // NativeUfs may still be publishing its GPT. No rail or PCIe lock
    // is held while sleeping, reading FAT or hashing firmware.
    const uint64_t until=nowMs()+30000;
    int rc;
    while ((rc=sm8750_wifi_firmware_open(nullptr))==Sm8750WifiFwNotReady && nowMs()<until)
        IOSleep(250);
    if (rc) return rc;
    rc=gImages.load([](uint32_t size){return static_cast<uint8_t *>(IOMallocData(size));},
                    erhai_wifi_odm_firmware);
    sm8750_wifi_firmware_close();
    publish(Files,int(gImages.verified));
    publish(OdmFiles,int(gImages.odmUsed));
    return rc;
}

int powerRadio(const Options &opt) {
    if (!sm8750_wcn_kernel_mutex(&gWcn)) return -201;
    auto &rails=gWcn.rails;
    if (sm8750_wcn_pmu_lock(&rails,1)) return -202;
    reportPmic();
    for(unsigned i=0;i<kRailCount;++i) {
        powerState.rails[i].ppid=gRailPpid[i];
        powerState.rails[i].address=gRailAddress[i];
    }
    rails.retained_vote_fields=&gAppliedPmuFields;
    const int rc=policy::railsAndPins(rails,powerState,gHw,opt);
    gChipHeld=(sm8750_wcn_rails_owners(&rails)&SM8750_WCN_WLAN)!=0;
    sm8750_wcn_pmu_lock(&rails,0);
    return rc;
}

__attribute__((noinline)) int passiveScan() {
    if (!cePlan(scanCe,gArena,kCePipeMaskWithHtt) || !httPlan(scanRx,gArena,stationMode)) return -601;
    httFill(scanRx);
    if (stationMode) {
        if (int rc=prepareStation()) return rc;
    }
    ceProgram(scanCe,gChipIo);
    for(unsigned i=0;i<kCeHostPipeCount;++i) cePostRx(scanCe,gChipIo,i);
    auto opts=policy::passiveOptions(scanRx);
    if (stationMode) {
        scanLink.scan.entries=networks;
        scanLink.scan.capacity=kScanEntriesMax;
        opts.handOff=true;
        opts.ownMacSet=true;
        opts.ownMacFrom="boot-local";
        __builtin_memcpy(opts.ownMac,stationMac,6);
    } else heard.attach(scanLink);
    linkBegin(scanLink,scanCe,gChipIo,opts,nowMs());
    int step=scanLink.step;
    while(step!=kLinkDone && step!=kLinkStopped && step!=kLinkHandOff) {
        if(levelLate() || mhiHealth(gMhiIo,gBoot.bhi).dead()) {
            captureCrash(60);
            return -602;
        }
        step=linkRun(scanLink,nowMs());
        if (stationMode) dpPoll(dp,gChipIo,[](uint32_t,const uint8_t *,uint32_t,uint32_t){});
        if (step!=kLinkDone && step!=kLinkStopped) IOSleep(2);
    }
    if (step!=(stationMode?kLinkHandOff:kLinkDone) || !scanLink.scanStarted || !scanLink.scanCompleted ||
        scanLink.scanTimedOut || scanLink.scanReason!=kWmiScanReasonCompleted ||
        scanLink.deleted==stationMode || scanLink.round!=0) return -603;
    if (stationMode) {
        publish(Wmi,1);
        return serveStation();
    }
    // Wait for firmware to take the final delete before disabling DMA rings.
    const uint64_t until=nowMs()+1000;
    while (!linkStopRequest(scanLink,nowMs())) {
        if (nowMs()>=until) return -604;
        IOSleep(5);
    }
    linkDisable(scanLink);
    publish(Count,int(heard.count));
    publish(Overflow,heard.full);
    publish(Wmi,1);
    return 0;
}

__attribute__((noinline)) int runOnce(const Options &opt) {
    publish(Level,1);
    static Survey surveyState;
    surveyClocks(surveyState,load,false);
    surveyPins(surveyState,load);
    reportCmdDb();
    const int files=verifyFiles();
    if (files) return files;
    if (!policy::uniqueRails(gRailAddress) || !policy::separateBcm(gRailAddress,gNoc.address)) return -101;
    if (!mapWindows() || !mapRsc() || gMapFailures) return -102;
    publish(Level,2);
    int rc=powerRadio(opt);
    if (rc) return rc;
    publish(Level,3);
    // Install translated stream 0x1401 before PCI bus mastering.
    // Never install the macOS bypass bank, even briefly.
    if (!windowReady) {
        if (!dmaWindow() || !iovaWindow()) return -301;
        windowReady=true;
    }
    nocVote(true);
    if (!gNoc.voted) return -302;
    pciAttempted=true;
    rc=linkUp(pci,powerState,gHw,opt);
    if (rc || !idIsEndpoint(pci.endpointId)) return rc?rc:-303;
    publish(LinkUp,1);
    publish(Level,4);
    levelBegin(4,gArgs.deadlineMs);
    if ((rc=level4(pci,powerState,opt))) return rc;
    publish(Mission,1);
    publish(Level,5);
    levelBegin(5,gArgs.deadlineMs);
    rc=level5(powerState,opt);
    publish(Channel,int(gStartup.channel));
    publish(MhiReportedState,int(gStartup.state));
    publish(ChannelStatus,int(gStartup.completion));
    publish(RxPosted,int(gStartup.posted));
    publish(ExecEnv,int(gStartup.ee));
    publish(Doorbells,int(gStartup.rings));
    publish(Dropped,int(gIpcr.dropped));
    if (rc) return rc;
    // The firmware-verified copies were only needed by BHI and WLFW.
    gImages.release([](uint8_t *p,uint32_t bytes){IOFreeData(p,bytes);});
    publish(Qmi,1);
    publish(Level,6);
    levelBegin(6,gArgs.deadlineMs);
    return passiveScan();
}

// Under vmm-present=1, MobileGestalt reads /chosen/mac-address-wifi0 for both
// the wifi capability (Settings -> Wi-Fi row and join sheet) and WifiAddressData
// (wifid private address derivation). Publish synchronously in sheng_wifi_probe()
// before PID 1 unlinks the MobileGestalt cache and launches userspace.
void publishDeviceTreeMac() {
    IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
    OSData *existing=chosen ? OSDynamicCast(OSData,chosen->getProperty("mac-address-wifi0")) : nullptr;
    OSData *chipId=chosen ? OSDynamicCast(OSData,chosen->getProperty("unique-chip-id")) : nullptr;
    const auto *existingBytes=existing ? static_cast<const uint8_t *>(existing->getBytesNoCopy()) : nullptr;
    const uint32_t existingLen=existing ? existing->getLength() : 0u;
    const auto *chipBytes=chipId ? static_cast<const uint8_t *>(chipId->getBytesNoCopy()) : nullptr;
    const uint32_t chipLen=chipId ? chipId->getLength() : 0u;
    const bool hadValidChosen=existingBytes && existingLen==6u && wmiMacUsable(existingBytes);
    if (!policy::resolveStationMac(existingBytes,existingLen,chipBytes,chipLen,stationMac)) {
        read_random(stationMac,sizeof stationMac);
        stationMac[0]=uint8_t((stationMac[0]&0xfcu)|2u);
    }
    if (chosen && !hadValidChosen) {
        if (OSData *macData=OSData::withBytes(stationMac,sizeof stationMac)) {
            chosen->setProperty("mac-address-wifi0",macData);
            macData->release();
        }
    }
    OSSafeReleaseNULL(chosen);
    if (IORegistryEntry *wlan=IORegistryEntry::fromPath("/arm-io/wlan",gIODTPlane)) {
        OSData *local=OSDynamicCast(OSData,wlan->getProperty("local-mac-address"));
        const auto *localBytes=local ? static_cast<const uint8_t *>(local->getBytesNoCopy()) : nullptr;
        if (!localBytes || local->getLength()!=6u || !wmiMacUsable(localBytes)) {
            if (OSData *macData=OSData::withBytes(stationMac,sizeof stationMac)) {
                wlan->setProperty("local-mac-address",macData);
                macData->release();
            }
        }
        wlan->release();
    }
}

void scanWorker(void *,wait_result_t) {
    if (stationMode && !wmiMacUsable(stationMac)) {
        // Fallback only if sheng_wifi_probe() ran before IODeviceTree was ready.
        read_random(stationMac,sizeof stationMac);
        stationMac[0]=uint8_t((stationMac[0]&0xfcu)|2u);
    }
    gArgs.level=stationMode?8:6;
    gArgs.gen=kDefaultGen;
    gArgs.physeq=gArgs.rcg=gArgs.smmu=gArgs.iova=gArgs.mode=1;
    gArgs.noc=gArgs.socreset=gArgs.msi=gArgs.wake=gArgs.rddm=1;
    gArgs.dmaMib=kDmaWindowBytesL5>>20;
    gArgs.fwTimeoutMs=20000;
    gArgs.qmiTimeoutMs=kWlfwTimeoutMs;
    gArgs.deadlineMs=60000;
    const Options opt=options();
    for (;;) {
        int rc=-100;
        if (mapWindow(gWin[kWinTlmm])) {
            safeOff(gHw,powerState,opt);
            if (wifiOffPins(gHw)) rc=runOnce(opt);
            // Applies on all exits, including success. Only the numeric
            // completion survives. Never withdraw a regulator enable vote.
            safeOff(gHw,powerState,opt);
            const bool parked=wifiOffPins(gHw);
            publish(Off,parked);
            if (!parked) rc=-701;
            if (gChipHeld) { wcnPut(); gChipHeld=false; }
            if (pciAttempted) {
                const auto down=pciePowerDown(gHw);
                if ((!rc || rc==-716) && (!down.ok() || gNoc.voted)) rc=-702;
            } else nocVote(false);
            // The translation stays pinned until reset. After the hardware
            // is parked, discard any firmware and RX data still in the arena.
            if (parked && gArena.va) bzero(gArena.va,size_t(gArena.bytes));
            unmapWindows();
        }
        gImages.release([](uint8_t *p,uint32_t bytes){IOFreeData(p,bytes);});
        unmapAll();
        bzero(&heard,sizeof heard);
        bzero(&scanLink,sizeof scanLink);
        publish(LastResult,rc);
        publish(Finished,1);
        if (stationMode) stationDown(rc==0);
        // An uncertain, in-flight key install requires a full hardware
        // shutdown before the next association. Wait for explicit OFF/ON.
        if (!stationMode || !netStarted || (rc && rc!=-716)) break;
        if (rc==-716) {
            while (desiredPower()) {
                events();
                sleepStation(1000);
            }
            IOLockLock(stationLock);
            apple.allowRestartAfterOff();
            IOLockUnlock(stationLock);
        }
        publish(Level,0);
        while (!desiredPower()) {
            events();
            sleepStation(1000);
        }
        // Explicit user power cycle only. Never retry a failed ladder.
        // Reuse the pinned DMA area and the original SMMU mappings.
        for(unsigned m=Level;m<=Dropped;m++) publish(Metric(m),0);
        gLevelDeadline=0;
        gArena.used=gArena.allocations=gArena.failures=0;
        gChipDead=gIpcrPlanned=pciAttempted=false;
        gRddmArmed=gCrashReported=false;
        gLinkState=nullptr;
        __atomic_store_n(&gCrash.recorded,0u,__ATOMIC_RELEASE);
        renew(gCrash);
        renew(gRddm);
        renew(gMsi);
        renew(gIpcr);
        renew(gContexts);
        renew(gBoot);
        renew(gClient);
        renew(gStartup);
        renew(gRouter);
        renew(scanCe);
        renew(scanRx);
        renew(scanLink);
        renew(powerState);
        renew(pci);
    }
    thread_terminate(current_thread());
}
} // namespace

extern "C" void wifi_static_init(void) __asm__("__GLOBAL__sub_I_Sm8750Wifi.cpp");
extern "C" void sheng_wifi_probe(void) {
    unsigned level=0;
    if (!PE_parse_boot_argn("wifi",&level,sizeof level) || (level!=6 && level!=8) ||
        __atomic_exchange_n(&once,1u,__ATOMIC_ACQ_REL)) return;
    wifi_static_init();
    stationMode=level==8;
    if (stationMode) publishDeviceTreeMac();
    thread_t t=nullptr;
    if (kernel_thread_start(scanWorker,nullptr,&t)==KERN_SUCCESS) thread_deallocate(t);
    else { publish(LastResult,-99); publish(Finished,1); }
}

extern "C" int erhai_wifi_snapshot(char *dst,unsigned bytes) {
    if (!dst || bytes<448 || !__atomic_load_n(&once,__ATOMIC_ACQUIRE)) return 0;
    const unsigned done=metric(Finished);
    const int n=snprintf(dst,bytes,
        "[wifi] stage=%u link=%u mhi=%u qmi=%u wmi=%u scan_count=%u err=%d fw=%02x off=%u done=%u full=%u odm=%02x "
        "ch=%u mstate=%u cc=%u posted=%u ee=%u rings=%u drop=%u en0=%u iferr=%d scans=%u joins=%u sta=%u jerr=%d assoc=%u "
        "eapol=%u/%u installs=%u rx=%u tx=%u ipv4=%u ev_err=%u\n",
        metric(Level),metric(LinkUp),metric(Mission),metric(Qmi),metric(Wmi),metric(Count),
        int(metric(LastResult)),metric(Files),metric(Off),done,metric(Overflow),metric(OdmFiles),
        metric(Channel),metric(MhiReportedState),metric(ChannelStatus),metric(RxPosted),
        metric(ExecEnv),metric(Doorbells),metric(Dropped),
        metric(Attached),int(metric(IfError)),metric(Scans),metric(Joins),metric(StaPhase),int(metric(JoinError)),metric(Assoc),
        metric(EapRx),metric(EapTx),metric(Installed),metric(Received),metric(Transmitted),erhai_wifi_net_ipv4(),metric(EventErrors));
    if (n<=0 || unsigned(n)>=bytes) return 0;
    int total=n;
    if (stationMode) {
        const int a=snprintf(dst+total,bytes-unsigned(total),
            "[wifi-a80211] get=%u/%u set=%u/%u eperm=%u lget=%d:%d lset=%d:%d jreq=%u/%u "
            "jhdr=%u:%x:%x:%x:%x:%u:%u:%d v4ready=%u scan_req=%u/%u named=%u/%u walks=%u/%u/%u held=%u/%u/%u/%u\n",
            loadAppleDiag(0),loadAppleDiag(1),loadAppleDiag(2),loadAppleDiag(3),erhai_wifi_net_eperm(),
            int(loadAppleDiag(4)),int(loadAppleDiag(5)),int(loadAppleDiag(6)),int(loadAppleDiag(7)),
            loadAppleDiag(8),loadAppleDiag(9),loadAppleDiag(10),loadAppleDiag(11),loadAppleDiag(12),
            loadAppleDiag(13),loadAppleDiag(14),loadAppleDiag(15),loadAppleDiag(16),int(loadAppleDiag(17)),
            __atomic_load_n(&ipReady,__ATOMIC_ACQUIRE),loadAppleDiag(18),loadAppleDiag(19),
            loadAppleDiag(20),loadAppleDiag(21),loadAppleDiag(22),loadAppleDiag(23),loadAppleDiag(24),
            loadAppleDiag(25),loadAppleDiag(26),loadAppleDiag(27),loadAppleDiag(28));
        if (a>0 && unsigned(total+a)<bytes) total+=a;
    }
    const int extra=policy::formatWifiCrash(gCrash,dst+total,bytes-unsigned(total));
    return extra>0 && unsigned(total+extra)<bytes ? total+extra : total;
}

extern "C" int erhai_wifi_apple_request(bool set,int32_t type,int32_t *value,uint8_t *buffer,uint32_t *length) {
    return requestApple(set,type,value,buffer,length);
}
extern "C" int erhai_wifi_tx(const uint8_t *frame,uint32_t length) {
    return queueEthernet(frame,length);
}
