// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 2 Pro (erhai / OPD2413, SM8750) Novatek NT36536 touch producer
// for iPadOS 27.0.1 (24A446) NativeHidInput (UniXNU/ShengHidInput).
//
// Hardware protocol from real-hardware-verified drivers/ErhaiBoard/touch/Nt36536.cpp:
//   - Direct TLMM bit-banged SPI0 on GPIO 48..51 (MISO/MOSI/CLK/CS), up to 12 MHz via cntvct_el0
//   - GPIO 162 falling-edge TLMM raw-status latch (INTR_RAW_STATUS_EN, 2 ms worker poll)
//   - Verified cascade SRAM upload of pinned nt36536-xn242.bin (258,048 B, SHA-256 verified)
//   - Publishes 10-finger contacts via native_touch_seq seqlock into NativeHidInput
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/crypto/sha2.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "ErhaiBoard.h"
extern "C" void erhai_live_input(uint64_t);
#include "ErhaiStage3aLogic.h"
#include "ErhaiTouchWake.h"
#include "TouchSpiTiming.h"
#if defined(ERHAI_USB_REMOTE) && ERHAI_USB_REMOTE
#include "ErhaiUsbTouch.h"
extern "C" volatile int native_hid_input_results[8];
#endif

extern "C" {
char native_touch_rows[4][120];
volatile uint32_t native_touch_stage_req, native_touch_stage_done, native_touch_step;
volatile uint32_t native_touch_frames, native_touch_valid, native_touch_contacts, native_touch_hid_reports;
volatile int native_touch_error;
volatile int native_touch_last_x = -1, native_touch_last_y = -1;
volatile uint32_t native_touch_seq;
volatile uint32_t native_touch_count;
volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
volatile uint32_t native_touch_spi_wait[8];
volatile uint32_t native_touch_irq_stats[4];

extern const uint8_t native_touch_firmware[] __attribute__((weak_import));
extern const uint32_t native_touch_firmware_size __attribute__((weak_import));
extern volatile uint32_t native_legacy_panel_off __attribute__((weak_import));
#ifdef ERHAI_A830_TOUCH
void sm8750_gpu_input_boost(void);
void sm8750_cpu_input_boost(void);
#endif
}

namespace {

static void (*volatile gTouchSink)(void *) = nullptr;
static void *volatile gTouchSinkContext = nullptr;
static volatile uint32_t gTouchStarted = 0;
#if defined(ERHAI_USB_REMOTE) && ERHAI_USB_REMOTE
static erhai_usb_touch_detail::Queue gUsbTouch{};
#endif

struct TlmmPin {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *regs = nullptr;
    uint32_t origCtl = 0, origOut = 0, origIntr = 0;

    bool open(unsigned pin) {
        auto *mem = IODeviceMemory::withRange(uint64_t(erhai::tlmm) + uint64_t(pin) * erhai::stride, erhai::stride);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (!map) return false;
        regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        origCtl = regs[0];
        origOut = regs[1] & 2u;
        origIntr = regs[2];
        return true;
    }
    void configure(unsigned drive, bool output) {
        regs[0] = (origCtl & ~0x3ffu) | (drive << 6) | (unsigned(output) << 9) |
                  ((origCtl & (1u << 11)) ? (1u << 12) : 0u);
    }
    void set(bool high) {
        regs[1] = high ? 2u : 0u;
        __builtin_arm_dsb(0xf);
    }
    void setRaw(bool high) { regs[1] = high ? 2u : 0u; }
    bool hasDirection(bool output) const {
        const uint32_t ctl = regs[0];
        return !(ctl & (0xfu << 2)) && bool(ctl & (1u << 9)) == output &&
               (!(ctl & (1u << 11)) || (ctl & (1u << 12)));
    }
    void restore() {
        if (!regs) return;
        regs[2] = origIntr;
        regs[1] = origOut;
        regs[0] = origCtl;
        __builtin_arm_dsb(0xf);
    }
    void close() {
        OSSafeReleaseNULL(map);
        regs = nullptr;
    }
};

struct ErhaiNtSpi {
    TlmmPin bus[4]{};
    TlmmPin irq{};
    uint64_t halfCycleTicks = 2;
    bool configured = false;
    bool wide = false;
    uint8_t fwVer = 0;

    static inline uint64_t readCntvct() {
        uint64_t v = 0;
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v) :: "memory");
        return v;
    }
    static inline uint64_t readCntvctAfter(uint32_t dep) {
        uint64_t v = 0;
        __asm__ volatile(
            "cbz %w1, 1f\n"
            "1:\n"
            "isb\n"
            "mrs %0, cntvct_el0"
            : "=&r"(v)
            : "r"(dep)
            : "memory");
        return v;
    }
    void waitHalfCycle() const {
        __builtin_arm_dsb(0xf);
        const uint64_t start = readCntvct();
        while (readCntvct() - start < halfCycleTicks) {}
    }
    void waitHalfCycleAfterLoad(uint32_t dep) const {
        const uint64_t start = readCntvctAfter(dep);
        while (readCntvct() - start < halfCycleTicks) {}
    }

    struct FastSpiOps {
        ErhaiNtSpi *self;
        void setMosi(bool high) const { self->bus[erhai::mosi - erhai::miso].setRaw(high); }
        void setClk(bool high) const { self->bus[erhai::clk - erhai::miso].setRaw(high); }
        uint32_t readMiso() const { return self->bus[0].regs[1]; }
        void paceLow() const { self->waitHalfCycle(); }
        void paceHigh() const { self->waitHalfCycle(); }
        void paceHighAfterLoad(uint32_t dep) const { self->waitHalfCycleAfterLoad(dep); }
    };

    void begin() { bus[erhai::cs - erhai::miso].set(false); IODelay(2); }
    void end() { waitHalfCycle(); bus[erhai::cs - erhai::miso].set(true); IODelay(2); }

    uint8_t byteSlow(uint8_t tx) {
        uint8_t rx = 0;
        for (unsigned i = 0; i < 8u; ++i) {
            bus[erhai::mosi - erhai::miso].setRaw((tx & 0x80u) != 0u);
            waitHalfCycle();
            bus[erhai::clk - erhai::miso].setRaw(true);
            waitHalfCycle();
            rx = uint8_t((rx << 1) | (bus[0].regs[1] & 1u));
            bus[erhai::clk - erhai::miso].setRaw(false);
            tx = uint8_t(tx << 1);
        }
        return rx;
    }

    void selectPage(uint32_t address) {
        begin();
        FastSpiOps ops{this};
        bool mosiHigh = true;
        bus[erhai::mosi - erhai::miso].setRaw(true);
        erhaitouch::spiWriteByte(ops, 0xffu, mosiHigh);
        erhaitouch::spiWriteByte(ops, uint8_t(address >> 15), mosiHigh);
        erhaitouch::spiWriteByte(ops, uint8_t(address >> 7), mosiHigh);
        end();
    }

    void write(uint32_t addr, const uint8_t *data, unsigned size) {
        selectPage(addr);
        begin();
        FastSpiOps ops{this};
        bool mosiHigh = true;
        bus[erhai::mosi - erhai::miso].setRaw(true);
        erhaitouch::spiWriteByte(ops, uint8_t(0x80u | (addr & 0x7fu)), mosiHigh);
        for (unsigned n = 0; n < size; ++n) erhaitouch::spiWriteByte(ops, data[n], mosiHigh);
        end();
    }

    void word(uint32_t addr, uint32_t value, unsigned size = 1u) {
        uint8_t data[4];
        for (unsigned i = 0; i < size; ++i) data[i] = uint8_t(value >> (8u * i));
        write(addr, data, size);
    }

    void read(uint32_t addr, uint8_t *data, unsigned size) {
        selectPage(addr);
        begin();
        FastSpiOps ops{this};
        bool mosiHigh = false;
        bus[erhai::mosi - erhai::miso].setRaw(false);
        erhaitouch::spiWriteByte(ops, uint8_t(addr & 0x7fu), mosiHigh);
        erhaitouch::spiWriteByte(ops, 0u, mosiHigh);
        waitHalfCycle();
        for (unsigned n = 0; n < size; ++n) data[n] = erhaitouch::spiReadByte(ops);
        end();
    }

    bool openPins() {
        uint64_t cntfrq = 0;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
        halfCycleTicks = erhaitouch::spiHalfCycleTicks(cntfrq, erhai::spiMaxHz);
        if (!irq.open(erhai::irq)) return false;
        for (unsigned i = 0; i < 4u; ++i) {
            if (!bus[i].open(erhai::miso + i)) return false;
        }
        configured = true;
        for (unsigned i = 0; i < 4u; ++i) {
            bus[i].configure((i & 1u) ? 1u : 2u, false);
            bus[i].regs[2] = bus[i].origIntr & ~0x81u;
        }
        __builtin_arm_dsb(0xf);
        bus[erhai::cs - erhai::miso].set(true);
        bus[erhai::clk - erhai::miso].set(false);
        bus[erhai::mosi - erhai::miso].set(false);
        bus[erhai::cs - erhai::miso].configure(1u, true);
        bus[erhai::clk - erhai::miso].configure(2u, true);
        bus[erhai::mosi - erhai::miso].configure(1u, true);
        irq.configure(3u, false);
        __builtin_arm_dsb(0xf);
        bool ok = irq.hasDirection(false);
        for (unsigned i = 0; i < 4u; ++i) ok &= bus[i].hasDirection(i != 0u);
        return ok;
    }

    void armIrqLatch() {
        // Sm8750Irq.h::tlmm::intrCfg(origIntr, Trigger::falling, false):
        // clear kCfgOwned (0x79f), route to KPSS (3<<8) with INTR_RAW_STATUS_EN + falling-edge latch (0x1a).
        irq.regs[2] = (irq.origIntr & ~0x79fu) | 0x31au;
        irq.regs[3] = 0u;
        __builtin_arm_dsb(0xf);
    }

    bool irqLatched() const { return irq.regs && (irq.regs[3] & 1u) != 0u; }
    void clearIrqLatch() {
        if (!irq.regs) return;
        irq.regs[3] = 0u;
        __builtin_arm_dsb(0xf);
    }

    bool verifyTrim(uint8_t outId[6]) {
        const uint8_t zeros[6]{};
        const uint8_t expected[6] = {0x15, 0x0e, 0x00, 0x23, 0x65, 0x03};
        word(0x1fb43e, 0x69);
        IOSleep(5);
        write(0x1fb104, zeros, sizeof(zeros));
        begin();
        (void)byteSlow(0x04);
        (void)byteSlow(0x00);
        for (unsigned i = 0; i < 6u; ++i) outId[i] = byteSlow(0x00);
        end();
        return outId[0] == expected[0] && outId[1] == expected[1] &&
               memcmp(outId + 3, expected + 3, 3) == 0;
    }

    bool downloadFirmware(const uint8_t *image) {
        uint8_t id[6]{};
        if (!verifyTrim(id)) {
            snprintf(native_touch_rows[1], sizeof(native_touch_rows[1]),
                     "ErhaiTouch: bad trim %02x %02x %02x %02x %02x %02x",
                     id[0], id[1], id[2], id[3], id[4], id[5]);
            IOLog("%s\n", native_touch_rows[1]);
            return false;
        }
        uint8_t cascadeMode = 0xff;
        read(0x1fb12c, &cascadeMode, 1u);
        if (cascadeMode & 1u) {
            snprintf(native_touch_rows[1], sizeof(native_touch_rows[1]),
                     "ErhaiTouch: cascade mode invalid 0x%02x", cascadeMode);
            IOLog("%s\n", native_touch_rows[1]);
            return false;
        }
        word(0x1fb43e, 0x69);
        IOSleep(5);
        struct Part { uint32_t addr, offset, size, crc; };
        constexpr Part parts[] = {
            {0x000000u, 0x00250u, 0x1fe44u, 0xa6b863aeu},
            {0x100000u, 0x22000u, 0x159f8u, 0xdf14ad7eu},
            {0x1159f8u, 0x00000u, 0x00100u, 0u},
            {0x115af8u, 0x00100u, 0x00100u, 0u},
        };
        for (unsigned i = 0; i < 2u; ++i) {
            const uint32_t reg = 0x1fcc30u + 16u * i;
            word(reg, parts[i].addr, 3u);
            word(reg + 4u, parts[i].size - 1u, 3u);
            word(reg + 8u, parts[i].crc, 4u);
        }
        word(0x1fc825, 0x56);
        for (const auto &part : parts) {
            for (unsigned n = 0; n < part.size; n += 1024u) {
                const unsigned chunk = (part.size - n < 1024u) ? (part.size - n) : 1024u;
                write(part.addr + n, image + part.offset + n, chunk);
            }
        }
        uint8_t state = 0xff;
        for (unsigned n = 0; n < 200u && state != 0u; ++n) {
            read(0x1fc825, &state, 1u);
            if (state != 0u) IOSleep(1);
        }
        if (state != 0u) {
            snprintf(native_touch_rows[1], sizeof(native_touch_rows[1]),
                     "ErhaiTouch: SRAM copy timeout state=0x%02x", state);
            IOLog("%s\n", native_touch_rows[1]);
            return false;
        }
        word(0x130960, 0u);
        word(0x130950, 0xaeu);
        word(0x1fb50d, 1u);
        for (unsigned n = 0; n < 15u; ++n) {
            IOSleep(10);
            read(0x130960, &state, 1u);
            if (state >= erhaitouch::kResetStateInit && state <= erhaitouch::kResetStateMax) break;
        }
        if (state < erhaitouch::kResetStateInit || state > erhaitouch::kResetStateMax) {
            snprintf(native_touch_rows[1], sizeof(native_touch_rows[1]),
                     "ErhaiTouch: boot state failed 0x%02x", state);
            IOLog("%s\n", native_touch_rows[1]);
            return false;
        }
        uint8_t info[38]{};
        read(0x130978, info, sizeof(info));
        if (!erhaitouch::bootSignatureOk(state, info[0], info[1])) {
            snprintf(native_touch_rows[1], sizeof(native_touch_rows[1]),
                     "ErhaiTouch: fw info mismatch %02x/%02x", info[0], info[1]);
            IOLog("%s\n", native_touch_rows[1]);
            return false;
        }
        fwVer = info[0];
        wide = (info[12] == 0xf1u);
        snprintf(native_touch_rows[0], sizeof(native_touch_rows[0]),
                 "ErhaiTouch: NT36536 trim=%02x%02x%02x%02x fw=0x%02x %u-bit",
                 id[0], id[1], id[4], id[5], fwVer, wide ? 16u : 12u);
        IOLog("%s\n", native_touch_rows[0]);
        IOSleep(35);
        return true;
    }

    bool checkAlive() {
        uint8_t rst = 0, info[2]{};
        read(0x130960, &rst, 1u);
        read(0x130978, info, sizeof(info));
        return erhaitouch::bootSignatureOk(rst, info[0], info[1], nullptr, fwVer);
    }

    void closeAll() {
        if (configured) {
            irq.restore();
            for (auto &p : bus) p.restore();
            configured = false;
        }
        irq.close();
        for (auto &p : bus) p.close();
    }
};

static bool verifyEmbeddedFirmware() {
    if (!&native_touch_firmware || !&native_touch_firmware_size) return false;
    if (native_touch_firmware_size != erhai::imageSize) return false;
    SHA256_CTX ctx;
    uint8_t digest[32]{};
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, native_touch_firmware, erhai::imageSize);
    SHA256_Final(digest, &ctx);
    return memcmp(digest, erhai::digest, sizeof(digest)) == 0;
}

static void publishContacts(const erhai_stage3a::TouchContacts &c) {
    __atomic_add_fetch(&native_touch_seq, 1u, __ATOMIC_ACQ_REL);
    for (unsigned i = 0; i < c.count && i < 10u; ++i) {
        native_touch_ids[i] = c.ids[i];
        native_touch_xs[i] = c.xs[i];
        native_touch_ys[i] = c.ys[i];
    }
#if defined(ERHAI_USB_REMOTE) && ERHAI_USB_REMOTE
    // Scrub inactive slots while the publication sequence is still odd.
    for (unsigned i = c.count; i < 10u; ++i) {
        native_touch_ids[i] = 0;
        native_touch_xs[i] = 0;
        native_touch_ys[i] = 0;
    }
#endif
    native_touch_count = c.count;
    __asm__ volatile("dmb ish" ::: "memory");
    __atomic_add_fetch(&native_touch_seq, 1u, __ATOMIC_RELEASE);
    if (c.count > 0u) {
#if !defined(ERHAI_USB_REMOTE) || !ERHAI_USB_REMOTE
        native_touch_last_x = c.xs[0];
        native_touch_last_y = c.ys[0];
#endif
        native_touch_contacts = native_touch_contacts + 1u;
    }
    void (*sink)(void *) = __atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE);
    if (sink) sink(gTouchSinkContext);
}

#if defined(ERHAI_USB_REMOTE) && ERHAI_USB_REMOTE
static uint64_t usbTouchNow() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static bool usbTouchReady() {
    return &native_legacy_panel_off != nullptr &&
           !__atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE) != nullptr;
}

static bool sendUsbContact(const erhai_stage3a::TouchContacts &c) {
    // The original sink executes touchAction synchronously. A release is
    // always published, even if the session has expired or the panel is dark.
    if (c.count && (!usbTouchReady() || !erhai_usb_remote_active())) return false;
    const uint32_t before = __atomic_load_n(&native_touch_hid_reports, __ATOMIC_ACQUIRE);
    publishContacts(c);
    return __atomic_load_n(&native_touch_hid_reports, __ATOMIC_ACQUIRE) != before &&
           __atomic_load_n(&native_hid_input_results[6], __ATOMIC_ACQUIRE) == 0;
}

static void usbTouchIdle(bool sensorIdle) {
    if (!sensorIdle || !usbTouchReady()) {
        gUsbTouch.interrupt(sendUsbContact);
    } else if (gUsbTouch.armIfIdle()) {
        gUsbTouch.tick(usbTouchNow(), erhai_usb_remote_active(), sendUsbContact);
    }
}
#endif

static void touchWorkerThread(void *, wait_result_t) {
    native_touch_step = 1u;
    if (!verifyEmbeddedFirmware()) {
        native_touch_error = -2;
        snprintf(native_touch_rows[0], sizeof(native_touch_rows[0]),
                 "ErhaiTouch: missing or SHA-256 invalid nt36536-xn242.bin (size=%u)",
                 &native_touch_firmware_size ? native_touch_firmware_size : 0u);
        IOLog("%s\n", native_touch_rows[0]);
        thread_terminate(current_thread());
        return;
    }
    native_touch_stage_done = 1u;
    native_touch_step = 2u;

    ErhaiNtSpi spi{};
    if (!spi.openPins()) {
        native_touch_error = -5;
        snprintf(native_touch_rows[0], sizeof(native_touch_rows[0]),
                 "ErhaiTouch: TLMM GPIO 48..51/162 map or direction readback failed");
        IOLog("%s\n", native_touch_rows[0]);
        spi.closeAll();
        thread_terminate(current_thread());
        return;
    }
    native_touch_stage_done = 2u;
    native_touch_step = 3u;

    // Wait for active GOP panel rails/reset settle, then upload cascade SRAM (retry up to 3 times).
    bool loaded = false;
    IOSleep(500);
    for (unsigned attempt = 0; attempt < 3u && !loaded; ++attempt) {
        if (attempt > 0u) IOSleep(250);
        loaded = spi.downloadFirmware(native_touch_firmware);
    }
    if (!loaded) {
        native_touch_error = -19;
        spi.closeAll();
        thread_terminate(current_thread());
        return;
    }
    native_touch_stage_done = 4u;
    native_touch_step = 4u;
    spi.armIrqLatch();
    native_touch_irq_stats[0] = 1u;

    bool hadContacts = false;
#if defined(ERHAI_USB_REMOTE) && ERHAI_USB_REMOTE
    // Initial setup succeeded. After an unsuccessful reload, stay inhibited
    // until a valid physical contact or a successful controller self-check.
    bool usbSensorReady = true;
#endif
#ifdef ERHAI_A830_TOUCH
    erhai_stage3a::TouchGpuHint gpuHint{};
#endif
#if !defined(ERHAI_USB_REMOTE) || !ERHAI_USB_REMOTE
    bool loggedFirstContact = false;
#endif
    bool wasDark = false;
    unsigned badFrames = 0;

    for (;;) {
        const bool panelDark = (&native_legacy_panel_off != nullptr) &&
                               (__atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) != 0u);
        if (panelDark) {
#if defined(ERHAI_USB_REMOTE) && ERHAI_USB_REMOTE
            gUsbTouch.interrupt(sendUsbContact);
#endif
            if (!wasDark) {
                wasDark = true;
                if (hadContacts) {
                    erhai_stage3a::TouchContacts empty{};
                    publishContacts(empty);
                    hadContacts = false;
                }
            }
            IOSleep(25);
            continue;
        }
        if (wasDark) {
            wasDark = false;
            IOSleep(500);
#if defined(ERHAI_USB_REMOTE) && ERHAI_USB_REMOTE
            usbSensorReady = spi.checkAlive() || spi.downloadFirmware(native_touch_firmware);
#else
            if (!spi.checkAlive()) {
                (void)spi.downloadFirmware(native_touch_firmware);
            }
#endif
            spi.armIrqLatch();
        }

        if (!spi.irqLatched()) {
#if defined(ERHAI_USB_REMOTE) && ERHAI_USB_REMOTE
            usbTouchIdle(usbSensorReady && !hadContacts && !badFrames);
#endif
            IOSleep(erhaitouch::kDrainYieldMs);
            continue;
        }

        unsigned drained = 0;
        while (drained < erhaitouch::kMaxDrainFrames && spi.irqLatched()) {
            spi.clearIrqLatch();
            native_touch_irq_stats[1] = native_touch_irq_stats[1] + 1u;
            ++drained;

            uint8_t frame[65]{};
            spi.read(0x130900, frame, sizeof(frame));
            native_touch_frames = native_touch_frames + 1u;

            if (erhaitouch::isRecoveryFrame(frame, sizeof(frame))) {
#if defined(ERHAI_USB_REMOTE) && ERHAI_USB_REMOTE
                gUsbTouch.interrupt(sendUsbContact);
#endif
                if (hadContacts) {
                    erhai_stage3a::TouchContacts empty{};
                    publishContacts(empty);
                    hadContacts = false;
                }
                IOLog("ErhaiTouch: recovery frame (0x77x6), reloading cascade firmware\n");
                IOSleep(50);
#if defined(ERHAI_USB_REMOTE) && ERHAI_USB_REMOTE
                usbSensorReady = spi.downloadFirmware(native_touch_firmware);
#else
                (void)spi.downloadFirmware(native_touch_firmware);
#endif
                spi.armIrqLatch();
                badFrames = 0;
                break;
            }

            if (!erhai_stage3a::ntFrameChecksumOk(frame, sizeof(frame))) {
#if defined(ERHAI_USB_REMOTE) && ERHAI_USB_REMOTE
                gUsbTouch.interrupt(sendUsbContact);
#endif
                if (++badFrames == 3u && hadContacts) {
                    erhai_stage3a::TouchContacts empty{};
                    publishContacts(empty);
                    hadContacts = false;
                }
                continue;
            }

            badFrames = 0;
            native_touch_valid = native_touch_valid + 1u;
            const erhai_stage3a::TouchContacts contacts = erhai_stage3a::decodeNt36536Frame(frame, spi.wide);
#if defined(ERHAI_USB_REMOTE) && ERHAI_USB_REMOTE
            // No overlap: publish the synthetic tip-up before physical down.
            if (contacts.count) usbSensorReady = true;
            if (contacts.count || hadContacts) gUsbTouch.interrupt(sendUsbContact);
            else usbTouchIdle(usbSensorReady);
#endif
            if (contacts.count > 0u || hadContacts) {
#ifdef ERHAI_A830_TOUCH
                uint64_t nowNs = 0;
                absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
                erhai_live_input(nowNs);
                if (contacts.count) {
                    if (gpuHint.due(contacts.count, hadContacts, panelDark, nowNs)) {
                        sm8750_cpu_input_boost();
                        sm8750_gpu_input_boost();
                    }
                }
#endif
                publishContacts(contacts);
#if !defined(ERHAI_USB_REMOTE) || !ERHAI_USB_REMOTE
                if (!loggedFirstContact && contacts.count > 0u) {
                    loggedFirstContact = true;
                    snprintf(native_touch_rows[2], sizeof(native_touch_rows[2]),
                             "ErhaiTouch: first contact id=%d x=%d y=%d (hid_reports=%u)",
                             contacts.ids[0], contacts.xs[0], contacts.ys[0], native_touch_hid_reports);
                    IOLog("%s\n", native_touch_rows[2]);
                }
#endif
                hadContacts = contacts.count > 0u;
            }
        }
    }
}

}  // namespace

#if defined(ERHAI_USB_REMOTE) && ERHAI_USB_REMOTE
extern "C" int erhai_usb_touch(unsigned x0, unsigned y0, unsigned x1, unsigned y1, unsigned ms) {
    return gUsbTouch.submit(x0, y0, x1, y1, ms, usbTouchNow(),
                            usbTouchReady() && erhai_usb_remote_active());
}

extern "C" int erhai_usb_touch_state(void) { return gUsbTouch.state(); }
extern "C" void erhai_usb_touch_cancel(void) { gUsbTouch.cancel(); }
#endif

extern "C" void native_touch_set_sink(void (*sink)(void *), void *context) {
    gTouchSinkContext = context;
    __atomic_store_n(&gTouchSink, sink, __ATOMIC_RELEASE);
}

extern "C" void native_touch_probe(void) {
    unsigned level = 0;
    if (!PE_parse_boot_argn("touch", &level, sizeof(level)) || level < 4u) return;
    if (__atomic_exchange_n(&gTouchStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    native_touch_stage_req = level;
    thread_t thread = nullptr;
    if (kernel_thread_start(touchWorkerThread, nullptr, &thread) == KERN_SUCCESS) {
        thread_set_thread_name(thread, "ErhaiTouch");
        thread_deallocate(thread);
    } else {
        native_touch_error = -12;
        __atomic_store_n(&gTouchStarted, 0u, __ATOMIC_RELEASE);
    }
}
