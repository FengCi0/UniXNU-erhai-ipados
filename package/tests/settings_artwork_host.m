// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ABI doubles. Run once as iconservicesagent and once as a different job.
#define ERHAI_IPADOS27 1
#import "../ErhaiSettingsArtwork.m"
#import <dispatch/dispatch.h>
#include <assert.h>

@interface ISTypeIcon : NSObject
@property(copy) NSString *type;
@end
@implementation ISTypeIcon
@end

@interface ISBundleIcon : NSObject
@property(copy) NSString *type;
@end
@implementation ISBundleIcon
@end

@interface ISLayeredIcon : NSObject
@property(copy) NSString *typeIdentifier;
@end
@implementation ISLayeredIcon
@end

@interface ISGraphicSymbolIcon : NSObject
@property(copy) NSString *symbolName;
@end
@implementation ISGraphicSymbolIcon
@end

@interface SubtypeIcon : ISTypeIcon
@end
@implementation SubtypeIcon
@end

@interface FakeIFColor : NSObject {
    CGColorRef _cg;
}
- (instancetype)initWithR:(CGFloat)r g:(CGFloat)g b:(CGFloat)b a:(CGFloat)a;
- (CGColorRef)cgColor;
@end
@implementation FakeIFColor
- (instancetype)initWithR:(CGFloat)r g:(CGFloat)g b:(CGFloat)b a:(CGFloat)a {
    if ((self = [super init])) {
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGFloat comps[4] = {r, g, b, a};
        _cg = CGColorCreate(cs, comps);
        CGColorSpaceRelease(cs);
    }
    return self;
}
- (CGColorRef)cgColor { return _cg; }
- (void)dealloc { if (_cg) CGColorRelease(_cg); }
@end

@interface FakeGraphicDescriptor : NSObject
@property(copy) NSString *resolvedName;
@property(strong) NSArray *resolvedEnclosureColors;
@property(strong) NSArray *resolvedSymbolColors;
@property NSInteger resolvedShape;
@end
@implementation FakeGraphicDescriptor
@end

@interface FakeGlyphImage : NSObject {
    CGImageRef _cg;
}
- (instancetype)initWithCGImage:(CGImageRef)img;
- (CGImageRef)CGImage;
@end
@implementation FakeGlyphImage
- (instancetype)initWithCGImage:(CGImageRef)img {
    if ((self = [super init])) _cg = img ? CGImageRetain(img) : NULL;
    return self;
}
- (CGImageRef)CGImage { return _cg; }
- (void)dealloc { if (_cg) CGImageRelease(_cg); }
@end

static CGImageRef createTestMaskGlyph(void) {
    uint8_t buf[40 * 40 * 4];
    memset(buf, 0, sizeof(buf));
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(
        buf, 40, 40, 8, 40 * 4, cs,
        (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cs);
    CGContextSetRGBFillColor(ctx, 1.0, 1.0, 1.0, 1.0);
    // Crisp cross shape (~25% opaque pixels) so cgImageHasAlpha accepts it.
    CGContextFillRect(ctx, CGRectMake(16.0, 6.0, 8.0, 28.0));
    CGContextFillRect(ctx, CGRectMake(6.0, 16.0, 28.0, 8.0));
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    return img;
}

@interface IFSymbol : NSObject
@property(copy) NSString *name;
@property BOOL provideMaskImage;
- (BOOL)_useIconStack;
- (id)imageForGraphicSymbolDescriptor:(id)descriptor;
- (id)imageForDescriptor:(id)descriptor;
- (id)imageForSize:(CGSize)size scale:(double)scale;
@end
@implementation IFSymbol
- (BOOL)_useIconStack { return YES; }
- (id)imageForGraphicSymbolDescriptor:(id)descriptor {
    (void)descriptor;
    return nil;
}
- (id)imageForDescriptor:(id)descriptor {
    (void)descriptor;
    return nil;
}
- (id)imageForSize:(CGSize)size scale:(double)scale {
    (void)size;
    (void)scale;
    if (!self.provideMaskImage) return nil;
    CGImageRef img = createTestMaskGlyph();
    FakeGlyphImage *wrapped = [[FakeGlyphImage alloc] initWithCGImage:img];
    CGImageRelease(img);
    return wrapped;
}
@end

@interface Sample : NSObject {
    CGImageRef _cgImage;
}
@property BOOL placeholder;
@property(strong) NSData *bitmapData;
- (CGImageRef)CGImage;
- (CGImageRef)_CGImage;
- (void)setBackingCGImage:(CGImageRef)img;
@end
@implementation Sample
- (CGImageRef)CGImage { return _cgImage; }
- (CGImageRef)_CGImage { return _cgImage; }
- (void)setBackingCGImage:(CGImageRef)img {
    if (_cgImage) CGImageRelease(_cgImage);
    _cgImage = img ? CGImageRetain(img) : NULL;
}
- (void)dealloc {
    if (_cgImage) CGImageRelease(_cgImage);
}
@end

@interface SubclassSample : Sample
@end
@implementation SubclassSample
- (NSData *)bitmapData { return [super bitmapData]; }
- (CGImageRef)CGImage { return [super CGImage]; }
@end

@interface ISGenerationRequest : NSObject
@property(strong) id icon;
@property(strong) IFSymbol *symbol;
@property(strong) FakeGraphicDescriptor *graphicDesc;
@property(strong) Sample *primary, *alt;
@property CGSize size;
@property double scale;
@property unsigned calls;
@property BOOL raises;
@property BOOL skipSymbol;
- (id)generateImageReturningRecordIdentifiers:(id __autoreleasing *)result;
@end
@implementation ISGenerationRequest
- (id)imageDescriptor { return self; }
- (id)generateImageReturningRecordIdentifiers:(id __autoreleasing *)result {
    self.calls++;
    if (self.skipSymbol) {
        if (result) *result = @"original";
        return self.primary;
    }
    if (self.graphicDesc) {
        (void)[self.symbol imageForDescriptor:@{}];
        (void)[self.symbol imageForGraphicSymbolDescriptor:self.graphicDesc];
    }
    BOOL stack = [self.symbol _useIconStack];
    if (result) *result = stack ? @"original" : @"vector";
    if (!stack && self.raises)
        @throw [NSException exceptionWithName:@"test" reason:@"unavailable" userInfo:nil];
    return stack ? self.primary : self.alt;
}
@end

static Sample *sampleSized(float ptW, float ptH, uint32_t scale, float contentW, float contentH, BOOL visible) {
    unsigned pxW = (unsigned)lrintf(ptW * (float)scale);
    unsigned pxH = (unsigned)lrintf(ptH * (float)scale);
    uint32_t pixelBytes = pxW * pxH * 4u;
    NSMutableData *data = [NSMutableData dataWithLength:48u + pixelBytes];
    const struct {
        uint32_t v, bytes, layers, scale;
        float dims[6];
        uint32_t format;
        float ratio;
    } header = {9, pixelBytes, 0, scale, {ptW, ptH, contentW, contentH, ptW, ptH}, 0x200000, 1.0f};
    memcpy(data.mutableBytes, &header, sizeof(header));
    uint8_t *p = data.mutableBytes;
    if (visible) p[48u + pixelBytes - 1u] = 255; // Last alpha is authoritative too.
    Sample *s = [Sample new];
    s.bitmapData = data;
    return s;
}

static Sample *sample(BOOL visible) {
    return sampleSized(28.0f, 28.0f, 2u, 21.0f, 21.0f, visible);
}

static void setHeadroom(Sample *s, uint32_t bits) {
    NSMutableData *copy = [s.bitmapData mutableCopy];
    memcpy((uint8_t *)copy.mutableBytes + 44, &bits, 4);
    s.bitmapData = copy;
}
static void setContentSize(Sample *s, float w, float h) {
    NSMutableData *copy = [s.bitmapData mutableCopy];
    memcpy((uint8_t *)copy.mutableBytes + 24, &w, 4);
    memcpy((uint8_t *)copy.mutableBytes + 28, &h, 4);
    s.bitmapData = copy;
}

static ISGenerationRequest *fixture(unsigned i) {
    ISGenerationRequest *request = [ISGenerationRequest new];
    ISTypeIcon *ti = [ISTypeIcon new];
    ti.type = artwork[i].type;
    request.icon = ti;
    request.symbol = [IFSymbol new];
    request.symbol.name = artwork[i].glyph;
    request.primary = sample(NO);
    request.alt = sample(YES);
    request.size = CGSizeMake(28, 28);
    request.scale = 2.0;
    return request;
}

static void exercise(ISGenerationRequest *r, BOOL repaired, unsigned calls) {
    id identifiers = nil;
    id result = [r generateImageReturningRecordIdentifiers:&identifiers];
    assert(result == (repaired ? r.alt : r.primary));
    assert([identifiers isEqual:(repaired ? @"vector" : @"original")]);
    assert(calls == r.calls && !retrySlot && !retryUniversal && !vectorCalled && !symbolObserved &&
           !capturedSymbol && !capturedDescriptor);
    assert([r.symbol _useIconStack]);
}

static void exerciseTier2Sized(ISGenerationRequest *r, unsigned pxW, unsigned pxH) {
    NSData *origHeader = [r.primary.bitmapData subdataWithRange:NSMakeRange(0, 48)];
    id identifiers = nil;
    id result = [r generateImageReturningRecordIdentifiers:&identifiers];
    assert(result == r.primary);
    assert([identifiers isEqual:@"original"]);
    assert(r.calls == 2 && !retrySlot && !retryUniversal && !vectorCalled && !symbolObserved &&
           !capturedSymbol && !capturedDescriptor);
    assert([r.symbol _useIconStack]);
    struct V9Info info;
    assert(parseV9Generic(result, &info) && info.cov == Visible && info.pxW == pxW && info.pxH == pxH);
    NSData *patched = [result bitmapData];
    assert(patched.length == 48u + (size_t)pxW * (size_t)pxH * 4u);
    assert(memcmp(patched.bytes, origHeader.bytes, 48) == 0);
    const uint8_t *px = (const uint8_t *)patched.bytes + 48;
    unsigned opaque = 0;
    for (unsigned y = 0; y < pxH; ++y) {
        for (unsigned x = 0; x < pxW; ++x) {
            const uint8_t *c = px + (y * pxW + x) * 4;
            if (c[3] > 200) ++opaque;
        }
    }
    // Rounded/circular enclosure has transparent corner (0,0) and substantial opaque interior.
    assert(px[3] == 0);
    assert(opaque > (pxW * pxH) / 2u && opaque < pxW * pxH);
    assert([(Sample *)result CGImage] != NULL);
    assert([(Sample *)result _CGImage] == [(Sample *)result CGImage]);
}

static void exerciseTier2(ISGenerationRequest *r) {
    exerciseTier2Sized(r, 56u, 56u);
    assert(coverage(r.primary) == Visible);
    const uint8_t *px = (const uint8_t *)[r.primary bitmapData].bytes + 48;
    unsigned bright = 0;
    for (unsigned i = 0; i < 56u * 56u; ++i) {
        const uint8_t *c = px + i * 4;
        if (c[0] > 230 && c[1] > 230 && c[2] > 230 && c[3] > 230) ++bright;
    }
    assert(bright > 50);
}

int main(void) {
    @autoreleasepool {
        if (strcmp(getprogname(), "iconservicesagent")) {
            assert(!generate && !useStack);
            exercise(fixture(0), NO, 1);
            return 0;
        }
        assert(generate && useStack && origGraphicDesc && origPlainDesc);

        // 1. All 8 core sidebar slots (Tier 1, Tier 2, subclasses, headroom, bounds).
        for (unsigned i = 0; i < 8; ++i) {
            for (unsigned pair = 0; pair < 4; pair++) {
                ISGenerationRequest *mixed = fixture(i);
                setHeadroom(mixed.primary, pair & 1 ? 0x3f800000u : 0);
                setHeadroom(mixed.alt, pair & 2 ? 0x3f800000u : 0);
                exercise(mixed, YES, 2);
                mixed = fixture(i);
                mixed.primary = sample(YES);
                setHeadroom(mixed.primary, pair & 1 ? 0x3f800000u : 0);
                exercise(mixed, NO, 1);
            }
            ISGenerationRequest *flex = fixture(i);
            setContentSize(flex.alt, 28.0f, 28.0f);
            exercise(flex, YES, 2);

            ISGenerationRequest *dbl = fixture(i);
            dbl.alt = sample(NO);
            exerciseTier2(dbl);

            ISGenerationRequest *sub = fixture(i);
            SubtypeIcon *si = [SubtypeIcon new];
            si.type = artwork[i].type;
            sub.icon = si;
            exercise(sub, YES, 2);

            ISGenerationRequest *bundle = fixture(i);
            ISBundleIcon *bi = [ISBundleIcon new];
            bi.type = artwork[i].type;
            bundle.icon = bi;
            exercise(bundle, YES, 2);

            ISGenerationRequest *layer = fixture(i);
            ISLayeredIcon *li = [ISLayeredIcon new];
            li.typeIdentifier = artwork[i].type;
            layer.icon = li;
            exercise(layer, YES, 2);

            ISGenerationRequest *r = fixture(i);
            r.primary = sample(YES);
            exercise(r, NO, 1);
        }

        // 2. Byte-order matching, [super bitmapData] subclass forwarding, and alpha validation.
        {
            uint8_t dummy[56 * 56 * 4] = {0};
            CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            CGContextRef bgraCtx = CGBitmapContextCreate(
                dummy, 56, 56, 8, 56 * 4, cs,
                (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
            CGImageRef bgraRef = CGBitmapContextCreateImage(bgraCtx);
            CGContextRelease(bgraCtx);

            uint8_t solid[56 * 56 * 4];
            memset(solid, 255, sizeof(solid));
            CGContextRef noAlphaCtx = CGBitmapContextCreate(
                solid, 56, 56, 8, 56 * 4, cs,
                (CGBitmapInfo)kCGImageAlphaNoneSkipLast | kCGBitmapByteOrder32Big);
            CGImageRef noAlphaRef = CGBitmapContextCreateImage(noAlphaCtx);
            CGContextRelease(noAlphaCtx);
            assert(!cgImageHasAlpha(noAlphaRef));
            CGImageRelease(noAlphaRef);

            CGContextRef solidAlphaCtx = CGBitmapContextCreate(
                solid, 56, 56, 8, 56 * 4, cs,
                (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
            CGImageRef solidAlphaRef = CGBitmapContextCreateImage(solidAlphaCtx);
            CGContextRelease(solidAlphaCtx);
            assert(!cgImageHasAlpha(solidAlphaRef));
            CGImageRelease(solidAlphaRef);
            CGColorSpaceRelease(cs);

            ISGenerationRequest *bgraReq = fixture(3); // blue
            [bgraReq.primary setBackingCGImage:bgraRef];
            CGImageRelease(bgraRef);
            bgraReq.alt = sample(NO);
            exerciseTier2(bgraReq);
            const uint8_t *bpx = (const uint8_t *)[bgraReq.primary bitmapData].bytes + 48 + (6 * 56 + 28) * 4;
            assert(bpx[0] > 200 && bpx[2] < 40 && bpx[3] == 255); // BGRA: B high, R low

            ISGenerationRequest *rgbaReq = fixture(3); // blue, default RGBA
            rgbaReq.alt = sample(NO);
            exerciseTier2(rgbaReq);
            const uint8_t *rpx = (const uint8_t *)[rgbaReq.primary bitmapData].bytes + 48 + (6 * 56 + 28) * 4;
            assert(rpx[2] > 200 && rpx[0] < 40 && rpx[3] == 255); // RGBA: R low, B high

            ISGenerationRequest *subReq = fixture(6); // Focus
            SubclassSample *subPrim = [SubclassSample new];
            subPrim.bitmapData = subReq.primary.bitmapData;
            subReq.primary = subPrim;
            subReq.alt = sample(NO);
            exerciseTier2(subReq);

            SubclassSample *unpatchedSub = [SubclassSample new];
            unpatchedSub.bitmapData = sample(YES).bitmapData;
            assert(unpatchedSub.bitmapData.length == 12592);
            assert([unpatchedSub CGImage] == NULL);
        }

        // 3. Universal graphic-icon repair: Passcode, Privacy, General subpages, Accessibility subpages.
        {
            // Already-visible icons take the zero-retry fast path.
            for (NSString *type in @[@"airplane-mode", @"gear", @"accessibility", @"dark-mode",
                                     @"pencil", @"display", @"search", @"wallpaper", @"notifications"]) {
                ISGenerationRequest *vis = fixture(0);
                ISTypeIcon *ti = [ISTypeIcon new];
                ti.type = [@"com.apple.graphic-icon." stringByAppendingString:type];
                vis.icon = ti;
                vis.primary = sample(YES);
                exercise(vis, NO, 1);
            }

            // Blank Privacy icon (28pt @2x) repaired via Tier 1 when vector retry is visible.
            ISGenerationRequest *priv = fixture(0);
            ISTypeIcon *pi = [ISTypeIcon new];
            pi.type = @"com.apple.graphic-icon.privacy";
            priv.icon = pi;
            priv.symbol.name = @"hand.raised.fill";
            exercise(priv, YES, 2);

            // Blank Passcode icon (29pt @2x = 58x58) repaired via Universal Tier 2 with
            // live IFGraphicSymbolDescriptor red enclosure + white symbol colors.
            ISGenerationRequest *pass = [ISGenerationRequest new];
            ISTypeIcon *passIcon = [ISTypeIcon new];
            passIcon.type = @"com.apple.graphic-icon.passcode";
            pass.icon = passIcon;
            pass.symbol = [IFSymbol new];
            pass.symbol.name = @"touchid";
            pass.symbol.provideMaskImage = YES;
            FakeGraphicDescriptor *gd = [FakeGraphicDescriptor new];
            gd.resolvedName = @"touchid";
            gd.resolvedEnclosureColors = @[[[FakeIFColor alloc] initWithR:0.95 g:0.15 b:0.15 a:1.0]];
            gd.resolvedSymbolColors = @[[[FakeIFColor alloc] initWithR:1.0 g:1.0 b:1.0 a:1.0]];
            pass.graphicDesc = gd;
            pass.primary = sampleSized(29.0f, 29.0f, 2u, 22.0f, 22.0f, NO);
            pass.alt = sampleSized(29.0f, 29.0f, 2u, 22.0f, 22.0f, NO);
            pass.size = CGSizeMake(29, 29);
            pass.scale = 2.0;
            exerciseTier2Sized(pass, 58u, 58u);
            const uint8_t *ppx = (const uint8_t *)[pass.primary bitmapData].bytes + 48 + (6 * 58 + 29) * 4;
            assert(ppx[0] > 200 && ppx[1] < 80 && ppx[2] < 80 && ppx[3] == 255); // Red enclosure

            // White enclosure + white symbol must trigger contrast guard (blue glyph on white card).
            ISGenerationRequest *whiteCard = [ISGenerationRequest new];
            ISGraphicSymbolIcon *gsi = [ISGraphicSymbolIcon new];
            gsi.symbolName = @"apple.logo";
            whiteCard.icon = gsi;
            whiteCard.symbol = [IFSymbol new];
            whiteCard.symbol.name = @"apple.logo";
            whiteCard.symbol.provideMaskImage = YES;
            FakeGraphicDescriptor *wgd = [FakeGraphicDescriptor new];
            wgd.resolvedName = @"apple.logo";
            wgd.resolvedEnclosureColors = @[[[FakeIFColor alloc] initWithR:1.0 g:1.0 b:1.0 a:1.0]];
            wgd.resolvedSymbolColors = @[[[FakeIFColor alloc] initWithR:1.0 g:1.0 b:1.0 a:1.0]];
            whiteCard.graphicDesc = wgd;
            whiteCard.primary = sampleSized(28.0f, 28.0f, 2u, 0.0f, 0.0f, NO);
            whiteCard.alt = sampleSized(28.0f, 28.0f, 2u, 0.0f, 0.0f, NO);
            whiteCard.size = CGSizeMake(28, 28);
            whiteCard.scale = 2.0;
            exerciseTier2Sized(whiteCard, 56u, 56u);
            // Center pixel (28,28) hits the cross glyph -> contrast-guarded iOS blue (B high, R low).
            const uint8_t *cpx = (const uint8_t *)[whiteCard.primary bitmapData].bytes + 48 + (28 * 56 + 28) * 4;
            assert(cpx[2] > 200 && cpx[0] < 40 && cpx[3] == 255);

            // Circular 20pt @2x (40x40) Accessibility subpage icon.
            ISGenerationRequest *circ = [ISGenerationRequest new];
            ISTypeIcon *accIcon = [ISTypeIcon new];
            accIcon.type = @"com.apple.graphic-icon.accessibility.display-and-text";
            circ.icon = accIcon;
            circ.symbol = [IFSymbol new];
            circ.symbol.name = @"textformat.size";
            circ.symbol.provideMaskImage = YES;
            FakeGraphicDescriptor *cgd = [FakeGraphicDescriptor new];
            cgd.resolvedName = @"textformat.size";
            cgd.resolvedShape = 3;
            circ.graphicDesc = cgd;
            circ.primary = sampleSized(20.0f, 20.0f, 2u, 16.0f, 16.0f, NO);
            circ.alt = sampleSized(20.0f, 20.0f, 2u, 16.0f, 16.0f, NO);
            circ.size = CGSizeMake(20, 20);
            circ.scale = 2.0;
            exerciseTier2Sized(circ, 40u, 40u);

            // Non-symbol blank icon: retry runs but never invokes IFSymbol -> left untouched.
            ISGenerationRequest *nonSym = [ISGenerationRequest new];
            ISTypeIcon *nsIcon = [ISTypeIcon new];
            nsIcon.type = @"com.example.empty-custom";
            nonSym.icon = nsIcon;
            nonSym.symbol = [IFSymbol new];
            nonSym.skipSymbol = YES;
            nonSym.primary = sample(NO);
            nonSym.alt = sample(NO);
            nonSym.size = CGSizeMake(28, 28);
            nonSym.scale = 2.0;
            exercise(nonSym, NO, 2);
        }

        // 4. Negative, malformed-header, and boundary safety checks.
        ISGenerationRequest *r = fixture(0);
        setHeadroom(r.primary, 0x7fc00000u); exercise(r, NO, 1);
        r = fixture(0); setHeadroom(r.alt, 0x40000000u); exerciseTier2(r);
        r = fixture(0); setHeadroom(r.primary, 0); r.alt = sample(NO);
        setHeadroom(r.alt, 0); exerciseTier2(r);
        r = fixture(0); r.icon = nil; exercise(r, NO, 1);
        r = fixture(0); r.primary.placeholder = YES; exercise(r, NO, 1);
        r = fixture(0); r.primary = nil; exercise(r, NO, 1);
        r = fixture(0); r.alt.placeholder = YES; exerciseTier2(r);
        r = fixture(0); r.alt = sample(NO); exerciseTier2(r);
        r = fixture(0); r.symbol.name = @"gear"; exercise(r, NO, 2);
        r = fixture(0); r.raises = YES; exercise(r, NO, 2);
        r = fixture(0); r.symbol.name = @"battery.100percent"; exercise(r, YES, 2);
        for (unsigned i = 0; i < 48; i++) {
            r = fixture(1);
            NSMutableData *data = [r.primary.bitmapData mutableCopy];
            ((uint8_t *)data.mutableBytes)[i] ^= 1;
            r.primary.bitmapData = data;
            exercise(r, NO, 1);
        }
        r = fixture(0); r.primary.bitmapData = [r.primary.bitmapData subdataWithRange:NSMakeRange(0, 12591)];
        exercise(r, NO, 1);

        // 5. High-concurrency stress across both core slots and universal icons.
        dispatch_apply(96, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^(size_t i) {
            @autoreleasepool {
                ISGenerationRequest *parallel = fixture((unsigned)i % 8);
                if (i & 1) {
                    ISTypeIcon *ti = [ISTypeIcon new];
                    ti.type = @"com.apple.graphic-icon.gear";
                    parallel.icon = ti;
                    parallel.primary = sample(YES);
                    exercise(parallel, NO, 1);
                } else if (i & 2) {
                    parallel.alt = sample(NO);
                    exerciseTier2(parallel);
                } else {
                    exercise(parallel, YES, 2);
                }
            }
        });

        assert((reported & 0x1fe00u) == 0x1fe00u);
        uint32_t v[Metrics] = {};
        [ErhaiArtworkSnapshot erhaiCopyArtworkCounters:v capacity:Metrics];
        assert(v[Installed] == 1 && v[TargetMask] == 255 && v[RepairedMask] == 255);
        assert(v[Retried] == v[Repaired] + v[Failed] && v[OriginalVisible] == 40);
        assert(v[Requests] > v[Target] && v[Target] == v[UnknownLayout] + v[OriginalVisible] + v[Retried]);
    }
    return 0;
}
