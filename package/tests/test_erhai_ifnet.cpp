// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline mocks for ErhaiWifiNet.cpp in the 24A446 static board build.
#define __STDC_WANT_LIB_EXT1__ 1
#include <stddef.h>
#include <stdint.h>
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioccom.h>
#include "ErhaiWifiNet.h"
#include "Sm8750WifiNet.h"
using user_addr_t=uint64_t;
using errno_t=int;
enum {IFNAMSIZ=16, IFM_IEEE80211=0x80, IFM_AUTO=0, KEV_MSG_HEADER_SIZE=24,
      ETHER_ADDR_LEN=6, IFM_ACTIVE=2, IFM_AVALID=1, SIOCSIFFLAGS=10,
      SIOCADDMULTI, SIOCDELMULTI, SIOCGIFMEDIA64, SIOCGIFMEDIA32, SIOCSIFMEDIA,
      SIOCGIFDEVMTU, SIOCSIFMTU, SIOCSIFADDR, AF_INET=2, IFF_UP=1, IFF_RUNNING=0x40,
      DLT_EN10MB=1, KEV_VENDOR_APPLE=1, KEV_NETWORK_CLASS=1, KEV_IEEE80211_CLASS=6,
      KEV_DL_SUBCLASS=2, KEV_DL_LINK_ON=5, KEV_DL_LINK_OFF=6, IFNET_FAMILY_ETHERNET=2, MBUF_DONTWAIT=0};
struct ether_header { uint8_t bytes[14]; };
struct ifnet{unsigned flags;uint64_t bps;int mtu;};
using ifnet_t=ifnet*;
struct ifreq{int ifr_media;int ifr_mtu;struct {int ifdm_current,ifdm_min,ifdm_max;} ifr_devmtu;};
struct ifaddr{int family;};
using ifaddr_t=ifaddr*;
struct sockaddr {uint8_t sa_len,sa_family;char sa_data[14];};
static uint8_t firstByte,secondByte;
static bool failList,failAddr;
static unsigned released;
static ifaddr local4{AF_INET};
static ifaddr_t localList[]={&local4,nullptr};
static int ifnet_get_address_list_family(ifnet_t,ifaddr_t **out,int family){
    assert(family==AF_INET);
    if(failList)return ENOMEM;
    *out=localList;return 0;
}
static int ifaddr_address(ifaddr_t a,struct sockaddr *s,size_t size){
    assert(a==&local4 && size==sizeof(*s));
    if(failAddr)return EIO;
    s->sa_len=16;s->sa_family=AF_INET;s->sa_data[2]=char(firstByte);s->sa_data[3]=char(secondByte);return 0;
}
static void ifnet_free_address_list(ifaddr_t *p){assert(p==localList);++released;}
struct ifmediareq64{int ifm_current,ifm_active,ifm_count,ifm_status,ifm_mask;uint64_t ifmu_ulist;};
struct ifmediareq32{int ifm_current,ifm_active,ifm_count,ifm_status,ifm_mask;uint32_t ifmu_ulist;};
struct IOLock { bool held=false; };
struct kern_event_msg { uint32_t total_size,vendor_code,kev_class,kev_subclass,id,event_code; };
struct net_event_data { uint32_t if_family,if_unit; char if_name[IFNAMSIZ]; };
struct kev_msg { uint32_t vendor_code,kev_class,kev_subclass,event_code; struct { void *data_ptr; uint32_t data_length; } dv[5]; };
struct ifnet_stat_increment_param{ unsigned packets_in,bytes_in; };
static bool root=true,failIn,failOut,failAlloc,failMbuf,chainMbuf,failData,failRCV,failInput,failTx,failCopy;
static unsigned allocs,frees,copyIns,copyOuts,calls,mode,inTap,outTap,ifInput,ifOutput,heldMbuf,rxErr,txErr,txOk,kevs,dlOn,dlOff;
static uint32_t lastPayload;
static ifnet en{IFF_UP};
static IOLock lock;
static int current_proc(){return 1;}
static int proc_suser(int){return root?0:EPERM;}
static void *IOMallocZeroData(size_t len){ if(failAlloc)return nullptr;allocs++;return calloc(1,len); }
static void IOFreeData(void *p,size_t len){for(size_t i=0;i<len;++i)assert(!((uint8_t*)p)[i]);free(p);frees++;}
static int copyin(user_addr_t addr,void *p,size_t len){++copyIns;if(failIn){memset(p,0xa5,len/2);return EFAULT;}memcpy(p,(void*)addr,len);return 0;}
static int copyout(const void *p,user_addr_t addr,size_t len){++copyOuts;if(failOut)return EFAULT;memcpy((void*)addr,p,len);return 0;}
static uint32_t ifnet_flags(ifnet_t p){return p->flags;}
static int ifnet_mtu(ifnet_t p){return p->mtu;}
static int ifnet_set_mtu(ifnet_t p,uint32_t n){p->mtu=n;return 0;}
static int ifaddr_address_family(ifaddr_t a){return a->family;}
static int ifnet_set_flags(ifnet_t p,unsigned f,unsigned mask){p->flags=(p->flags&~mask)|(f&mask);return 0;}
static void ifnet_set_baudrate(ifnet_t p,uint64_t b){p->bps=b;}
static void IOLockLock(IOLock *l){assert(!l->held);l->held=true;}
static void IOLockUnlock(IOLock *l){assert(l->held);l->held=false;}
static int ifnet_event(ifnet_t p,kern_event_msg *k){
    assert(p==&en && k->total_size==48 && k->kev_class==1 && k->kev_subclass==2);
    auto *d=(net_event_data*)(k+1);
    assert(!strcmp(d->if_name,"en") && d->if_family==2 && d->if_unit==0);
    if(k->event_code==KEV_DL_LINK_ON){++dlOn;assert(p->flags&IFF_RUNNING);}
    else {++dlOff;assert(k->event_code==KEV_DL_LINK_OFF && !(p->flags&IFF_RUNNING));}
    return 0;
}
static int kev_post_msg(kev_msg *k){
    assert(k->vendor_code==1 && k->kev_class==6 && k->kev_subclass==1);
    assert(k->dv[0].data_length==16 && !strcmp((char*)k->dv[0].data_ptr,"en0"));
    assert(k->dv[2].data_length==0);
    lastPayload=k->dv[1].data_length;
    if(k->event_code==9)assert(lastPayload==548);
    ++kevs;return 0;
}
struct pkt{alignas(8) uint8_t bytes[2048];uint8_t* start;void *hdr;size_t len,size;pkt *next;ifnet_t rcv;};
using mbuf_t=pkt*;
static void *mbuf_datastart(mbuf_t m){return m->bytes;}
static void *mbuf_data(mbuf_t m){return m->start;}
static int mbuf_setdata(mbuf_t m,void *data,size_t n){
    if(failData)return EINVAL;
    assert((uint8_t*)data+n<=m->bytes+sizeof(m->bytes));m->start=(uint8_t*)data;m->len=n;return 0;
}
static int mbuf_allocpacket(int how,size_t n,unsigned *chunks,mbuf_t *m){
    if(failMbuf)return ENOBUFS;
    assert(*chunks==1 && n<=1602 && how==MBUF_DONTWAIT);
    *m=new pkt{};(*m)->start=(*m)->bytes;(*m)->size=n;++heldMbuf;
    if(chainMbuf){(*m)->next=new pkt{};++heldMbuf;*chunks=2;}
    return 0;
}
static mbuf_t mbuf_next(mbuf_t p){return p->next;}
static int mbuf_copydata(mbuf_t p,size_t off,size_t n,void *dest){
    if(failCopy)return EINVAL;assert(!off);
    auto *q=(uint8_t*)dest;
    while(p&&n){assert(p->len<=n);memcpy(q,p->start,p->len);n-=p->len;q+=p->len;p=p->next;}
    assert(!n);return 0;
}
static size_t mbuf_len(mbuf_t p){return p->len;}
static size_t mbuf_pkthdr_len(mbuf_t p){return p->size;}
static void mbuf_pkthdr_setlen(mbuf_t p,size_t n){p->size=n;}
static int mbuf_pkthdr_setrcvif(mbuf_t p,ifnet_t i){p->rcv=i;return failRCV?EINVAL:0;}
static void mbuf_pkthdr_setheader(mbuf_t p,void *b){p->hdr=b;}
static void mbuf_adj(mbuf_t p,size_t n){assert(n==14 && p->len>=n && p->size>=n);p->start+=n;p->len-=n;p->size-=n;}
static void mbuf_freem(mbuf_t p){while(p){auto *q=p->next;delete p;p=q;assert(heldMbuf);--heldMbuf;}}
static uint8_t frame[1600];
static void bpf_tap_in(ifnet_t i,unsigned link,mbuf_t m,void *,unsigned){
    assert(i==&en&&link==1&&m->hdr==nullptr&&m->size==m->len&&!memcmp(m->start,frame,m->len));++inTap;
}
static void bpf_tap_out(ifnet_t i,unsigned link,mbuf_t m,void *,unsigned){
    assert(i==&en&&link==1&&m->len&&m->size>=m->len);++outTap;
}
static int ifnet_input(ifnet_t i,mbuf_t m,ifnet_stat_increment_param *stats){
    assert(i==&en&&m->rcv==i&&m->hdr==m->start-14&&((uintptr_t)m->start&3)==0);
    assert(stats->packets_in==1 && stats->bytes_in==m->size+14 && !memcmp(m->hdr,frame,stats->bytes_in));
    ++ifInput;mbuf_freem(m);return failInput?EINVAL:0;
}
static void ifnet_stat_increment_in(ifnet_t,unsigned,unsigned,unsigned e){rxErr+=e;}
static void ifnet_stat_increment_out(ifnet_t,unsigned ok,unsigned n,unsigned e){assert(!ok||n>=14);txOk+=ok;txErr+=e;}
extern "C" int erhai_wifi_tx(const uint8_t *p,uint32_t n){
    assert(n<=sizeof frame&&n>=14&&!memcmp(p,frame,n));++ifOutput;return failTx?ENOBUFS:0;
}
extern "C" int erhai_wifi_apple_request(bool set,int32_t type,int32_t *v,uint8_t *buf,uint32_t *len){
    assert(type==77);++calls;
    if(!*len){assert(!buf);*v=17;return 0;}
    assert(buf[0]==0x81);memset(buf,0x3a,*len);
    if(mode==1)return EINVAL;
    if(mode==2){++*len;return 0;}
    if(!set){*len=2;*v=9;}
    return 0;
}

#include "driver.inc"
// ifnet mock captures setup ordering and failure unwinding.
enum { IFNET_INIT_CURRENT_VERSION=2, IFNET_INIT_LEGACY=1, IFNET_INIT_NX_NOAUTO=4,
       IFNET_SUBFAMILY_WIFI=3, IFT_ETHER=6, IFF_BROADCAST=2, IFF_SIMPLEX=0x800,
       IFF_MULTICAST=0x8000, IFEF_ENQUEUE_MULTI=16,
       ether_demux=31, ether_add_proto, ether_del_proto, ether_check_multi, ether_frameout };
struct ifnet_init_eparams{
    uint32_t ver,len,flags;
    const char *name;
    int unit,family,subfamily,type;
    errno_t (*output)(ifnet_t,mbuf_t);
    int demux,add_proto,del_proto,check_multi,framer;
    errno_t (*ioctl)(ifnet_t,unsigned long,void *);
    void (*event)(ifnet_t,const kev_msg *);
    const uint8_t *broadcast_addr;
    unsigned broadcast_len;
};
static unsigned step,failAt,detachCount,releaseCount;
static uint8_t sampleMac[6]={2,5,6,7,3,4};
static ifnet pending;
static int nextStep(unsigned i) {assert(++step==i);return failAt==i?EIO:0;}
static int ifnet_allocate_extended(ifnet_init_eparams *params,ifnet_t *out) {
    assert(params->ver==IFNET_INIT_CURRENT_VERSION &&params->len==sizeof(*params)&&params->flags==5);
    assert(!strcmp(params->name,"en")&&!params->unit&&params->family==2&&params->subfamily==3&&params->type==6);
    assert(params->output && params->ioctl && params->event &&params->demux==ether_demux&&params->add_proto==ether_add_proto);
    assert(params->del_proto==ether_del_proto&&params->check_multi==ether_check_multi&&params->framer==ether_frameout);
    assert(params->broadcast_len==6);
    for(int i=0;i<6;i++)assert(params->broadcast_addr[i]==255);
    int rc=nextStep(1);
    if(!rc)*out=&pending;
    return rc;
}
static int staged_mtu(ifnet_t p,int n){assert(p==&pending&&n==1500);return nextStep(2);}
static int staged_flags(ifnet_t p,unsigned f,unsigned mask){
    assert(p==&pending&&mask==f);
    if(f==IFF_UP)return nextStep(10);
    assert(f==(IFF_BROADCAST|IFF_SIMPLEX|IFF_MULTICAST));return nextStep(3);
}
static int ifnet_set_hdrlen(ifnet_t p,unsigned n){assert(p==&pending&&n==14);return nextStep(4);}
static int ifnet_set_addrlen(ifnet_t p,unsigned n){assert(p==&pending&&n==6);return nextStep(5);}
static int ifnet_set_eflags(ifnet_t p,unsigned f,unsigned mask){assert(p==&pending&&f==mask&&f==IFEF_ENQUEUE_MULTI);return nextStep(6);}
static int ifnet_attach(ifnet_t p,void *sa){assert(p==&pending&&!sa);return nextStep(7);}
static int ifnet_set_lladdr(ifnet_t p,const uint8_t *addr,unsigned n){assert(p==&pending&&n==6&&!memcmp(addr,sampleMac,n));return nextStep(8);}
static int bpf_attach(ifnet_t p,unsigned dlt,unsigned n,void *send,void *tap){
    assert(p==&pending&&dlt==DLT_EN10MB&&n==14&&!send&&!tap);return nextStep(9);
}
static void ifnet_detach(ifnet_t p){assert(p==&pending);++detachCount;}
static void ifnet_release(ifnet_t p){assert(p==&pending);++releaseCount;}
#define ifnet_set_mtu staged_mtu
#define ifnet_set_flags staged_flags

#include "attach.inc"
#undef ifnet_set_mtu
#undef ifnet_set_flags
static void checkAttach(){
    for(failAt=0;failAt<=10;failAt++){
        ifnet_t result=nullptr;
        step=detachCount=releaseCount=0;
        const int error=attachInterface(sampleMac,result);
        if(failAt){
            assert(error==EIO&&!result&&step==failAt);
            assert(releaseCount==(failAt>1)&&detachCount==(failAt>7));
        } else assert(error==0&&result==&pending&&step==10&&!detachCount&&!releaseCount);
    }
    puts("PASS en0 family and flags, all-ones broadcast, null attach, MAC then BPF then IFF_UP, rollback at all 10 steps");
}

int main() {
    checkAttach();
    uint8_t bytes[16384]; memset(bytes,0x81,sizeof(bytes));
    Request req{"en0",77,0,16,0xfeedface,(user_addr_t)bytes};
    ifnet foreign{};
    assert(control(&en,kGet,&req)==ENXIO);
    assert(erhai_wifi_net_event(9,bytes,548)==ENXIO);
    gInterface=&en; gLinkLock=&lock;
    assert(control(&foreign,kGet,&req)==ENXIO && !calls);
    assert(control(&en,kGet,nullptr)==EINVAL);
    root=false;
    assert(control(&en,kSet,&req)==EPERM&&erhai_wifi_net_eperm()==1&&!copyIns&&!allocs&&!calls);
    assert(!control(&en,kGet,&req)&&erhai_wifi_net_eperm()==1&&calls==1&&copyIns==1&&copyOuts==1&&allocs==1&&frees==1);
    calls=copyIns=copyOuts=allocs=frees=0;
    memset(bytes,0x81,sizeof(bytes));
    req={ "en0",77,0,16,0xfeedface,(user_addr_t)bytes };
    root=true;
    req.name[2]='1';assert(control(&en,kGet,&req)==ENXIO&&!calls);req.name[2]='0';
    req.length=16385;assert(control(&en,kSet,&req)==EMSGSIZE&&!calls&&!allocs);
    req.length=65535;assert(control(&en,kGet,&req)==EMSGSIZE&&!calls&&!allocs);
    req.length=16;req.bytes=0;assert(control(&en,kSet,&req)==EFAULT&&!calls&&!allocs);
    req.length=0;assert(!control(&en,kGet,&req)&&req.value==17&&!req.length&&!req.padding&&!allocs);
    assert(!control(&en,kSet,&req)&&calls==2);
    req.length=16384;req.bytes=(user_addr_t)bytes;req.padding=1;
    failAlloc=true;assert(control(&en,kSet,&req)==ENOMEM);failAlloc=false;
    failIn=true;assert(control(&en,kSet,&req)==EFAULT&&calls==2);failIn=false;
    mode=1;assert(control(&en,kGet,&req)==EINVAL&&!copyOuts&&calls==3);
    mode=2;assert(control(&en,kGet,&req)==EMSGSIZE&&!copyOuts&&calls==4);
    mode=0;assert(!control(&en,kSet,&req)&&calls==5&&!copyOuts&&bytes[0]==0x81);
    failOut=true;assert(control(&en,kGet,&req)==EFAULT&&calls==6&&req.length==16384);failOut=false;
    assert(!control(&en,kGet,&req)&&req.length==2&&!req.padding&&req.value==9&&calls==7&&bytes[1]==0x3a&&bytes[2]==0x81);
    assert(allocs==frees && frees==6);
    ifmediareq64 media{};assert(!control(&en,SIOCGIFMEDIA64,&media)&&media.ifm_status==IFM_AVALID&&media.ifm_count==1);
    ifmediareq32 m32{};m32.ifm_count=-1;assert(control(&en,SIOCGIFMEDIA32,&m32)==EINVAL);
    assert(!control(&en,SIOCSIFFLAGS,nullptr)&&!control(&en,SIOCADDMULTI,nullptr)&&!control(&en,SIOCDELMULTI,nullptr));
    ifreq ireq{};ireq.ifr_mtu=1600;assert(control(&en,SIOCSIFMTU,&ireq)==EINVAL);
    ireq.ifr_mtu=1500;assert(!control(&en,SIOCSIFMTU,&ireq)&&!control(&en,SIOCGIFDEVMTU,&ireq)&&ireq.ifr_devmtu.ifdm_current==1500);
    ifaddr ipv4{2},ipv6{30};
    assert(!control(&en,SIOCSIFADDR,&ipv6)&&!erhai_wifi_net_ipv4());
    assert(!control(&en,SIOCSIFADDR,&ipv4)&&erhai_wifi_net_ipv4()==1);
    assert(control(&en,1234,nullptr)==EOPNOTSUPP);
    puts("PASS ioctl privilege, capacity, GET input, SET no copyout, scalar, fault and wipe paths, media/MTU, IPv4 only");
    assert(erhai_wifi_net_event(9,nullptr,548)==EINVAL);
    for(int n=0;n<548;n++)assert(erhai_wifi_net_event(9,bytes,n)==EMSGSIZE);
    assert(erhai_wifi_net_event(9,bytes,549)==EMSGSIZE&&!kevs);
    assert(!erhai_wifi_net_event(9,bytes,548)&&lastPayload==548&&kevs==1);
    assert(!erhai_wifi_net_event(10,nullptr,0)&&lastPayload==0&&kevs==2);
    for(unsigned j=0;j<sizeof(frame);++j) frame[j]=uint8_t(j+11);
    auto tx=[](unsigned n,unsigned first){
        auto *m=new pkt{};++heldMbuf;m->start=m->bytes;m->size=n;m->len=first;
        if(n<=1600){memcpy(m->start,frame,first);
            if(first<n){m->next=new pkt{};++heldMbuf;m->next->start=m->next->bytes;m->next->len=n-first;memcpy(m->next->start,frame+first,n-first);}
        }return transmit(&en,m);
    };
    erhai_wifi_net_input(frame,1500);assert(!ifInput);
    assert(tx(1500,64)==ENETDOWN&&!ifOutput&&!heldMbuf);
    assert(!erhai_wifi_net_configured()&&!released);
    erhai_wifi_net_link(true,1000);erhai_wifi_net_link(true,2000);
    failList=true;assert(!erhai_wifi_net_configured()&&!released);failList=false;
    failAddr=true;assert(!erhai_wifi_net_configured()&&released==1);failAddr=false;
    assert(!erhai_wifi_net_configured());
    firstByte=127;assert(!erhai_wifi_net_configured());
    firstByte=169;secondByte=254;assert(!erhai_wifi_net_configured());
    firstByte=224;assert(!erhai_wifi_net_configured());
    firstByte=192;secondByte=0;assert(erhai_wifi_net_configured()&&released==6);
    puts("PASS IPv4 address readiness, link-local exclusion, release on success and error");
    assert(dlOn==1&&!dlOff&&en.bps==2000);
    int word=0;media.ifmu_ulist=(user_addr_t)&word;
    assert(!control(&en,SIOCGIFMEDIA64,&media)&&media.ifm_status==(IFM_ACTIVE|IFM_AVALID)&&word==kMedia);
    assert(!tx(1514,1514)&&!tx(1600,14)&&ifOutput==2&&txOk==2&&outTap==2);
    failTx=true;assert(tx(70,14)==ENOBUFS);failTx=false;
    failCopy=true;assert(tx(80,14)==EINVAL);failCopy=false;
    assert(tx(1,1)==EMSGSIZE&&tx(1601,1601)==EMSGSIZE&&!heldMbuf&&txErr==5&&outTap==3);
    for(unsigned n=14;n<=1600;n++)erhai_wifi_net_input(frame,n);
    assert(inTap==1587&&ifInput==1587&&!heldMbuf&&!rxErr);
    erhai_wifi_net_input(frame,13);erhai_wifi_net_input(frame,1601);erhai_wifi_net_input(nullptr,100);
    failMbuf=true;erhai_wifi_net_input(frame,1514);failMbuf=false;
    chainMbuf=true;erhai_wifi_net_input(frame,1514);chainMbuf=false;
    failData=true;erhai_wifi_net_input(frame,1514);failData=false;
    failRCV=true;erhai_wifi_net_input(frame,1514);failRCV=false;
    failInput=true;erhai_wifi_net_input(frame,1514);failInput=false;
    assert(!heldMbuf&&rxErr==8&&inTap==1588&&ifInput==1588);
    erhai_wifi_net_link(false,5000);erhai_wifi_net_link(false,0);
    assert(!erhai_wifi_net_configured()&&released==6);
    assert(dlOn==1&&dlOff==1&&!en.bps&&!lock.held);
    erhai_wifi_net_input(frame,1514);assert(ifInput==1588&&tx(14,14)==ENETDOWN&&!heldMbuf);
    puts("PASS 548-B association guard, BSD link transitions, authorization, chained TX, 14-1600 B aligned RX, taps and mbuf ownership");
}
