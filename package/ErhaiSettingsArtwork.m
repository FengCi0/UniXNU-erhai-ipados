// SPDX-License-Identifier: BSD-2-Clause-Patent
// The 24A446 agent serializes the returned IFImage at +0x1d78. Keep the
// request, palette, enclosure and LS invalidation records together.
//
// Universal 24A446 graphic-symbol repair:
//   - Zero overhead for any already-visible icon, placeholder, or non-v9 image.
//   - For any blank (all-zero-alpha) uncompressed 32bpp IFImage v9 (16..256 px),
//     retries once on the current thread with -[IFSymbol _useIconStack] = NO
//     while capturing the live IFSymbol and IFGraphicSymbolDescriptor.
//   - Tier 1: accepts Apple's own non-Solarium vector output when visible.
//   - Tier 2: when Apple's retry also returns blank for an IFSymbol graphic
//     icon, extracts Apple's live enclosure/symbol colors from the captured
//     IFGraphicSymbolDescriptor (with official iOS Settings palette fallback)
//     and renders Apple's real SF Symbol / CoreGlyphs mask into primary's exact
//     pixel dimensions, CGBitmapInfo byte order, and color space using pure CPU
//     CoreGraphics (zero Metal dependency).
#ifdef ERHAI_IPADOS27
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <dispatch/dispatch.h>
#import <objc/runtime.h>
#import <os/log.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

@protocol ErhaiRequest
- (id)icon;
- (id)imageDescriptor;
@end
@protocol ErhaiType
- (NSString *)type;
- (NSString *)typeIdentifier;
- (NSString *)symbolName;
@end
@protocol ErhaiDescriptor
- (CGSize)size;
- (double)scale;
@end
@protocol ErhaiResult
- (BOOL)placeholder;
- (NSData *)bitmapData;
@end
@protocol ErhaiGlyph
- (NSString *)name;
- (NSURL *)bundleURL;
- (NSURL *)catalogURL;
@end
@protocol ErhaiGraphicDesc
- (NSString *)resolvedName;
- (NSString *)name;
- (NSArray *)resolvedEnclosureColors;
- (NSArray *)enclosureColors;
- (NSArray *)resolvedSymbolColors;
- (NSArray *)symbolColors;
- (id)tintColor;
- (NSInteger)resolvedShape;
- (NSInteger)shape;
@end
@protocol ErhaiColorObj
- (CGColorRef)cgColor;
- (CGColorRef)CGColor;
- (id)initWithSystemColor:(NSInteger)systemColor;
@end
@protocol ErhaiPrivateGlyphs
- (CGImageRef)CGImage;
- (CGImageRef)_CGImage;
- (CGImageRef)image;
- (CGPathRef)maskShape;
- (CGPathRef)path;
- (id)initWithURL:(NSURL *)url error:(NSError *__autoreleasing *)error;
- (id)imageForSize:(CGSize)size scale:(double)scale;
- (id)imageWithName:(NSString *)name scaleFactor:(double)scale;
- (CGImageRef)rasterizeImageUsingScaleFactor:(double)scale forTargetSize:(CGSize)size;
- (id)namedVectorGlyphWithName:(NSString *)name
                   scaleFactor:(double)scale
                   deviceIdiom:(NSInteger)idiom
               layoutDirection:(NSInteger)direction
                     glyphSize:(NSInteger)glyphSize
                   glyphWeight:(NSInteger)glyphWeight
                glyphPointSize:(double)pointSize
                appearanceName:(NSString *)appearance;
- (id)namedVectorGlyphWithName:(NSString *)name
                   scaleFactor:(double)scale
                   deviceIdiom:(NSInteger)idiom
               layoutDirection:(NSInteger)direction
                     glyphSize:(NSInteger)glyphSize
                   glyphWeight:(NSInteger)glyphWeight
                glyphPointSize:(double)pointSize
                appearanceName:(NSString *)appearance
                        locale:(id)locale;
@end

// Eight originally tracked Settings sidebar UTIs (bits 0..7 in TargetMask/RepairedMask)
// plus their official Apple sRGB gradients and pure-CG geometric safety fallbacks.
static const struct {
    __unsafe_unretained NSString *type, *glyph;
    CGFloat top[3], bot[3];
} artwork[] = {
    {@"com.apple.graphic-icon.battery",        @"battery.100",
     {0.204, 0.780, 0.349}, {0.157, 0.706, 0.294}},
    {@"com.apple.graphic-icon.camera",         @"camera.fill",
     {0.557, 0.557, 0.576}, {0.443, 0.443, 0.467}},
    {@"com.apple.graphic-icon.control-center", @"switch.2",
     {0.557, 0.557, 0.576}, {0.443, 0.443, 0.467}},
    {@"com.apple.graphic-icon.apps-on-ipad",   @"apps.ipad",
     {0.039, 0.518, 1.000}, {0.000, 0.427, 0.902}},
    {@"com.apple.graphic-icon.stage-manager",  @"squares.leading.rectangle",
     {0.039, 0.518, 1.000}, {0.000, 0.427, 0.902}},
    {@"com.apple.graphic-icon.sound",          @"speaker.wave.3.fill",
     {1.000, 0.216, 0.373}, {0.918, 0.145, 0.306}},
    {@"com.apple.graphic-icon.focus",          @"moon.fill",
     {0.369, 0.361, 0.902}, {0.302, 0.294, 0.816}},
    {@"com.apple.graphic-icon.screen-time",    @"hourglass",
     {0.369, 0.361, 0.902}, {0.302, 0.294, 0.816}},
};

typedef id (*Generator)(id, SEL, id __autoreleasing *);
typedef BOOL (*StackChoice)(id, SEL);
typedef id (*SymbolImageFn)(id, SEL, id);
static Generator generate;
static StackChoice useStack;
static SymbolImageFn origGraphicDesc;
static SymbolImageFn origPlainDesc;
static Class typeClass, bundleClass, layeredClass;
static __thread unsigned retrySlot, retryUniversal, vectorCalled, symbolObserved;
static __thread void *capturedSymbol;
static __thread void *capturedDescriptor;
static unsigned reported;
static uint32_t universalLogged;

// Numeric snapshots for the existing rate-limited Metal note. No filenames,
// glyph names, request data, extra timer or file IO in the rendering agent.
enum Metric { Installed, Requests, Target, UnknownLayout, OriginalVisible, Retried,
              VectorUsed, Repaired, Failed, TargetMask, RepairedMask, Metrics };
static uint32_t counts[Metrics];
static void count(enum Metric index) {
    __atomic_fetch_add(&counts[index], 1u, __ATOMIC_RELAXED);
}
@interface ErhaiArtworkSnapshot : NSObject
+ (void)erhaiCopyArtworkCounters:(uint32_t *)out capacity:(unsigned)n;
@end
@implementation ErhaiArtworkSnapshot
+ (void)erhaiCopyArtworkCounters:(uint32_t *)out capacity:(unsigned)n {
    if (!out || n < Metrics) return;
    for (unsigned i = 0; i < Metrics; ++i)
        out[i] = __atomic_load_n(&counts[i], __ATOMIC_RELAXED);
}
@end

@interface ErhaiCGImageBox : NSObject
@property(nonatomic, readonly) CGImageRef image;
- (instancetype)initWithCGImage:(CGImageRef)img;
@end
@implementation ErhaiCGImageBox
- (instancetype)initWithCGImage:(CGImageRef)img {
    if ((self = [super init])) _image = img ? CGImageRetain(img) : NULL;
    return self;
}
- (void)dealloc {
    if (_image) CGImageRelease(_image);
}
@end

typedef NSData *(*BitmapDataFn)(id, SEL);
typedef CGImageRef (*CGImageFn)(id, SEL);
struct PatchedClass {
    Class cls;
    BitmapDataFn origData;
    CGImageFn origCG;
    CGImageFn origPrivCG;
};
static struct PatchedClass patchedClasses[16];
static unsigned patchedClassCount;
static pthread_mutex_t patchLock = PTHREAD_MUTEX_INITIALIZER;
static const char kPatchedDataKey = 0;
static const char kPatchedImageKey = 0;
static __thread BitmapDataFn activeBitmapOrig;
static __thread CGImageFn activeCGOrig;
static __thread CGImageFn activePrivCGOrig;

static NSData *patchedBitmapData(id self, SEL cmd) {
    NSData *override = objc_getAssociatedObject(self, &kPatchedDataKey);
    if (override) return override;
    BitmapDataFn orig = NULL;
    BitmapDataFn skip = activeBitmapOrig;
    pthread_mutex_lock(&patchLock);
    for (Class c = object_getClass(self); c && !orig; c = class_getSuperclass(c)) {
        for (unsigned i = 0; i < patchedClassCount; ++i) {
            if (patchedClasses[i].cls == c && patchedClasses[i].origData &&
                patchedClasses[i].origData != skip) {
                orig = patchedClasses[i].origData;
                break;
            }
        }
    }
    pthread_mutex_unlock(&patchLock);
    if (!orig) return nil;
    activeBitmapOrig = orig;
    @try { return orig(self, cmd); }
    @finally { activeBitmapOrig = skip; }
}

static CGImageRef patchedCGImage(id self, SEL cmd) {
    ErhaiCGImageBox *box = objc_getAssociatedObject(self, &kPatchedImageKey);
    if (box && box.image) return box.image;
    CGImageFn orig = NULL;
    CGImageFn skip = activeCGOrig;
    pthread_mutex_lock(&patchLock);
    for (Class c = object_getClass(self); c && !orig; c = class_getSuperclass(c)) {
        for (unsigned i = 0; i < patchedClassCount; ++i) {
            if (patchedClasses[i].cls == c && patchedClasses[i].origCG &&
                patchedClasses[i].origCG != skip) {
                orig = patchedClasses[i].origCG;
                break;
            }
        }
    }
    pthread_mutex_unlock(&patchLock);
    if (!orig) return NULL;
    activeCGOrig = orig;
    @try { return orig(self, cmd); }
    @finally { activeCGOrig = skip; }
}

static CGImageRef patchedPrivCGImage(id self, SEL cmd) {
    ErhaiCGImageBox *box = objc_getAssociatedObject(self, &kPatchedImageKey);
    if (box && box.image) return box.image;
    CGImageFn orig = NULL;
    CGImageFn skip = activePrivCGOrig;
    pthread_mutex_lock(&patchLock);
    for (Class c = object_getClass(self); c && !orig; c = class_getSuperclass(c)) {
        for (unsigned i = 0; i < patchedClassCount; ++i) {
            if (patchedClasses[i].cls == c && patchedClasses[i].origPrivCG &&
                patchedClasses[i].origPrivCG != skip) {
                orig = patchedClasses[i].origPrivCG;
                break;
            }
        }
    }
    pthread_mutex_unlock(&patchLock);
    if (!orig) return NULL;
    activePrivCGOrig = orig;
    @try { return orig(self, cmd); }
    @finally { activePrivCGOrig = skip; }
}

static BOOL isInt64Enc(const char *enc) {
    return enc[0] == 'q' || enc[0] == 'Q';
}

static BOOL returnsObject(Method m) {
    if (!m || method_getNumberOfArguments(m) != 2) return NO;
    char ret[32];
    method_getReturnType(m, ret, sizeof(ret));
    return ret[0] == '@';
}

static BOOL returnsPointerType(Method m, const char *needle) {
    if (!m || method_getNumberOfArguments(m) != 2) return NO;
    char ret[64];
    method_getReturnType(m, ret, sizeof(ret));
    return ret[0] == '^' && strstr(ret, needle) != NULL;
}

static BOOL returnsCGImage(Method m) { return returnsPointerType(m, "CGImage"); }
static BOOL returnsCGColor(Method m) { return returnsPointerType(m, "CGColor"); }
static BOOL returnsCGPath(Method m)  { return returnsPointerType(m, "CGPath"); }

static BOOL returnsInt64(Method m) {
    if (!m || method_getNumberOfArguments(m) != 2) return NO;
    char ret[32];
    method_getReturnType(m, ret, sizeof(ret));
    return isInt64Enc(ret);
}

static BOOL ensureClassHooked(Class cls) {
    if (!cls) return NO;
    pthread_mutex_lock(&patchLock);
    for (unsigned i = 0; i < patchedClassCount; ++i) {
        if (patchedClasses[i].cls == cls) {
            pthread_mutex_unlock(&patchLock);
            return YES;
        }
    }
    Method dm = class_getInstanceMethod(cls, @selector(bitmapData));
    if (!returnsObject(dm)) {
        pthread_mutex_unlock(&patchLock);
        return NO;
    }
    BitmapDataFn origData = (BitmapDataFn)method_getImplementation(dm);
    if (origData == patchedBitmapData) {
        pthread_mutex_unlock(&patchLock);
        return YES;
    }
    if (patchedClassCount >= sizeof(patchedClasses)/sizeof(*patchedClasses)) {
        pthread_mutex_unlock(&patchLock);
        return NO;
    }
    SEL cgSel = sel_registerName("CGImage");
    Method cm = class_getInstanceMethod(cls, cgSel);
    CGImageFn origCG = NULL;
    BOOL hookCG = NO;
    if (returnsCGImage(cm)) {
        origCG = (CGImageFn)method_getImplementation(cm);
        if (origCG != patchedCGImage) hookCG = YES;
        else origCG = NULL;
    }
    SEL privCgSel = sel_registerName("_CGImage");
    Method pm = class_getInstanceMethod(cls, privCgSel);
    CGImageFn origPrivCG = NULL;
    BOOL hookPrivCG = NO;
    if (returnsCGImage(pm)) {
        origPrivCG = (CGImageFn)method_getImplementation(pm);
        if (origPrivCG != patchedPrivCGImage) hookPrivCG = YES;
        else origPrivCG = NULL;
    }
    patchedClasses[patchedClassCount++] = (struct PatchedClass){cls, origData, origCG, origPrivCG};
    if (!class_addMethod(cls, @selector(bitmapData), (IMP)patchedBitmapData, method_getTypeEncoding(dm)))
        method_setImplementation(dm, (IMP)patchedBitmapData);
    if (hookCG && cm) {
        if (!class_addMethod(cls, cgSel, (IMP)patchedCGImage, method_getTypeEncoding(cm)))
            method_setImplementation(cm, (IMP)patchedCGImage);
    }
    if (hookPrivCG && pm) {
        if (!class_addMethod(cls, privCgSel, (IMP)patchedPrivCGImage, method_getTypeEncoding(pm)))
            method_setImplementation(pm, (IMP)patchedPrivCGImage);
    }
    pthread_mutex_unlock(&patchLock);
    return YES;
}

struct IFImageHeaderV9 {
    uint32_t version, bytes, layers, scale;
    float width, height, contentWidth, contentHeight, canvasWidth, canvasHeight;
    uint32_t format, headroomBits;
};
_Static_assert(sizeof(struct IFImageHeaderV9) == 48, "IFImage v9 layout");

enum Coverage { Unknown, Blank, Visible };

struct V9Info {
    struct IFImageHeaderV9 h;
    unsigned pxW, pxH;
    enum Coverage cov;
};

static BOOL parseV9Generic(id image, struct V9Info *out) {
    memset(out, 0, sizeof(*out));
    out->cov = Unknown;
    if (!image || ![image respondsToSelector:@selector(placeholder)] ||
        [(id<ErhaiResult>)image placeholder] ||
        ![image respondsToSelector:@selector(bitmapData)])
        return NO;
    NSData *data = [(id<ErhaiResult>)image bitmapData];
    if (![data isKindOfClass:NSData.class] || data.length < sizeof(struct IFImageHeaderV9))
        return NO;
    const uint8_t *p = data.bytes;
    if (!p) return NO;
    struct IFImageHeaderV9 h;
    memcpy(&h, p, sizeof(h));
    if (h.version != 9 || h.layers != 0 || h.format != (32u << 16) ||
        (h.headroomBits != 0 && h.headroomBits != 0x3f800000u))
        return NO;
    if (h.scale < 1 || h.scale > 4) return NO;
    if (!isfinite(h.width) || !isfinite(h.height) ||
        !isfinite(h.canvasWidth) || !isfinite(h.canvasHeight) ||
        !isfinite(h.contentWidth) || !isfinite(h.contentHeight))
        return NO;
    if (h.width < 8.0f || h.width > 128.0f || h.height < 8.0f || h.height > 128.0f)
        return NO;
    if ((h.canvasWidth != 0.0f && fabsf(h.canvasWidth - h.width) > 0.5f) ||
        (h.canvasHeight != 0.0f && fabsf(h.canvasHeight - h.height) > 0.5f))
        return NO;
    if (h.contentWidth < 0.0f || h.contentWidth > h.width + 0.5f ||
        h.contentHeight < 0.0f || h.contentHeight > h.height + 0.5f)
        return NO;
    long pw = lrintf(h.width * (float)h.scale);
    long ph = lrintf(h.height * (float)h.scale);
    if (pw < 16 || pw > 256 || ph < 16 || ph > 256) return NO;
    size_t expectedBytes = (size_t)pw * (size_t)ph * 4u;
    if (h.bytes != expectedBytes || data.length != sizeof(h) + expectedBytes)
        return NO;
    out->h = h;
    out->pxW = (unsigned)pw;
    out->pxH = (unsigned)ph;
    for (size_t i = sizeof(h) + 3; i < sizeof(h) + expectedBytes; i += 4) {
        if (p[i]) {
            out->cov = Visible;
            return YES;
        }
    }
    out->cov = Blank;
    return YES;
}

// Strict 28pt @2x check used for the 8 originally tracked sidebar slots.
static enum Coverage coverageEx(id image, BOOL allowFlexibleContent) {
    struct V9Info info;
    if (!parseV9Generic(image, &info)) return Unknown;
    const struct IFImageHeaderV9 *h = &info.h;
    BOOL contentOk = allowFlexibleContent
        ? (h->contentWidth >= 14.0f && h->contentWidth <= 28.0f &&
           h->contentHeight >= 14.0f && h->contentHeight <= 28.0f)
        : (h->contentWidth == 21.0f && h->contentHeight == 21.0f);
    if (h->scale != 2 || h->width != 28.0f || h->height != 28.0f ||
        h->canvasWidth != 28.0f || h->canvasHeight != 28.0f || !contentOk)
        return Unknown;
    return info.cov;
}

static enum Coverage coverage(id image) {
    return coverageEx(image, NO);
}

// Color utilities: extract sRGB RGBA from IFColor / CGColorRef / NSString / NSNumber.
struct ErhaiRGBA {
    CGFloat r, g, b, a;
};

static CGColorSpaceRef sharedSRGB(void) {
    static CGColorSpaceRef cs = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        if (!cs) cs = CGColorSpaceCreateDeviceRGB();
    });
    return cs;
}

static CGFloat clamp01(CGFloat v) {
    return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
}

static CGFloat luminanceOf(struct ErhaiRGBA c) {
    return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b;
}

static BOOL rgbaFromCGColor(CGColorRef cg, struct ErhaiRGBA *out) {
    if (!cg || !out) return NO;
    CGColorSpaceRef srgb = sharedSRGB();
    if (!srgb) return NO;
    CGColorRef conv = CGColorCreateCopyByMatchingToColorSpace(srgb, kCGRenderingIntentDefault, cg, NULL);
    CGColorRef src = conv ? conv : cg;
    size_t n = CGColorGetNumberOfComponents(src);
    const CGFloat *c = CGColorGetComponents(src);
    BOOL ok = NO;
    if (c && n >= 4) {
        out->r = clamp01(c[0]);
        out->g = clamp01(c[1]);
        out->b = clamp01(c[2]);
        out->a = clamp01(c[3]);
        ok = YES;
    } else if (c && n == 2) {
        out->r = out->g = out->b = clamp01(c[0]);
        out->a = clamp01(c[1]);
        ok = YES;
    }
    if (conv) CGColorRelease(conv);
    return ok;
}

static BOOL rgbaFromNamedColor(NSString *raw, struct ErhaiRGBA *out) {
    if (![raw isKindOfClass:NSString.class] || !out) return NO;
    NSString *s = raw.lowercaseString;
    static const struct {
        const char *name;
        CGFloat r, g, b, a;
    } table[] = {
        {"blue",    0.039, 0.518, 1.000, 1.0},
        {"green",   0.204, 0.780, 0.349, 1.0},
        {"red",     1.000, 0.231, 0.188, 1.0},
        {"orange",  1.000, 0.584, 0.000, 1.0},
        {"yellow",  1.000, 0.800, 0.000, 1.0},
        {"pink",    1.000, 0.176, 0.333, 1.0},
        {"purple",  0.686, 0.322, 0.871, 1.0},
        {"indigo",  0.369, 0.361, 0.902, 1.0},
        {"teal",    0.188, 0.690, 0.780, 1.0},
        {"cyan",    0.196, 0.678, 0.902, 1.0},
        {"mint",    0.000, 0.780, 0.745, 1.0},
        {"brown",   0.635, 0.518, 0.369, 1.0},
        {"gray",    0.557, 0.557, 0.576, 1.0},
        {"grey",    0.557, 0.557, 0.576, 1.0},
        {"black",   0.110, 0.110, 0.118, 1.0},
        {"white",   0.980, 0.980, 0.985, 1.0},
        {"clear",   0.000, 0.000, 0.000, 0.0},
    };
    const char *cs = s.UTF8String;
    if (!cs) return NO;
    for (size_t i = 0; i < sizeof(table)/sizeof(*table); ++i) {
        if (strcmp(cs, table[i].name) == 0 || strstr(cs, table[i].name) != NULL) {
            out->r = table[i].r;
            out->g = table[i].g;
            out->b = table[i].b;
            out->a = table[i].a;
            return YES;
        }
    }
    return NO;
}

static BOOL rgbaFromAnyColor(id item, struct ErhaiRGBA *out) {
    if (!item || !out) return NO;
    if (CFGetTypeID((__bridge CFTypeRef)item) == CGColorGetTypeID())
        return rgbaFromCGColor((__bridge CGColorRef)item, out);
    if ([item isKindOfClass:NSString.class])
        return rgbaFromNamedColor((NSString *)item, out);
    if ([item isKindOfClass:NSNumber.class]) {
        Class ifColor = objc_getClass("IFColor");
        if (ifColor) {
            SEL initSel = sel_registerName("initWithSystemColor:");
            Method im = class_getInstanceMethod(ifColor, initSel);
            if (im && method_getNumberOfArguments(im) == 3) {
                char r[16], a2[16];
                method_getReturnType(im, r, sizeof(r));
                method_getArgumentType(im, 2, a2, sizeof(a2));
                if (r[0] == '@' && isInt64Enc(a2)) {
                    @try {
                        id c = [(id<ErhaiColorObj>)[ifColor alloc] initWithSystemColor:[(NSNumber *)item integerValue]];
                        if (c && c != item) return rgbaFromAnyColor(c, out);
                    } @catch (NSException *e) {
                        (void)e;
                    }
                }
            }
        }
        return NO;
    }
    Class cls = object_getClass(item);
    SEL s1 = sel_registerName("cgColor");
    Method m1 = class_getInstanceMethod(cls, s1);
    if (returnsCGColor(m1)) {
        @try {
            CGColorRef cg = [(id<ErhaiColorObj>)item cgColor];
            if (cg) return rgbaFromCGColor(cg, out);
        } @catch (NSException *e) {
            (void)e;
        }
    }
    SEL s2 = sel_registerName("CGColor");
    Method m2 = class_getInstanceMethod(cls, s2);
    if (returnsCGColor(m2)) {
        @try {
            CGColorRef cg = [(id<ErhaiColorObj>)item CGColor];
            if (cg) return rgbaFromCGColor(cg, out);
        } @catch (NSException *e) {
            (void)e;
        }
    }
    return NO;
}

static unsigned readColorArray(id obj, SEL sel, struct ErhaiRGBA out[2]) {
    if (!obj) return 0;
    Method m = class_getInstanceMethod(object_getClass(obj), sel);
    if (!returnsObject(m)) return 0;
    @try {
        id val = ((id (*)(id, SEL))method_getImplementation(m))(obj, sel);
        if (![val isKindOfClass:NSArray.class]) return 0;
        NSArray *arr = (NSArray *)val;
        unsigned found = 0;
        for (id item in arr) {
            if (found >= 2) break;
            if (rgbaFromAnyColor(item, &out[found])) ++found;
        }
        return found;
    } @catch (NSException *e) {
        (void)e;
        return 0;
    }
}

static NSString *readStringProperty(id obj, SEL sel) {
    if (!obj) return nil;
    Method m = class_getInstanceMethod(object_getClass(obj), sel);
    if (!returnsObject(m)) return nil;
    @try {
        id val = ((id (*)(id, SEL))method_getImplementation(m))(obj, sel);
        if ([val isKindOfClass:NSString.class] && [(NSString *)val length] > 0)
            return (NSString *)val;
    } @catch (NSException *e) {
        (void)e;
    }
    return nil;
}

static NSURL *readURLProperty(id obj, SEL sel) {
    if (!obj) return nil;
    Method m = class_getInstanceMethod(object_getClass(obj), sel);
    if (!returnsObject(m)) return nil;
    @try {
        id val = ((id (*)(id, SEL))method_getImplementation(m))(obj, sel);
        if ([val isKindOfClass:NSURL.class]) return (NSURL *)val;
    } @catch (NSException *e) {
        (void)e;
    }
    return nil;
}

// Secondary palette lookup for official Apple Settings UTIs / symbol names
// if IFGraphicSymbolDescriptor does not provide live colors.
static void fallbackPaletteForIcon(unsigned slot, NSString *type, NSString *glyphName,
                                   struct ErhaiRGBA *encTop, struct ErhaiRGBA *encBot,
                                   struct ErhaiRGBA *symCol) {
    *symCol = (struct ErhaiRGBA){1.0, 1.0, 1.0, 1.0};
    if (slot >= 1 && slot <= sizeof(artwork)/sizeof(*artwork)) {
        const CGFloat *t = artwork[slot - 1].top;
        const CGFloat *b = artwork[slot - 1].bot;
        *encTop = (struct ErhaiRGBA){t[0], t[1], t[2], 1.0};
        *encBot = (struct ErhaiRGBA){b[0], b[1], b[2], 1.0};
        return;
    }
    NSString *hay = [[NSString stringWithFormat:@"%@ %@",
                      type ? type.lowercaseString : @"",
                      glyphName ? glyphName.lowercaseString : @""] copy];
    const char *s = hay.UTF8String ? hay.UTF8String : "";

    static const struct {
        const char *needle;
        CGFloat tr, tg, tb, br, bg, bb;
    } rules[] = {
        // Red / Pink Settings icons
        {"passcode",       1.000, 0.231, 0.188, 0.902, 0.145, 0.122},
        {"touchid",        1.000, 0.231, 0.188, 0.902, 0.145, 0.122},
        {"touch-id",       1.000, 0.231, 0.188, 0.902, 0.145, 0.122},
        {"applecare",      1.000, 0.231, 0.188, 0.902, 0.145, 0.122},
        {"warranty",       1.000, 0.231, 0.188, 0.902, 0.145, 0.122},
        {"emergency",      1.000, 0.231, 0.188, 0.902, 0.145, 0.122},
        {"sos",            1.000, 0.231, 0.188, 0.902, 0.145, 0.122},
        {"health",         1.000, 0.216, 0.373, 0.918, 0.145, 0.306},
        {"sound",          1.000, 0.216, 0.373, 0.918, 0.145, 0.306},
        {"speaker",        1.000, 0.216, 0.373, 0.918, 0.145, 0.306},
        {"notification",   1.000, 0.231, 0.188, 0.902, 0.145, 0.122},
        // Green Settings icons
        {"faceid",         0.204, 0.780, 0.349, 0.157, 0.706, 0.294},
        {"face-id",        0.204, 0.780, 0.349, 0.157, 0.706, 0.294},
        {"battery",        0.204, 0.780, 0.349, 0.157, 0.706, 0.294},
        {"cellular",       0.204, 0.780, 0.349, 0.157, 0.706, 0.294},
        {"hotspot",        0.204, 0.780, 0.349, 0.157, 0.706, 0.294},
        {"facetime",       0.204, 0.780, 0.349, 0.157, 0.706, 0.294},
        {"messages",       0.204, 0.780, 0.349, 0.157, 0.706, 0.294},
        {"phone",          0.204, 0.780, 0.349, 0.157, 0.706, 0.294},
        // Indigo / Purple Settings icons
        {"focus",          0.369, 0.361, 0.902, 0.302, 0.294, 0.816},
        {"moon",           0.369, 0.361, 0.902, 0.302, 0.294, 0.816},
        {"screen-time",    0.369, 0.361, 0.902, 0.302, 0.294, 0.816},
        {"hourglass",      0.369, 0.361, 0.902, 0.302, 0.294, 0.816},
        {"siri",           0.369, 0.361, 0.902, 0.302, 0.294, 0.816},
        // Orange Settings icons
        {"airplane",       1.000, 0.584, 0.000, 0.922, 0.490, 0.000},
        {"books",          1.000, 0.584, 0.000, 0.922, 0.490, 0.000},
        // Accessibility (checked before generic keyboard/textformat/display rules)
        {"accessibility",  0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"hearing",        0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"assistive",      0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"live-speech",    0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        // Gray General & hardware Settings icons
        {"general",        0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"about",          0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"storage",        0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"internaldrive",  0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"dictionary",     0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"character.book", 0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"fonts",          0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"keyboard",       0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"legal",          0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"regulatory",     0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"transfer",       0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"reset",          0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"camera",         0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"control-center", 0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"date",           0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"language",       0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"software",       0.557, 0.557, 0.576, 0.443, 0.443, 0.467},
        {"vpn",            0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        // Blue Privacy, AirPlay, Accessibility & System icons
        {"privacy",        0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"hand.raised",    0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"airplay",        0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"handoff",        0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"continuity",     0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"ear",            0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"speech",         0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"voice",          0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"switch",         0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"motion",         0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"textformat",     0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"head",           0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"audio",          0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"wifi",           0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"bluetooth",      0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
        {"display",        0.039, 0.518, 1.000, 0.000, 0.427, 0.902},
    };
    for (size_t i = 0; i < sizeof(rules)/sizeof(*rules); ++i) {
        if (strstr(s, rules[i].needle) != NULL) {
            *encTop = (struct ErhaiRGBA){rules[i].tr, rules[i].tg, rules[i].tb, 1.0};
            *encBot = (struct ErhaiRGBA){rules[i].br, rules[i].bg, rules[i].bb, 1.0};
            return;
        }
    }
    // Default neutral Apple Settings slate blue-gray.
    *encTop = (struct ErhaiRGBA){0.039, 0.518, 1.000, 1.0};
    *encBot = (struct ErhaiRGBA){0.000, 0.427, 0.902, 1.0};
}

static void resolveColors(unsigned slot, NSString *type, NSString *glyphName, id descriptor,
                          struct ErhaiRGBA *encTop, struct ErhaiRGBA *encBot,
                          struct ErhaiRGBA *symCol, BOOL *drawEnclosure) {
    *drawEnclosure = YES;
    fallbackPaletteForIcon(slot, type, glyphName, encTop, encBot, symCol);
    if (!descriptor) return;

    struct ErhaiRGBA enc[2];
    unsigned nEnc = readColorArray(descriptor, sel_registerName("resolvedEnclosureColors"), enc);
    if (!nEnc) nEnc = readColorArray(descriptor, sel_registerName("enclosureColors"), enc);

    struct ErhaiRGBA sym[2];
    unsigned nSym = readColorArray(descriptor, sel_registerName("resolvedSymbolColors"), sym);
    if (!nSym) nSym = readColorArray(descriptor, sel_registerName("symbolColors"), sym);
    if (!nSym) {
        Method tm = class_getInstanceMethod(object_getClass(descriptor), sel_registerName("tintColor"));
        if (returnsObject(tm)) {
            @try {
                id tc = [(id<ErhaiGraphicDesc>)descriptor tintColor];
                if (rgbaFromAnyColor(tc, &sym[0])) nSym = 1;
            } @catch (NSException *e) {
                (void)e;
            }
        }
    }

    if (nEnc >= 2) {
        if (enc[0].a < 0.08 && enc[1].a < 0.08) {
            *drawEnclosure = NO;
        } else {
            *encTop = enc[0];
            *encBot = enc[1];
        }
    } else if (nEnc == 1) {
        if (enc[0].a < 0.08) {
            *drawEnclosure = NO;
        } else if (luminanceOf(enc[0]) > 0.90) {
            // White/light enclosure: keep crisp near-flat white card.
            *encTop = enc[0];
            *encBot = (struct ErhaiRGBA){
                clamp01(enc[0].r * 0.97), clamp01(enc[0].g * 0.97),
                clamp01(enc[0].b * 0.97), enc[0].a};
        } else {
            // Subtle iOS Settings vertical gradient around Apple's live enclosure color.
            *encTop = (struct ErhaiRGBA){
                clamp01(enc[0].r * 1.06 + 0.02), clamp01(enc[0].g * 1.06 + 0.02),
                clamp01(enc[0].b * 1.06 + 0.02), enc[0].a};
            *encBot = (struct ErhaiRGBA){
                clamp01(enc[0].r * 0.88), clamp01(enc[0].g * 0.88),
                clamp01(enc[0].b * 0.88), enc[0].a};
        }
    }

    if (nSym >= 1 && sym[0].a >= 0.15) {
        *symCol = sym[0];
    }

    // Contrast guard: never render an invisible white-on-white or dark-on-dark glyph.
    if (*drawEnclosure) {
        CGFloat encL = 0.5 * (luminanceOf(*encTop) + luminanceOf(*encBot));
        CGFloat symL = luminanceOf(*symCol);
        if (fabs(symL - encL) < 0.22) {
            if (encL >= 0.70) {
                *symCol = (struct ErhaiRGBA){0.039, 0.518, 1.000, 1.0};
            } else {
                *symCol = (struct ErhaiRGBA){1.0, 1.0, 1.0, 1.0};
            }
        }
    } else if (symCol->a < 0.15) {
        *symCol = (struct ErhaiRGBA){0.039, 0.518, 1.000, 1.0};
    }
}

static BOOL cgImageHasAlpha(CGImageRef img) {
    if (!img) return NO;
    CGImageAlphaInfo ai = CGImageGetAlphaInfo(img);
    if (ai == kCGImageAlphaNone || ai == kCGImageAlphaNoneSkipFirst ||
        ai == kCGImageAlphaNoneSkipLast)
        return NO;
    size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img);
    if (w == 0 || h == 0 || w > 1024 || h > 1024) return NO;
    uint8_t mask[56 * 56];
    memset(mask, 0, sizeof(mask));
    CGContextRef mctx = CGBitmapContextCreate(mask, 56, 56, 8, 56, NULL, (CGBitmapInfo)kCGImageAlphaOnly);
    if (!mctx) return NO;
    CGContextDrawImage(mctx, CGRectMake(0.0, 0.0, 56.0, 56.0), img);
    CGContextRelease(mctx);
    unsigned visible = 0;
    for (size_t i = 0; i < sizeof(mask); ++i)
        if (mask[i] > 16) ++visible;
    // Reject both blank images and solid filled rectangles (e.g. missing alpha mask),
    // while allowing delicate thin SF Symbols (e.g. "info", "textformat").
    return visible >= 8 && visible <= 3020;
}

static CGImageRef copyCGImageFromObject(id obj) {
    if (!obj) return NULL;
    Class cls = object_getClass(obj);
    SEL s = sel_registerName("CGImage");
    Method m = class_getInstanceMethod(cls, s);
    if (returnsCGImage(m)) {
        CGImageRef img = [(id<ErhaiPrivateGlyphs>)obj CGImage];
        if (cgImageHasAlpha(img)) return CGImageRetain(img);
    }
    SEL s2 = sel_registerName("image");
    Method m2 = class_getInstanceMethod(cls, s2);
    if (returnsCGImage(m2)) {
        CGImageRef img = [(id<ErhaiPrivateGlyphs>)obj image];
        if (cgImageHasAlpha(img)) return CGImageRetain(img);
    }
    return NULL;
}

static id openCatalogAtURL(NSURL *url) {
    if (!url || !url.isFileURL) return nil;
    static NSMutableDictionary<NSString *, id> *cache = nil;
    static pthread_mutex_t catLock = PTHREAD_MUTEX_INITIALIZER;
    NSString *key = url.path;
    if (!key.length) return nil;
    pthread_mutex_lock(&catLock);
    if (!cache) cache = [NSMutableDictionary new];
    id existing = cache[key];
    pthread_mutex_unlock(&catLock);
    if (existing) return (existing == [NSNull null]) ? nil : existing;

    id opened = nil;
    @try {
        if ([[NSFileManager defaultManager] fileExistsAtPath:key]) {
            Class catCls = objc_getClass("CUICatalog");
            if (catCls) {
                SEL initSel = sel_registerName("initWithURL:error:");
                Method m = class_getInstanceMethod(catCls, initSel);
                if (m && method_getNumberOfArguments(m) == 4) {
                    char ret[32], a2[32], a3[32];
                    method_getReturnType(m, ret, sizeof(ret));
                    method_getArgumentType(m, 2, a2, sizeof(a2));
                    method_getArgumentType(m, 3, a3, sizeof(a3));
                    if (ret[0] == '@' && a2[0] == '@' && strncmp(a3 + strspn(a3, "onNr"), "^@", 2) == 0) {
                        NSError *err = nil;
                        opened = [(id<ErhaiPrivateGlyphs>)[catCls alloc] initWithURL:url error:&err];
                    }
                }
            }
        }
    } @catch (NSException *e) {
        (void)e;
        opened = nil;
    }

    pthread_mutex_lock(&catLock);
    if (cache.count < 64) cache[key] = opened ? opened : [NSNull null];
    pthread_mutex_unlock(&catLock);
    return opened;
}

static NSArray *systemGlyphCatalogs(id symbol) {
    NSMutableArray *list = [NSMutableArray arrayWithCapacity:5];
    if (symbol) {
        NSURL *catURL = readURLProperty(symbol, sel_registerName("catalogURL"));
        if (catURL) {
            id c = openCatalogAtURL(catURL);
            if (c) [list addObject:c];
        }
        NSURL *bundleURL = readURLProperty(symbol, sel_registerName("bundleURL"));
        if (bundleURL) {
            id c = openCatalogAtURL([bundleURL URLByAppendingPathComponent:@"Assets.car"]);
            if (c && ![list containsObject:c]) [list addObject:c];
        }
    }
    static NSArray<NSString *> *paths = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        paths = @[
            @"/System/Library/CoreServices/CoreGlyphs.bundle/Assets.car",
            @"/System/Library/CoreServices/CoreGlyphsPrivate.bundle/Assets.car",
            @"/System/Library/PrivateFrameworks/SFSymbols.framework/CoreGlyphs.bundle/Assets.car",
            @"/System/Library/PrivateFrameworks/SFSymbols.framework/CoreGlyphsPrivate.bundle/Assets.car",
        ];
    });
    for (NSString *path in paths) {
        id c = openCatalogAtURL([NSURL fileURLWithPath:path]);
        if (c && ![list containsObject:c]) [list addObject:c];
    }
    return list;
}

static CGImageRef copyRasterFromCGPath(CGPathRef path, unsigned pxSize) {
    if (!path || pxSize < 16 || pxSize > 256) return NULL;
    CGRect bb = CGPathGetPathBoundingBox(path);
    if (CGRectIsEmpty(bb) || CGRectIsNull(bb) || bb.size.width <= 0.0 || bb.size.height <= 0.0)
        return NULL;
    NSMutableData *buf = [NSMutableData dataWithLength:(size_t)pxSize * (size_t)pxSize * 4u];
    CGColorSpaceRef cs = sharedSRGB();
    if (!cs) return NULL;
    CGContextRef ctx = CGBitmapContextCreate(
        buf.mutableBytes, pxSize, pxSize, 8, (size_t)pxSize * 4u, cs,
        (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    if (!ctx) return NULL;
    CGContextSetShouldAntialias(ctx, true);
    CGContextSetAllowsAntialiasing(ctx, true);
    CGFloat pad = (CGFloat)pxSize * 0.08;
    CGFloat avail = (CGFloat)pxSize - 2.0 * pad;
    CGFloat s = fmin(avail / bb.size.width, avail / bb.size.height);
    CGFloat tx = ((CGFloat)pxSize - bb.size.width * s) * 0.5 - bb.origin.x * s;
    CGFloat ty = ((CGFloat)pxSize - bb.size.height * s) * 0.5 - bb.origin.y * s;
    CGContextTranslateCTM(ctx, tx, ty);
    CGContextScaleCTM(ctx, s, s);
    CGContextSetRGBFillColor(ctx, 1.0, 1.0, 1.0, 1.0);
    CGContextAddPath(ctx, path);
    CGContextFillPath(ctx);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    if (cgImageHasAlpha(img)) return img;
    if (img) CGImageRelease(img);
    return NULL;
}

static CGImageRef copyRasterFromVectorGlyph(id vg, double scale, CGFloat targetPx) {
    if (!vg) return NULL;
    Class cls = object_getClass(vg);
    SEL isel = sel_registerName("image");
    Method im = class_getInstanceMethod(cls, isel);
    if (returnsCGImage(im)) {
        CGImageRef img = [(id<ErhaiPrivateGlyphs>)vg image];
        if (cgImageHasAlpha(img)) return CGImageRetain(img);
    }
    SEL rsel = sel_registerName("rasterizeImageUsingScaleFactor:forTargetSize:");
    Method rm = class_getInstanceMethod(cls, rsel);
    if (rm && method_getNumberOfArguments(rm) == 4) {
        char ret[64], a2[32], a3[64];
        method_getReturnType(rm, ret, sizeof(ret));
        method_getArgumentType(rm, 2, a2, sizeof(a2));
        method_getArgumentType(rm, 3, a3, sizeof(a3));
        if (ret[0] == '^' && strstr(ret, "CGImage") && a2[0] == 'd' && strncmp(a3, "{CGSize=", 8) == 0) {
            CGImageRef img = [(id<ErhaiPrivateGlyphs>)vg rasterizeImageUsingScaleFactor:scale
                                                                          forTargetSize:CGSizeMake(targetPx, targetPx)];
            if (cgImageHasAlpha(img)) return CGImageRetain(img);
        }
    }
    // Pure vector CGPath fallback on CUINamedVectorGlyph (zero CoreImage dependency).
    SEL psels[2] = {sel_registerName("maskShape"), sel_registerName("path")};
    for (unsigned i = 0; i < 2; ++i) {
        Method pm = class_getInstanceMethod(cls, psels[i]);
        if (returnsCGPath(pm)) {
            CGPathRef p = ((CGPathRef (*)(id, SEL))method_getImplementation(pm))(vg, psels[i]);
            CGImageRef img = copyRasterFromCGPath(p, (unsigned)lrint(targetPx));
            if (img) return img;
        }
    }
    return NULL;
}

static CGImageRef copyRealAppleGlyph(unsigned slot, id symbol, NSString *glyphName,
                                     CGFloat ptSide, double scale, BOOL *isFullColorAsset) {
    if (isFullColorAsset) *isFullColorAsset = NO;
    CGFloat targetPt = ptSide * 0.72;
    if (targetPt < 14.0) targetPt = 14.0;
    CGFloat targetPx = ptSide * (CGFloat)scale * 0.62;
    if (targetPx < 20.0) targetPx = 20.0;
    if (targetPx > 160.0) targetPx = 160.0;

    // Path 2A: ask the captured IFSymbol directly for its plain glyph image,
    // bypassing the broken Solarium / graphic-symbol enclosure pipeline.
    if (symbol) {
        @try {
            SEL s = sel_registerName("imageForSize:scale:");
            Method m = class_getInstanceMethod(object_getClass(symbol), s);
            if (m && method_getNumberOfArguments(m) == 4) {
                char ret[32], a2[64], a3[32];
                method_getReturnType(m, ret, sizeof(ret));
                method_getArgumentType(m, 2, a2, sizeof(a2));
                method_getArgumentType(m, 3, a3, sizeof(a3));
                if (ret[0] == '@' && strncmp(a2, "{CGSize=", 8) == 0 && a3[0] == 'd') {
                    id imgObj = [(id<ErhaiPrivateGlyphs>)symbol imageForSize:CGSizeMake(targetPt, targetPt)
                                                                       scale:scale];
                    CGImageRef cg = copyCGImageFromObject(imgObj);
                    if (cg) return cg;
                }
            }
        } @catch (NSException *e) {
            (void)e;
        }
    }

    // Build candidate SF Symbol names (exact captured name + battery alias + .fill variants).
    NSMutableArray<NSString *> *names = [NSMutableArray arrayWithCapacity:4];
    if (slot == 1) {
        [names addObject:@"battery.100percent"];
        [names addObject:@"battery.100"];
    }
    if (glyphName.length && ![names containsObject:glyphName])
        [names addObject:glyphName];
    if (slot >= 1 && slot <= sizeof(artwork)/sizeof(*artwork)) {
        NSString *known = artwork[slot - 1].glyph;
        if (known.length && ![names containsObject:known]) [names addObject:known];
    }
    if (glyphName.length) {
        if ([glyphName hasSuffix:@".fill"]) {
            NSString *bare = [glyphName substringToIndex:glyphName.length - 5];
            if (bare.length && ![names containsObject:bare]) [names addObject:bare];
        } else {
            NSString *filled = [glyphName stringByAppendingString:@".fill"];
            if (![names containsObject:filled]) [names addObject:filled];
        }
    }
    if (!names.count) return NULL;

    // Path 2B: read the vector glyph from symbol's bundle catalog, CoreGlyphs, or CoreGlyphsPrivate.
    NSArray *catalogs = systemGlyphCatalogs(symbol);
    for (id catalog in catalogs) {
        @try {
            Class cls = object_getClass(catalog);
            SEL sel8 = sel_registerName(
                "namedVectorGlyphWithName:scaleFactor:deviceIdiom:layoutDirection:"
                "glyphSize:glyphWeight:glyphPointSize:appearanceName:");
            SEL sel9 = sel_registerName(
                "namedVectorGlyphWithName:scaleFactor:deviceIdiom:layoutDirection:"
                "glyphSize:glyphWeight:glyphPointSize:appearanceName:locale:");
            Method m8 = class_getInstanceMethod(cls, sel8);
            Method m9 = class_getInstanceMethod(cls, sel9);
            BOOL ok8 = NO, ok9 = NO;
            if (m8 && method_getNumberOfArguments(m8) == 10) {
                char r[32], a2[16], a3[16], a4[16], a5[16], a6[16], a7[16], a8[16], a9[16];
                method_getReturnType(m8, r, sizeof(r));
                method_getArgumentType(m8, 2, a2, sizeof(a2));
                method_getArgumentType(m8, 3, a3, sizeof(a3));
                method_getArgumentType(m8, 4, a4, sizeof(a4));
                method_getArgumentType(m8, 5, a5, sizeof(a5));
                method_getArgumentType(m8, 6, a6, sizeof(a6));
                method_getArgumentType(m8, 7, a7, sizeof(a7));
                method_getArgumentType(m8, 8, a8, sizeof(a8));
                method_getArgumentType(m8, 9, a9, sizeof(a9));
                ok8 = (r[0] == '@' && a2[0] == '@' && a3[0] == 'd' && isInt64Enc(a4) &&
                       isInt64Enc(a5) && isInt64Enc(a6) && isInt64Enc(a7) && a8[0] == 'd' && a9[0] == '@');
            }
            if (!ok8 && m9 && method_getNumberOfArguments(m9) == 11) {
                char r[32], a2[16], a3[16], a4[16], a5[16], a6[16], a7[16], a8[16], a9[16], a10[16];
                method_getReturnType(m9, r, sizeof(r));
                method_getArgumentType(m9, 2, a2, sizeof(a2));
                method_getArgumentType(m9, 3, a3, sizeof(a3));
                method_getArgumentType(m9, 4, a4, sizeof(a4));
                method_getArgumentType(m9, 5, a5, sizeof(a5));
                method_getArgumentType(m9, 6, a6, sizeof(a6));
                method_getArgumentType(m9, 7, a7, sizeof(a7));
                method_getArgumentType(m9, 8, a8, sizeof(a8));
                method_getArgumentType(m9, 9, a9, sizeof(a9));
                method_getArgumentType(m9, 10, a10, sizeof(a10));
                ok9 = (r[0] == '@' && a2[0] == '@' && a3[0] == 'd' && isInt64Enc(a4) &&
                       isInt64Enc(a5) && isInt64Enc(a6) && isInt64Enc(a7) && a8[0] == 'd' &&
                       a9[0] == '@' && a10[0] == '@');
            }
            if (ok8 || ok9) {
                NSInteger idioms[2] = {0, 2}; // Universal, iPad
                NSString *appearances[2] = {@"UIAppearanceAny", nil};
                double glyphPt = fmax(12.0, fmin(48.0, (double)ptSide * 0.64));
                for (NSString *n in names) {
                    for (unsigned idm = 0; idm < 2; ++idm) {
                        for (unsigned ap = 0; ap < 2; ++ap) {
                            id vg = ok8
                                ? [(id<ErhaiPrivateGlyphs>)catalog namedVectorGlyphWithName:n
                                                                                scaleFactor:scale
                                                                                deviceIdiom:idioms[idm]
                                                                            layoutDirection:0
                                                                                  glyphSize:2
                                                                                glyphWeight:4
                                                                             glyphPointSize:glyphPt
                                                                             appearanceName:appearances[ap]]
                                : [(id<ErhaiPrivateGlyphs>)catalog namedVectorGlyphWithName:n
                                                                                scaleFactor:scale
                                                                                deviceIdiom:idioms[idm]
                                                                            layoutDirection:0
                                                                                  glyphSize:2
                                                                                glyphWeight:4
                                                                             glyphPointSize:glyphPt
                                                                             appearanceName:appearances[ap]
                                                                                     locale:nil];
                            CGImageRef cg = copyRasterFromVectorGlyph(vg, scale, targetPx);
                            if (cg) return cg;
                        }
                    }
                }
            }
            // Path 2C: named raster/PDF image inside a bundle catalog.
            SEL imSel = sel_registerName("imageWithName:scaleFactor:");
            Method imm = class_getInstanceMethod(cls, imSel);
            if (imm && method_getNumberOfArguments(imm) == 4) {
                char r[16], a2[16], a3[16];
                method_getReturnType(imm, r, sizeof(r));
                method_getArgumentType(imm, 2, a2, sizeof(a2));
                method_getArgumentType(imm, 3, a3, sizeof(a3));
                if (r[0] == '@' && a2[0] == '@' && a3[0] == 'd') {
                    for (NSString *n in names) {
                        id ni = [(id<ErhaiPrivateGlyphs>)catalog imageWithName:n scaleFactor:scale];
                        CGImageRef cg = copyCGImageFromObject(ni);
                        if (cg) {
                            if (isFullColorAsset) *isFullColorAsset = YES;
                            return cg;
                        }
                    }
                }
            }
        } @catch (NSException *e) {
            (void)e;
        }
    }
    return NULL;
}

static void fillRoundedRect(CGContextRef ctx, CGRect rect, CGFloat radius) {
    CGPathRef p = CGPathCreateWithRoundedRect(rect, radius, radius, NULL);
    if (!p) return;
    CGContextAddPath(ctx, p);
    CGContextFillPath(ctx);
    CGPathRelease(p);
}

static void strokeRoundedRect(CGContextRef ctx, CGRect rect, CGFloat radius, CGFloat width) {
    CGPathRef p = CGPathCreateWithRoundedRect(rect, radius, radius, NULL);
    if (!p) return;
    CGContextSetLineWidth(ctx, width);
    CGContextAddPath(ctx, p);
    CGContextStrokePath(ctx);
    CGPathRelease(p);
}

// Pure-CoreGraphics Retina vector fallback for the 8 core sidebar icons if
// neither IFSymbol nor CUICatalog returns a visible mask.
static CGImageRef copyGeometricGlyphImage(unsigned slot) {
    if (slot < 1 || slot > 8) return NULL;
    uint8_t buf[56 * 56 * 4];
    memset(buf, 0, sizeof(buf));
    CGColorSpaceRef cs = sharedSRGB();
    if (!cs) return NULL;
    CGContextRef ctx = CGBitmapContextCreate(
        buf, 56, 56, 8, 56 * 4, cs,
        (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    if (!ctx) return NULL;
    CGContextSetShouldAntialias(ctx, true);
    CGContextSetAllowsAntialiasing(ctx, true);
    CGContextSetRGBFillColor(ctx, 1.0, 1.0, 1.0, 1.0);
    CGContextSetRGBStrokeColor(ctx, 1.0, 1.0, 1.0, 1.0);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextSetLineJoin(ctx, kCGLineJoinRound);

    switch (slot) {
    case 1: // battery.100
        strokeRoundedRect(ctx, CGRectMake(11.0, 19.0, 29.0, 18.0), 4.0, 2.6);
        fillRoundedRect(ctx, CGRectMake(14.5, 22.5, 22.0, 11.0), 2.0);
        fillRoundedRect(ctx, CGRectMake(42.5, 24.5, 3.0, 7.0), 1.5);
        break;
    case 2: // camera.fill
        fillRoundedRect(ctx, CGRectMake(11.5, 15.5, 33.0, 22.0), 4.5);
        CGContextBeginPath(ctx);
        CGContextMoveToPoint(ctx, 20.5, 37.0);
        CGContextAddLineToPoint(ctx, 23.0, 41.5);
        CGContextAddLineToPoint(ctx, 33.0, 41.5);
        CGContextAddLineToPoint(ctx, 35.5, 37.0);
        CGContextClosePath(ctx);
        CGContextFillPath(ctx);
        CGContextSetBlendMode(ctx, kCGBlendModeClear);
        CGContextFillEllipseInRect(ctx, CGRectMake(20.5, 19.0, 15.0, 15.0));
        CGContextSetBlendMode(ctx, kCGBlendModeNormal);
        CGContextFillEllipseInRect(ctx, CGRectMake(23.5, 22.0, 9.0, 9.0));
        break;
    case 3: // switch.2 (Control Center)
        strokeRoundedRect(ctx, CGRectMake(13.5, 30.5, 29.0, 12.0), 6.0, 2.4);
        CGContextFillEllipseInRect(ctx, CGRectMake(16.0, 32.7, 7.6, 7.6));
        fillRoundedRect(ctx, CGRectMake(13.5, 13.5, 29.0, 12.0), 6.0);
        CGContextSetBlendMode(ctx, kCGBlendModeClear);
        CGContextFillEllipseInRect(ctx, CGRectMake(32.4, 15.7, 7.6, 7.6));
        break;
    case 4: // apps.ipad (Home Screen & App Library)
        strokeRoundedRect(ctx, CGRectMake(9.5, 15.0, 37.0, 26.0), 4.0, 2.5);
        for (int row = 0; row < 2; ++row) {
            for (int col = 0; col < 3; ++col) {
                fillRoundedRect(ctx, CGRectMake(15.5 + col * 9.75, 20.5 + row * 9.5, 5.5, 5.5), 1.4);
            }
        }
        break;
    case 5: // squares.leading.rectangle (Multitasking & Gestures)
        fillRoundedRect(ctx, CGRectMake(11.5, 34.5, 6.5, 6.5), 1.8);
        fillRoundedRect(ctx, CGRectMake(11.5, 24.75, 6.5, 6.5), 1.8);
        fillRoundedRect(ctx, CGRectMake(11.5, 15.0, 6.5, 6.5), 1.8);
        fillRoundedRect(ctx, CGRectMake(21.5, 15.0, 23.0, 26.0), 4.0);
        break;
    case 6: // speaker.wave.3.fill (Sound)
        CGContextBeginPath(ctx);
        CGContextMoveToPoint(ctx, 11.0, 23.5);
        CGContextAddLineToPoint(ctx, 17.5, 23.5);
        CGContextAddLineToPoint(ctx, 25.0, 16.5);
        CGContextAddLineToPoint(ctx, 25.0, 39.5);
        CGContextAddLineToPoint(ctx, 17.5, 32.5);
        CGContextAddLineToPoint(ctx, 11.0, 32.5);
        CGContextClosePath(ctx);
        CGContextFillPath(ctx);
        CGContextSetLineWidth(ctx, 2.5);
        for (int w = 0; w < 3; ++w) {
            CGFloat rad = 5.5 + w * 5.0;
            CGContextBeginPath(ctx);
            CGContextAddArc(ctx, 25.5, 28.0, rad, -0.72, 0.72, 0);
            CGContextStrokePath(ctx);
        }
        break;
    case 7: // moon.fill (Focus)
        CGContextFillEllipseInRect(ctx, CGRectMake(13.5, 13.5, 29.0, 29.0));
        CGContextSetBlendMode(ctx, kCGBlendModeClear);
        CGContextFillEllipseInRect(ctx, CGRectMake(22.0, 21.5, 24.0, 24.0));
        break;
    case 8: // hourglass (Screen Time)
        fillRoundedRect(ctx, CGRectMake(15.5, 39.5, 25.0, 3.0), 1.5);
        fillRoundedRect(ctx, CGRectMake(15.5, 13.5, 25.0, 3.0), 1.5);
        CGContextSetLineWidth(ctx, 2.4);
        CGContextBeginPath(ctx);
        CGContextMoveToPoint(ctx, 18.5, 40.0);
        CGContextAddLineToPoint(ctx, 18.5, 35.0);
        CGContextAddLineToPoint(ctx, 26.5, 28.0);
        CGContextAddLineToPoint(ctx, 18.5, 21.0);
        CGContextAddLineToPoint(ctx, 18.5, 16.0);
        CGContextMoveToPoint(ctx, 37.5, 40.0);
        CGContextAddLineToPoint(ctx, 37.5, 35.0);
        CGContextAddLineToPoint(ctx, 29.5, 28.0);
        CGContextAddLineToPoint(ctx, 37.5, 21.0);
        CGContextAddLineToPoint(ctx, 37.5, 16.0);
        CGContextStrokePath(ctx);
        CGContextBeginPath(ctx);
        CGContextMoveToPoint(ctx, 22.0, 17.5);
        CGContextAddLineToPoint(ctx, 34.0, 17.5);
        CGContextAddLineToPoint(ctx, 28.0, 24.0);
        CGContextClosePath(ctx);
        CGContextFillPath(ctx);
        break;
    default:
        break;
    }

    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    return img;
}

static CGContextRef createMatchedContext(id primary, uint8_t *pixels, unsigned pxW, unsigned pxH) {
    size_t rowBytes = (size_t)pxW * 4u;
    memset(pixels, 0, rowBytes * (size_t)pxH);
    CGColorSpaceRef srgb = sharedSRGB();
    if (!srgb) return NULL;

    CGColorSpaceRef chosenCS = srgb;
    CGBitmapInfo chosenInfo = (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big;

    CGImageRef orig = NULL;
    SEL cgSel = sel_registerName("CGImage");
    Method m = class_getInstanceMethod(object_getClass(primary), cgSel);
    if (returnsCGImage(m)) orig = [(id<ErhaiPrivateGlyphs>)primary CGImage];
    if (!orig) {
        SEL privSel = sel_registerName("_CGImage");
        Method pm = class_getInstanceMethod(object_getClass(primary), privSel);
        if (returnsCGImage(pm)) orig = [(id<ErhaiPrivateGlyphs>)primary _CGImage];
    }
    if (orig && CGImageGetWidth(orig) == pxW && CGImageGetHeight(orig) == pxH &&
        CGImageGetBitsPerComponent(orig) == 8 && CGImageGetBitsPerPixel(orig) == 32 &&
        CGImageGetBytesPerRow(orig) == rowBytes) {
        CGBitmapInfo oi = CGImageGetBitmapInfo(orig);
        uint32_t alpha = oi & kCGBitmapAlphaInfoMask;
        uint32_t order = oi & kCGBitmapByteOrderMask;
        // Accept only formats whose alpha channel sits at byte +3 (RGBA big/default or BGRA little).
        BOOL rgba = (alpha == kCGImageAlphaPremultipliedLast &&
                     (order == kCGBitmapByteOrderDefault || order == kCGBitmapByteOrder32Big));
        BOOL bgra = (alpha == kCGImageAlphaPremultipliedFirst &&
                     order == kCGBitmapByteOrder32Little);
        if (rgba || bgra) {
            chosenInfo = oi;
            CGColorSpaceRef ocs = CGImageGetColorSpace(orig);
            if (ocs && CGColorSpaceGetModel(ocs) == kCGColorSpaceModelRGB) chosenCS = ocs;
        }
    }

    CGContextRef ctx = CGBitmapContextCreate(pixels, pxW, pxH, 8, rowBytes, chosenCS, chosenInfo);
    if (!ctx) {
        ctx = CGBitmapContextCreate(pixels, pxW, pxH, 8, rowBytes, srgb,
                                    (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    }
    return ctx;
}

static NSString *iconTypeString(id icon) {
    if (!icon) return nil;
    NSString *t = readStringProperty(icon, @selector(type));
    if (t) return t;
    return readStringProperty(icon, @selector(typeIdentifier));
}

static BOOL renderFallbackIntoPrimary(id primary, const struct V9Info *pInfo,
                                      unsigned slot, id icon,
                                      id symbol, id descriptor) {
    if (!primary || !pInfo || pInfo->pxW < 16 || pInfo->pxH < 16 ||
        pInfo->pxW > 256 || pInfo->pxH > 256)
        return NO;
    NSData *origData = [(id<ErhaiResult>)primary bitmapData];
    size_t pixelBytes = (size_t)pInfo->pxW * (size_t)pInfo->pxH * 4u;
    if (![origData isKindOfClass:NSData.class] ||
        origData.length != sizeof(struct IFImageHeaderV9) + pixelBytes || !origData.bytes)
        return NO;

    NSString *type = iconTypeString(icon);
    NSString *glyphName = readStringProperty(descriptor, sel_registerName("resolvedName"));
    if (!glyphName) glyphName = readStringProperty(descriptor, sel_registerName("name"));
    if (!glyphName) glyphName = readStringProperty(symbol, @selector(name));
    if (!glyphName) glyphName = readStringProperty(icon, sel_registerName("symbolName"));
    if (!glyphName && slot >= 1 && slot <= sizeof(artwork)/sizeof(*artwork))
        glyphName = artwork[slot - 1].glyph;

    CGFloat ptSide = fmin((CGFloat)pInfo->h.width, (CGFloat)pInfo->h.height);
    double scale = (double)pInfo->h.scale;
    BOOL isFullColor = NO;
    CGImageRef realGlyph = copyRealAppleGlyph(slot, symbol, glyphName, ptSide, scale, &isFullColor);
    CGImageRef geoGlyph = NULL;
    if (!realGlyph && slot >= 1 && slot <= 8) {
        geoGlyph = copyGeometricGlyphImage(slot);
    }
    // For non-hardcoded universal icons, require a real Apple glyph mask/asset so we never
    // fabricate a blank colored square for an unrecognized non-symbol resource.
    if (!realGlyph && !geoGlyph) return NO;

    if (!ensureClassHooked(object_getClass(primary))) {
        if (realGlyph) CGImageRelease(realGlyph);
        if (geoGlyph) CGImageRelease(geoGlyph);
        return NO;
    }

    NSMutableData *patched = [NSMutableData dataWithLength:sizeof(struct IFImageHeaderV9) + pixelBytes];
    uint8_t *dst = patched.mutableBytes;
    memcpy(dst, origData.bytes, sizeof(struct IFImageHeaderV9));
    uint8_t *pixels = dst + sizeof(struct IFImageHeaderV9);

    CGContextRef ctx = createMatchedContext(primary, pixels, pInfo->pxW, pInfo->pxH);
    if (!ctx) {
        if (realGlyph) CGImageRelease(realGlyph);
        if (geoGlyph) CGImageRelease(geoGlyph);
        return NO;
    }

    CGFloat fw = (CGFloat)pInfo->pxW;
    CGFloat fh = (CGFloat)pInfo->pxH;
    CGFloat minSide = fmin(fw, fh);

    struct ErhaiRGBA encTop, encBot, symCol;
    BOOL drawEnclosure = YES;
    resolveColors(slot, type, glyphName, descriptor, &encTop, &encBot, &symCol, &drawEnclosure);

    // 1. Rounded-square Apple Settings enclosure with resolved gradient.
    if (drawEnclosure) {
        CGFloat radius = minSide * (12.5 / 56.0);
        // Honor explicit circular shape if IFGraphicSymbolDescriptor specifies circle (3).
        if (descriptor) {
            SEL shSel = sel_registerName("resolvedShape");
            Method shm = class_getInstanceMethod(object_getClass(descriptor), shSel);
            if (!returnsInt64(shm)) {
                shSel = sel_registerName("shape");
                shm = class_getInstanceMethod(object_getClass(descriptor), shSel);
            }
            if (returnsInt64(shm)) {
                @try {
                    NSInteger sh = ((NSInteger (*)(id, SEL))method_getImplementation(shm))(descriptor, shSel);
                    if (sh == 3) radius = minSide * 0.5;
                } @catch (NSException *e) {
                    (void)e;
                }
            }
        }
        CGPathRef squircle = CGPathCreateWithRoundedRect(CGRectMake(0.0, 0.0, fw, fh), radius, radius, NULL);
        CGColorSpaceRef gradCS = sharedSRGB();
        if (squircle && gradCS) {
            CGFloat comps[8] = {
                encTop.r, encTop.g, encTop.b, encTop.a,
                encBot.r, encBot.g, encBot.b, encBot.a
            };
            CGFloat locs[2] = {0.0, 1.0};
            CGGradientRef grad = CGGradientCreateWithColorComponents(gradCS, comps, locs, 2);
            if (grad) {
                CGContextSaveGState(ctx);
                CGContextAddPath(ctx, squircle);
                CGContextClip(ctx);
                CGContextDrawLinearGradient(ctx, grad, CGPointMake(0.0, fh), CGPointMake(0.0, 0.0), 0);
                CGContextRestoreGState(ctx);
                CGGradientRelease(grad);
            }
            // Subtle 1px hairline border on white cards so they remain distinct on white rows.
            if (luminanceOf(encTop) > 0.90) {
                CGContextSaveGState(ctx);
                CGContextSetRGBStrokeColor(ctx, 0.0, 0.0, 0.0, 0.09);
                CGContextSetLineWidth(ctx, 1.0);
                CGPathRef inset = CGPathCreateWithRoundedRect(
                    CGRectMake(0.5, 0.5, fw - 1.0, fh - 1.0),
                    fmax(1.0, radius - 0.5), fmax(1.0, radius - 0.5), NULL);
                if (inset) {
                    CGContextAddPath(ctx, inset);
                    CGContextStrokePath(ctx);
                    CGPathRelease(inset);
                }
                CGContextRestoreGState(ctx);
            }
        }
        if (squircle) CGPathRelease(squircle);
    }

    // 2. Crisp SF Symbol / CoreGlyphs overlay (or 8-slot CG vector fallback).
    if (realGlyph) {
        CGFloat maxSide = minSide * (drawEnclosure ? (34.0 / 56.0) : 0.86);
        CGRect target = CGRectMake((fw - maxSide) * 0.5, (fh - maxSide) * 0.5, maxSide, maxSide);
        CGFloat gw = (CGFloat)CGImageGetWidth(realGlyph);
        CGFloat gh = (CGFloat)CGImageGetHeight(realGlyph);
        if (gw > 0.0 && gh > 0.0) {
            CGFloat s = (gw >= gh) ? (maxSide / gw) : (maxSide / gh);
            CGFloat dw = gw * s, dh = gh * s;
            target = CGRectMake((fw - dw) * 0.5, (fh - dh) * 0.5, dw, dh);
        }
        CGContextSaveGState(ctx);
        if (isFullColor) {
            CGContextDrawImage(ctx, target, realGlyph);
        } else {
            CGContextClipToMask(ctx, target, realGlyph);
            CGContextSetRGBFillColor(ctx, symCol.r, symCol.g, symCol.b, symCol.a);
            CGContextFillRect(ctx, target);
        }
        CGContextRestoreGState(ctx);
        CGImageRelease(realGlyph);
    } else if (geoGlyph) {
        CGContextDrawImage(ctx, CGRectMake(0.0, 0.0, fw, fh), geoGlyph);
        CGImageRelease(geoGlyph);
    }

    CGImageRef cgOut = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    if (!cgOut) return NO;

    BOOL anyAlpha = NO;
    for (size_t i = 3; i < pixelBytes; i += 4) {
        if (pixels[i]) { anyAlpha = YES; break; }
    }
    if (!anyAlpha) {
        CGImageRelease(cgOut);
        return NO;
    }

    ErhaiCGImageBox *box = [[ErhaiCGImageBox alloc] initWithCGImage:cgOut];
    CGImageRelease(cgOut);
    objc_setAssociatedObject(primary, &kPatchedDataKey, patched, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(primary, &kPatchedImageKey, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);

    struct V9Info checkInfo;
    return parseV9Generic(primary, &checkInfo) && checkInfo.cov == Visible;
}

static BOOL symbolMatchesRetry(id symbol) {
    if (!symbol) return NO;
    if (retryUniversal) return YES;
    if (retrySlot >= 1 && retrySlot <= sizeof(artwork)/sizeof(*artwork)) {
        NSString *s = readStringProperty(symbol, @selector(name));
        return [s isEqualToString:artwork[retrySlot - 1].glyph] ||
               (retrySlot == 1 && [s isEqualToString:@"battery.100percent"]);
    }
    return NO;
}

static void recordSymbolAndDescriptor(id symbol, id descriptor, BOOL preferDescriptor) {
    if (!symbolMatchesRetry(symbol)) return;
    symbolObserved = 1;
    if (!capturedSymbol) capturedSymbol = (__bridge_retained void *)symbol;
    if (descriptor && (preferDescriptor || !capturedDescriptor)) {
        if (capturedDescriptor) CFBridgingRelease(capturedDescriptor);
        capturedDescriptor = (__bridge_retained void *)descriptor;
    }
}

static BOOL chooseStack(id symbol, SEL cmd) {
    if ((retrySlot || retryUniversal) && symbolMatchesRetry(symbol)) {
        vectorCalled = 1;
        recordSymbolAndDescriptor(symbol, nil, NO);
        return NO; // IFSymbol 0x2343239ec -> 0x234323af4, original CoreUI descriptor
    }
    return useStack(symbol, cmd);
}

static id observeGraphicDesc(id symbol, SEL cmd, id descriptor) {
    if (retrySlot || retryUniversal) recordSymbolAndDescriptor(symbol, descriptor, YES);
    return origGraphicDesc(symbol, cmd, descriptor);
}

static id observePlainDesc(id symbol, SEL cmd, id descriptor) {
    if (retrySlot || retryUniversal) recordSymbolAndDescriptor(symbol, descriptor, NO);
    return origPlainDesc(symbol, cmd, descriptor);
}

static unsigned slotFor(id<ErhaiRequest> request) {
    id icon = [request icon];
    // Only the three concrete 24A446 icon families with string UTIs.
    // ISGraphicIconConfiguration is a resource descriptor, not an icon.
    BOOL byType = [icon isKindOfClass:typeClass] ||
                  (bundleClass && [icon isKindOfClass:bundleClass]);
    if (!byType && !(layeredClass && [icon isKindOfClass:layeredClass])) return 0;
    id<ErhaiDescriptor> descriptor = [request imageDescriptor];
    CGSize size = [descriptor size];
    if (size.width != 28 || size.height != 28 || [descriptor scale] != 2) return 0;
    if (![icon respondsToSelector:byType ? @selector(type) : @selector(typeIdentifier)]) return 0;
    NSString *type = byType ? [(id<ErhaiType>)icon type] : [(id<ErhaiType>)icon typeIdentifier];
    if (![type isKindOfClass:NSString.class]) return 0;
    for (unsigned i = 0; i < sizeof(artwork)/sizeof(*artwork); i++)
        if ([type isEqualToString:artwork[i].type]) return i + 1;
    return 0;
}

static id render(id request, SEL cmd, id __autoreleasing *records) {
    // Nested work must not inherit the outer symbol's retry state.
    if (retrySlot || retryUniversal) {
        unsigned savedSlot = retrySlot, savedUniv = retryUniversal;
        unsigned savedVec = vectorCalled, savedObs = symbolObserved;
        void *savedSym = capturedSymbol, *savedDesc = capturedDescriptor;
        retrySlot = retryUniversal = vectorCalled = symbolObserved = 0;
        capturedSymbol = capturedDescriptor = NULL;
        @try { return generate(request, cmd, records); }
        @finally {
            retrySlot = savedSlot;
            retryUniversal = savedUniv;
            vectorCalled = savedVec;
            symbolObserved = savedObs;
            capturedSymbol = savedSym;
            capturedDescriptor = savedDesc;
        }
    }
    id primary = generate(request, cmd, records);
    BOOL didRetry = NO;
    @try {
        unsigned slot = slotFor(request);
        count(Requests);
        struct V9Info pInfo;
        BOOL universal = NO;

        if (slot) {
            count(Target);
            __atomic_fetch_or(&counts[TargetMask], 1u << (slot - 1), __ATOMIC_RELAXED);
            enum Coverage status = coverage(primary);
            if (status != Blank) {
                count(status == Visible ? OriginalVisible : UnknownLayout);
                return primary;
            }
            parseV9Generic(primary, &pInfo);
        } else {
            // Universal path: only intervene if primary is a proven blank uncompressed
            // 32bpp IFImage v9 (16..256 px) with a real request icon.
            if (!parseV9Generic(primary, &pInfo) || pInfo.cov != Blank || ![request icon])
                return primary;
            universal = YES;
            count(Target);
        }

        didRetry = YES;
        count(Retried);
        id ids = nil, second = nil, sym = nil, desc = nil;
        unsigned used = 0, observed = 0;
        @try {
            retrySlot = slot;
            retryUniversal = universal ? 1u : 0u;
            vectorCalled = 0;
            symbolObserved = 0;
            capturedSymbol = NULL;
            capturedDescriptor = NULL;
            second = generate(request, cmd, &ids);
            used = vectorCalled;
            observed = symbolObserved;
        } @finally {
            void *rawSym = capturedSymbol;
            void *rawDesc = capturedDescriptor;
            retrySlot = retryUniversal = vectorCalled = symbolObserved = 0;
            capturedSymbol = capturedDescriptor = NULL;
            if (rawSym) sym = CFBridgingRelease(rawSym);
            if (rawDesc) desc = CFBridgingRelease(rawDesc);
        }
        if (used) count(VectorUsed);

        // Tier 1: accept Apple's own non-Solarium vector output when visible
        // with matching pixel dimensions.
        BOOL tier1Valid = NO;
        if (used || observed) {
            if (slot) {
                tier1Valid = used && coverageEx(second, YES) == Visible;
            } else {
                struct V9Info sInfo;
                tier1Valid = parseV9Generic(second, &sInfo) &&
                             sInfo.cov == Visible &&
                             sInfo.pxW == pInfo.pxW && sInfo.pxH == pInfo.pxH;
            }
        }
        if (tier1Valid) {
            count(Repaired);
            if (slot) {
                __atomic_fetch_or(&counts[RepairedMask], 1u << (slot - 1), __ATOMIC_RELAXED);
                unsigned mask = 1u << (slot + 8);
                if (!(__atomic_fetch_or(&reported, mask, __ATOMIC_RELAXED) & mask))
                    os_log_info(OS_LOG_DEFAULT, "ErhaiSettingsArtwork slot=%u tier=1 vector=%u accepted=1", slot, used);
            } else if (__atomic_fetch_add(&universalLogged, 1u, __ATOMIC_RELAXED) < 16u) {
                os_log_info(OS_LOG_DEFAULT, "ErhaiSettingsArtwork universal tier=1 px=%ux%u accepted=1",
                            pInfo.pxW, pInfo.pxH);
            }
            if (records && ids) *records = ids;
            return second;
        }

        // Tier 2: only when an IFSymbol was actually observed on the retry,
        // compose Apple's real glyph & resolved descriptor colors into primary's
        // exact IFImage v9 layout & byte order.
        id reqIcon = [(id<ErhaiRequest>)request icon];
        BOOL tier2Valid = (used || observed) &&
                          renderFallbackIntoPrimary(primary, &pInfo, slot, reqIcon, sym, desc);
        if (tier2Valid) {
            count(Repaired);
            if (slot) {
                __atomic_fetch_or(&counts[RepairedMask], 1u << (slot - 1), __ATOMIC_RELAXED);
                unsigned mask = 1u << (slot + 8);
                if (!(__atomic_fetch_or(&reported, mask, __ATOMIC_RELAXED) & mask))
                    os_log_info(OS_LOG_DEFAULT, "ErhaiSettingsArtwork slot=%u tier=2 vector=%u accepted=1", slot, used);
            } else if (__atomic_fetch_add(&universalLogged, 1u, __ATOMIC_RELAXED) < 16u) {
                os_log_info(OS_LOG_DEFAULT, "ErhaiSettingsArtwork universal tier=2 px=%ux%u desc=%u accepted=1",
                            pInfo.pxW, pInfo.pxH, desc != nil ? 1u : 0u);
            }
            return primary;
        }

        count(Failed);
        if (slot) {
            unsigned mask = 1u << slot;
            if (!(__atomic_fetch_or(&reported, mask, __ATOMIC_RELAXED) & mask))
                os_log_info(OS_LOG_DEFAULT, "ErhaiSettingsArtwork slot=%u vector=%u accepted=0", slot, used);
        }
    } @catch (NSException *failure) {
        // Errors in optional regeneration must preserve the original result.
        (void)failure;
        if (didRetry) count(Failed);
    }
    return primary;
}

static BOOL hookSymbolDescriptorMethod(Class symbol, const char *selName,
                                       SymbolImageFn *origOut, SymbolImageFn replacement) {
    Method m = class_getInstanceMethod(symbol, sel_registerName(selName));
    if (!m || method_getNumberOfArguments(m) != 3) return NO;
    char r[32], a2[32];
    method_getReturnType(m, r, sizeof(r));
    method_getArgumentType(m, 2, a2, sizeof(a2));
    if (r[0] != '@' || a2[0] != '@') return NO;
    *origOut = (SymbolImageFn)method_getImplementation(m);
    method_setImplementation(m, (IMP)replacement);
    return YES;
}

// A required dependency of this agent alone. No Metal initialization,
// filesystem work or change of process/global feature defaults.
__attribute__((constructor)) static void installArtwork(void) {
    if (strcmp(getprogname(), "iconservicesagent")) return;
    Class request = objc_getClass("ISGenerationRequest");
    Class symbol = objc_getClass("IFSymbol");
    typeClass = objc_getClass("ISTypeIcon");
    bundleClass = objc_getClass("ISBundleIcon");
    layeredClass = objc_getClass("ISLayeredIcon");
    Method gen = class_getInstanceMethod(request, sel_registerName("generateImageReturningRecordIdentifiers:"));
    Method stack = class_getInstanceMethod(symbol, sel_registerName("_useIconStack"));
    if (!gen || !stack || !typeClass || method_getNumberOfArguments(gen) != 3 ||
        method_getNumberOfArguments(stack) != 2 ||
        !class_getInstanceMethod(symbol, @selector(name)) ||
        !class_getInstanceMethod(typeClass, @selector(type))) return;
    char result[32], arg[32], choice[32];
    method_getReturnType(gen, result, sizeof(result));
    method_getArgumentType(gen, 2, arg, sizeof(arg));
    method_getReturnType(stack, choice, sizeof(choice));
    if (result[0] != '@' || strncmp(arg + strspn(arg, "onNr"), "^@", 2) ||
        (choice[0] != 'B' && choice[0] != 'c')) return;
    generate = (Generator)method_getImplementation(gen);
    useStack = (StackChoice)method_getImplementation(stack);
    method_setImplementation(stack, (IMP)chooseStack);
    hookSymbolDescriptorMethod(symbol, "imageForGraphicSymbolDescriptor:", &origGraphicDesc, observeGraphicDesc);
    hookSymbolDescriptorMethod(symbol, "imageForDescriptor:", &origPlainDesc, observePlainDesc);
    method_setImplementation(gen, (IMP)render);
    count(Installed);
}
#endif // ERHAI_IPADOS27
