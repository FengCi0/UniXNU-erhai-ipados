// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 development-only USB device. The shipping macOS monitor,
// network, user pipe and raw memory helpers are not linked here.
#ifdef ERHAI_IPADOS27
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/random.h>
#include "ErhaiUsbProtocol.h"
#if defined(ERHAI_USB_REMOTE)
#ifndef ERHAI_USB_PAIRED
#error "Remote development requires a paired controller"
#endif
#include "ErhaiUsbPreview.h"
#include "Sm8750DpuFlipClient.h"
namespace sm8750dpu {
bool erhaiDpuServing();
IOReturn scanoutRead(Sm8750DpuScanoutRequest *, Sm8750DpuScanoutDiagnostics *);
}
extern "C" {
extern volatile uint32_t native_legacy_panel_off, native_touch_hid_reports, native_touch_count;
void erhai_dpu_stats(uint32_t v[9]);
int erhai_usb_touch(unsigned,unsigned,unsigned,unsigned,unsigned);
int erhai_usb_touch_state(void);
void erhai_usb_touch_cancel(void);
int erhai_usb_remote_snapshot(char *,unsigned);
}
#endif

extern "C" int erhai_usb_snapshot(char *,unsigned);
#if defined(ERHAI_USB_PAIRED)
#include "ErhaiUsbPeer.h"
#include "ErhaiUsbDma.h"
#include "Dwc3Gadget.h"
#include "Sm8750UsbHw.h"
#include "ErhaiUsbSession.h"
#include "smmu/Sm8750SmmuLock.h"

// XNU's trimmed headers lack these declarations. Use the linked 2023
// corecrypto provider (ccec/corecrypto/ccec.h); a P-256 public context is
// a 16-byte aligned header followed by three 32-byte coordinates.
extern "C" {
struct ccec_cp;
struct ccec_pub_ctx;
struct ccdigest_info;
const struct ccec_cp *ccec_cp_256(void);
const struct ccdigest_info *ccsha256_di(void);
int ccec_x963_import_pub(const struct ccec_cp *,size_t,const uint8_t *,struct ccec_pub_ctx *);
int ccec_verify_msg(struct ccec_pub_ctx *,const struct ccdigest_info *,
                    size_t,const uint8_t *,size_t,const uint8_t *,uint8_t *);
int erhai_wifi_snapshot(char *,unsigned);
int erhai_battery_snapshot(char *,unsigned);
int erhai_battery_external(void);
int erhai_battery_data_allowed(void);
int boot_reset_probe(char *,unsigned);
int boot_reset_mark_bootloader(char *,unsigned);
int reboot_kernel(int,char *);
}

static int statusLine(char *,unsigned);
namespace {
using namespace sm8750usb;
using namespace sm8750hw;
namespace dma=erhai_usb_dma;
using erhai_usb::Operation;
static_assert(dma::kBytes==Layout::kBytes && dma::kSid==kUsbStream && kSmmuBytes==dma::kSmmuBytes);
static_assert(sizeof kErhaiUsbPeer==65 && kErhaiUsbPeer[0]==4);
enum Item { Stage, Error, Configured, Resets, Rx, Tx, Auth, Reject, Boot,
            External, Signals, EventCount, Setups, Connects, Items };
uint32_t metrics[Items];
#ifdef ERHAI_USB_REMOTE
uint32_t inputEnabled,remoteMetrics[4];
struct Sample {
    uint8_t *dst;
    unsigned bytes,scale;
};
bool displayReady() {
    return !__atomic_load_n(&native_legacy_panel_off,__ATOMIC_ACQUIRE) &&
           sm8750dpu::erhaiDpuServing();
}
int sampleCurrent(void *ctx,const OSObject *surface,IOMemoryMap *map,uint64_t offset,
                  uint32_t stride,uint32_t w,uint32_t h) {
    if (!surface || !map || !displayReady() || !map->getVirtualAddress()) return -1;
    const auto &r=*static_cast<Sample *>(ctx);
    const auto *src=reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
    return erhai_usb::sample(r.dst,r.bytes,r.scale,src,map->getLength(),offset,stride,w,h)?0:-2;
}
#endif
unsigned launched;
// Only the paired, bounded test boot can attest to a detached USB
// data session. An old observation, data activity or worker exit revokes it.
bool chargeWindow;
uint64_t idleSince, idleObserved, chargeStarted;
uint32_t idleEpoch;
bool hadHost, lostHost;
extern "C" volatile uint32_t boot_log_state, boot_log_rounds, boot_log_errors;
void set(Item i,unsigned v) { __atomic_store_n(&metrics[i],v,__ATOMIC_RELAXED); }
unsigned get(Item i) { return __atomic_load_n(&metrics[i],__ATOMIC_RELAXED); }
uint64_t micros() {
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return ns/1000;
}
void syncIO() { __asm__ volatile("dsb sy" ::: "memory"); }

struct Region {
    IOMemoryMap *mapping;
    uintptr_t va;
    bool open(uint64_t base,unsigned len) {
        IODeviceMemory *m=IODeviceMemory::withRange(base,len);
        if (!m) return false;
        mapping=m->map(kIOMapAnywhere|kIOMapInhibitCache);
        m->release();
        if (!mapping) return false;
        va=uintptr_t(mapping->getVirtualAddress());
        return va!=0;
    }
    void close() { OSSafeReleaseNULL(mapping); va=0; }
    uint32_t read(unsigned off) const {
        uint32_t v;
        __asm__ volatile("ldr %w0, [%1]":"=r"(v):"r"(va+off):"memory");
        return v;
    }
    void write(unsigned off,uint32_t v) const {
        __asm__ volatile("str %w0, [%1]"::"r"(v),"r"(va+off):"memory");
        syncIO();
    }
};
struct Buffer {
    IOBufferMemoryDescriptor *desc;
    void *ptr;
    uint64_t phys;
    bool allocate(unsigned size) {
        desc=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
             IOOptionBits(kIODirectionInOut)|IOOptionBits(kIOMemoryPhysicallyContiguous)|
             IOOptionBits(kIOMemoryMapperNone),size,0xffffff000ull);
        if (!desc) return false;
        if (desc->prepare()!=kIOReturnSuccess) { OSSafeReleaseNULL(desc);return false; }
        IOByteCount len=0;
        phys=desc->getPhysicalSegment(0,&len,kIOMemoryMapperNone);
        ptr=desc->getBytesNoCopy();
        if (!phys || !ptr || (phys&4095) || len<size) return false;
        bzero(ptr,size);
        return true;
    }
    void clean(unsigned size) {
        for (unsigned i=0;i<size;i+=64)
            __asm__ volatile("dc civac, %0"::"r"(uintptr_t(ptr)+i):"memory");
        syncIO();
    }
    void drop() {
        if (desc) { desc->complete();OSSafeReleaseNULL(desc); }
        ptr=nullptr;phys=0;
    }
};
Region gcc,core,smmu,qs;
constinit erhai_usb::SessionSignals signals{};
Buffer tables,bounce;
IOMemoryMap *uncached;
constinit dma::State window{};
constexpr unsigned gccBase=0x39000;
bool powered() {
    const unsigned gdsc=gcc.read(kGccUsb30Gdsc-gccBase);
    return gdsc!=~0u && (gdsc&kGdscPwrOn) && !(gdsc&kGdscSwCollapse) &&
           !((gcc.read(kGccUsb30Master-gccBase)|gcc.read(kGccCfgNocUsb3Axi-gccBase)|
              gcc.read(kGccAggreUsb3Axi-gccBase))&kCbcrClkOff);
}
bool device() {
    if (!powered()) return false;
    const unsigned g=core.read(dwc3::GCTL);
    return dwc3::roleOf(g)==dwc3::ROLE_DEVICE && !(g&dwc3::GCTL_CORESOFTRESET) &&
           (core.read(dwc3::GSTS)&dwc3::GSTS_CURMOD_MASK)==dwc3::GSTS_CURMOD_DEVICE;
}
bool halted() {
    if (!device() || (core.read(dwc3::DCTL)&(dwc3::DCTL_RUN_STOP|dwc3::DCTL_CSFTRST))) return false;
    const unsigned status=core.read(dwc3::DSTS);
    return status!=~0u && (status&dwc3::DSTS_DEVCTRLHLT);
}
uint32_t smmuRd(unsigned off) { return smmu.read(off); }
void smmuWr(unsigned off,uint32_t value) { smmu.write(off,value); }
bool ownRoute() {
    return window.active && smmuRd(dma::hw::smrOffset(window.slot))==dma::kMatch &&
           (smmuRd(dma::hw::s2crOffset(window.slot))&0x300ffu)==window.bank &&
           smmuRd(window.cb+dma::hw::kCbTtbr0Lo)==uint32_t(tables.phys) &&
           smmuRd(window.cb+dma::hw::kCbTtbr0Hi)==dma::hw::ttbr0Hi(tables.phys,window.bank) &&
           smmuRd(window.cb+dma::hw::kCbTcr)==dma::hw::kTcrWindow &&
           smmuRd(window.cb+dma::hw::kCbMair0)==dma::hw::kMair0Nc &&
           (smmuRd(window.cb+dma::hw::kCbSctlr)&dma::hw::kSctlrRequired)==dma::hw::kSctlrRequired;
}
bool owned() {
    return ownRoute() && !(smmuRd(window.cb+dma::hw::kCbFsr)&dma::hw::kFsrFaults);
}
bool prepareDma() {
    if (!smmu.open(kSmmu,kSmmuBytes) || !tables.allocate(dma::kTableBytes) ||
        !bounce.allocate(dma::kBytes)) return false;
    auto *t=static_cast<uint64_t *>(tables.ptr);
    if (!dma::build(t,tables.phys,bounce.phys)) return false;
    tables.clean(dma::kTableBytes);
    bounce.clean(dma::kBytes);
    uncached=bounce.desc->createMappingInTask(kernel_task,0,kIOMapAnywhere|kIOMapWriteCombineCache);
    if (!uncached || !uncached->getVirtualAddress() ||
        (uncached->getMapOptions()&kIOMapCacheMask)!=kIOMapWriteCombineCache) return false;
    Sm8750AppsSmmuGuard lock(0x45555342,5,20000);
    if (!lock.held || !dma::plan(window,halted(),smmuRd)) return false;
    const auto deadline=micros()+100000;
    return dma::apply(window,halted(),t,tables.phys,bounce.phys,smmuRd,smmuWr,
                      [deadline]{return micros()>=deadline;});
}
struct Glue {
    bool allowed() const { return device() && owned(); }
    uint32_t read(unsigned off) const { return qs.read(unsigned(kQscratch&4095)+off); }
    void write(unsigned off,uint32_t v) const { qs.write(unsigned(kQscratch&4095)+off,v); }
};
Glue glue;
bool dataCable() {
    const int v=erhai_battery_external();
    set(External,v==1?1u:0u);
    return v==1 && erhai_battery_data_allowed()==1;
}
bool updateSignals(bool attached) {
    if (signals.active==attached) return true;
    const bool ok=attached?signals.enable(glue,true):signals.restore(glue);
    set(Signals,ok?(signals.active?(signals.changed?2u:1u):0u):3u);
    return ok;
}
void cleanup() {
    if (!dma::safeToRelease(window)) {
        Sm8750AppsSmmuGuard lock(0x45555342,5,20000);
        if (!lock.held) return;
        const auto deadline=micros()+100000;
        if (!dma::restore(window,halted(),smmuRd,smmuWr,[deadline]{return micros()>=deadline;})) return;
    }
    if (!dma::safeToRelease(window)) return;
    OSSafeReleaseNULL(uncached);
    bounce.drop();tables.drop();smmu.close();core.close();qs.close();gcc.close();
}

// Extract only fixed decimal fields. Never forward kernel text, identifiers,
// scan results, addresses, passwords or other authentication material.
unsigned field(const char *s,const char *name,unsigned missing=0) {
    const size_t n=erhai_usb::width(name);
    for (;*s;++s) {
        if (*s!=' ' || strncmp(s+1,name,n) || s[1+n]!='=') continue;
        const char *p=s+n+2;
        const bool negative=*p=='-';
        if (negative) ++p;
        unsigned v=0;
        while (*p>='0' && *p<='9') v=v*10u+unsigned(*p++-'0');
        return negative?0u-v:v;
    }
    return missing;
}
struct Hal {
    erhai_usb::Session session;
    alignas(16) uint8_t context[128];
    char scratch[1536];
    bool dtr, refused, timed, restarting;
    uint64_t restartAt;
#ifdef ERHAI_USB_REMOTE
    // Development builds only. Every operation has its own challenge.
    // Buffer lifetime is confined to one pull, never a recording ring.
    erhai_usb::Preview preview;
    uint8_t *pixels;
    unsigned storage;
    uint64_t sessionEnd;
    bool visible() const {
        return dtr && !restarting && !refused && signals.active &&
               micros()<sessionEnd && displayReady();
    }
    bool idle() const {return !__atomic_load_n(&native_touch_count,__ATOMIC_ACQUIRE);}
    uint32_t reports() const {return __atomic_load_n(&native_touch_hid_reports,__ATOMIC_ACQUIRE);}
    uint32_t displayGeneration() const {
        uint32_t v[9];
        erhai_dpu_stats(v);
        return v[1];
    }
    void enableInput(bool on) {__atomic_store_n(&inputEnabled,unsigned(on),__ATOMIC_RELEASE);}
    void cancel() {erhai_usb_touch_cancel();}
    bool touch(const erhai_usb::Gesture &g) {
        return erhai_usb_touch(g.x0,g.y0,g.x1,g.y1,g.ms)==0;
    }
    int touchState() const {return erhai_usb_touch_state();}
    uint8_t *allocate(unsigned n) {
        if (!n || n>erhai_usb::maxBody) return nullptr;
        if (!pixels) {
            pixels=static_cast<uint8_t *>(IOMallocZeroData(n));
            if (pixels) storage=n;
        }
        return storage==n?pixels:nullptr;
    }
    void scrub(unsigned n) {if (pixels && n==storage) bzero(pixels,n);}
    void dispose() {
        if (pixels) {
            scrub(storage);
            IOFreeData(pixels,storage);
            pixels=nullptr;storage=0;
        }
    }
    int capture(uint8_t *dst,unsigned bytes,unsigned scale) {
        Sample sample{dst,bytes,scale};
        Sm8750DpuScanoutRequest r{sampleCurrent,&sample,-1,false};
        Sm8750DpuScanoutDiagnostics d{};
        const auto rc=sm8750dpu::scanoutRead(&r,&d);
        if (rc!=kIOReturnSuccess || r.error || !d.before.available || !d.before.surface ||
            !d.after.available || !d.after.surface) return -1;
        return r.changed?1:0;
    }
    void copyChunk(uint8_t *out,unsigned pos,unsigned n) {
        // The USB DMA window is never mapped onto the display surface.
        __builtin_memcpy(out,pixels+pos,n);
    }
    bool remote(const erhai_usb::RemoteRequest &r,uint64_t now) {
        return preview.start(*this,r,now);
    }
    void advance() {
        preview.run(*this,session,micros()/1000);
        __atomic_store_n(&remoteMetrics[0],preview.frames,__ATOMIC_RELAXED);
        __atomic_store_n(&remoteMetrics[1],preview.gestures,__ATOMIC_RELAXED);
        __atomic_store_n(&remoteMetrics[2],preview.aborted,__ATOMIC_RELAXED);
        __atomic_store_n(&remoteMetrics[3],preview.unstable,__ATOMIC_RELAXED);
    }
#endif
    void disconnect() {
        dtr=false;
#ifdef ERHAI_USB_REMOTE
        preview.stop(*this);
#endif
        session.disconnect();
    }
    uint32_t rd(uint32_t off) {
        if (refused || !powered() || dwc3::isXhciReg(off) || off>=kDwc3Bytes ||
            (dwc3::isDeviceReg(off) && !device())) {
            refused=true;return 0;
        }
        return core.read(off);
    }
    void wr(uint32_t off,uint32_t v) {
        if (refused || off>=kDwc3Bytes || dwc3::isXhciReg(off) || !device()) {refused=true;return;}
        core.write(off,v);
    }
    void barrier() { syncIO(); }
    void udelay(unsigned us) { if (us>=1000 && !(us%1000)) IOSleep(us/1000);else IODelay(us); }
    uint64_t nowUs() {return micros();}
    uint8_t *dma() {return reinterpret_cast<uint8_t *>(uncached->getVirtualAddress());}
    uint64_t dmaPhys() {return erhai_usb_dma::kIova;}
    void note(const char *,...) {}
    bool usbcEmpty(uint32_t *n) { *n=0;return false; }
    bool sessionOverride(bool) {return false;}
    unsigned netTxNext(uint8_t *,unsigned) {return 0;}
    unsigned netRxSpace() {return 0;}
    bool netRxFrame(const uint8_t *,unsigned) {return false;}
    void netRxDone() {}
    void netLink(bool,uint32_t) {}
    bool random(uint8_t *b,unsigned n) {
        read_random(b,n);
        unsigned any=0;
        for (unsigned i=0;i<n;++i) any|=b[i];
        return any!=0;
    }
    bool verify(const uint8_t *msg,size_t n,const uint8_t *sig,size_t bytes) {
        auto *pub=reinterpret_cast<ccec_pub_ctx *>(context);
        return ccec_verify_msg(pub,ccsha256_di(),n,msg,bytes,sig,nullptr)==0;
    }
    int reply(Operation op,char *out,unsigned size) {
        if (restarting) return 0;
        switch (op) {
        case Operation::Status:return statusLine(out,size);
        case Operation::Wifi: {
            bzero(scratch,sizeof scratch);
            const int n=erhai_wifi_snapshot(scratch,sizeof scratch);
            if (n<=0 || unsigned(n)>=sizeof scratch || field(scratch,"v4ready",~0u)>1u) return 0;
            const int r=snprintf(out,size,"[wifi] stage=%u err=%d en0=%u scans=%u joins=%u assoc=%u ipv4=%u ready=%u rx=%u tx=%u\n",
                 field(scratch,"stage"),int(field(scratch,"err")),field(scratch,"en0"),field(scratch,"scans"),
                 field(scratch,"joins"),field(scratch,"assoc"),field(scratch,"ipv4"),field(scratch,"v4ready"),
                 field(scratch,"rx"),field(scratch,"tx"));
            bzero(scratch,sizeof scratch);
            return r;
        }
        case Operation::Battery: {
            const int r=erhai_battery_snapshot(out,size);
            return r>0?r:snprintf(out,size,"[battery] ready=0\n");
        }
        case Operation::Bootloader: {
            // Timed test images already own the return marker and watchdog.
            if (timed || boot_reset_probe(scratch,sizeof scratch) ||
                boot_reset_mark_bootloader(scratch,sizeof scratch)) return 0;
            restarting=true;restartAt=micros()+500000;
            set(Boot,1);
            return snprintf(out,size,"[boot] accepted=1\n");
        }
        default:return 0;
        }
    }
    void lineState(unsigned port,uint16_t value) {
        if (port) return;
        dtr=(value&1u)!=0;
        if (!dtr) disconnect();
    }
    unsigned txFill(unsigned port,uint8_t *out,unsigned cap) {
        if (port || !dtr) return 0;
#ifdef ERHAI_USB_REMOTE
        const unsigned n=preview.transmit(*this,session,out,cap);
#else
        const unsigned n=session.take(out,cap);
#endif
        set(Tx,get(Tx)+n);return n;
    }
    unsigned rxSpace(unsigned port) {
#ifdef ERHAI_USB_REMOTE
        if (preview.busy()) return 0;
#endif
        return port || session.remaining || restarting?0u:4096u;
    }
    void rxData(unsigned port,const uint8_t *p,unsigned n) {
        if (port || !dtr || restarting) return;
        set(Rx,get(Rx)+n);
#ifdef ERHAI_USB_REMOTE
        if (preview.busy()) {disconnect();return;}
        const unsigned previousFailures=session.rejected;
#endif
        session.feed(*this,p,n,micros()/1000);
#ifdef ERHAI_USB_REMOTE
        if (previousFailures!=session.rejected) preview.stop(*this);
#endif
        set(Auth,session.accepted);set(Reject,session.rejected);
    }
};
constinit Hal hal{};
constinit Gadget<Hal> gadget{};

int bringup() {
    if (ccec_x963_import_pub(ccec_cp_256(),sizeof kErhaiUsbPeer,kErhaiUsbPeer,
                             reinterpret_cast<ccec_pub_ctx *>(hal.context))) return -1;
    // Leave the gadget idle on a dedicated charger. No changes to the
    // physical USB-C role, PMIC current limit or D+/D- switch.
    while (!dataCable()) IOSleep(250);
    set(Stage,2);
    if (!gcc.open(kGcc+gccBase,4096) || !powered()) return -2;
    // No cold start or USB host takeover. A powered, inherited device
    // controller with one ACM port must exist before touching DCTL.
    if (!core.open(kDwc3,kDwc3Bytes) || !device()) return -3;
    if (!qs.open(kQscratch&~4095ull,4096)) return -14;
    const unsigned id=hal.rd(dwc3::GSNPSID)>>16;
    const unsigned params=hal.rd(dwc3::GHWPARAMS3);
    const unsigned inputs=(params>>18)&31u, total=(params>>12)&63u;
    if ((id!=0x5533 && id!=0x3331 && id!=0x3332) ||
        params==~0u || inputs<3 || total<inputs+3 || total>32) return -4;
    set(Stage,3);
    gadget.bind(&hal,1,kProduct,0,false);
    if (!gadget.halt(100) || !halted() || hal.refused) return -5;
    set(Stage,4);
    if (!prepareDma()) return window.error?window.error-100:-6;
    set(Stage,5);
    uint32_t waited=0;
    if (!gadget.softReset(id!=0x5533,&waited) || !halted() || !owned() || hal.refused) return -7;
    if (!gadget.init() || hal.refused || !owned()) return -8;
    {
        Sm8750AppsSmmuGuard lock(0x45555342,5,20000);
        if (!lock.held || !halted() || !dma::verify(window,smmuRd) ||
            hal.rd(dwc3::GEVNTADRLO)!=dma::kIova || hal.rd(dwc3::GEVNTADRHI)!=0 ||
            hal.rd(dwc3::GEVNTSIZ)!=(dwc3::GEVNTSIZ_INTMASK|Layout::kEventBytes) || hal.refused)
            return -13;
    }
    set(Stage,6);
    if (!dataCable() || !updateSignals(true)) return -15;
    if (!gadget.run(50) || hal.refused) return -9;
    set(Stage,7);
    return 0;
}

void service(void *,wait_result_t) {
#ifdef ERHAI_USB_REMOTE
    hal.sessionEnd=micros()+900000000ull;
#endif
    int result=bringup();
    uint64_t nextCable=0;
    while (!result) {
        if (!device() || !owned() || hal.refused || gadget.wedged()) { result=-10;break; }
        if (micros()>=nextCable) {
            const bool cable=dataCable();
            if (!cable) hal.disconnect();
            if (!updateSignals(cable)) {result=-16;break;}
            nextCable=micros()+250000;
        }
        const unsigned events=gadget.poll();
#ifdef ERHAI_USB_REMOTE
        if (hal.dtr) hal.advance();
#endif
        gadget.pump();
        // Do not use the legacy monitor's automatic disconnect/restart.
        if (gadget.wedged() || hal.refused) { result=-10;break; }
        set(Configured,gadget.configured()?1u:0u);
        set(Resets,gadget.stats.resets);
        set(EventCount,gadget.stats.events);
        set(Setups,gadget.stats.setups);
        set(Connects,gadget.stats.connects);
        if (chargeWindow) {
            const uint64_t now=micros();
            if (gadget.configured() && get(Auth)>0) hadHost=true;
            if (hadHost && gadget.stats.disconnects && !gadget.configured()) lostHost=true;
            bool idle=lostHost && get(Auth)>0 && !get(Reject) && !hal.dtr && !hal.restarting &&
                !gadget.configured() && !gadget.ep0Active() && !signals.active &&
                !get(Signals) && get(External)==1 && !events;
            // restore() respects ABL's original bits. Never clear inherited
            // bits just to qualify the trial. Verify the actual inputs too.
            if (idle) idle=glue.allowed() &&
                !(glue.read(erhai_usb::SessionSignals::hs)&sm8750hw::kQsUtmiOtgVbusValid) &&
                !(glue.read(erhai_usb::SessionSignals::ss)&sm8750hw::kQsLane0PwrPresent);
            if (!idle) {
                if (idleSince) __atomic_add_fetch(&idleEpoch,1u,__ATOMIC_RELEASE);
                idleSince=0;
            }
            else if (!idleSince) idleSince=now;
            __atomic_store_n(&idleObserved,idleSince && now>=idleSince+500000 ? now : 0ull,__ATOMIC_RELEASE);
        }
        if (hal.restarting && micros()>=hal.restartAt) break;
        IOSleep(events || gadget.ep0Active() || hal.dtr?2:12);
    }
    __atomic_store_n(&idleObserved,0ull,__ATOMIC_RELEASE);
    if (get(Stage)<5) cleanup();
    else if (!hal.refused && device() && ownRoute() && gadget.halt(100) && halted()) {
        (void)signals.restore(glue);
        cleanup();
    }
    hal.disconnect();
    set(Configured,0);
    set(Error,unsigned(result));
    if (hal.restarting) {
        set(Stage,8);
        char reason[]="Erhai USB operator";
        reboot_kernel(0,reason);
        set(Error,unsigned(-11));
    }
    thread_terminate(current_thread());
}
} // namespace

extern "C" void sheng_usb_probe(void) {
    unsigned arg=0,timed=0;
    if (!PE_parse_boot_argn("usb",&arg,sizeof arg) || arg!=1 ||
        __atomic_exchange_n(&launched,1u,__ATOMIC_ACQ_REL)) return;
    PE_parse_boot_argn("autoreset",&timed,sizeof timed);
    hal.timed=timed!=0;
    chargeWindow=timed==105;
    chargeStarted=micros();
    set(Stage,1);
    thread_t t=THREAD_NULL;
    if (kernel_thread_start(service,nullptr,&t)==KERN_SUCCESS) thread_deallocate(t);
    else set(Error,unsigned(-12));
}

extern "C" int erhai_usb_charge_idle(void) {
    const auto g=__atomic_load_n(&idleEpoch,__ATOMIC_ACQUIRE);
    const auto at=__atomic_load_n(&idleObserved,__ATOMIC_ACQUIRE);
    const auto now=micros();
    const auto rounds=__atomic_load_n(&boot_log_rounds,__ATOMIC_ACQUIRE);
    return at && now>=at && now-at<=100000 && get(Stage)==7 && !get(Error) &&
           now>=chargeStarted && now-chargeStarted<82000000 && rounds && rounds<=41 &&
           __atomic_load_n(&boot_log_state,__ATOMIC_ACQUIRE)==2 &&
           !__atomic_load_n(&boot_log_errors,__ATOMIC_ACQUIRE) &&
           get(External)==1 && !get(Signals) && !get(Configured) &&
           g<0x7fffffffu && g==__atomic_load_n(&idleEpoch,__ATOMIC_ACQUIRE) &&
           at==__atomic_load_n(&idleObserved,__ATOMIC_ACQUIRE) ? int(g+1) : 0;
}
static int statusLine(char *dst,unsigned bytes) {
    if (!dst || bytes<160) return 0;
    const int n=snprintf(dst,bytes,"[usb] stage=%u err=%d cfg=%u reset=%u rx=%u tx=%u auth=%u fail=%u boot=%u\n",
        get(Stage),int(get(Error)),get(Configured),get(Resets),get(Rx),get(Tx),get(Auth),get(Reject),get(Boot));
    return n>0 && unsigned(n)<bytes?n:0;
}
extern "C" int erhai_usb_snapshot(char *dst,unsigned bytes) {
    const int n=statusLine(dst,bytes);
    if (!n || bytes-unsigned(n)<128) return n;
    const int extra=snprintf(dst+n,bytes-unsigned(n),
        "[usb-link] ext=%u session=%u events=%u connects=%u setups=%u\n",
        get(External),get(Signals),get(EventCount),get(Connects),get(Setups));
    const int size=extra>0 && unsigned(extra)<bytes-unsigned(n)?n+extra:n;
#ifdef ERHAI_USB_REMOTE
    return size+erhai_usb_remote_snapshot(dst+size,bytes-unsigned(size));
#else
    return size;
#endif
}
#ifdef ERHAI_USB_REMOTE
extern "C" bool erhai_usb_remote_active(void) {
    return __atomic_load_n(&inputEnabled,__ATOMIC_ACQUIRE)!=0;
}
extern "C" int erhai_usb_remote_snapshot(char *dst,unsigned bytes) {
    if (!dst || bytes<112) return 0;
    unsigned v[4];
    for (unsigned i=0;i<4;++i) v[i]=__atomic_load_n(&remoteMetrics[i],__ATOMIC_RELAXED);
    const int n=snprintf(dst,bytes,"[usb-view] frames=%u gestures=%u aborted=%u unstable=%u\n",
                         v[0],v[1],v[2],v[3]);
    return n>0 && unsigned(n)<bytes?n:0;
}
#endif
#else
// A clean checkout carries no pairing. Do not enumerate a command port.
extern "C" int erhai_usb_charge_idle(void) {return 0;}
extern "C" void sheng_usb_probe(void) {}
extern "C" int erhai_usb_snapshot(char *,unsigned) {return 0;}
#endif
#endif
