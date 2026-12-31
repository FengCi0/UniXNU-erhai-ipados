// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opt-in bring-up readout. Use the display's retained GOP map, never a new
// mapping of physical memory. No work in the interrupt or swap paths.
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "Adreno830Status.h"
#include "ErhaiMetalTrace.h"

extern "C" {
extern volatile int native_owner_cache_stage, native_owner_cache_status, native_cryptex_os_stage, native_cryptex_os_status;
extern volatile uint64_t native_ufs_block_failures;
extern volatile uint32_t native_ufs_integrity_failures;
extern volatile unsigned erhai_init_cache_stage;
extern volatile int erhai_init_cache_result, erhai_init_cache_map_result;
extern volatile int native_gpu_addon_stage, native_gpu_addon_status, native_gpu_addon_failed, native_gpu_addon_error;
extern volatile int native_gpu_addon3_stage, native_gpu_addon3_status, native_gpu_addon5_stage, native_gpu_addon5_status;
extern volatile uint32_t native_gop_ready, native_legacy_stage, native_legacy_transfer_calls;
extern volatile uint32_t native_legacy_gpu_fallbacks, native_legacy_gpu_last_status;
extern volatile uint64_t native_gop_gpu_offers, native_gop_gpu_completions, native_gop_gpu_failures;
extern volatile uint32_t native_adreno_ngp_stats[5];
extern volatile uint32_t erhai_cb0_step, erhai_cb0_pages, native_adreno_pool_stats[8];
extern uint32_t erhai_dcvs_inputs, erhai_dcvs_touch_mhz;
void erhai_metal_counters(uint32_t *);
volatile uint32_t erhai_gpu_probe_step, erhai_gpu_probe_rc;
}

#if defined(ERHAI_METAL_DIAGNOSTICS) && ERHAI_METAL_DIAGNOSTICS
namespace {
constexpr unsigned scale=5, columns=64, rows=13+ErhaiMetalTrace::count, inset=96;
constexpr unsigned width=columns*6*scale, height=rows*9*scale;
// 5x7, low bit at the top of each column.
constexpr uint8_t font[][5]={
 {62,81,73,69,62},{0,66,127,64,0},{66,97,81,73,70},{33,65,69,75,49},
 {24,20,18,127,16},{39,69,69,69,57},{60,74,73,73,48},{1,113,9,5,3},
 {54,73,73,73,54},{6,73,73,41,30},
 {126,17,17,17,126},{127,73,73,73,54},{62,65,65,65,34},{127,65,65,34,28},
 {127,73,73,73,65},{127,9,9,9,1},{62,65,73,73,122},{127,8,8,8,127},
 {0,65,127,65,0},{32,64,65,63,1},{127,8,20,34,65},{127,64,64,64,64},
 {127,2,12,2,127},{127,4,8,16,127},{62,65,65,65,62},{127,9,9,9,6},
 {62,65,81,33,94},{127,9,25,41,70},{70,73,73,73,49},{1,1,127,1,1},
 {63,64,64,64,63},{31,32,64,32,31},{63,64,56,64,63},{99,20,8,20,99},
 {7,8,112,8,7},{97,81,73,69,67},{8,8,8,8,8},{64,32,16,8,4},{0,54,54,0,0},{0,96,96,0,0}
};
volatile uint32_t *fb;
unsigned pitch;
unsigned screenHeight;
bool launched;

void draw(unsigned row,const char *text) {
    const uint32_t fg=row==0?0xff6cffce:0xffffffff;
    unsigned cells[columns];
    for(unsigned i=0;i<columns;++i) {
        char c=*text;
        if(c)++text;
        if(c>='a' && c<='z')c=char(c-'a'+'A');
        cells[i]=c>='0' && c<='9'?unsigned(c-'0'):c>='A' && c<='Z'?unsigned(c-'A'+10):
                 c=='-'?36:c=='/'?37:c==':'?38:c=='.'?39:40;
    }
    for(unsigned y=0;y<9*scale;++y) {
        auto *p=fb+(inset+row*9*scale+y)*pitch+inset;
        for(unsigned i=0;i<columns;++i)for(unsigned x=0;x<6;++x) {
            const unsigned bit=y/scale;
            const bool on=cells[i]<40 && x<5 && bit<7 && (font[cells[i]][x]&(1u<<bit));
            for(unsigned n=0;n<scale;++n)*p++=on?fg:0xff101921;
        }
    }
}

void worker(void *,wait_result_t) {
    // Diagnostic builds only. Screen samples stop after about three minutes.
    // Keep startup free of framebuffer traffic until the OS has had time to map its caches.
    IOSleep(20000);
    for(unsigned tick=80;tick<800;) {
        const volatile Adreno830Status &s=adreno830_status;
        char line[columns+1];
        // xnu-panic-screen.c writes this sentinel in the final row. Never
        // overwrite a panic. During PID 1 startup reserve all rows below
        // h/8 for its report even if panic and diagnostic workers overlap.
        const volatile uint32_t *mark=fb+(screenHeight-1)*pitch;
        if(mark[0]==0xc0ffee11u && mark[1]==0x5ceeda7au)break;
        if(erhai_init_cache_stage!=4) {
            if(s.reason && inset+2*9*scale<=screenHeight/8) {
                snprintf(line,sizeof line,"A830 T%u S%u STEP %X WHY %u ERR %08X",tick/4,s.stage,s.step,s.reason,s.ioreturn);
                draw(0,line);
                snprintf(line,sizeof line,"CB0 ALLOC %u PAGES %u POOL %u",erhai_cb0_step,erhai_cb0_pages,native_adreno_pool_stats[0]);
                draw(1,line);
                __asm__ volatile("dsb oshst" ::: "memory");
            }
            IOSleep(1000);
            tick+=4;
            continue;
        }
        const ErhaiMetalRow *bb=nullptr;
        for(const auto &r:erhaiMetalTrace.rows)
            if(__atomic_load_n(&r.published,__ATOMIC_ACQUIRE) && r.backboard)bb=&r;
        // Avoid painting the full startup table over a working desktop.
        // A fault, failed handoff or renderer restart restores the details.
        if(bb && bb->read(bb->stage)==30 && !s.reason && !s.faults && !s.hangs &&
           !native_gop_gpu_failures && !native_legacy_gpu_fallbacks &&
           !__atomic_load_n(&bb->failure,__ATOMIC_RELAXED)) {
            const auto stats=erhaiMetalTrace.frames.summary();
            const auto mode=bb->read(bb->queueMode);
            snprintf(line,sizeof line,"T%u M30 %s MHZ %u TOUCH %u/%u SUB %llu RET %llu",
                     tick/4,mode==2?"PIPE":mode==1?"SINGLE":"UNKNOWN",s.mhz,
                     __atomic_load_n(&erhai_dcvs_inputs,__ATOMIC_RELAXED),
                     __atomic_load_n(&erhai_dcvs_touch_mhz,__ATOMIC_RELAXED),s.submits,s.retired);
            draw(0,line);
            snprintf(line,sizeof line,"GOP %llu/%llu FAIL %llu FALL %u FAULT %u HANG %u",
                     native_gop_gpu_offers,native_gop_gpu_completions,native_gop_gpu_failures,
                     native_legacy_gpu_fallbacks,s.faults,s.hangs);
            draw(1,line);
            snprintf(line,sizeof line,"MS N %u COPY95 %u GAP95 %u MAX %u OVER33 %u",
                     stats.n,stats.service95,stats.gap95,stats.maxGap,stats.over33);
            draw(2,line);
            __asm__ volatile("dsb oshst" ::: "memory");
            IOSleep(1000);
            tick+=4;
            continue;
        }
        uint32_t m[13]={};erhai_metal_counters(m);
        snprintf(line,sizeof line,"A830 T%u GOP %u/%u PROBE %u RC %08X SOC %u",tick/4,native_legacy_stage,
                 native_gop_ready,erhai_gpu_probe_step,erhai_gpu_probe_rc,s.soc_id);
        draw(0,line);
        snprintf(line,sizeof line,"S%u STATE %u STEP %X WHY %u ERR %08X IRQ %X",s.stage,s.state,s.step,s.reason,s.ioreturn,s.irq_off);
        draw(1,line);
        if (s.reason) {
            if(s.stage==3 && s.step==0x131)
                snprintf(line,sizeof line,"CB0 ALLOC %u PAGES %u POOL %u",erhai_cb0_step,erhai_cb0_pages,native_adreno_pool_stats[0]);
            else snprintf(line,sizeof line,"REG %llX VAL %llX EXP %llX",s.reg,s.value,s.expect);
        } else {
            snprintf(line,sizeof line,"SYS %d/%d CRY %d/%d UFS %llu/%u MAP %u/%d/%d",
                     native_owner_cache_stage,native_owner_cache_status,native_cryptex_os_stage,native_cryptex_os_status,
                     native_ufs_block_failures,native_ufs_integrity_failures,erhai_init_cache_stage,
                     erhai_init_cache_result,erhai_init_cache_map_result);
        }
        draw(2,line);
        if (s.reason) {
            snprintf(line,sizeof line,"AUX %llX %llX MHZ %u FAULT %u HANG %u",s.aux[0],s.aux[1],s.mhz,s.faults,s.hangs);
        } else {
            snprintf(line,sizeof line,"MARK %u/%X Q %X CLOSE %u MHZ %u FAULT %u HANG %u",
                     m[8],m[9],m[12],m[11],s.mhz,s.faults,s.hangs);
        }
        draw(3,line);
        snprintf(line,sizeof line,"ADD %d/%d BAD %d/%d WALL %d/%d %d/%d",native_gpu_addon_stage,native_gpu_addon_status,
                 native_gpu_addon_failed,native_gpu_addon_error,native_gpu_addon3_stage,native_gpu_addon3_status,
                 native_gpu_addon5_stage,native_gpu_addon5_status);draw(4,line);
        snprintf(line,sizeof line,"METAL NAME %u OPEN %u BUSY %u BAD %u TYPE %X CALL %u",m[0],m[1],m[2],m[3],m[4],m[5]);draw(5,line);
        snprintf(line,sizeof line,"SEL %u/%08X SUB %llu RET %llu WAIT %u/%08X",m[6],m[7],s.submits,s.retired,
                 native_adreno_ngp_stats[0],native_adreno_ngp_stats[4]);draw(6,line);
        snprintf(line,sizeof line,"GOP %llu/%llu FAIL %llu FB %u FALL %u/%08X",native_gop_gpu_offers,native_gop_gpu_completions,
                 native_gop_gpu_failures,native_legacy_transfer_calls,native_legacy_gpu_fallbacks,native_legacy_gpu_last_status);
        draw(7,line);
        unsigned row=8;
        for(const auto &r:erhaiMetalTrace.rows) {
            if(!__atomic_load_n(&r.published,__ATOMIC_ACQUIRE))continue;
            const uint64_t error=__atomic_load_n(&r.failure,__ATOMIC_RELAXED);
            snprintf(line,sizeof line,"%.16s R%u M%u O%u/%u C%u S%u E%X/%08X",
                     r.name,r.renderer,r.read(r.stage),r.read(r.opens),r.read(r.closes),
                     r.read(r.calls),r.read(r.selector),uint32_t(error>>32),uint32_t(error));
            draw(row++,line);
        }
        if(bb) {
            const auto &r=*bb;
            snprintf(line,sizeof line,"BB %u CS %.32s P%u EQ%u R%u M%u A%u",r.pid,
                     r.identifier[0]?r.identifier:"NONE",r.platform,r.match,r.renderer,r.read(r.stage),
                     r.read(r.rendererAccess));
            draw(row++,line);
            for(unsigned i=0;i<2;++i) {
                const auto &o=i?r.handoff:r.gpu;
                const uint32_t user=__atomic_load_n(&o.user,__ATOMIC_ACQUIRE);
                const uint32_t driver=__atomic_load_n(&o.driver,__ATOMIC_ACQUIRE);
                snprintf(line,sizeof line,"BB %X U%u/%08X K%u MAC %X RES %08X",i?0x4148u:0x4147u,
                         user,r.read(o.result),driver,r.read(o.mac),r.read(o.resolver));
                draw(row++,line);
            }
            const auto io=__atomic_load_n(&r.ioError,__ATOMIC_RELAXED);
            snprintf(line,sizeof line,"BB IO %X/%08X BITS %X NEXT %u STAT %u CPU %u",uint32_t(io>>32),
                     uint32_t(io),r.read(r.methods),r.read(r.afterMap),r.read(r.statusMap),r.read(r.cpuMap));
            draw(row++,line);
            const auto gop=__atomic_load_n(&r.handoffError,__ATOMIC_RELAXED);
            const auto first=__atomic_load_n(&r.failure,__ATOMIC_RELAXED);
            snprintf(line,sizeof line,"BB ERR %X/%08X GOP ERR %X/%08X PRI %08X",uint32_t(first>>32),uint32_t(first),
                     uint32_t(gop>>32),uint32_t(gop),r.read(r.priorityHint));
            draw(row++,line);
        }
        __asm__ volatile("dsb oshst" ::: "memory");
        IOSleep(250);
        ++tick;
    }
    thread_terminate(current_thread());
}
}

extern "C" int boot_progress_pulse_anchor(uintptr_t address,uint64_t length,unsigned w,unsigned h,unsigned stride) {
    unsigned v=0,dpu=0;
    if(!PE_parse_boot_argn("erhai-gpu-diag",&v,sizeof v) || v!=1 ||
       !PE_parse_boot_argn("dpu-scanout",&dpu,sizeof dpu) || dpu!=0)return 0;
    if(!address || (address&3) || (stride&3) || stride>65536 || h>16384 || w>stride/4 ||
       w<width+inset || h<height+inset || uint64_t(stride)*h>length ||
       __atomic_exchange_n(&launched,true,__ATOMIC_ACQ_REL))return 0;
    fb=reinterpret_cast<volatile uint32_t *>(address);
    pitch=stride/4;
    screenHeight=h;
    thread_t thread=nullptr;
    if(kernel_thread_start(worker,nullptr,&thread)!=KERN_SUCCESS)return 0;
    __atomic_store_n(&erhaiMetalTrace.enabled,1u,__ATOMIC_RELEASE);
    thread_deallocate(thread);
    return 1;
}
#else
// A normal image never holds a screen mapping or starts a drawing worker.
// BootLog's independent log=1 path is left enabled.
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) {return 0;}
#endif
