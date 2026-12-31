// SPDX-License-Identifier: BSD-2-Clause-Patent
// 24A446 CoreBrightness selects frame-synchronous DBV (SyncDBV) for the
// integrated J820AP display via -[BLControl useSyncBrightnessTransactionForDisplay:].
// NativeLegacyDisplay does not implement hardware SyncDBV readback, so after
// screen lock fades brightness-nits to 0, wake sees 0 swap brightness feedback
// and CoreBrightness never sends another non-zero brightness-nits update to
// ErhaiAppleBacklight (dual KTZ8868). Returning NO selects CoreBrightness's
// direct IOKit brightness transaction path in backboardd only.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#import <stdlib.h>
#import <string.h>

static BOOL (*originalSyncBrightness)(id, SEL, id);

static BOOL erhaiUseSyncBrightness(id self, SEL command, id display) {
    // Keep BLControl's original display validation/classification side effects;
    // its argument is a display object (not an NSNumber).
    const BOOL synchronous = originalSyncBrightness
        ? originalSyncBrightness(self, command, display)
        : NO;
    if (synchronous) {
        static unsigned reported;
        if (__atomic_fetch_add(&reported, 1u, __ATOMIC_RELAXED) < 4u) {
            NSLog(@"[Erhai backlight] selected direct brightness for %@", display);
        }
    }
    return NO;
}

__attribute__((constructor)) static void erhaiSelectBrightnessTransactions(void) {
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "backboardd") != 0) return;
    @autoreleasepool {
        Class control = objc_getClass("BLControl");
        if (!control) {
            dlopen("/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness", RTLD_NOW);
            control = objc_getClass("BLControl");
        }
        Method method = control
            ? class_getInstanceMethod(control, sel_registerName("useSyncBrightnessTransactionForDisplay:"))
            : NULL;
        char argument[16] = "", result[16] = "";
        if (method) {
            method_getArgumentType(method, 2, argument, sizeof(argument));
            method_getReturnType(method, result, sizeof(result));
        }
        if (!method || method_getNumberOfArguments(method) != 3 ||
            argument[0] != '@' || (result[0] != 'B' && result[0] != 'c')) {
            NSLog(@"[Erhai backlight] brightness transaction ABI mismatch; inactive");
            return;
        }
        originalSyncBrightness = (void *)method_setImplementation(method, (IMP)erhaiUseSyncBrightness);
        NSLog(@"[Erhai backlight] brightness transaction override installed");
    }
}
