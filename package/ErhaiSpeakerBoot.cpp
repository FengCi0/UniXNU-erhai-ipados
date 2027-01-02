// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2413 24A446. No test tone, synthetic keys, mic or power control.
#ifdef ERHAI_IPADOS27
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "Sm8750Adsp.h"
#include "Sm8750Scm.h"
#include "ErhaiSpeaker.h"
#include "ErhaiBattery.h"

extern kmod_info_t g_kernel_kmod_info;
Sm8750Scm *adreno830_scm(void);
extern "C" {
void speaker_meta_init(void) __asm__("__GLOBAL__sub_I_Sm8750AudioDevice.cpp");
void transport_meta_init(void) __asm__("__GLOBAL__sub_I_ErhaiAudio.cpp");
bool erhai_audio_parents(const OSMetaClass *,const OSMetaClass *);
bool erhai_speaker_service(void);
}

namespace erhai_sound {
uint32_t metrics[Words]{};
static uint32_t requested,once;
static void pmicState(void *,int up) {
    store(Pmic,up!=0);
    erhai_battery_link(up);
}
static void pmicMessage(void *,const uint8_t *data,uint32_t length) {
    inc(PmicRx);
    erhai_battery_receive(data,length);
}
static const OSMetaClass *lookup(const char *className) {
    const auto *s=OSSymbol::withCString(className);
    const auto *meta=s?OSMetaClass::getMetaClassWithName(s):nullptr;
    if (s) s->release();
    return meta;
}
static bool registerClasses() {
    // In the static fileset, inclusion does not imply that a bundle's
    // constructors have run. Request only the already prelinked family.
    if (!lookup("IOAudio2Device") || !lookup("IOAudio2DeviceUserClient")) {
        OSReturn result=OSKextLoadKextWithIdentifier("com.apple.iokit.IOAudio2Family");
        if (result!=kOSReturnSuccess) {store(Family,result);return false;}
    }
    const auto *device=lookup("IOAudio2Device");
    const auto *client=lookup("IOAudio2DeviceUserClient");
    if (!erhai_audio_parents(device,client)) {store(Family,-2);return false;}
    void *token=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!token) {store(Family,-3);return false;}
    speaker_meta_init();
    transport_meta_init();
    if (OSMetaClass::postModLoad(token)!=kOSReturnSuccess) {store(Family,-4);return false;}
    const auto *speaker=lookup("Sm8750AudioDevice");
    const auto *user=lookup("Sm8750AudioUserClient");
    if (!speaker || !user || speaker->getSuperClass()!=device || user->getSuperClass()!=client) {
        store(Family,-5);return false;
    }
    store(Family,1);
    return true;
}
static void bringUp(void *, wait_result_t) {
    thread_set_thread_name(current_thread(),"erhai-speaker");
    store(Launch,2);
    // GPU startup owns PAS first. Do not initialize a competing SCM/IRQ
    // provider and do not delay display, touch or the watchdog.
    unsigned i=0;
    while (!adreno830_scm() && i++<600) IOSleep(100);
    if (!adreno830_scm()) {store(Launch,-2);return;}
    if (!registerClasses()) {store(Launch,-3);return;}
    store(Volume,InitialVolume);
    static const Sm8750AdspClient passive={pmicState,pmicMessage};
    auto *pmic=sm8750_adsp_channel("PMIC_RTR_ADSP_APPS",1024,8,0,&passive,nullptr);
    if (!pmic) {
        store(Launch,-4);return;
    }
    if (!erhai_speaker_service()) {store(Launch,-5);return;}
    store(Launch,3);
    sm8750_adsp_start();
    store(Launch,4);
    erhai_battery_start(pmic);
}
}
extern "C" void sheng_adsp_probe(void) {
    unsigned mode=0;
    PE_parse_boot_argn("adsp",&mode,sizeof(mode));
    __atomic_store_n(&erhai_sound::requested,mode,__ATOMIC_RELEASE);
}
extern "C" void sheng_audio_probe(void) {
    using namespace erhai_sound;
    unsigned mode=0;
    if (!PE_parse_boot_argn("audio",&mode,sizeof(mode)) ||
        !enabled(__atomic_load_n(&requested,__ATOMIC_ACQUIRE),mode) ||
        __atomic_exchange_n(&once,1u,__ATOMIC_ACQ_REL)) return;
    store(Launch,1);
    thread_t th=THREAD_NULL;
    if (kernel_thread_start(bringUp,nullptr,&th)==KERN_SUCCESS) thread_deallocate(th);
    else store(Launch,-1);
}
extern "C" void erhai_adsp_charger_domain(uint32_t state,uint32_t) {
    erhai_sound::store(erhai_sound::Domain,state);
}
extern "C" void erhai_adsp_charger_transport_lost(void) {
    erhai_battery_transport_lost();
    erhai_sound::store(erhai_sound::Domain,0);
    erhai_sound::store(erhai_sound::Pmic,0);
}
extern "C" void erhai_adsp_publish_irq(bool attached,uint32_t spi) {
    erhai_sound::store(erhai_sound::Irq,attached?spi:0);
}

// BootLog's compact path does not visit the legacy macOS audio block.
// Only numeric counters are copied. No PCM, extra polling or MMIO here.
extern "C" int erhai_wifi_snapshot(char *,unsigned);
extern "C" int erhai_usb_snapshot(char *,unsigned);
#if ERHAI_PUMP_PROBE_ONLY
extern "C" int erhai_pump_probe_snapshot(char *,unsigned);
#else
extern "C" int erhai_pump_snapshot(char *,unsigned);
#endif
static int compactExtras(char *dst,unsigned bytes) {
    // Wi-Fi may append several more rows following a firmware fault.
    if (!dst || !bytes) return 0;
    int n=erhai_battery_snapshot(dst,bytes);
    n+=erhai_charge_snapshot(dst+n,bytes-unsigned(n));
    n+=erhai_usb_snapshot(dst+n,bytes-unsigned(n));
    n+=erhai_wifi_snapshot(dst+n,bytes-unsigned(n));
#if ERHAI_PUMP_PROBE_ONLY
    // The immutable diagnostic snapshot is last and cannot displace WLAN.
    if (unsigned(n)<bytes) n+=erhai_pump_probe_snapshot(dst+n,bytes-unsigned(n));
#else
    if (unsigned(n)<bytes) n+=erhai_pump_snapshot(dst+n,bytes-unsigned(n));
#endif
    return n;
}
extern "C" int erhai_speaker_snapshot(char *dst,unsigned bytes) {
    using namespace erhai_sound;
    if (!dst || bytes<1024 || !read(Launch)) return compactExtras(dst,bytes);
    Sm8750AdspStatus s{};
    if (read(Launch)==4) sm8750_adsp_status(&s);
    const int n=snprintf(dst,bytes,
        "[adsp] launch=%d st=%d err=%d fw=%u kib=%u rpmh=%d handover=%u irq=%u slave=%x scm=%llx/%llx ms=%u fatal=%u\n"
        "[glink] agreed=%u broken=%u channels=%x rx=%u tx=%u qrtr=%u adsp_apps=%u PMIC_RTR_ADSP_APPS=%u pmic_rx=%u pd=%u\n"
        "[amps] id=%02x config=%02x on=%02x mute=%02x fault=%u off_error=%u\n"
        "[audio] spf=%u seq=%d err=%d map=%x bank1=%u start=%u stop=%u sent=%u done=%u frames=%u peak=%u\n"
        "[ioa2] family=%d published=%d clients=%u pid=%u opens=%u open_rc=%x status_mem=%u pcm_mem=%u start=%u rc=%x stop=%u level=%u mute=%u controls=%u unsupported=%u slew=%u wraps=%u\n",
        int(read(Launch)),s.stage,s.error,read(Firmware),s.adsp_kib,int(read(RpmhResult)),read(Handover),
        read(Irq),s.slave,uint64_t(s.scm_x0),s.scm_x1,s.ready_ms,s.fatal,
        s.version_agreed,s.broken,s.channels_up,s.glink_in,s.glink_out,s.qrtr_stage,read(Link),read(Pmic),
        read(PmicRx),read(Domain),read(Identified),read(Configured),read(Powered),read(Muted),read(LastError),read(OffError),
        read(Spf),int(read(Sequence)),int(read(SeqError)),read(Handle),read(StreamBank),read(Starts),read(Stops),
        read(Submitted),read(Completed),read(Mixed),read(Peak),int(read(Family)),int(read(Published)),
        read(AudClient),read(ClientPid),read(Opens),read(OpenError),read(StatusMemory),read(RingMemory),
        read(StartIO),read(StartRC),read(StopIO),read(Volume),read(Mute),read(Controls),read(UnknownSelector),
        read(ZtsSlewActive),read(ZtsWraps));
    if (n<=0 || unsigned(n)>=bytes) return 0;
    return n+compactExtras(dst+n,bytes-unsigned(n));
}
#endif
