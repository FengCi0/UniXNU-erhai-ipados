// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic radio and DHCP peer around the actual OPD2413 iPadOS callbacks.
// Production code is extracted verbatim from the source tree by the test.
#include "ifnet-model.inc"
#include "air.inc"
#include "peer.inc"

namespace owner {
#include "metrics.inc"
static Model m;
static Link scanLink;
static Sta &station=m.sta;
static HttRx &scanRx=m.htt;
static StaEnv environment;
static StaDma reorders[2];
static IOLock ownerLock;
static IOLock *stationLock=&ownerLock;
static policy::Apple apple;
static policy::Port port;
static policy::Refresh refresh;
static bool netStarted=true;
static unsigned httSelection;
static ScanEntry networks[kScanEntriesMax];
static uint8_t wmiScratch[1536];
static NetFrame pendingFrames[128];
static NetQueue outbound{pendingFrames,128};
static bool radioOnline,attachedPeer,scanRequested,stopping,wakeStation;
static uint32_t txSerial,joinSerial,ipReady,addressBaseline,reoqIndex;
static uint64_t scanLimit,lastScan,nextSnapshot,stopLimit,checkAddressAt,connectedAt;
static uint64_t nowMs() { return m.now; }
static uint64_t sleepNs;
static uint64_t scanClockNs() { return m.now*1000000ull+sleepNs; }
static unsigned scanStarts,scanStops;
static uint64_t callerThread=1;
static const char *callerProcess="other";
static uint64_t current_thread() { return callerThread; }
static uint64_t thread_tid(uint64_t t) { return t; }
static void proc_selfname(char *out,int capacity) {
    assert(!ownerLock.held && strlen(callerProcess)<size_t(capacity));
    memcpy(out,callerProcess,strlen(callerProcess)+1);
}
static void IOLockWakeup(IOLock *l,bool *b,bool single) {
    assert(l==stationLock && l->held && *b && single);
}
struct SimIo {};
struct SimDp { bool txReady; };
static SimIo gChipIo;
static SimDp dp;
static std::vector<Bytes> wirelessOut,commands;
static unsigned blockTx;
static void dpTxStop(SimDp &d){d.txReady=false;}
template<class P> static void dpTxSetupPeer(SimDp &d,SimIo &,uint32_t id,uint32_t,P peer) {
    assert(id==0 && peer); d.txReady=true;
}
static bool dpStageTx(SimDp &d,const uint8_t *f,uint32_t n) {
    assert(d.txReady && f && n>=14);
    if(blockTx){--blockTx;return false;}
    wirelessOut.emplace_back(f,f+n);
    return true;
}
static void dpFlushTx(SimDp &,SimIo &) {}
template<class F>static void dpPollEx(SimDp &,SimIo &,F,bool) {}
static int mockSend(Link &,const uint8_t *p,unsigned length) {
    if ((wmiGet(p,0)&kWmiCmdIdMask)==kWmiCmdStopScan) {
        ++scanStops;
        return 1;
    }
    if((wmiGet(p,0)&kWmiCmdIdMask)==kWmiCmdVdevInstallKey){
        commands.emplace_back(p,p+length);
        return 1;
    }
    if ((wmiGet(p,0)&kWmiCmdIdMask)==kWmiCmdStartScan && refresh.active) {
        ++scanStarts;
        uint32_t size=0;
        const auto *cmd=wmiFind(p+4,length-4,kWmiTagStartScanCmd,&size);
        assert(cmd && size==kWmiStartScanWords*4);
        assert((wmiGet(cmd,14)&kWmiScanFlagPassive)!=0 &&
               wmiGet(cmd,0)==refresh.request.scanId && !wmiGet(cmd,18));
        m.event(50,kWmiEvtScan,Model::fixed(kWmiTagScanEvent,
          {kWmiScanEvCompleted,0,0,kWmiScanRequestorId,wmiGet(cmd,0),0}));
        return 1;
    }
    m.onCommand(p,length);
    return 1;
}

#define linkSendWmi mockSend
#include "worker.inc"
#undef linkSendWmi

static int healthAfterData() {
#include "uncertain.inc"
    return 0;
}
static void stepHardware(unsigned ms=2,bool keyTimeout=false) {
    m.now+=ms;
    apple.tick(m.now);
    if(apple.takeDisconnect()) cancelJoin(m.now,2);
    if(apple.power && !scanRequested && apple.takeScan(scanClockNs())) {
        scanRequested=true;scanLimit=m.now+2000;
    }
    events();
    for(size_t i=0;i<m.pending.size();){
        if(m.pending[i].at>m.now){++i;continue;}
        Model::Pending p=m.pending[i];
        m.pending.erase(m.pending.begin()+long(i));
        if(p.htt)httReceive(scanRx,p.payload.data(),uint32_t(p.payload.size()));
        else (void)stationEvent(nullptr,p.id,p.payload.data(),uint32_t(p.payload.size()),m.now);
    }
    if(!joinSerial && !refresh.active)beginJoin(m.now);
    scanTurn(m.now);
    assert(!advanceJoin(m.now));
    transportTurn(m.now);
    events();
    assert(healthAfterData()==(keyTimeout?-716:0));
    if(keyTimeout)stationDown();
    assert(!ownerLock.held&&!lock.held&&failures==0);
}
static void complete(unsigned idx) {
    uint8_t event[28]{};
    WmiWriter w{event,sizeof event,0,false};
    auto payload=wmiStruct(w,kWmiTagVdevInstallKeyCompleteEvent,6);
    assert(payload && wmiEnd(w)==sizeof event);
    wmiPut(payload,0,station.options.vdevId);
    memcpy(payload+4,aa.data(),6);
    wmiPut(payload,3,idx);
    wmiPut(payload,4,idx?kWmiKeyGroup:kWmiKeyPairwise);
    assert(stationEvent(nullptr,kWmiEvtVdevInstallKeyComplete,event,sizeof event,m.now));
}
static DpRxMeta ingress(const uint8_t *f,bool encrypted) {
    DpRxMeta md{};
    md.fromDs=md.addrValid=true;md.mcbc=f[0]&1;md.encrypted=encrypted;
    memcpy(md.addr1,f,6);memcpy(md.addr2,aa.data(),6);
    return md;
}
static void injectKey(const Bytes &pdu) {
    Bytes eth=spa;
    append(eth,aa);append(eth,{0x88,0x8e});append(eth,pdu);
    deliver(kDpRxEapol,ingress(eth.data(),false),eth.data(),unsigned(eth.size()));
}
static void boot(bool protect,bool five){
    assert(!joinSerial&&!radioOnline&&!txSerial&&!ownerLock.held&&!heldMbuf);
    m.~Model();new(&m) Model{};
    sleepNs=0;
    m.begin(fastOptions(),false);
    environment=station.env;
    reorders[0]=reorders[1]=environment.reoq;
    renew(station);
    renew(scanLink);
    memcpy(scanLink.vdevMac,kOwn,6);
    scanLink.options.vdevId=0;
    scanLink.request.channelCount=1;
    scanLink.request.channels[0]=five?5200:2437;
    scanLink.reg.seen=true;
    scanLink.reg.ruleCount=2;
    scanLink.reg.rule[0]=RegRule{2402,2482,40,20,0};
    scanLink.reg.rule[1]=RegRule{5170,5250,80,23,0};
    chanListBuild(scanLink.chanList,scanLink.reg,true);
    memcpy(spa.data(),kOwn,6);memcpy(aa.data(),five?kAp5:kAp24,6);
    addToList(m.list,beacon(aa.data(),fixtureNetwork,sizeof fixtureNetwork,protect,five,
        kDot11CapEss|(protect?kDot11CapPrivacy:0),
        Bytes(apRsn.begin()+2,apRsn.end())),five?5200:2437,-57);
    assert(m.list.count==1);
    const uint8_t other[]={'l','a','b'};
    addToList(m.list,beacon(kOther,other,sizeof other,false,false,kDot11CapEss),2437,-60);
    assert(m.list.count==2);
    scanLink.scan=static_cast<ScanList&>(m.list);
    apple.init(kOwn);apple.tick(m.now);
    netKeysRadioReset(port.keys);
    supplyScan(true);
    firstByte=secondByte=0;
    commands.clear();wirelessOut.clear();blockTx=0;
}
} // namespace owner

extern "C" int erhai_wifi_tx(const uint8_t *p,uint32_t n){
    return owner::queueEthernet(p,n);
}
extern "C" int erhai_wifi_apple_request(bool set,int32_t type,int32_t *v,uint8_t *buf,uint32_t *len){
    return owner::requestApple(set,type,v,buf,len);
}
static int query(bool set,int type,void *buf,unsigned len,int *value=nullptr) {
    Request q{"en0",type,0,len,0,reinterpret_cast<user_addr_t>(buf)};
    int err=control(&en,set?kSet:kGet,&q);
    if(!err&&value)*value=q.value;
    assert(!owner::ownerLock.held && allocs==frees);
    return err;
}
static int outcome(){
    int n=0;
    assert(!query(false,a80211::kAssociateResult,nullptr,0,&n));
    return n;
}
static const uint8_t *dev=spa.data(),*ap=aa.data();
static const uint8_t multi[6]={255,255,255,255,255,255};
static const uint8_t ip[4]={192,0,2,2}, gw[4]={192,0,2,1}, any[4]={0}, all[4]={255,255,255,255};
static void be16(uint8_t *dst,unsigned value){dst[0]=uint8_t(value>>8);dst[1]=uint8_t(value);}
static uint16_t checksum(const uint8_t *bytes,unsigned n){
    unsigned value=0;
    for(unsigned i=0;i<n;i+=2)value+=unsigned(bytes[i])<<8|(i+1<n?bytes[i+1]:0);
    while(value>>16)value=(value&65535)+(value>>16);
    return uint16_t(~value);
}
static unsigned startframe(bool down,bool group,unsigned port,unsigned sz){
    memset(frame,0,sizeof(frame));
    memcpy(frame,group?multi:down?dev:ap,6);memcpy(frame+6,down?ap:dev,6);be16(frame+12,port?0x800:0x806);
    if(!port)return 42;
    uint8_t *v=frame+14;
    v[0]=0x45;be16(v+2,sz+28);v[8]=64;v[9]=17;
    bool lease=port==67;
    memcpy(v+12,down?gw:lease?any:ip,4);memcpy(v+16,group?all:down?ip:gw,4);
    be16(v+10,checksum(v,20));assert(checksum(v,20)==0);
    unsigned c=lease?68:49200;
    be16(v+20,down?port:c);be16(v+22,down?c:port);be16(v+24,sz+8);
    return sz+42;
}
static unsigned leaseframe(unsigned kind,bool group){
    bool down=(kind==2||kind==5);
    unsigned n=startframe(down,group,67,300);
    uint8_t *q=frame+42;
    q[0]=down?2:1;q[1]=1;q[2]=6;q[4]=0x31;q[7]=0x84;
    if(group)q[10]=128;
    if(down){memcpy(q+16,ip,4);memcpy(q+20,gw,4);}
    memcpy(q+28,dev,6);
    q[236]=99;q[237]=130;q[238]=83;q[239]=99;
    q[240]=53;q[241]=1;q[242]=uint8_t(kind);unsigned off=243;
    auto opt=[&](unsigned tag,const uint8_t *v){
        q[off++]=uint8_t(tag);q[off++]=4;memcpy(q+off,v,4);off+=4;
    };
    if(down||kind==3)opt(54,gw);
    if(kind==3)opt(50,ip);
    if(down){
        uint8_t life[4]={0,0,7,8},mask[4]={255,255,255,0};
        opt(51,life);opt(1,mask);opt(3,gw);opt(6,gw);
    }
    q[off]=255;return n;
}
static unsigned arpframe(bool down){
    unsigned n=startframe(down,!down,0,0);uint8_t *q=frame+14;
    be16(q,1);be16(q+2,0x800);q[4]=6;q[5]=4;be16(q+6,down?2:1);
    memcpy(q+8,down?ap:dev,6);memcpy(q+14,down?gw:ip,4);
    if(down)memcpy(q+18,dev,6);
    memcpy(q+24,down?ip:gw,4);return n;
}
static unsigned dnsframe(bool down){
    const uint8_t question[]={1,'a',4,'t','e','s','t',0,0,1,0,1};
    const uint8_t answer[]={0xc0,0x0c,0,1,0,1,0,0,0,60,0,4,192,0,2,80};
    unsigned n=startframe(down,false,53,12+sizeof(question)+(down?sizeof(answer):0));
    uint8_t *q=frame+42;be16(q,0x142);be16(q+2,down?0x8180:0x0100);q[5]=1;
    memcpy(q+12,question,sizeof question);
    if(down){q[7]=1;memcpy(q+12+sizeof question,answer,sizeof answer);}
    return n;
}

static void sendFromHost(unsigned n,unsigned split,bool live=true) {
    auto *m=new pkt{};++heldMbuf;
    m->size=n;m->start=m->bytes;m->len=split;assert(split>0 && split<n);
    m->next=new pkt{};++heldMbuf;m->next->len=n-split;m->next->start=m->next->bytes;
    memcpy(m->start,frame,split);memcpy(m->next->start,frame+split,n-split);
    const auto count=outTap;
    const int err=transmit(&en,m);
    assert(!heldMbuf && err==(live?0:ENETDOWN) && outTap==count+live);
    if(live) {
        assert(netQueueCount(owner::outbound)==1);
        auto pos=owner::wirelessOut.size();
        owner::stepHardware();
        assert(owner::wirelessOut.size()==pos+1 && owner::wirelessOut.back()==Bytes(frame,frame+n));
    }
    assert(!netQueueCount(owner::outbound));
}
static void fromAccessPoint(unsigned n,bool rsn,bool live=true){
    const unsigned tapped=inTap;
    const unsigned input=ifInput;
    auto md=owner::ingress(frame,rsn);
    if(rsn){md.encrypted=false;owner::deliver(kDpRxEthernet,md,frame,n);md.encrypted=true;}
    md.addr2[4]^=1;owner::deliver(kDpRxEthernet,md,frame,n);md.addr2[4]^=1;
    assert(tapped==inTap && ifInput==input);
    owner::deliver(kDpRxEthernet,md,frame,n);
    assert(!heldMbuf && inTap==tapped+live && ifInput==input+live);
}
static void lease(bool rsn,bool broadcast){
    assert(authorized() && (en.flags&IFF_RUNNING) && !erhai_wifi_net_configured());
    sendFromHost(leaseframe(1,true),17); fromAccessPoint(leaseframe(2,broadcast),rsn);
    sendFromHost(leaseframe(3,true),29); fromAccessPoint(leaseframe(5,broadcast),rsn);
    assert(!erhai_wifi_net_configured());
    firstByte=169;secondByte=254;
    assert(!control(&en,SIOCSIFADDR,&local4) && !erhai_wifi_net_configured());
    firstByte=192;secondByte=0;
    assert(!control(&en,SIOCSIFADDR,&local4) && erhai_wifi_net_configured());
    owner::stepHardware(2002);
    assert(owner::ipReady==1);
    sendFromHost(arpframe(false),14); fromAccessPoint(arpframe(true),rsn);
    sendFromHost(dnsframe(false),17); fromAccessPoint(dnsframe(true),rsn);
}
static void securePort(bool timeout=false){
    using namespace owner;
    assert(!authorized() && !station.authorized && port.armed && dp.txReady);
    injectKey(message(0x008a,1));
    blockTx=1;stepHardware();
    assert(wirelessOut.empty()&&!authorized());
    stepHardware();
    assert(wirelessOut.size()==1);
    auto &m2=wirelessOut[0];
    assert(netIsEapol(m2.data()));
    const auto ptk=apPtk(nonce,Bytes(m2.begin()+14,m2.end()));
    injectKey(message(0x13ca,2,nonce,&ptk,fullData(),123));
    stepHardware();
    assert(wirelessOut.size()==2 && commands.size()==1 && !authorized());
    assert(wmiGet(commands[0].data(),5)==0);
    assert(netEapolKind(wirelessOut[1].data()+14,unsigned(wirelessOut[1].size()-14)).message==4);
    assert(!memcmp(commands[0].data()+commands[0].size()-16,ptk.data()+32,16));
    if(timeout){stepHardware(2100,true);assert(!authorized() && !ipReady);return;}
    complete(1);stepHardware();assert(commands.size()==1 && !authorized());
    complete(0);stepHardware();
    assert(commands.size()==2 && !authorized());
    assert(wmiGet(commands[1].data(),5)==1);
    assert(!memcmp(commands[1].data()+commands[1].size()-16,gtk.data(),16));
    sendFromHost(leaseframe(1,true),12,false);
    fromAccessPoint(leaseframe(5,true),true,false);
    complete(1);stepHardware();
    assert(commands.size()==2 && authorized() && station.authorized && owner::m.authorizeValue==1);
}
static int liveScan() {
    uint8_t q[5528]={1};
    q[0x34]=1;
    return query(true,a80211::kScanReq,q,sizeof q);
}
static unsigned walk(int type,uint32_t age) {
    alignas(8) uint8_t row[2280]{};
    int rc;
    unsigned n=0;
    while (!(rc=query(false,type,row,sizeof row))) {
        uint32_t delta;
        uint64_t stamp;
        memcpy(&delta,row+offsetof(a80211::ScanResult,ageMs),4);
        memcpy(&stamp,row+0x8d0,8);
        assert(++n<=kScanEntriesMax && delta==age &&
               stamp+uint64_t(age)*1000000ull==owner::scanClockNs());
    }
    assert(rc==a80211::kErrEndOfResults);
    return n;
}
static void hearAgain() {
    auto &list=owner::scanLink.scan;
    auto heard=list.entries[0];
    addToList(list,beacon(aa.data(),fixtureNetwork,sizeof fixtureNetwork,heard.security.rsn,
        heard.freq>3000,heard.capability,Bytes(apRsn.begin()+2,apRsn.end())),heard.freq,-56);
    assert(list.roundFrames && list.entries[0].heardRound==list.round);
}
static void testServiceCacheCallback() {
    using namespace owner;
    boot(true,true);
    unsigned before=kevs,starts=scanStarts;
    auto held=[](unsigned bytes=5528) {
        uint8_t b[5528]={1}; b[0x34]=3;
        return query(true,a80211::kScanReq,b,bytes);
    };
    auto afterAsync=[]() {
        uint8_t q[0xa08]{};
        assert(query(false,erhai::kPowerDebugInfo,q,sizeof q)==a80211::kErrUnsupported);
    };
    // Caller gating, exact wire size, no notice for GET alone or the
    // synchronous form that reads the cache before any async acknowledgement.
    assert(!held());afterAsync();events();
    callerProcess="wifid";
    afterAsync();events();
    assert(!held(56));afterAsync();events();
    assert(!held());events();
    uint8_t shortQuery[8]{};
    assert(query(false,erhai::kPowerDebugInfo,shortQuery,sizeof shortQuery)==a80211::kErrUnsupported);
    events();assert(kevs==before);
    assert(walk(a80211::kScanResult,0)==2);
    afterAsync();events();
    assert(kevs==before && scanStarts==starts);
    assert(!held());
    ++callerThread;afterAsync();events();
    assert(kevs==before);
    --callerThread;
    root=false;afterAsync();events();root=true;
    assert(kevs==before);
    afterAsync();events();events();afterAsync();events();
    assert(kevs==before+1 && !lastPayload && scanStarts==starts);
    assert(walk(a80211::kScanResult,0)==2);
    assert(apple.diagnostics().cachedNotified==1);
    assert(!held());stepHardware(1501);afterAsync();events();
    assert(kevs==before+1);
    // A real scan supersedes an undelivered cache notice. A stale
    // notification must not allow reading before its radio round finishes.
    stepHardware(2000);
    assert(!held());afterAsync();
    assert(!liveScan());stepHardware();
    assert(refresh.active && kevs==before+1);
    hearAgain();stepHardware(60);
    assert(!refresh.active && kevs==before+2 && scanStarts==starts+1);
    for (int op:{int(erhai::kAbortScan),int(a80211::kScanCacheClear),int(a80211::kDisassociate)}) {
        assert(!held());afterAsync();
        assert(!query(true,op,nullptr,0));
        events();assert(kevs==before+2);
    }
    a80211::Power off{1,1,{0}},on{1,1,{1}};
    assert(!held());afterAsync();
    assert(!query(true,a80211::kPower,&off,sizeof off));
    stationDown(true);
    assert(kevs==before+3);
    assert(!query(true,a80211::kPower,&on,sizeof on));
    assert(!held());afterAsync();events();
    assert(kevs==before+4);
    supplyScan(true);
    events();events();
    assert(kevs==before+5 && !lastPayload && apple.diagnostics().cachedNotified==2);
    // A real notification waiting for delivery also services this waiter.
    // While it is being posted, no new waiter may be installed.
    assert(!liveScan());
    assert(!query(true,erhai::kAbortScan,nullptr,0));
    assert(!held());afterAsync();
    policy::Event e{};
    bool supplemental=true;
    assert(apple.takeNotice(e,supplemental) && !supplemental && e.code==a80211::kEvScanDone);
    assert(held()==EBUSY && liveScan()==EBUSY);
    apple.endScanNotice(false,true);
    assert(!apple.takeNotice(e,supplemental));
    // The new ON and the confirmed cache request reached the ioctl before
    // the old radio finished parking. Do not lose that receipt at teardown.
    boot(true,true);
    assert(!query(true,a80211::kPower,&off,sizeof off));
    assert(!query(true,a80211::kPower,&on,sizeof on));
    assert(!held());afterAsync();
    stationDown(true);events();
    before=kevs;
    assert(!apple.diagnostics().cachedNotified);
    supplyScan(true);events();events();
    assert(kevs==before+1 && apple.diagnostics().cachedNotified==1);
    // An aborted live round has already posted its own completion, but
    // firmware is still draining the old scan ID. A new waiter needs its own.
    boot(true,true);
    stepHardware(3000);assert(!liveScan());stepHardware();
    assert(refresh.active && !query(true,erhai::kAbortScan,nullptr,0));
    events();before=kevs;
    assert(!held());afterAsync();events();stepHardware(60);
    assert(!refresh.active && kevs==before+1 && apple.diagnostics().cachedNotified==1);
    // A display hint can cancel a background survey, not a cache receipt.
    boot(true,true);
    stepHardware(18010);
    assert(refresh.active && !held());afterAsync();
    before=kevs;
    assert(!query(true,erhai::kDisplayState,nullptr,0));
    events();stepHardware(60);
    assert(!refresh.active && kevs==before+1 && apple.diagnostics().cachedNotified==1);
    callerProcess="other";
    puts("PASS 24A446 async cached scan handshake, synchronous walk, cancellation, power cycle and notice isolation");
}
static void testCacheReaderIsolation() {
    using namespace owner;
    // The same privileged process may have a second cache walker between
    // the first thread's SET10 and GET115, or before delivery of event 10.
    // Start a named walk with the second fixture row selected first.
    for (bool confirmed:{false,true}) for (const char *reader:{"wifid","configd"}) {
        boot(true,true);
        const unsigned before=kevs, starts=scanStarts;
        callerProcess="wifid";
        uint8_t ask[0x1598]={1};
        ask[0x34]=3;
        ask[0x10]=3;
        memcpy(ask+0x14,"lab",3);
        assert(!query(true,a80211::kScanReq,ask,sizeof ask));
        auto confirm=[](){
            uint8_t info[0xa08]{};
            assert(query(false,erhai::kPowerDebugInfo,info,sizeof info)==a80211::kErrUnsupported);
        };
        if (confirmed) confirm();
        callerProcess=reader;
        ++callerThread;
        alignas(8) uint8_t row[2280]{};
        assert(!query(false,a80211::kScanResult,row,sizeof row));
        assert(apple.diagnostics().cachedCancelled==0);
        assert(!memcmp(row+0x61,fixtureNetwork,sizeof fixtureNetwork));
        --callerThread;
        callerProcess="wifid";
        if (!confirmed) confirm();
        events();events();
        const auto &d=apple.diagnostics();
        assert(kevs==before+1 && scanStarts==starts && !lastPayload);
        assert(d.cachedArmed==1 && d.cachedConfirmed==1 && d.cachedNotified==1 && !d.cachedCancelled);
        assert(!query(false,a80211::kScanResult,row,sizeof row) && !memcmp(row+0x61,"lab",3));
        assert(walk(a80211::kScanResult,0)==1);
    }
    callerProcess="other";
    puts("PASS independent privileged GET11 before and after GET115 preserves waiter and first result");
}
static void scanRecovery(){
    using namespace owner;
    a80211::Power off{1,1,{0}},on{1,1,{1}};
    boot(true,true);
    for (unsigned i=0;i<3;++i) {
        assert(!query(true,a80211::kPower,&off,sizeof off));
        if (i==0) stationDown(true);
        m.now+=2000;
        assert(!query(true,a80211::kPower,&on,sizeof on));
        events();
        unsigned before=kevs;
        if (i==1) stationDown(true);
        assert(!liveScan());
        if (i==2) stationDown(true); // ON and live request raced park
        assert(!apple.takeScan() && kevs==before);
        m.now+=6000;
        sleepNs+=34000000000ull;
        supplyScan(true);
        events();
        stepHardware(3);
        assert(kevs==before+1 && !scanRequested && !refresh.active);
        assert(walk(a80211::kScanResult,3)==2 && walk(erhai::kBeaconScanCache,3)==2);
    }
    // Reading an old snapshot must not silently make it young. No new
    // work without demand, no RF on unprivileged walks or after SET90.
    unsigned before=kevs, n=scanStarts;
    stepHardware(100000);
    assert(scanStarts==n);
    root=false;
    assert(walk(a80211::kScanResult,100003)==2);
    root=true;
    stepHardware();
    assert(scanStarts==n);
    assert(walk(erhai::kBeaconScanCache,100005)==2 && walk(a80211::kScanResult,100005)==2);
    stepHardware();
    assert(scanStarts==n+1 && refresh.active);
    hearAgain();
    stepHardware(60);
    assert(kevs==before && !refresh.active && walk(a80211::kScanResult,0)>0);
    stepHardware(18000);
    assert(walk(a80211::kScanResult,18000)>0);
    assert(refresh.active && !liveScan()); // adopt, don't launch a second round
    hearAgain();stepHardware(60);
    assert(kevs==before+1 && scanStarts==n+2);
    for (auto cancel:{int(a80211::kScanCacheClear),int(erhai::kAbortScan)}) {
        stepHardware(3000);
        assert(!liveScan());
        stepHardware();
        assert(refresh.active);
        unsigned stops=scanStops;
        assert(!query(true,cancel,nullptr,0) && !liveScan());
        stepHardware();
        assert(scanStops==stops+1);
        stepHardware(60);
        assert(!refresh.active);
        if (cancel==a80211::kScanCacheClear) assert(!walk(a80211::kScanResult,0));
        stepHardware();
        assert(refresh.active);
        hearAgain();stepHardware(60);
        assert(!refresh.active && walk(a80211::kScanResult,0)==1);
    }
    assert(!query(true,a80211::kScanCacheClear,nullptr,0));
    stepHardware(20000);
    assert(!walk(a80211::kScanResult,0) && !apple.takeScan());
    stationDown(false);
    assert(!query(true,a80211::kPower,&off,sizeof off));
    assert(!query(true,a80211::kPower,&on,sizeof on));
    assert(liveScan()==EBUSY);
    events();
    puts("PASS scan resume, continuous age, cache-only walks, passive refresh, joined live request, abort/clear and hard stop");
}
static void scan() {
    uint8_t req[56]{};req[0]=1;
    req[0x34]=1;
    const unsigned before=owner::metric(owner::Scans);
    assert(!query(true,a80211::kScanReq,req,sizeof req));
    owner::stepHardware();
    assert(!owner::refresh.active && owner::metric(owner::Scans)==before);
    assert(!query(true,a80211::kScanCacheClear,nullptr,0));
    assert(!query(true,a80211::kScanReq,req,sizeof req));
    owner::stepHardware();
    if(!owner::refresh.active) fprintf(stderr,"After clear + fresh request: no radio scan; live count unchanged=%u\n",
                                        unsigned(owner::metric(owner::Scans)==before));
    assert(owner::refresh.active && owner::refresh.request.passive);
    // Hear the selected lab peer again, but not the second, stale fixture.
    hearAgain();
    owner::stepHardware(60);
    assert(!owner::refresh.active && owner::metric(owner::Scans)==before+1);
    alignas(8) uint8_t reply[2280]{};
    assert(!query(false,a80211::kScanResult,reply,sizeof reply));
    a80211::ScanResult entry{};
    memcpy(&entry,reply,sizeof entry);
    assert(entry.ssidLength==sizeof fixtureNetwork && !memcmp(entry.ssid,fixtureNetwork,sizeof fixtureNetwork));
    assert(!memcmp(entry.bssid,ap,6));
    assert(query(false,a80211::kScanResult,reply,sizeof reply)==a80211::kErrEndOfResults);
}
template<class Req>static void session(int security,bool five,bool broadcast,bool timeout=false,bool stale=false){
    const bool rsn=security!=0;
    owner::boot(rsn,five);
    if(stale){
        // A previous service may still own its address when the new peer is
        // authorized. The host has not configured the new association yet.
        firstByte=192;secondByte=0;
    }
    scan();
    Req q{};
    q.version=1;q.mode=2;q.auth_lower=1;q.auth_upper=rsn?16:0;
    q.network.ssid_length=sizeof fixtureNetwork;
    memcpy(q.network.ssid,fixtureNetwork,sizeof fixtureNetwork);
    if(five)memcpy(q.network.bssid,aa.data(),6);
    if(rsn){
        q.network.key_version=1;
        q.network.key_cipher=security==1?10:6;
        const char test[]="unit-lab-ONLY";
        assert(CCKeyDerivationPBKDF(kCCPBKDF2,test,sizeof(test)-1,fixtureNetwork,
            sizeof fixtureNetwork,kCCPRFHmacAlgSHA1,4096,pmk.data(),pmk.size())==kCCSuccess);
        if(security==1){
            q.network.key_length=sizeof(test)-1;memcpy(q.network.key,test,sizeof(test)-1);
        }else{
            q.network.key_length=32;memcpy(q.network.key,pmk.data(),32);
        }
    }
    assert(!query(true,a80211::kAssociate,&q,sizeof q));
    memset(&q,0,sizeof q);
    assert(outcome()==0xffff && !authorized());
    for(unsigned i=0;i<4800 && owner::station.step!=kStaAssociated;++i) owner::stepHardware();
    assert(owner::station.step==kStaAssociated && owner::attachedPeer && !failures);
    if(rsn)securePort(timeout);
    if(!timeout){
        assert(outcome()==1 && authorized() && owner::radioOnline);
        assert(owner::apple.authorized(owner::joinSerial) && owner::txSerial);
        if(stale){
            assert(erhai_wifi_net_configured());
            fprintf(stderr,"Reassociation before an address event: ready=%u scan_held_at_7s=%u\n",
                owner::ipReady,unsigned(erhai::reuseScan(owner::connectedAt+7000,owner::lastScan,true,
                                                         owner::connectedAt,owner::ipReady)));
            assert(!owner::ipReady && erhai::reuseScan(owner::connectedAt+7000,owner::lastScan,true,
                                                        owner::connectedAt,owner::ipReady));
            firstByte=secondByte=0;
        }
        lease(rsn,broadcast);
        if (stale) {
            // A DHCP hold cannot complete a live scan with a cleared cache.
            assert(!query(true,a80211::kScanCacheClear,nullptr,0) && !liveScan());
            owner::stepHardware();
            owner::stepHardware(2050);
            assert(owner::scanRequested && !owner::refresh.active);
            owner::stepHardware(7000);
            assert(owner::refresh.active);
            hearAgain();owner::stepHardware(60);
            assert(walk(a80211::kScanResult,0)==1);
            owner::stepHardware(20000);
            assert(walk(a80211::kScanResult,20000)==1 && !owner::apple.takeScan());
        }
        assert(!query(true,a80211::kDisassociate,nullptr,0));
        assert(!owner::txSerial);
        owner::stepHardware();
        assert(!authorized() && !erhai_wifi_net_configured() && !owner::ipReady);
    }
    for(unsigned i=0;i<2100 && owner::joinSerial;++i)owner::stepHardware();
    if(timeout) {
        // The real worker takes the radio out of service immediately if
        // completion is unknowable. It must wait for a deliberate off/on.
        assert(!owner::joinSerial && owner::port.keys.completionUncertain);
        uint8_t find[56]={1};
        assert(query(true,a80211::kScanReq,find,sizeof find)==16);
        a80211::Power off{1,1,{0}};
        assert(!query(true,a80211::kPower,&off,sizeof off) && !owner::apple.power);
        owner::events();
    }else {
        assert(!owner::joinSerial && owner::m.down && owner::m.peerDeleted && owner::m.stopped);
    }
    assert(!authorized()&&!owner::txSerial&&!owner::radioOnline && !netQueueCount(owner::outbound));
    sendFromHost(leaseframe(1,true),17,false);fromAccessPoint(leaseframe(2,true),rsn,false);
    assert(!heldMbuf && allocs==frees && !lock.held && !owner::ownerLock.held);
}
int main() {
    checkAttach();gInterface=&en;gLinkLock=&lock;
    testServiceCacheCallback();
    testCacheReaderIsolation();
    scanRecovery();
    for(int sec=0;sec<3;++sec)for(int band=0;band<2;++band)for(bool group:{false,true}){
        session<a80211::AssociateRequestLegacy>(sec,band,group);
        session<a80211::AssociateRequest27>(sec,band,group);
    }
    assert(dlOn==24 && dlOff==24 && outTap==96 && inTap==96 && ifInput==96 && !rxErr && !failures);
    printf("PASS 24 sessions through BSD ioctl, scan, SET20 592/656, STA/WMI, Open and WPA2 (text or derived input), M1-M4, both key confirmations, GET21, KEV, DLIL. DHCP/ARP/DNS TX=%u RX=%u. No live network.\n",outTap,inTap);
    session<a80211::AssociateRequest27>(1,true,true,false,true);
    session<a80211::AssociateRequestLegacy>(0,false,true,false,true);
    session<a80211::AssociateRequest27>(2,true,true,true);
    assert(!authorized() && !owner::radioOnline && !owner::ipReady && owner::port.keys.completionUncertain);
    assert(dlOn==26 && dlOff==26 && outTap==104 && inTap==104);
    a80211::Power on{1,1,{1}};
    assert(!query(true,a80211::kPower,&on,sizeof on) && owner::apple.power);
    assert(owner::port.keys.completionUncertain);
    // Repopulate only after a modeled radio reload. An ordinary power
    // notification must not be treated as the firmware acknowledgment.
    session<a80211::AssociateRequest27>(2,false,true);
    assert(!owner::port.keys.completionUncertain && dlOn==27 && dlOff==27);
    puts("PASS stale service address on WPA2/Open, key-install timeout leaves traffic closed and requires radio reset");
    return 0;
}
