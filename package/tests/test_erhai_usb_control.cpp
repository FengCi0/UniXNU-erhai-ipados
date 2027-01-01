// SPDX-License-Identifier: BSD-2-Clause-Patent
// Drive the same parser and CDC descriptors as the kernel, with an
// ephemeral Security.framework verifier instead of the XNU provider.
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <cassert>
#include <string>
#include <cstring>
#include <vector>
#include <cstdio>
#include "ErhaiUsbProtocol.h"
#include "ErhaiUsbSession.h"
#include "UsbDescriptors.h"
using namespace erhai_usb;

static SecKeyRef makeKey() {
    int bits=256;
    auto size=CFNumberCreate(nullptr,kCFNumberIntType,&bits);
    const void *keys[]={kSecAttrKeyType,kSecAttrKeySizeInBits};
    const void *values[]={kSecAttrKeyTypeECSECPrimeRandom,size};
    auto attrs=CFDictionaryCreate(nullptr,keys,values,2,&kCFTypeDictionaryKeyCallBacks,
                                   &kCFTypeDictionaryValueCallBacks);
    auto key=SecKeyCreateRandomKey(attrs,nullptr);
    CFRelease(attrs); CFRelease(size);
    assert(key);
    return key;
}
static std::string sign(SecKeyRef key,const std::string &msg) {
    auto data=CFDataCreate(nullptr,reinterpret_cast<const UInt8 *>(msg.data()),msg.size());
    auto sig=SecKeyCreateSignature(key,kSecKeyAlgorithmECDSASignatureMessageX962SHA256,data,nullptr);
    assert(sig);
    std::string result;
    for (int i=0;i<CFDataGetLength(sig);++i) {
        char h[3];std::snprintf(h,sizeof h,"%02x",CFDataGetBytePtr(sig)[i]);result+=h;
    }
    CFRelease(sig); CFRelease(data); return result;
}
struct Mock {
    SecKeyRef host=makeKey(),peer=SecKeyCopyPublicKey(host);
    Session s{};
    unsigned count=0,actions=0,boots=0;
    bool disable=false;
    ~Mock(){CFRelease(peer);CFRelease(host);}
    bool random(uint8_t *p,unsigned n){memset(p,++count,n);return !disable;}
    bool verify(const uint8_t *m,size_t n,const uint8_t *p,size_t len) {
        auto data=CFDataCreate(nullptr,m,n);
        auto sig=CFDataCreate(nullptr,p,len);
        bool ok=SecKeyVerifySignature(peer,kSecKeyAlgorithmECDSASignatureMessageX962SHA256,data,sig,nullptr);
        CFRelease(sig);CFRelease(data);return ok;
    }
    int reply(Operation op,char *out,unsigned n) {
        ++actions;
        if (op==Operation::Bootloader) ++boots;
        return snprintf(out,n,"OK\n");
    }
    void send(const std::string &v,uint64_t now) {
        s.feed(*this,reinterpret_cast<const uint8_t *>(v.data()),unsigned(v.size()),now);
    }
    std::string drain() {
        std::string out;
        uint8_t data[7];
        while(unsigned n=s.take(data,sizeof data)) out.append((char *)data,n);
        return out;
    }
    std::string command(const std::string &op,uint64_t now,SecKeyRef signer=nullptr) {
        send("EH1 HE",now);send("LLO\n",now);
        const std::string line=drain();
        assert(line.size()==75 && line.starts_with("EH1 NONCE "));
        const auto sig=sign(signer?signer:host,"Erhai-Control-1\n"+line.substr(10,64)+"\n"+op+"\n");
        return "EH1 "+op+" "+sig+"\n";
    }
};
static void cableTest() {
    using S=SessionSignals;
    struct Model {
        uint32_t high=0x10,super=0x208;
        bool ready=true,failHigh=false;
        std::vector<unsigned> writes;
        bool allowed() const {return ready;}
        uint32_t read(unsigned off) const {
            assert(off==S::ss || off==S::hs);
            return off==S::hs?high:super;
        }
        void write(unsigned off,uint32_t v) {
            assert(ready && (off==S::ss || off==S::hs));
            const auto mask=off==S::ss?S::ssMask:S::hsMask;
            assert(!((v^read(off))&~mask));
            writes.push_back(off);
            if (off==S::ss) super=v;
            else if (!failHigh) high=v;
        }
    } io;
    S session{};
    assert(!session.enable(io,false) && io.writes.empty());
    io.ready=false;
    assert(!session.enable(io,true) && io.writes.empty());
    io.ready=true;
    auto before=io.high; io.high=~0u;
    assert(!session.enable(io,true) && io.writes.empty());
    io.high=before;
    io.failHigh=true;
    assert(!session.enable(io,true) && !session.active && io.super==0x208);
    io.failHigh=false;io.writes.clear();
    assert(session.enable(io,true) && session.active && session.changed);
    assert((io.writes==std::vector<unsigned>{S::ss,S::hs}));
    io.high|=0x40;
    assert(session.restore(io) && !session.active && io.high==0x50 && io.super==0x208);
    assert((io.writes==std::vector<unsigned>{S::ss,S::hs,S::hs,S::ss}));
    io.high|=S::hsMask;io.super|=S::ssMask;io.writes.clear();
    assert(session.enable(io,true) && !session.changed);
    assert(session.restore(io) && io.writes.empty());
    io.high=io.super=0;
    assert(session.enable(io,true));
    io.ready=false;io.writes.clear();
    assert(!session.restore(io) && io.writes.empty());
    puts("PASS external-power and USB role gates, HS/SS session order, register preservation and detach rollback");
}
int main(){
    cableTest();
    Mock m;
    uint64_t t=100;
    for(auto op:{"STATUS","WIFI","BATTERY","BOOTLOADER"}) {
        auto q=m.command(op,t);
        for (char c:q) m.send(std::string(1,c),t+3);
        assert(m.drain()==std::string("EH1 OK ")+op+" 3\nOK\n");
        m.send(q,t+10);assert(m.drain()=="EH1 ERROR\n");t+=1000;
    }
    auto alt=makeKey();
    auto q=m.command("BOOTLOADER",t,alt); CFRelease(alt);
    m.send(q,t);assert(m.drain()=="EH1 ERROR\n");t+=500;
    q=m.command("WIFI",t);q.replace(4,4,"BOOTLOADER");
    m.send(q,t);assert(m.drain()=="EH1 ERROR\n");t+=500;
    q=m.command("BOOTLOADER",t);m.s.disconnect();m.send(q,t);
    assert(m.drain()=="EH1 ERROR\n");t+=500;
    q=m.command("STATUS",t);t+=12001;m.send(q,t);
    assert(m.drain()=="EH1 ERROR\n");t+=500;
    for(auto op:{"RESET","READ","WRITE","SHELL","INPUT","FLASH"}) {
        m.send(m.command(op,t),t);assert(m.drain()=="EH1 ERROR\n");t+=500;
    }
    q=m.command("BOOTLOADER",t);
    m.send(q+q,t);assert(m.drain()=="EH1 ERROR\n");t+=500;
    for(auto v:{std::string(4096,'a')+"\n",std::string("a\0b\n",4),std::string("EH1 HELLO\r\n")}) {
        m.send(v,t);assert(m.drain()=="EH1 ERROR\n");t+=500;
    }
    m.disable=true;m.send("EH1 HELLO\n",t);assert(m.drain()=="EH1 ERROR\n");
    assert(m.actions==4 && m.boots==1);
    using namespace sm8750usb;
    uint8_t d[256]{};
    assert(deviceDescriptor(d,sizeof d,kProduct)==18 && d[8]==9 && d[9]==0x12 && d[10]==1 && !d[11]);
    for(bool hs:{false,true}) {
        assert(configDescriptor(d,sizeof d,2,hs,1,false)==75 && d[4]==2);
        unsigned endpoints=0;
        for(unsigned i=0;i<75;i+=d[i]) {assert(d[i] && d[i]+i<=75);if(d[i+1]==5)++endpoints;}
        assert(endpoints==3);
    }
    assert(!strcmp(kStrings[2],"Erhai iPadOS Control") && !strcmp(kStrings[3],"ERHAICTL"));
    assert(stringDescriptor(d,sizeof d,5)==0);
    puts("PASS single CDC ACM, P-256 signed commands, fragmentation, replay, timeout, rejection, no unsolicited I/O");
}
