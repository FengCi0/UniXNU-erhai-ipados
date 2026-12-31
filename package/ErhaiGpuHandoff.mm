// SPDX-License-Identifier: BSD-2-Clause-Patent
// iOS compositor side of the A830 presenter. Only the renderer opens the dedicated
// queue. The ordinary Metal device owns its separate, ABI v2 0x4147 connection.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <stdlib.h>
#if ERHAI_METAL_DIAGNOSTICS
#include <os/lock.h>
#endif
#include "GpuScanoutPresenter.h"

extern "C" {
kern_return_t IOServiceOpen(mach_port_t, mach_port_t, uint32_t, mach_port_t *);
kern_return_t IOServiceClose(mach_port_t);
kern_return_t IOConnectCallStructMethod(mach_port_t, uint32_t, const void *, size_t, void *, size_t *);
kern_return_t IOConnectMapMemory64(mach_port_t, uint32_t, mach_port_t, uint64_t *, uint64_t *, uint32_t);
kern_return_t IOConnectUnmapMemory64(mach_port_t, uint32_t, mach_port_t, uint64_t);
}

#if ERHAI_METAL_DIAGNOSTICS
// noteMarker records progress without opening a client. Only the original
// renderer connection can perform handoff operations.
extern "C" void erhai_discovery_step(mach_port_t service, uint16_t step) {
    mach_port_t marker = MACH_PORT_NULL;
    if (service && IOServiceOpen(service, mach_task_self(), 0x41470000u | step, &marker) == KERN_SUCCESS && marker)
        IOServiceClose(marker);
}

extern "C" void erhai_metal_failure(mach_port_t service, uint32_t point, uint32_t status) {
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    os_unfair_lock_lock(&lock);
    erhai_discovery_step(service, 0x1000 | (status >> 24));
    erhai_discovery_step(service, 0x2000 | ((status >> 12) & 0xfff));
    erhai_discovery_step(service, 0x3000 | (status & 0xfff));
    erhai_discovery_step(service, 0x4000 | (point & 0xfff));
    os_unfair_lock_unlock(&lock);
}
#else
static inline void erhai_discovery_step(mach_port_t, uint16_t) {}
static inline void erhai_metal_failure(mach_port_t, uint32_t, uint32_t) {}
#endif

namespace {
constexpr uint32_t kHandoff = 0x4148, kBase = 0x7000, kScanout = 0x5343;
constexpr uint32_t kTimeout = 0xe00002d6U, kCopyError = 0xe00002bcU;
// IOMapTypes.h and the iPadOS presenter request an uncached firmware scanout.
constexpr uint32_t kScanoutOptions = 0x101; // kIOMapAnywhere | kIOMapInhibitCache

struct Connection {
    mach_port_t port;
    uint64_t address = 0;
    ~Connection() {
        if (address) IOConnectUnmapMemory64(port, kScanout, mach_task_self(), address);
        IOServiceClose(port); // abandons any pending frame before the display falls back
    }
};

void serve(id<MTLDevice> device, mach_port_t port, mach_port_t accelerator) {
    Connection connection{port};
    NGPMode mode{};
    size_t size = sizeof(mode);
    const auto modeStatus = IOConnectCallStructMethod(port, kBase + NGP_METHOD_MODE, nullptr, 0, &mode, &size);
    if (modeStatus ||
        size != sizeof(mode) || mode.version != NGP_VERSION || mode.format != NGP_BGRX8888 ||
        !mode.width || mode.width > 16384 || !mode.height || mode.height > 16384 ||
        mode.stride < mode.width * 4 || mode.stride > mode.bytes / mode.height) {
        erhai_metal_failure(accelerator, 0x302, modeStatus);
        return;
    }
    erhai_discovery_step(accelerator, 8);
    uint64_t length = 0;
    const auto mapStatus = IOConnectMapMemory64(port, kScanout, mach_task_self(), &connection.address, &length, kScanoutOptions);
    if (mapStatus || !connection.address || !length || length < mode.bytes) {
        erhai_metal_failure(accelerator, 0x303, mapStatus);
        return;
    }
    erhai_discovery_step(accelerator, 9);
    gpupresent::Presenter presenter(device, {reinterpret_cast<void *>(connection.address),
        size_t(length), size_t(mode.stride), uint32_t(mode.width), uint32_t(mode.height)});
    if (!presenter.ready()) {
        erhai_metal_failure(accelerator, 0x304, 0);
        return;
    }
    erhai_discovery_step(accelerator, 10);
#if ERHAI_METAL_DIAGNOSTICS
    bool firstFrame = true;
#endif

    for (;;) {
        @autoreleasepool {
            NGPWait wait{500};
            NGPSwap frame{};
            size = sizeof(frame);
            const auto status = IOConnectCallStructMethod(port, kBase + NGP_METHOD_WAIT_SWAP,
                &wait, sizeof(wait), &frame, &size);
            if (uint32_t(status) == kTimeout) continue;
            if (status || size != sizeof(frame)) {
                erhai_metal_failure(accelerator, 0x305, status);
                break;
            }
            auto result = gpupresent::kBadFrame;
            if (frame.width == mode.width && frame.height == mode.height && frame.bytes &&
                frame.stride <= frame.bytes / frame.height) {
                result = presenter.present({reinterpret_cast<const void *>(frame.address),
                    size_t(frame.bytes), size_t(frame.stride), frame.width, frame.height, frame.reserved, frame.format});
            }
            NGPComplete complete{frame.sequence, result == gpupresent::kOk ? 0u : kCopyError, 0};
            const auto done = IOConnectCallStructMethod(port, kBase + NGP_METHOD_COMPLETE_SWAP,
                                                        &complete, sizeof(complete), nullptr, nullptr);
            if (result != gpupresent::kOk || done) {
                if (result != gpupresent::kOk) erhai_metal_failure(accelerator, 0x306, result);
                else erhai_metal_failure(accelerator, 0x307, done);
                break;
            }
#if ERHAI_METAL_DIAGNOSTICS
            if (firstFrame) {
                firstFrame = false;
                erhai_discovery_step(accelerator, 30);
            }
#endif
        }
    }
}
} // namespace

extern "C" void erhai_start_gop(id<MTLDevice> device, mach_port_t accelerator) {
    const char *name = getprogname();
    if (!device || !accelerator || !name || strcmp(name, "backboardd")) {
        erhai_discovery_step(accelerator, 26);
        return;
    }
    // The kernel independently verifies the platform signing identity on open and each call.
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        erhai_discovery_step(accelerator, 6);
        mach_port_t port = MACH_PORT_NULL;
        const auto kr = IOServiceOpen(accelerator, mach_task_self(), kHandoff, &port);
        if (kr || !port) {
            erhai_metal_failure(accelerator, 0x301, kr);
            return;
        }
        erhai_discovery_step(accelerator, 7);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
            @autoreleasepool { serve(device, port, accelerator); }
        });
    });
}
