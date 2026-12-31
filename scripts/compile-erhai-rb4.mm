// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host only. Extract the AIR for our own MSL just as the native plugin
// wraps a source library. The phone never invokes the source compiler.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 3) return 1;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSError *err = nil;
        NSString *src = [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:&err];
        id<MTLLibrary> lib = src ? [dev newLibraryWithSource:src options:nil error:&err] : nil;
        if (!lib) { NSLog(@"Metal source compilation failed %@",err); return 2; }
        for (NSString *method in @[@"libraryDataContents", @"bitcodeData"]) {
            SEL sel = NSSelectorFromString(method);
            if (![lib respondsToSelector:sel]) continue;
            NSData *d = ((id (*)(id,SEL))objc_msgSend)(lib,sel);
            if ([d isKindOfClass:NSData.class] && d.length>88 && !memcmp(d.bytes,"MTLB",4))
                return [d writeToFile:@(argv[2]) atomically:YES] ? 0 : 3;
        }
        NSLog(@"No AIR library data");
        return 4;
    }
}
