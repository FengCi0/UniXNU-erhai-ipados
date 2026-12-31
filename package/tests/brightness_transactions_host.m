// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for ErhaiBrightnessTransactions.m (run as both "backboardd" and "other",
// and once with -DERHAI_BAD_ABI=1 to verify the ABI mismatch safety guard).
#import <Foundation/Foundation.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>

@interface ErhaiFakeDisplay : NSObject
@property (nonatomic) NSInteger displayType;
@property (nonatomic, copy) NSString *label;
@end

@implementation ErhaiFakeDisplay
- (NSString *)description {
    return self.label ?: @"ErhaiFakeDisplay";
}
@end

static unsigned gOriginalCalls = 0;

@interface BLControl : NSObject
#ifdef ERHAI_BAD_ABI
- (BOOL)useSyncBrightnessTransactionForDisplay:(long long)displayId;
#else
- (BOOL)useSyncBrightnessTransactionForDisplay:(id)display;
#endif
@end

@implementation BLControl
#ifdef ERHAI_BAD_ABI
- (BOOL)useSyncBrightnessTransactionForDisplay:(long long)displayId {
    ++gOriginalCalls;
    return displayId == 0;
}
#else
- (BOOL)useSyncBrightnessTransactionForDisplay:(id)display {
    ++gOriginalCalls;
    if (![display isKindOfClass:[ErhaiFakeDisplay class]]) return NO;
    return ((ErhaiFakeDisplay *)display).displayType == 0;
}
#endif
@end

int main(void) {
    @autoreleasepool {
        BLControl *control = [BLControl new];
        const char *prog = getprogname();
        const BOOL isBackboard = (prog && strcmp(prog, "backboardd") == 0);
#ifdef ERHAI_BAD_ABI
        assert(isBackboard);
        // ABI mismatch (long long instead of id '@'): override must stay inactive.
        assert([control useSyncBrightnessTransactionForDisplay:0] == YES);
        assert([control useSyncBrightnessTransactionForDisplay:1] == NO);
        assert(gOriginalCalls == 2u);
#else
        ErhaiFakeDisplay *integrated = [ErhaiFakeDisplay new];
        integrated.displayType = 0;
        integrated.label = @"J820AP-integrated";

        ErhaiFakeDisplay *external = [ErhaiFakeDisplay new];
        external.displayType = 1;
        external.label = @"external";

        if (isBackboard) {
            // Backboardd override forces direct transactions (NO) while preserving
            // the original display classification call and bounding logs to 4.
            for (unsigned i = 0; i < 6u; ++i) {
                assert([control useSyncBrightnessTransactionForDisplay:integrated] == NO);
            }
            assert([control useSyncBrightnessTransactionForDisplay:external] == NO);
            assert(gOriginalCalls == 7u);
        } else {
            // Unrelated processes must never be swizzled.
            assert([control useSyncBrightnessTransactionForDisplay:integrated] == YES);
            assert([control useSyncBrightnessTransactionForDisplay:external] == NO);
            assert(gOriginalCalls == 2u);
        }
#endif
    }
    return 0;
}
