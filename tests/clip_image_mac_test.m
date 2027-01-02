// Regression test for macOS clipboard image capture and re-copy (TIFF orientation 1-8, alpha,
// color space, reported dimensions, and PNG pass-through) against an in-memory fake pasteboard.
// Never reads or writes the real system NSPasteboard.
//
// Compile & run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework ImageIO -framework UniformTypeIdentifiers \
//     -framework Quartz -framework Vision \
//     tests/clip_image_mac_test.m -o /tmp/clip_image_mac_test && /tmp/clip_image_mac_test
#include "desktop_internal.h"
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

@interface FakeImageApp : NSObject
@property (nonatomic, copy) NSString *bundleIdentifier;
@property (nonatomic, copy) NSString *localizedName;
@end
@implementation FakeImageApp
@end

@interface FakeImagePasteboard : NSObject
@property (nonatomic, assign) NSInteger cc;
@property (nonatomic, assign) unsigned dataReads;
@property (nonatomic, strong) NSMutableDictionary<NSPasteboardType, NSData *> *items;
@property (nonatomic, strong) NSMutableSet<NSPasteboardType> *declared;
- (void)declareTypeWithoutData:(NSPasteboardType)type;
@end

@implementation FakeImagePasteboard
- (instancetype)init {
    self = [super init];
    if (self) {
        _cc = 1;
        _items = [NSMutableDictionary dictionary];
        _declared = [NSMutableSet set];
    }
    return self;
}
- (NSInteger)changeCount { return self.cc; }
- (NSArray<NSPasteboardItem *> *)pasteboardItems { return @[]; }
- (NSArray<NSPasteboardType> *)types {
    NSMutableSet<NSPasteboardType> *all = [self.declared mutableCopy];
    [all addObjectsFromArray:self.items.allKeys];
    return all.allObjects;
}
- (NSPasteboardType)availableTypeFromArray:(NSArray<NSPasteboardType> *)types {
    for (NSPasteboardType t in types) {
        if (self.items[t] != nil || [self.declared containsObject:t]) return t;
    }
    return nil;
}
- (NSString *)stringForType:(NSPasteboardType)type {
    NSData *d = self.items[type];
    if (!d) return nil;
    return [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
}
- (NSData *)dataForType:(NSPasteboardType)type {
    self.dataReads++;
    return self.items[type];
}
- (NSInteger)clearContents {
    [self.items removeAllObjects];
    [self.declared removeAllObjects];
    self.cc++;
    return self.cc;
}
- (void)declareTypeWithoutData:(NSPasteboardType)type {
    [self.declared addObject:type];
}
- (BOOL)setData:(NSData *)data forType:(NSPasteboardType)type {
    if (!data || !type) return NO;
    [self.declared addObject:type];
    self.items[type] = [data copy];
    return YES;
}
- (BOOL)setString:(NSString *)str forType:(NSPasteboardType)type {
    if (!str || !type) return NO;
    [self.declared addObject:type];
    self.items[type] = [str dataUsingEncoding:NSUTF8StringEncoding];
    return YES;
}
- (BOOL)writeObjects:(NSArray *)objects {
    (void)objects;
    return NO;
}
@end

static FakeImagePasteboard *g_fake_pb = nil;
static NSString *g_front_app_id = nil;
static bool g_front_is_pm = false;
static unsigned g_wakes = 0;

@interface NSPasteboard (ClipImageTest)
+ (NSPasteboard *)testGeneralPasteboard;
@end
@implementation NSPasteboard (ClipImageTest)
+ (NSPasteboard *)testGeneralPasteboard { return (NSPasteboard *)g_fake_pb; }
@end

@interface NSWorkspace (ClipImageTest)
- (NSRunningApplication *)testFrontmostApplication;
@end
@implementation NSWorkspace (ClipImageTest)
- (NSRunningApplication *)testFrontmostApplication {
    if (!g_front_app_id) return nil;
    FakeImageApp *app = [[FakeImageApp alloc] init];
    app.bundleIdentifier = g_front_app_id;
    app.localizedName = @"FakeApp";
    return (NSRunningApplication *)app;
}
@end

#define generalPasteboard testGeneralPasteboard
#define frontmostApplication testFrontmostApplication
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "desktop_clip_mac.m"
#include "clip_blob_mem.c"
#include "sys_media_mac.m"
#pragma clang diagnostic pop

_Atomic(SwitchbladeDesktop *) g_desktop;

bool switchblade_session_on_console(void) { return true; }
bool ax_is_password_manager_bundle(NSString *bid) {
    return g_front_is_pm && bid != nil && [bid isEqualToString:g_front_app_id];
}
void *blood_mac_nswindow(uint64_t host) { (void)host; return NULL; }
void blood_mac_set_file_drop_handler(uint64_t host, UiFileDropFn fn, void *ctx) {
    (void)host; (void)fn; (void)ctx;
}
uint64_t switchblade_desktop_live_host(uint64_t host) { (void)host; return 0; }
void switchblade_desktop_notify_host(uint64_t host, int32_t menu_a) { (void)host; (void)menu_a; }
uint64_t desktop_run_paste_back_tx(uint64_t host, SwitchbladeDesktop *d, bool restore_on_fail,
                                   uint64_t cursor_back, bool (^write_pb)(NSPasteboard *pb)) {
    (void)host; (void)d; (void)restore_on_fail; (void)cursor_back; (void)write_pb;
    return 0;
}
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    (void)host; (void)mods; (void)b;
    if (kind == SWITCHBLADE_EV_TICK && a == SWITCHBLADE_TICK_CLIPBOARD) g_wakes++;
    return 1;
}
uint64_t switchblade_mac_write_private_file(const uint8_t *path, uint64_t path_len,
                                            const uint8_t *data, uint64_t data_len) {
    if (!path || path_len == 0 || !data) return 0;
    char *cpath = (char *)malloc((size_t)path_len + 1u);
    if (!cpath) return 0;
    memcpy(cpath, path, (size_t)path_len);
    cpath[path_len] = '\0';
    int fd = open(cpath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    free(cpath);
    if (fd < 0) return 0;
    size_t off = 0;
    while (off < (size_t)data_len) {
        ssize_t w = write(fd, data + off, (size_t)data_len - off);
        if (w <= 0) { close(fd); return 0; }
        off += (size_t)w;
    }
    close(fd);
    return 1;
}

typedef struct { uint8_t r, g, b, a; } Rgba;

static NSData *encode_rgba_image(size_t w, size_t h, const Rgba *px, CFStringRef uti,
                                 CFStringRef cs_name, int orientation) {
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(cs_name);
    assert(cs != NULL);
    NSData *raw = [NSData dataWithBytes:px length:w * h * 4u];
    CGDataProviderRef prov = CGDataProviderCreateWithCFData((__bridge CFDataRef)raw);
    assert(prov != NULL);
    CGBitmapInfo info = (CGBitmapInfo)kCGImageAlphaLast | (CGBitmapInfo)kCGBitmapByteOrder32Big;
    CGImageRef cg = CGImageCreate(w, h, 8, 32, w * 4u, cs, info, prov, NULL, false, kCGRenderingIntentDefault);
    assert(cg != NULL);
    NSMutableData *out = [NSMutableData data];
    CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)out, uti, 1, NULL);
    assert(dst != NULL);
    NSDictionary *props = orientation > 0
        ? @{ (__bridge NSString *)kCGImagePropertyOrientation: @(orientation) }
        : nil;
    CGImageDestinationAddImage(dst, cg, (__bridge CFDictionaryRef)props);
    assert(CGImageDestinationFinalize(dst));
    CFRelease(dst);
    CGImageRelease(cg);
    CGDataProviderRelease(prov);
    CGColorSpaceRelease(cs);
    return out;
}

static void inspect_image_meta(NSData *data, size_t *out_w, size_t *out_h, int *out_orient) {
    CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
    assert(src != NULL && CGImageSourceGetCount(src) >= 1);
    NSDictionary *props = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(src, 0, NULL));
    assert(props != nil);
    *out_w = (size_t)[props[(__bridge NSString *)kCGImagePropertyPixelWidth] unsignedLongValue];
    *out_h = (size_t)[props[(__bridge NSString *)kCGImagePropertyPixelHeight] unsignedLongValue];
    NSNumber *o = props[(__bridge NSString *)kCGImagePropertyOrientation];
    *out_orient = o ? o.intValue : 1;
    CFRelease(src);
}

// Decodes into premultiplied RGBA8 (top-left origin) in the given color space.
static Rgba *decode_premul_rgba(NSData *data, CFStringRef cs_name, size_t *out_w, size_t *out_h) {
    CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
    assert(src != NULL);
    CGImageRef cg = CGImageSourceCreateImageAtIndex(src, 0, NULL);
    CFRelease(src);
    assert(cg != NULL);
    size_t w = CGImageGetWidth(cg);
    size_t h = CGImageGetHeight(cg);
    Rgba *buf = (Rgba *)calloc(w * h, sizeof(Rgba));
    assert(buf != NULL);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(cs_name);
    assert(cs != NULL);
    CGBitmapInfo info = (CGBitmapInfo)kCGImageAlphaPremultipliedLast | (CGBitmapInfo)kCGBitmapByteOrder32Big;
    CGContextRef ctx = CGBitmapContextCreate(buf, w, h, 8, w * 4u, cs, info);
    assert(ctx != NULL);
    CGContextSetBlendMode(ctx, kCGBlendModeCopy);
    CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), cg);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    CGImageRelease(cg);
    *out_w = w;
    *out_h = h;
    return buf;
}

static void map_orient(int orient, size_t w, size_t h, size_t x, size_t y, size_t *dx, size_t *dy) {
    switch (orient) {
        case 1: *dx = x;         *dy = y;         break;
        case 2: *dx = w - 1 - x; *dy = y;         break;
        case 3: *dx = w - 1 - x; *dy = h - 1 - y; break;
        case 4: *dx = x;         *dy = h - 1 - y; break;
        case 5: *dx = y;         *dy = x;         break;
        case 6: *dx = h - 1 - y; *dy = x;         break;
        case 7: *dx = h - 1 - y; *dy = w - 1 - x; break;
        case 8: *dx = y;         *dy = w - 1 - x; break;
        default: assert(false);
    }
}

static NSString *poll_and_recopy(NSString *dir, NSData *payload, NSPasteboardType type,
                                 size_t *out_tsv_w, size_t *out_tsv_h, NSData **out_stored) {
    [g_fake_pb clearContents];
    assert([g_fake_pb setData:payload forType:type]);
    uint8_t buf[4096] = {0};
    assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
    const char *dir_utf8 = dir.UTF8String;
    uint64_t n = switchblade_mac_clipboard_poll_image(
        7u, (const uint8_t *)dir_utf8, strlen(dir_utf8), buf, sizeof(buf) - 1u);
    assert(n > 0u);
    buf[n] = '\0';
    NSString *resp = [NSString stringWithUTF8String:(const char *)buf];
    NSArray<NSString *> *parts = [resp componentsSeparatedByString:@"\t"];
    assert(parts.count == 3);
    NSString *path = parts[0];
    *out_tsv_w = (size_t)parts[1].integerValue;
    *out_tsv_h = (size_t)parts[2].integerValue;
    NSData *stored = [NSData dataWithContentsOfFile:path];
    assert(stored != nil && stored.length > 0);

    // Re-copy writes the stored PNG and a matching TIFF, and advances pb_last_change_count.
    const char *path_utf8 = path.UTF8String;
    assert(switchblade_mac_write_clipboard_image(7u, (const uint8_t *)path_utf8, strlen(path_utf8)) == 1u);
    NSData *recopied_png = [g_fake_pb dataForType:NSPasteboardTypePNG];
    NSData *recopied_tiff = [g_fake_pb dataForType:NSPasteboardTypeTIFF];
    assert([recopied_png isEqualToData:stored]);
    assert(recopied_tiff.length > 0);
    size_t tw = 0, th = 0;
    int to = 0;
    inspect_image_meta(recopied_tiff, &tw, &th, &to);
    assert(tw == *out_tsv_w && th == *out_tsv_h && to == 1);
    assert(switchblade_mac_clipboard_poll_image(
        7u, (const uint8_t *)dir_utf8, strlen(dir_utf8), buf, sizeof(buf) - 1u) == 0u);
    if (out_stored) *out_stored = stored;
    return path;
}

static bool near_u8(uint8_t a, uint8_t b, int tol) {
    int d = (int)a - (int)b;
    return d >= -tol && d <= tol;
}

int main(void) {
    @autoreleasepool {
        g_fake_pb = [[FakeImagePasteboard alloc] init];
        SwitchbladeDesktop *d = (SwitchbladeDesktop *)calloc(1, sizeof(SwitchbladeDesktop));
        assert(d != NULL);
        d->host = 7u;
        atomic_store(&g_desktop, d);

        char tmpl[] = "/tmp/sb-clip-img-test-XXXXXX";
        char *tmp = mkdtemp(tmpl);
        assert(tmp != NULL);
        NSString *dir = [NSString stringWithUTF8String:tmp];

        // 1. All 8 EXIF/TIFF orientations on a 4x2 asymmetric opaque RGBA grid.
        const size_t sw = 4, sh = 2;
        const Rgba src_px[8] = {
            { 255,   0,   0, 255 }, {   0, 255,   0, 255 }, {   0,   0, 255, 255 }, { 255, 255,   0, 255 },
            { 255,   0, 255, 255 }, {   0, 255, 255, 255 }, {  64, 128, 192, 255 }, { 240, 240, 240, 255 },
        };
        NSMutableSet<NSString *> *seen_paths = [NSMutableSet set];
        for (int orient = 1; orient <= 8; orient++) {
            NSData *tiff = encode_rgba_image(sw, sh, src_px, (__bridge CFStringRef)UTTypeTIFF.identifier,
                                             kCGColorSpaceSRGB, orient);
            size_t iw = 0, ih = 0;
            int io = 0;
            inspect_image_meta(tiff, &iw, &ih, &io);
            assert(iw == sw && ih == sh && io == orient);
            size_t tsv_w = 0, tsv_h = 0;
            NSData *stored = nil;
            NSString *path = poll_and_recopy(dir, tiff, NSPasteboardTypeTIFF, &tsv_w, &tsv_h, &stored);
            size_t want_w = (orient >= 5) ? sh : sw;
            size_t want_h = (orient >= 5) ? sw : sh;
            assert(tsv_w == want_w && tsv_h == want_h);

            size_t pw = 0, ph = 0;
            int po = 0;
            inspect_image_meta(stored, &pw, &ph, &po);
            assert(pw == want_w && ph == want_h && po == 1);

            size_t dw = 0, dh = 0;
            Rgba *got = decode_premul_rgba(stored, kCGColorSpaceSRGB, &dw, &dh);
            assert(dw == want_w && dh == want_h);
            for (size_t y = 0; y < sh; y++) {
                for (size_t x = 0; x < sw; x++) {
                    size_t dx = 0, dy = 0;
                    map_orient(orient, sw, sh, x, y, &dx, &dy);
                    Rgba want = src_px[y * sw + x];
                    Rgba cur = got[dy * dw + dx];
                    assert(near_u8(cur.r, want.r, 1) && near_u8(cur.g, want.g, 1) &&
                           near_u8(cur.b, want.b, 1) && cur.a == 255);
                }
            }
            free(got);
            [seen_paths addObject:path];
        }
        assert(seen_paths.count == 8);

        // 2. Missing and out-of-range orientation tags stay upright without failing.
        {
            size_t w = 0, h = 0;
            NSData *tiff_none = encode_rgba_image(sw, sh, src_px, (__bridge CFStringRef)UTTypeTIFF.identifier,
                                                  kCGColorSpaceSRGB, 0);
            (void)poll_and_recopy(dir, tiff_none, NSPasteboardTypeTIFF, &w, &h, NULL);
            assert(w == sw && h == sh);

            NSData *tiff_bad = encode_rgba_image(sw, sh, src_px, (__bridge CFStringRef)UTTypeTIFF.identifier,
                                                 kCGColorSpaceSRGB, 99);
            (void)poll_and_recopy(dir, tiff_bad, NSPasteboardTypeTIFF, &w, &h, NULL);
            assert(w == sw && h == sh);
        }

        // 3. Issue #515 dimensions (900x280) across orientations 1, 3, 6, and 8.
        {
            const size_t lw = 900, lh = 280;
            Rgba *big = (Rgba *)calloc(lw * lh, sizeof(Rgba));
            assert(big != NULL);
            for (size_t i = 0; i < lw * lh; i++) big[i] = (Rgba){ 255, 255, 255, 255 };
            big[0] = (Rgba){ 255, 0, 0, 255 };
            big[lw - 1] = (Rgba){ 0, 255, 0, 255 };
            big[(lh - 1) * lw] = (Rgba){ 0, 0, 255, 255 };
            const int orients[4] = { 1, 3, 6, 8 };
            NSMutableSet<NSString *> *big_paths = [NSMutableSet set];
            for (int i = 0; i < 4; i++) {
                int o = orients[i];
                NSData *tiff = encode_rgba_image(lw, lh, big, (__bridge CFStringRef)UTTypeTIFF.identifier,
                                                 kCGColorSpaceSRGB, o);
                size_t w = 0, h = 0;
                NSData *stored = nil;
                NSString *path = poll_and_recopy(dir, tiff, NSPasteboardTypeTIFF, &w, &h, &stored);
                size_t want_w = (o >= 5) ? lh : lw;
                size_t want_h = (o >= 5) ? lw : lh;
                assert(w == want_w && h == want_h);
                size_t dw = 0, dh = 0;
                Rgba *got = decode_premul_rgba(stored, kCGColorSpaceSRGB, &dw, &dh);
                size_t rx = 0, ry = 0;
                map_orient(o, lw, lh, 0, 0, &rx, &ry);
                Rgba red = got[ry * dw + rx];
                assert(near_u8(red.r, 255, 1) && near_u8(red.g, 0, 1) && near_u8(red.b, 0, 1));
                free(got);
                [big_paths addObject:path];
            }
            assert(big_paths.count == 4);
            free(big);
        }

        // 4. Alpha preservation on rotated (orientation 6) TIFF.
        {
            const Rgba alpha_px[6] = {
                { 255, 0, 0, 255 }, { 0, 255, 0, 128 }, { 0, 0, 255, 0 },
                { 10, 20, 30, 255 }, { 40, 50, 60, 255 }, { 70, 80, 90, 255 },
            };
            NSData *tiff = encode_rgba_image(3, 2, alpha_px, (__bridge CFStringRef)UTTypeTIFF.identifier,
                                             kCGColorSpaceSRGB, 6);
            size_t w = 0, h = 0;
            NSData *stored = nil;
            (void)poll_and_recopy(dir, tiff, NSPasteboardTypeTIFF, &w, &h, &stored);
            assert(w == 2 && h == 3);
            size_t dw = 0, dh = 0;
            Rgba *got = decode_premul_rgba(stored, kCGColorSpaceSRGB, &dw, &dh);
            // (0,0)->(1,0) opaque, (1,0)->(1,1) half-alpha, (2,0)->(1,2) transparent.
            assert(got[0 * dw + 1].a == 255);
            assert(near_u8(got[1 * dw + 1].a, 128, 2));
            assert(got[2 * dw + 1].a == 0);
            free(got);
        }

        // 5. Display P3 color space preserved on rotated (orientation 6) TIFF.
        {
            NSData *tiff = encode_rgba_image(sw, sh, src_px, (__bridge CFStringRef)UTTypeTIFF.identifier,
                                             kCGColorSpaceDisplayP3, 6);
            size_t w = 0, h = 0;
            NSData *stored = nil;
            (void)poll_and_recopy(dir, tiff, NSPasteboardTypeTIFF, &w, &h, &stored);
            assert(w == sh && h == sw);
            CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)stored, NULL);
            CGImageRef cg = CGImageSourceCreateImageAtIndex(src, 0, NULL);
            CFRelease(src);
            assert(cg != NULL);
            CGColorSpaceRef cs = CGImageGetColorSpace(cg);
            assert(cs != NULL && CGColorSpaceIsWideGamutRGB(cs));
            CGImageRelease(cg);
        }

        // 6. Real PNG passes through byte-for-byte; mislabeled TIFF under PNG type still rotates.
        {
            NSData *png = encode_rgba_image(sw, sh, src_px, (__bridge CFStringRef)UTTypePNG.identifier,
                                            kCGColorSpaceSRGB, 0);
            size_t w = 0, h = 0;
            NSData *stored = nil;
            (void)poll_and_recopy(dir, png, NSPasteboardTypePNG, &w, &h, &stored);
            assert(w == sw && h == sh && [stored isEqualToData:png]);

            NSData *tiff6 = encode_rgba_image(sw, sh, src_px, (__bridge CFStringRef)UTTypeTIFF.identifier,
                                              kCGColorSpaceSRGB, 6);
            (void)poll_and_recopy(dir, tiff6, NSPasteboardTypePNG, &w, &h, NULL);
            assert(w == sh && h == sw);
        }

        // 7. #1680: bounded retries when polling between clearContents and setData:/setString:
        //    or after PNG/TIFF is declared before its bytes arrive (same changeCount).
        {
            const Rgba px2[4] = {
                { 255, 0, 0, 255 }, { 0, 255, 0, 255 },
                { 0, 0, 255, 255 }, { 255, 255, 0, 255 },
            };
            NSData *png2 = encode_rgba_image(2, 2, px2, (__bridge CFStringRef)UTTypePNG.identifier,
                                             kCGColorSpaceSRGB, 0);
            NSData *tiff2 = encode_rgba_image(2, 2, px2, (__bridge CFStringRef)UTTypeTIFF.identifier,
                                              kCGColorSpaceSRGB, 0);
            const char *dir_utf8 = dir.UTF8String;
            size_t dir_len = strlen(dir_utf8);
            uint8_t buf[4096] = {0};
            d->pb_watch_enabled = true;
            assert(switchblade_mac_clipboard_sync(7u) == 1u);

            NSArray<NSPasteboardType> *fmts = @[NSPasteboardTypePNG, NSPasteboardTypeTIFF];
            NSArray<NSData *> *payloads = @[png2, tiff2];

            // 7a. clearContents -> poll (text + image) while empty -> setData:forType: (same cc) -> captured.
            for (NSUInteger i = 0; i < fmts.count; i++) {
                NSInteger prev = d->pb_last_change_count;
                NSInteger cc = [g_fake_pb clearContents];
                g_wakes = 0;
                clip_watch_tick(7u);
                assert(g_wakes == 1);
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) == 0u);
                assert(d->pb_last_change_count == prev);

                assert([g_fake_pb setData:payloads[i] forType:fmts[i]]);
                assert(g_fake_pb.changeCount == cc);
                clip_watch_tick(7u);
                assert(g_wakes == 2);
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                uint64_t n = switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u);
                assert(n > 0u);
                buf[n] = '\0';
                NSArray<NSString *> *parts = [[NSString stringWithUTF8String:(const char *)buf] componentsSeparatedByString:@"\t"];
                assert(parts.count == 3 && parts[1].integerValue == 2 && parts[2].integerValue == 2);
                assert(d->pb_last_change_count == cc && !g_pb_retry_valid);
                clip_watch_tick(7u);
                assert(g_wakes == 2);
            }

            // 7b. clearContents -> poll while empty -> setString:forType: (same cc) -> captured.
            {
                NSInteger prev = d->pb_last_change_count;
                NSInteger cc = [g_fake_pb clearContents];
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) == 0u);
                assert(d->pb_last_change_count == prev);
                assert([g_fake_pb setString:@"hello" forType:NSPasteboardTypeString]);
                assert(g_fake_pb.changeCount == cc);
                g_wakes = 0;
                clip_watch_tick(7u);
                assert(g_wakes == 1);
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 5u && memcmp(buf, "hello", 5u) == 0);
                assert(d->pb_last_change_count == cc && !g_pb_retry_valid);
            }

            // 7c. Declared PNG/TIFF with nil or 0-byte data on first poll -> valid bytes on same cc -> captured.
            for (NSUInteger i = 0; i < fmts.count; i++) {
                for (int zero_len = 0; zero_len <= 1; zero_len++) {
                    NSInteger prev = d->pb_last_change_count;
                    NSInteger cc = [g_fake_pb clearContents];
                    if (zero_len) {
                        assert([g_fake_pb setData:[NSData data] forType:fmts[i]]);
                    } else {
                        [g_fake_pb declareTypeWithoutData:fmts[i]];
                    }
                    g_wakes = 0;
                    clip_watch_tick(7u);
                    assert(g_wakes == 1);
                    assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                    assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) == 0u);
                    assert(d->pb_last_change_count == prev && g_pb_image_retries == 1u);

                    assert([g_fake_pb setData:payloads[i] forType:fmts[i]]);
                    assert(g_fake_pb.changeCount == cc);
                    clip_watch_tick(7u);
                    assert(g_wakes == 2);
                    assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                    uint64_t n = switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u);
                    assert(n > 0u && d->pb_last_change_count == cc && !g_pb_retry_valid);
                    clip_watch_tick(7u);
                    assert(g_wakes == 2);
                }
            }

            // 7d. Genuinely empty pasteboard stops retrying and consumes cc after PB_EMPTY_RETRY_MAX retries.
            {
                NSInteger prev = d->pb_last_change_count;
                NSInteger cc = [g_fake_pb clearContents];
                for (uint32_t r = 0; r < PB_EMPTY_RETRY_MAX; r++) {
                    g_wakes = 0;
                    clip_watch_tick(7u);
                    clip_watch_tick(7u); // deduplicated until Blood polls
                    assert(g_wakes == 1);
                    assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                    assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) == 0u);
                    assert(d->pb_last_change_count == prev);
                }
                g_wakes = 0;
                clip_watch_tick(7u);
                assert(g_wakes == 1);
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(d->pb_last_change_count == cc && !g_pb_retry_valid);
                g_wakes = 0;
                clip_watch_tick(7u);
                assert(g_wakes == 0);
            }

            // 7e. Permanently empty declared image (nil PNG and 0-byte TIFF) stops after PB_IMAGE_RETRY_MAX retries.
            for (int zero_len = 0; zero_len <= 1; zero_len++) {
                NSInteger prev = d->pb_last_change_count;
                NSInteger cc = [g_fake_pb clearContents];
                if (zero_len) {
                    assert([g_fake_pb setData:[NSData data] forType:NSPasteboardTypeTIFF]);
                } else {
                    [g_fake_pb declareTypeWithoutData:NSPasteboardTypePNG];
                }
                for (uint32_t r = 0; r < PB_IMAGE_RETRY_MAX; r++) {
                    g_wakes = 0;
                    clip_watch_tick(7u);
                    assert(g_wakes == 1);
                    assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                    assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) == 0u);
                    assert(d->pb_last_change_count == prev);
                }
                g_wakes = 0;
                clip_watch_tick(7u);
                assert(g_wakes == 1);
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) == 0u);
                assert(d->pb_last_change_count == cc && !g_pb_retry_valid);
                g_wakes = 0;
                clip_watch_tick(7u);
                assert(g_wakes == 0);
            }

            // 7f. Unsupported non-empty type, corrupt non-empty PNG, and write failure consume immediately.
            {
                NSInteger cc = [g_fake_pb clearContents];
                assert([g_fake_pb setData:[@"payload" dataUsingEncoding:NSUTF8StringEncoding] forType:@"com.example.custom"]);
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(d->pb_last_change_count == cc && !g_pb_retry_valid);
                g_wakes = 0;
                clip_watch_tick(7u);
                assert(g_wakes == 0);

                cc = [g_fake_pb clearContents];
                assert([g_fake_pb setData:[@"not-a-valid-png" dataUsingEncoding:NSUTF8StringEncoding] forType:NSPasteboardTypePNG]);
                g_fake_pb.dataReads = 0;
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) == 0u);
                assert(d->pb_last_change_count == cc && !g_pb_retry_valid);
                unsigned reads_after = g_fake_pb.dataReads;
                g_wakes = 0;
                clip_watch_tick(7u);
                assert(g_wakes == 0);
                assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) == 0u);
                assert(g_fake_pb.dataReads == reads_after);

                const char *bad_dir = "/nonexistent-sb-clip-img-dir-1680/sub";
                cc = [g_fake_pb clearContents];
                assert([g_fake_pb setData:png2 forType:NSPasteboardTypePNG]);
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)bad_dir, strlen(bad_dir), buf, sizeof(buf) - 1u) == 0u);
                assert(d->pb_last_change_count == cc && !g_pb_retry_valid);
            }

            // 7g. Concealed marker or password-manager frontmost app on retry blocks and consumes immediately.
            {
                NSInteger cc = [g_fake_pb clearContents];
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) == 0u);
                assert([g_fake_pb setData:png2 forType:NSPasteboardTypePNG]);
                assert([g_fake_pb setString:@"" forType:@"org.nspasteboard.ConcealedType"]);
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) == 0u);
                assert(d->pb_last_change_count == cc && !g_pb_retry_valid);

                cc = [g_fake_pb clearContents];
                [g_fake_pb declareTypeWithoutData:NSPasteboardTypePNG];
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) == 0u);
                assert([g_fake_pb setData:png2 forType:NSPasteboardTypePNG]);
                g_front_app_id = @"com.1password.1password";
                g_front_is_pm = true;
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) == 0u);
                assert(d->pb_last_change_count == cc && !g_pb_retry_valid);
                g_front_app_id = nil;
                g_front_is_pm = false;
            }

            // 7h. changeCount advancing mid-retry resets the retry budget and captures the new copy;
            //     clipboard_sync clears retry state and skips the existing pending copy.
            {
                NSInteger prev = d->pb_last_change_count;
                (void)[g_fake_pb clearContents];
                for (uint32_t r = 0; r < PB_EMPTY_RETRY_MAX; r++) {
                    assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                }
                assert(d->pb_last_change_count == prev && g_pb_empty_retries == PB_EMPTY_RETRY_MAX);

                NSInteger cc2 = [g_fake_pb clearContents];
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(d->pb_last_change_count == prev && g_pb_retry_cc == cc2 && g_pb_empty_retries == 1u);
                assert([g_fake_pb setData:png2 forType:NSPasteboardTypePNG]);
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) > 0u);
                assert(d->pb_last_change_count == cc2 && !g_pb_retry_valid);

                NSInteger cc3 = [g_fake_pb clearContents];
                [g_fake_pb declareTypeWithoutData:NSPasteboardTypePNG];
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) == 0u);
                assert(g_pb_retry_valid);
                assert(switchblade_mac_clipboard_sync(7u) == 1u);
                assert(d->pb_last_change_count == cc3 && !g_pb_retry_valid);
                assert([g_fake_pb setData:png2 forType:NSPasteboardTypePNG]);
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)dir_utf8, dir_len, buf, sizeof(buf) - 1u) == 0u);
            }

            d->pb_watch_enabled = false;
        }

        [[NSFileManager defaultManager] removeItemAtPath:dir error:nil];
        atomic_store(&g_desktop, NULL);
        free(d);
        printf("clip_image_mac_test: ok\n");
    }
    return 0;
}
