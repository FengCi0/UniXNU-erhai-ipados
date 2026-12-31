// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dedicated, unattended OPD2413 installer. Built one operation per RAM image.
// No filesystem, script, secret, shell command or offset is accepted over USB.
// Only the pre-reviewed GPT pair or the fixed, SHA-pinned OS stream is writable.
#include <asm/fcntl.h>
#include <asm/unistd.h>
#include <asm/ioctl.h>
#include "LayoutOps.h"
#include "WifiSha256.h"
#include "Plan.h"
using namespace install;
using namespace sm8750wifi;

#if (defined(RUN_GPT)+defined(RUN_ROOT)+defined(RUN_ANDROID))!=1
#error "Exactly one operation"
#endif

extern "C" void *memset(void *p,int v,size_t n) {
    auto s=(volatile uint8_t *)p; while(n--)*s++=(uint8_t)v; return p;
}
extern "C" void *memcpy(void *p,const void *q,size_t n) {
    auto s=(volatile uint8_t *)p;auto d=(const uint8_t*)q;while(n--)*s++=*d++;return p;
}
static inline long sys(long nr,long a=0,long b=0,long c=0,long d=0,long e=0,long f=0) {
    register long n __asm__("x8")=nr;
    register long x0 __asm__("x0")=a;
    register long x1 __asm__("x1")=b;
    register long x2 __asm__("x2")=c;
    register long x3 __asm__("x3")=d;
    register long x4 __asm__("x4")=e;
    register long x5 __asm__("x5")=f;
    __asm__ volatile("svc 0":"+r"(x0):"r"(n),"r"(x1),"r"(x2),"r"(x3),"r"(x4),"r"(x5):"memory");
    return x0;
}
static long openFile(const char *s,long flags=0) {return sys(__NR_openat,-100,(long)s,flags|O_CLOEXEC);}
static void closeFile(long f) {if(f>=0)sys(__NR_close,f);}
#ifndef RUN_GPT
static bool digest(const uint8_t *s,size_t n,const uint8_t *pin) {
    Sha256 ctx{};uint8_t sum[32];
    sha256Update(ctx,s,n);sha256Final(ctx,sum);
    return sha256Same(sum,pin);
}
#endif
static bool receive(uint8_t *p,size_t n,int seconds=75) {
    struct Poll {int fd;short events,revents;};
    struct Ts {long s,n;};
    while(n) {
        Poll f{0,1,0};Ts timeout{seconds,0};
        if(sys(__NR_ppoll,(long)&f,1,(long)&timeout)!=1 || !(f.revents&1))return false;
        long k=sys(__NR_read,0,(long)p,n>262144?262144:n);
        if(k<=0)return false;
        n-=k;p+=k;
    }
    return true;
}
static bool send(const char *s) {
    size_t n=0;while(s[n])++n;
    while(n) {
        long k=sys(__NR_write,1,(long)s,n);
        if(k<=0)return false;
        s+=k;n-=k;
    }
    return true;
}
static bool number(unsigned x) {
    char buf[16];char *q=buf+sizeof(buf);
    *--q=0;*--q='\n';
    do {*--q=char('0'+x%10);x/=10;}while(x);
    return send(q);
}
static bool command(const char *s,int timeout=20) {
    for(size_t i=0;s[i];i++) {
        uint8_t b;
        if(!receive(&b,1,timeout) || b!=(uint8_t)s[i])return false;
    }
    return true;
}
alignas(block) static uint8_t live[captureBytes];
#ifndef RUN_GPT
alignas(block) static uint8_t a[partBytes];
#endif
alignas(block) static uint8_t b[partBytes];
struct Device {
    long fd=-1;
    bool init(const char *path,uint64_t size,bool writable) {
        // O_DIRECT on all media accesses, O_EXCL|O_RDWR|O_DSYNC on the single write target.
        fd=openFile(path,O_DIRECT | (writable?(O_EXCL|O_RDWR|O_DSYNC):O_RDONLY));
        uint64_t bytes=0;
        uint32_t sector=0;
        return fd>=0 && sys(__NR_ioctl,fd,_IOR(0x12,114,size_t),(long)&bytes)==0 && bytes==size*block &&
            sys(__NR_ioctl,fd,_IO(0x12,104),(long)&sector)==0 && sector==block;
    }
    bool read(uint64_t lba,uint8_t *p,size_t n) const {
        return fd>=0 && n && n<=partBytes && sys(__NR_pread64,fd,(long)p,n,lba*block)==(long)n;
    }
    bool capture(uint8_t *p) const {
        return read(0,p,6*block) && read(end,p+6*block,5*block);
    }
    bool write(uint64_t lba,const uint8_t *p,size_t n) const {
#ifdef RUN_GPT
        if(!gptTarget(lba,n))return false;
#elif defined(RUN_ROOT)
        if(!ipadTarget(lba,n))return false;
#elif defined(RUN_ANDROID)
        // Only the leading signature region of the newly shortened userdata,
        // so Android's own formattable, encrypted /data setup can run.
        if(lba!=0 || n!=4*1024*1024)return false;
        for(size_t i=0;i<n;i++)if(p[i])return false;
#endif
        return fd>=0 && sys(__NR_pwrite64,fd,(long)p,n,lba*block)==(long)n && sys(__NR_fsync,fd)==0 &&
            read(lba,b,n) && equal(p,b,n);
    }
    void close(){closeFile(fd);fd=-1;}
};

static bool confirm() {
    // After the Mac opens ACM, it must identify this exact one-shot plan.
    for(unsigned i=0;i<40;i++) {
        if(!send("\nERHAIDUAL READY " PLAN_ID "\n"))return false;
        uint8_t start=0;
        if(!receive(&start,1,2))continue;
        return start=='O' && command("PEN " PLAN_ID "\n");
    }
    return false;
}

#if defined(RUN_ROOT)
alignas(block) static uint8_t manifest[block];
static int readTemp(const char *path) {
    // Peak available CPU sensor, milli-Celsius. No other telemetry.
    long f=openFile(path);
    if(f<0)return -1;
    char v[24]={};long n=sys(__NR_read,f,(long)v,22);closeFile(f);
    if(n<2)return -1;
    int t=0;
    for(int i=0;i<n && v[i]>='0' && v[i]<='9' && t<200000;i++)t=10*t+v[i]-'0';
    return t;
}
static int peak=0;
static int thermal() {
    int high=-1;
    char name[]="/run/cpu-00";
    for(unsigned i=0;i<16;i++) {
        name[9]=char('0'+i/10);name[10]=char('0'+i%10);
        int t=readTemp(name);
        if(t>1000 && t>high)high=t;
    }
    if(high>peak)peak=high;
    return high;
}
static bool cool() {
    for(unsigned waited=0;waited<75;waited++) {
        int t=thermal();
        if (t<0 || t>95000)return false;
        if(t<(waited?69000:79000))return true;
        struct {long s,ns;} delay{1,0};
        sys(__NR_nanosleep,(long)&delay);
    }
    return false;
}
static int rootWrite(Device &p) {
    if (!p.read(0,a,block) || !p.read(storeOffset,b,block))return 51;
    if (equal(a,(const uint8_t*)"SHNGROOT",8) || equal(b,(const uint8_t*)"SHNGDATA",8))return 52;
    if(!cool())return 53;
    if(!send("ERHAIDUAL STAGED\n") || !command("INSTALL " PLAN_ID "\n"))return 54;
    // The immutable manifest is committed last. Every chunk is hashed in
    // RAM and read back after flush before acknowledging the next chunk.
    for(unsigned i=0;i<total;i++) {
        if(!cool())return 55;
        if(!send("PEAK ") || !number((unsigned)peak) ||
           !send("NEXT ") || !number(i) || !receive(a,partBytes))return 56;
        if(!digest(a,partBytes,chunkSha[i]))return 57;
        if(i==0)memcpy(manifest,a,block);
        const unsigned skip=i?0:1;
        if(!p.write(uint64_t(i)*step+skip,a+skip*block,partBytes-skip*block))return 58;
    }
    if(!cool())return 59;
    memset(a,0,partBytes);
    if(!p.write(logOffset,a,partBytes)||!p.write(logOffset+step,a,partBytes))return 60;
    memcpy(a,storeHeader,64);
    if(!digest(a,provisionBlocks*block,storeSha)||!p.write(storeOffset,a,provisionBlocks*block))return 61;
    if(!p.write(0,manifest,block))return 62;
    return 0;
}
#endif

static int run() {
    if(!confirm())return 10;
    Device disk;
#ifdef RUN_GPT
    if(!disk.init("/run/lun",diskBlocks,true))return 11;
    if(!disk.capture(live)||!equal(live,stock,captureBytes))return 12;
    if(!send("ERHAIDUAL STAGED\n")||!command("INSTALL " PLAN_ID "\n"))return 13;
    int rc=applyGpt(disk,stock,dual,live);
    disk.close();
    return rc;
#else
    if(!disk.init("/run/lun",diskBlocks,false))return 14;
    if(!disk.capture(live)||!equal(live,dual,captureBytes))return 15;
    disk.close();
    Device part;
#ifdef RUN_ROOT
    if(!part.init("/run/ipad",ipadBlocks,true))return 16;
    int rc=rootWrite(part);
    part.close();
    if(rc)return rc;
#else
    // No writes to Android if the OS or Data staging didn't commit.
    if(!part.init("/run/ipad",ipadBlocks,false))return 17;
    if(!part.read(0,a,block) || !digest(a,block,manifestSha) ||
       !part.read(storeOffset,a,block) || !equal(a,(const uint8_t*)"SHNGDATA",8) ||
       !equal(a+16,storeHeader+16,40))return 18;
    part.close();
    if(!part.init("/run/android",androidBlocks,true))return 19;
    if(!send("ERHAIDUAL STAGED\n")||!command("INSTALL " PLAN_ID "\n"))return 20;
    memset(a,0,4*1024*1024);
    if(!part.write(0,a,4*1024*1024))return 21;
    part.close();
#endif
    if(!disk.init("/run/lun",diskBlocks,false) || !disk.capture(live) ||
       !equal(live,dual,captureBytes))return 22;
    disk.close();
    return 0;
#endif
}
extern "C" __attribute__((noreturn)) void _start() {
    int rc=run();
    if(send("ERHAIDUAL RESULT ") && number((unsigned)rc)) (void)command("ACK\n",8);
    sys(__NR_exit,rc);
    __builtin_unreachable();
}
