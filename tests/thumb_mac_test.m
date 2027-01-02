// Standalone test for libs/switchblade_host/mac/thumb_mac.m and thumb_cache.h:
// 1. Failed favicon fetches do not retry every frame inside THUMB_FAVICON_RETRY_NS,
//    then retry and succeed once the cooldown expires (offline -> online, zero real network).
// 2. Cached file thumbnails refresh after atomic or in-place edits once THUMB_STAT_COOLDOWN_NS elapses.
#import <Cocoa/Cocoa.h>
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

static _Atomic uint64_t g_fake_now_ns = 100uLL * 1000000000uLL;
static uint64_t fake_mono_ns(void) { return atomic_load(&g_fake_now_ns); }

static _Atomic bool g_fake_dataless = false;
static _Atomic int g_img_src_calls = 0;
static _Atomic int g_img_src_policy = -1;
static bool fake_path_bytes_dataless(const uint8_t *bytes, size_t len) {
    if (atomic_load(&g_fake_dataless)) return true;
    return g2_path_bytes_dataless(bytes, len);
}
static CGImageSourceRef fake_img_src_with_url(CFURLRef url, CFDictionaryRef opts) {
    atomic_fetch_add(&g_img_src_calls, 1);
    atomic_store(&g_img_src_policy,
                 getiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD));
    return CGImageSourceCreateWithURL(url, opts);
}

#define g2_mono_ns fake_mono_ns
#define g2_path_bytes_dataless fake_path_bytes_dataless
#define CGImageSourceCreateWithURL fake_img_src_with_url
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "clip_blob_mem.c"
#include "thumb_mac.m"
#pragma clang diagnostic pop
#undef CGImageSourceCreateWithURL
#undef g2_path_bytes_dataless
#undef g2_mono_ns

static _Atomic bool g_online = false;
static _Atomic int g_requests = 0;
static _Atomic uint32_t g_last_rgb = 0;
static _Atomic int g_uploads = 0;
static _Atomic int g_releases = 0;
static _Atomic uint64_t g_last_w = 0;
static _Atomic uint64_t g_last_h = 0;

uint64_t switchblade_contacts_generation(void) { return 0; }
NSData *switchblade_contact_thumbnail(uint64_t token) { (void)token; return nil; }
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    (void)host; (void)kind; (void)mods; (void)a; (void)b;
    return 1;
}
uint64_t blood_ui_image_release(uint64_t host, uint64_t image) {
    (void)host; (void)image;
    atomic_fetch_add(&g_releases, 1);
    return 1;
}
uint64_t blood_ui_image(uint64_t host, uint64_t image, const uint8_t *rgba, uint64_t len, uint64_t w, uint64_t h) {
    (void)host;
    assert(len == w * h * 4u);
    atomic_store(&g_last_w, w);
    atomic_store(&g_last_h, h);
    const uint8_t *p = rgba + ((h / 2u) * w + (w / 2u)) * 4u;
    uint32_t rgb = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
    atomic_store(&g_last_rgb, rgb);
    atomic_fetch_add(&g_uploads, 1);
    return image;
}

static NSString *g_last_request_url = nil;
static NSString *take_last_request_url(void) {
    @synchronized ([NSFileManager class]) {
        NSString *u = g_last_request_url;
        g_last_request_url = nil;
        return u;
    }
}

@interface FakeFaviconProtocol : NSURLProtocol
@end
@implementation FakeFaviconProtocol
+ (BOOL)canInitWithRequest:(NSURLRequest *)r { (void)r; return YES; }
+ (NSURLRequest *)canonicalRequestForRequest:(NSURLRequest *)r { return r; }
- (void)startLoading {
    @synchronized ([NSFileManager class]) {
        g_last_request_url = [self.request.URL.absoluteString copy];
    }
    atomic_fetch_add(&g_requests, 1);
    if (!atomic_load(&g_online)) {
        NSError *err = [NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorNotConnectedToInternet userInfo:nil];
        [self.client URLProtocol:self didFailWithError:err];
        return;
    }
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc]
        initWithBitmapDataPlanes:NULL pixelsWide:32 pixelsHigh:32 bitsPerSample:8 samplesPerPixel:4
        hasAlpha:YES isPlanar:NO colorSpaceName:NSCalibratedRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
    memset(rep.bitmapData, 0xC0, (size_t)(rep.bytesPerRow * rep.pixelsHigh));
    NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    NSHTTPURLResponse *resp = [[NSHTTPURLResponse alloc]
        initWithURL:self.request.URL statusCode:200 HTTPVersion:@"HTTP/1.1" headerFields:nil];
    [self.client URLProtocol:self didReceiveResponse:resp cacheStoragePolicy:NSURLCacheStorageNotAllowed];
    [self.client URLProtocol:self didLoadData:png];
    [self.client URLProtocolDidFinishLoading:self];
}
- (void)stopLoading {}
@end

static void wait_thumbs_idle(SwitchbladeThumbCache *tc) {
    for (int i = 0; i < 200; i++) {
        dispatch_sync(tc->q, ^{});
        if (tc->favicon_grp) {
            dispatch_group_wait(tc->favicon_grp, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
        }
        switchblade_thumbs_sync(tc);
        pthread_mutex_lock(&tc->mu);
        bool busy = tc->inflight_count > 0 || tc->ready_count > 0;
        pthread_mutex_unlock(&tc->mu);
        if (!busy) return;
        usleep(5000);
    }
    assert(false && "timed out waiting for thumb cache");
}

static void test_favicon_retry(NSString *home) {
    setenv("SWITCHBLADE_HOME", home.fileSystemRepresentation, 1);
    unsetenv("SWITCHBLADE_DEMO");
    SwitchbladeThumbCache *tc = switchblade_thumbs_create(1, false);
    assert(tc != NULL);
    [tc->favicon_sess invalidateAndCancel];
    NSOperationQueue *oq = [NSOperationQueue new];
    oq.maxConcurrentOperationCount = 1;
    oq.underlyingQueue = tc->q;
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.protocolClasses = @[ FakeFaviconProtocol.class ];
    tc->favicon_sess = [NSURLSession sessionWithConfiguration:cfg delegate:nil delegateQueue:oq];

    const char *host = "example.org";
    atomic_store(&g_online, false);
    atomic_store(&g_requests, 0);

    // Offline: tries both icon services once and marks failed with a cooldown.
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_FAVICON, (const uint8_t *)host, strlen(host), 320, 320, 0, 2.0f) == 0);
    wait_thumbs_idle(tc);
    assert(atomic_load(&g_requests) == 2);

    // Online inside cooldown: must not retry on every frame.
    atomic_store(&g_online, true);
    atomic_fetch_add(&g_fake_now_ns, THUMB_FAVICON_RETRY_NS - 1000000uLL);
    for (int i = 0; i < 10; i++) {
        assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_FAVICON, (const uint8_t *)host, strlen(host), 320, 320, 0, 2.0f) == 0);
    }
    wait_thumbs_idle(tc);
    assert(atomic_load(&g_requests) == 2);

    // Past cooldown: retries and returns a valid image slot.
    atomic_fetch_add(&g_fake_now_ns, 2000000uLL);
    (void)switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_FAVICON, (const uint8_t *)host, strlen(host), 320, 320, 0, 2.0f);
    wait_thumbs_idle(tc);
    assert(atomic_load(&g_requests) == 3);
    uint64_t slot = switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_FAVICON, (const uint8_t *)host, strlen(host), 320, 320, 0, 2.0f);
    assert((slot & 0xFFFFFFFFuLL) != 0);

    // Hiding the panel keeps cached favicons warm.
    atomic_store(&g_releases, 0);
    switchblade_thumbs_release_previews(tc);
    assert(atomic_load(&g_releases) == 0);
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_FAVICON, (const uint8_t *)host, strlen(host), 320, 320, 0, 2.0f) == slot);

    switchblade_thumbs_destroy(tc);
}

static void write_solid_png(NSString *path, uint8_t r, uint8_t g, uint8_t b, BOOL atomically) {
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc]
        initWithBitmapDataPlanes:NULL pixelsWide:64 pixelsHigh:48 bitsPerSample:8 samplesPerPixel:4
        hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
    for (NSInteger i = 0; i < rep.bytesPerRow * rep.pixelsHigh; i += 4) {
        rep.bitmapData[i] = r;
        rep.bitmapData[i + 1] = g;
        rep.bitmapData[i + 2] = b;
        rep.bitmapData[i + 3] = 255;
    }
    NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    assert([png writeToFile:path atomically:atomically]);
}

static uint32_t resolve_card_rgb(SwitchbladeThumbCache *tc, const char *p) {
    uint64_t slot = switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_CARD, (const uint8_t *)p, strlen(p), 64 * 16, 48 * 16, 0, 1.0f);
    if (slot == 0) {
        wait_thumbs_idle(tc);
        slot = switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_CARD, (const uint8_t *)p, strlen(p), 64 * 16, 48 * 16, 0, 1.0f);
    }
    assert((slot & 0xFFFFFFFFuLL) != 0);
    return atomic_load(&g_last_rgb);
}

static void test_edited_file_refreshes(NSString *dir) {
    setenv("SWITCHBLADE_DEMO", "1", 1);
    SwitchbladeThumbCache *tc = switchblade_thumbs_create(1, false);
    assert(tc != NULL);
    NSString *path = [dir stringByAppendingPathComponent:@"shot.png"];
    const char *p = path.fileSystemRepresentation;

    write_solid_png(path, 255, 0, 0, YES);
    atomic_store(&g_uploads, 0);
    uint32_t c1 = resolve_card_rgb(tc, p);
    assert(((c1 >> 16) & 0xFFu) > 200u && (c1 & 0xFFu) < 40u);
    int u1 = atomic_load(&g_uploads);
    assert(u1 == 1);

    // Atomic replacement (new inode) refreshes after THUMB_STAT_COOLDOWN_NS without explicit evict.
    write_solid_png(path, 0, 0, 255, YES);
    atomic_fetch_add(&g_fake_now_ns, THUMB_STAT_COOLDOWN_NS + 1000000uLL);
    uint32_t c2 = resolve_card_rgb(tc, p);
    assert(((c2 >> 16) & 0xFFu) < 40u && (c2 & 0xFFu) > 200u);
    assert(atomic_load(&g_uploads) == 2);

    // In-place overwrite (same inode, bumped mtime) also refreshes.
    write_solid_png(path, 0, 255, 0, NO);
    struct stat st;
    assert(stat(p, &st) == 0);
    struct utimbuf ut = { .actime = st.st_atime, .modtime = st.st_mtime + 2 };
    assert(utime(p, &ut) == 0);
    atomic_fetch_add(&g_fake_now_ns, THUMB_STAT_COOLDOWN_NS + 1000000uLL);
    uint32_t c3 = resolve_card_rgb(tc, p);
    assert(((c3 >> 8) & 0xFFu) > 200u && (c3 & 0xFFu) < 40u);
    assert(atomic_load(&g_uploads) == 3);

    switchblade_thumbs_destroy(tc);
}

static void write_sized_image(NSString *path, size_t w, size_t h, int orientation) {
    NSMutableData *raw = [NSMutableData dataWithLength:w * h * 4u];
    memset(raw.mutableBytes, 0xFF, raw.length);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGDataProviderRef prov = CGDataProviderCreateWithCFData((__bridge CFDataRef)raw);
    CGBitmapInfo info = (CGBitmapInfo)kCGImageAlphaLast | (CGBitmapInfo)kCGBitmapByteOrder32Big;
    CGImageRef cg = CGImageCreate(w, h, 8, 32, w * 4u, cs, info, prov, NULL, false, kCGRenderingIntentDefault);
    assert(cg != NULL);
    NSMutableData *out = [NSMutableData data];
    CFStringRef uti = orientation > 0 ? CFSTR("public.tiff") : CFSTR("public.png");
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
    assert([out writeToFile:path atomically:YES]);
}

static uint64_t resolve_preview(SwitchbladeThumbCache *tc, const char *p, float scale) {
    uint64_t h = switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)p, strlen(p), 420 * 16, 220 * 16, 160, scale);
    if (h == 0 && !tc->headless) {
        wait_thumbs_idle(tc);
        h = switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)p, strlen(p), 420 * 16, 220 * 16, 160, scale);
    }
    assert((h & 0xFFFFFFFFuLL) != 0);
    return h;
}

static bool handle_is(uint64_t h, uint64_t w, uint64_t hh) {
    return ((h >> 32) & 0xFFFFu) == w && ((h >> 48) & 0xFFFFu) == hh;
}

static bool texture_is(uint64_t w, uint64_t h) {
    return atomic_load(&g_last_w) == w && atomic_load(&g_last_h) == h;
}

static uint64_t cached_bytes(SwitchbladeThumbCache *tc) {
    return sb_tcache_used_bytes(&tc->slots[0].use, sizeof(ThumbSlot), THUMB_SLOT_CAP);
}

static void test_preview_sizing_and_hide(NSString *dir) {
    setenv("SWITCHBLADE_DEMO", "1", 1);
    NSString *png = [dir stringByAppendingPathComponent:@"wide.png"];
    write_sized_image(png, 1600, 800, 0);
    const char *p = png.fileSystemRepresentation;

    // The handle keeps the 1536 px logical size; the texture holds the 400x200 pt drawn size.
    SwitchbladeThumbCache *tc = switchblade_thumbs_create(1, false);
    assert(tc != NULL);
    uint64_t h = resolve_preview(tc, p, 2.0f);
    assert(handle_is(h, 1536, 768) && texture_is(800, 400));
    assert(resolve_preview(tc, p, 2.0f) == h);
    assert(handle_is(resolve_preview(tc, p, 1.0f), 1536, 768) && texture_is(400, 200));

    // Corners stay rounded at the same on-screen radius (10 pt = 10 px at 1x).
    uint16_t ow = 0, oh = 0;
    uint8_t *rgba = decode_thumb_straight_rgba(SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)p, strlen(p), 420, 220, 160, 1.0f, &ow, &oh);
    assert(rgba != NULL && ow == 400 && oh == 200);
    assert(rgba[3] == 0u && rgba[(12u * 400u + 12u) * 4u + 3u] == 255u);
    free(rgba);

    // Hiding drops previews and cards (including queued and late-completing ones),
    // and keeps mini row thumbnails and contacts.
    uint64_t mini = switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)p, strlen(p), 320, 320, 0, 2.0f);
    assert(mini == 0);
    wait_thumbs_idle(tc);
    mini = switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)p, strlen(p), 320, 320, 0, 2.0f);
    assert(handle_is(mini, 64, 64));

    uint64_t card = switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_CARD, (const uint8_t *)p, strlen(p), 160 * 16, 100 * 16, 128, 2.0f);
    assert(card == 0);
    wait_thumbs_idle(tc);
    card = switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_CARD, (const uint8_t *)p, strlen(p), 160 * 16, 100 * 16, 128, 2.0f);
    assert(handle_is(card, 320, 200) && texture_is(320, 200));

    uint8_t *cpx = calloc(96u * 96u, 4u);
    assert(cpx != NULL);
    ThumbDims cd = { .w = 96, .h = 96, .logical_w = 96, .logical_h = 96 };
    assert(upload_into_cache(tc, CONTACT_KEY | CONTACT_DEMO_TOKEN, 0, 0, cd, cpx) != 0u);
    free(cpx);
    uint64_t contact = switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_CONTACT, (const uint8_t *)"1", 1, 336, 336, 0, 2.0f);
    assert(handle_is(contact, 96, 96));

    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)p, strlen(p), 420 * 16, 220 * 16, 160, 1.5f) == 0);
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_CARD, (const uint8_t *)p, strlen(p), 120 * 16, 80 * 16, 128, 2.0f) == 0);
    uint64_t late_key = sb_tcache_tag_key(
        thumb_cache_key(SWITCHBLADE_THUMB_CARD, 80, 60, 0, (const uint8_t *)p, strlen(p)),
        SWITCHBLADE_THUMB_CARD, 1.0f);
    pthread_mutex_lock(&tc->mu);
    assert(mark_inflight_locked(tc, late_key, 1u));
    pthread_mutex_unlock(&tc->mu);

    const uint64_t kept_bytes = 64u * 64u * 4u + 96u * 96u * 4u;
    atomic_store(&g_releases, 0);
    switchblade_thumbs_release_previews(tc);
    assert(atomic_load(&g_releases) == 3);
    // A card decode finishing after hide must be discarded instead of repopulating the cache.
    uint8_t *late_px = calloc(80u * 60u, 4u);
    assert(late_px != NULL);
    commit_ready_thumb(tc, late_key, 1u, 0, 80, 60, late_px);
    wait_thumbs_idle(tc);
    assert(cached_bytes(tc) == kept_bytes);
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)p, strlen(p), 320, 320, 0, 2.0f) == mini);
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_CONTACT, (const uint8_t *)"1", 1, 336, 336, 0, 2.0f) == contact);
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_CARD, (const uint8_t *)p, strlen(p), 160 * 16, 100 * 16, 128, 2.0f) == 0);
    wait_thumbs_idle(tc);
    card = switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_CARD, (const uint8_t *)p, strlen(p), 160 * 16, 100 * 16, 128, 2.0f);
    assert(handle_is(card, 320, 200) && texture_is(320, 200));
    assert(handle_is(resolve_preview(tc, p, 2.0f), 1536, 768) && texture_is(800, 400));
    switchblade_thumbs_destroy(tc);

    // Headless decodes synchronously, reports the same sizes and ignores hide.
    tc = switchblade_thumbs_create(1, true);
    assert(tc != NULL);
    h = resolve_preview(tc, p, 2.0f);
    assert(handle_is(h, 1536, 768) && texture_is(800, 400));
    switchblade_thumbs_release_previews(tc);
    assert(cached_bytes(tc) == 800u * 400u * 4u);

    // EXIF orientation 6 rotates before sizing.
    NSString *jpg = [dir stringByAppendingPathComponent:@"rotated.tiff"];
    write_sized_image(jpg, 1200, 600, 6);
    assert(handle_is(resolve_preview(tc, jpg.fileSystemRepresentation, 2.0f), 600, 1200) && texture_is(200, 400));
    switchblade_thumbs_destroy(tc);
}

static void test_byte_budget(void) {
    setenv("SWITCHBLADE_DEMO", "1", 1);
    SwitchbladeThumbCache *tc = switchblade_thumbs_create(1, false);
    assert(tc != NULL);
    uint8_t *px = calloc(1536u * 1536u, 4u); // 9 MiB
    assert(px != NULL);
    ThumbDims d = { .w = 1536, .h = 1536, .logical_w = 1536, .logical_h = 1536 };
    atomic_store(&g_releases, 0);
    assert(upload_into_cache(tc, 1, 1, 0, d, px) == 1u);
    assert(upload_into_cache(tc, 2, 2, 0, d, px) == 2u);
    tc->slots[0].use.lru = ++tc->lru_clock;
    assert(upload_into_cache(tc, 3, 3, 0, d, px) == 2u);
    assert(atomic_load(&g_releases) == 1 && tc->slots[0].key == 1 && tc->slots[1].key == 3);
    assert(cached_bytes(tc) <= SB_TCACHE_BUDGET_BYTES);
    free(px);
    switchblade_thumbs_destroy(tc);
}

static NSData *make_large_png(void) {
    // 1400x1400 pseudo-random RGB (opaque alpha) compresses to > 5 MiB as a real PNG.
    const size_t w = 1400u, h = 1400u;
    NSMutableData *raw = [NSMutableData dataWithLength:w * h * 4u];
    uint32_t *px = (uint32_t *)raw.mutableBytes;
    uint32_t st = 0x12345678u;
    for (size_t i = 0; i < w * h; i++) {
        st ^= st << 13; st ^= st >> 17; st ^= st << 5;
        px[i] = st | 0xFF000000u;
    }
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGDataProviderRef prov = CGDataProviderCreateWithCFData((__bridge CFDataRef)raw);
    CGBitmapInfo info = (CGBitmapInfo)kCGImageAlphaLast | (CGBitmapInfo)kCGBitmapByteOrder32Big;
    CGImageRef cg = CGImageCreate(w, h, 8, 32, w * 4u, cs, info, prov, NULL, false, kCGRenderingIntentDefault);
    assert(cg != NULL);
    NSMutableData *out = [NSMutableData data];
    CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)out, CFSTR("public.png"), 1, NULL);
    assert(dst != NULL);
    CGImageDestinationAddImage(dst, cg, NULL);
    assert(CGImageDestinationFinalize(dst));
    CFRelease(dst);
    CGImageRelease(cg);
    CGDataProviderRelease(prov);
    CGColorSpaceRelease(cs);
    assert(out.length >= 5u * 1024u * 1024u);
    return out;
}

static void test_encrypted_clip_blobs(NSString *dir) {
    setenv("SWITCHBLADE_DEMO", "1", 1);
    NSString *clip_dir = [dir stringByAppendingPathComponent:@"clip-images"];
    assert([NSFileManager.defaultManager createDirectoryAtPath:clip_dir withIntermediateDirectories:YES attributes:nil error:nil]);
    sb_clip_blob_clear();
    sb_clip_blob_set_capture(true);

    const uint8_t enc_stub[16] = { 'S', 'B', 'C', 'E', '1', 0, 2, 0, 1, 2, 3, 4, 5, 6, 7, 8 };
    NSData *enc_data = [NSData dataWithBytes:enc_stub length:sizeof(enc_stub)];
    NSData *large_png = make_large_png();

    SwitchbladeThumbCache *tc = switchblade_thumbs_create(1, false);
    assert(tc != NULL);

    // 1. An unstaged encrypted clip image is not passed to ImageIO, is not permanently
    //    negative-cached, and decodes immediately once staged (even inside the retry cooldown).
    NSString *one = [clip_dir stringByAppendingPathComponent:@"clip-one.png"];
    assert([enc_data writeToFile:one atomically:YES]);
    const char *op = one.fileSystemRepresentation;
    atomic_store(&g_img_src_calls, 0);
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)op, strlen(op), 320, 320, 0, 2.0f) == 0);
    wait_thumbs_idle(tc);
    assert(atomic_load(&g_img_src_calls) == 0);
    pthread_mutex_lock(&tc->mu);
    assert(tc->failed_count == 1u && tc->failed[0].retry_after_ns != 0uLL && tc->failed[0].blob_seq == 0uLL);
    pthread_mutex_unlock(&tc->mu);

    // Stage and immediately remove after resolve queues: snapshot keeps the decode alive.
    assert(sb_clip_blob_put(op, strlen(op), (const uint8_t *)large_png.bytes, large_png.length));
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)op, strlen(op), 320, 320, 0, 2.0f) == 0);
    assert(sb_clip_blob_remove(op, strlen(op)));
    wait_thumbs_idle(tc);
    uint64_t one_slot = switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)op, strlen(op), 320, 320, 0, 2.0f);
    assert((one_slot & 0xFFFFFFFFuLL) != 0uLL);
    assert(atomic_load(&g_img_src_calls) == 0);

    // 2. A full page of ten >= 5 MiB encrypted screenshots (10 row icons + 1 selected preview)
    //    stages and resolves with zero blank tiles, and stays readable after hiding previews (#1824).
    NSMutableArray<NSString *> *paths = [NSMutableArray arrayWithCapacity:10];
    for (int i = 0; i < 10; i++) {
        NSString *p = [clip_dir stringByAppendingPathComponent:[NSString stringWithFormat:@"clip-%02d.png", i]];
        assert([enc_data writeToFile:p atomically:YES]);
        const char *fs = p.fileSystemRepresentation;
        assert(sb_clip_blob_put(fs, strlen(fs), (const uint8_t *)large_png.bytes, large_png.length));
        [paths addObject:p];
    }
    for (NSString *p in paths) {
        const char *fs = p.fileSystemRepresentation;
        (void)switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)fs, strlen(fs), 320, 320, 0, 2.0f);
    }
    const char *sel = paths[0].fileSystemRepresentation;
    (void)switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)sel, strlen(sel), 420 * 16, 220 * 16, 160, 2.0f);
    wait_thumbs_idle(tc);
    for (NSString *p in paths) {
        const char *fs = p.fileSystemRepresentation;
        uint64_t h = switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)fs, strlen(fs), 320, 320, 0, 2.0f);
        assert((h & 0xFFFFFFFFuLL) != 0uLL);
    }
    assert((switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)sel, strlen(sel), 420 * 16, 220 * 16, 160, 2.0f) & 0xFFFFFFFFuLL) != 0uLL);

    // Reopen after hide: preview re-decodes cleanly and all 10 row icons remain warm.
    switchblade_thumbs_release_previews(tc);
    assert((resolve_preview(tc, sel, 2.0f) & 0xFFFFFFFFuLL) != 0uLL);
    assert(atomic_load(&g_img_src_calls) == 0);

    // 3. Zero-copy NSData sharing across two retained readers and safe wrap failure path.
    {
        uint64_t s1 = 0u, s2 = 0u;
        NSData *a = sb_clip_blob_retain_data((const uint8_t *)sel, strlen(sel), &s1);
        NSData *b = sb_clip_blob_retain_data((const uint8_t *)sel, strlen(sel), &s2);
        assert(a != nil && b != nil && a.bytes == b.bytes && s1 != 0u && s1 == s2);
        assert(sb_clip_blob_remove(sel, strlen(sel)));
        assert(a.length == large_png.length && memcmp(a.bytes, large_png.bytes, 64) == 0);
        assert(sb_clip_blob_wrap_ref(NULL, NULL, 0u) == nil);
    }

    // 4. Pending retained blob bytes stay bounded by THUMB_PENDING_BLOB_MAX_BYTES without
    //    marking deferred jobs failed, and hide-during-decode releases pending bytes cleanly.
    sb_clip_blob_clear();
    const size_t max_item = SB_CLIP_BLOB_MAX_ITEM_BYTES;
    NSMutableData *padded = [NSMutableData dataWithLength:max_item];
    memcpy(padded.mutableBytes, large_png.bytes, large_png.length);
    dispatch_suspend(tc->q);
    for (int i = 0; i < 6; i++) {
        NSString *p = [clip_dir stringByAppendingPathComponent:[NSString stringWithFormat:@"cap-%d.png", i]];
        const char *fs = p.fileSystemRepresentation;
        assert(sb_clip_blob_put(fs, strlen(fs), (const uint8_t *)padded.bytes, padded.length));
        assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)fs, strlen(fs), 420 * 16, 220 * 16, 160, 2.0f) == 0);
    }
    NSString *over = [clip_dir stringByAppendingPathComponent:@"cap-over.png"];
    const char *ofs = over.fileSystemRepresentation;
    assert(sb_clip_blob_put_persisted(ofs, strlen(ofs), (const uint8_t *)large_png.bytes, large_png.length));
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)ofs, strlen(ofs), 320, 320, 0, 2.0f) == 0);
    pthread_mutex_lock(&tc->mu);
    assert(tc->pending_blob_bytes == THUMB_PENDING_BLOB_MAX_BYTES);
    assert(tc->inflight_count == 6u);
    assert(tc->failed_count == 0u);
    assert(tc->blob_budget_deferred);
    pthread_mutex_unlock(&tc->mu);

    // Cancel all 6 queued previews via hide while they are still queued, then drain.
    switchblade_thumbs_release_previews(tc);
    dispatch_resume(tc->q);
    dispatch_sync(tc->q, ^{});
    pthread_mutex_lock(&tc->mu);
    assert(tc->pending_blob_bytes == 0u);
    assert(tc->inflight_count == 0u);
    assert(tc->failed_count == 0u);
    assert(!tc->blob_budget_deferred);
    pthread_mutex_unlock(&tc->mu);

    // Deferred job now retries and decodes cleanly; trimming after enqueue keeps it alive.
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)ofs, strlen(ofs), 320, 320, 0, 2.0f) == 0);
    assert(sb_clip_blob_trim_persisted() == 1u);
    wait_thumbs_idle(tc);
    assert((switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)ofs, strlen(ofs), 320, 320, 0, 2.0f) & 0xFFFFFFFFuLL) != 0uLL);
    pthread_mutex_lock(&tc->mu);
    assert(tc->pending_blob_bytes == 0u);
    pthread_mutex_unlock(&tc->mu);

    switchblade_thumbs_destroy(tc);
    sb_clip_blob_clear();
    sb_clip_blob_set_capture(false);
}

static void test_favicon_host_sanitization(NSString *home) {
    // Valid ASCII and IDN hosts convert to exact lowercase ASCII / Punycode A-labels.
    NSDictionary<NSString *, NSString *> *valid = @{
        @"example.com": @"example.com",
        @"Example.COM": @"example.com",
        @"xn--bcher-kva.example": @"xn--bcher-kva.example",
        @"bücher.example": @"xn--bcher-kva.example",
        @"BÜCHER.EXAMPLE": @"xn--bcher-kva.example",
        @"пример.example.com": @"xn--e1afmkfd.example.com",
        @"xn--e1afmkfd.xn--p1ai": @"xn--e1afmkfd.xn--p1ai",
        @"пример.рф": @"xn--e1afmkfd.xn--p1ai",
    };
    for (NSString *in_host in valid) {
        NSString *got = favicon_sanitize_host(in_host);
        assert([got isEqualToString:valid[in_host]]);
    }

    // Invalid hosts, underscores, placeholders, and private suffixes are rejected, never stripped.
    NSArray<NSString *> *invalid = @[
        @"", @"localhost", @"my_team.example.com", @"{query}.example.com",
        @"bücher_1.example", @"a\u00a0b.example", @"example.xn--", @"example.xn---a",
        @"example.xn--a-", @"-bad.example.com", @"bad-.example.com", @"a..b.com",
        @".example.com", @"example.com.", @"user@example.com", @"example.com/path",
        @"example.com:8080", @"../etc/passwd", @"a%20b.example.com",
        @"127.0.0.1", @"[::1]", @"foo.local", @"foo.ts.net",
    ];
    for (NSString *bad in invalid) {
        assert(favicon_sanitize_host(bad) == nil);
    }

    // End-to-end cache resolve: IDN fetches its Punycode host; '_' and '{query}' send nothing.
    NSString *sub = [home stringByAppendingPathComponent:@"fav-idn"];
    setenv("SWITCHBLADE_HOME", sub.fileSystemRepresentation, 1);
    unsetenv("SWITCHBLADE_DEMO");
    SwitchbladeThumbCache *tc = switchblade_thumbs_create(1, false);
    assert(tc != NULL);
    [tc->favicon_sess invalidateAndCancel];
    NSOperationQueue *oq = [NSOperationQueue new];
    oq.maxConcurrentOperationCount = 1;
    oq.underlyingQueue = tc->q;
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.protocolClasses = @[ FakeFaviconProtocol.class ];
    tc->favicon_sess = [NSURLSession sessionWithConfiguration:cfg delegate:nil delegateQueue:oq];

    atomic_store(&g_online, true);
    atomic_store(&g_requests, 0);
    (void)take_last_request_url();

    const char *idn = "bücher.example";
    (void)switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_FAVICON, (const uint8_t *)idn, strlen(idn), 320, 320, 0, 2.0f);
    wait_thumbs_idle(tc);
    assert(atomic_load(&g_requests) == 1);
    assert([take_last_request_url() isEqualToString:@"https://icons.duckduckgo.com/ip3/xn--bcher-kva.example.ico"]);
    assert((switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_FAVICON, (const uint8_t *)idn, strlen(idn), 320, 320, 0, 2.0f) & 0xFFFFFFFFuLL) != 0);

    const char *blocked[] = { "my_team.example.com", "{query}.example.com" };
    for (size_t i = 0; i < 2; i++) {
        atomic_store(&g_requests, 0);
        (void)take_last_request_url();
        (void)switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_FAVICON, (const uint8_t *)blocked[i], strlen(blocked[i]), 320, 320, 0, 2.0f);
        wait_thumbs_idle(tc);
        assert(atomic_load(&g_requests) == 0);
        assert(take_last_request_url() == nil);
    }

    switchblade_thumbs_destroy(tc);
}

static void test_thumb_peek(NSString *dir) {
    setenv("SWITCHBLADE_DEMO", "1", 1);
    NSString *clip_dir = [dir stringByAppendingPathComponent:@"peek/clip-images"];
    assert([NSFileManager.defaultManager createDirectoryAtPath:clip_dir withIntermediateDirectories:YES attributes:nil error:nil]);
    NSString *png_path = [clip_dir stringByAppendingPathComponent:@"src.png"];
    write_solid_png(png_path, 40, 120, 220, YES);
    NSData *png = [NSData dataWithContentsOfFile:png_path];
    assert(png.length > 0);
    const uint8_t enc_stub[16] = { 'S', 'B', 'C', 'E', '1', 0, 2, 0, 9, 8, 7, 6, 5, 4, 3, 2 };
    NSData *enc_data = [NSData dataWithBytes:enc_stub length:sizeof(enc_stub)];
    NSString *enc_path = [clip_dir stringByAppendingPathComponent:@"clip-peek.png"];
    assert([enc_data writeToFile:enc_path atomically:YES]);
    const char *ep = enc_path.fileSystemRepresentation;
    const size_t elen = strlen(ep);
    const uint64_t mini_peek = SWITCHBLADE_THUMB_MINI | SWITCHBLADE_THUMB_PEEK;
    const uint64_t prev_peek = SWITCHBLADE_THUMB_PREVIEW | SWITCHBLADE_THUMB_PEEK;
    const uint64_t pw = 420u * 16u, ph = 192u * 16u, prad = 160u;

    sb_clip_blob_clear();
    sb_clip_blob_set_capture(true);

    // 1. Headless peek miss does not decode or upload.
    SwitchbladeThumbCache *htc = switchblade_thumbs_create(1, true);
    assert(htc != NULL);
    atomic_store(&g_uploads, 0);
    atomic_store(&g_img_src_calls, 0);
    const char *sp = png_path.fileSystemRepresentation;
    assert(switchblade_thumbs_resolve(htc, mini_peek, (const uint8_t *)sp, strlen(sp), 352, 352, 80, 2.0f) == 0);
    assert(atomic_load(&g_uploads) == 0 && atomic_load(&g_img_src_calls) == 0);
    switchblade_thumbs_destroy(htc);

    // 2. Async peek miss (and unknown kind) never enqueues, decodes, or marks failed.
    SwitchbladeThumbCache *tc = switchblade_thumbs_create(1, false);
    assert(tc != NULL);
    atomic_store(&g_uploads, 0);
    atomic_store(&g_img_src_calls, 0);
    assert(switchblade_thumbs_resolve(tc, mini_peek, (const uint8_t *)ep, elen, 352, 352, 80, 2.0f) == 0);
    assert(switchblade_thumbs_resolve(tc, 99u | SWITCHBLADE_THUMB_PEEK, (const uint8_t *)ep, elen, 352, 352, 80, 2.0f) == 0);
    pthread_mutex_lock(&tc->mu);
    assert(tc->inflight_count == 0u && tc->failed_count == 0u && tc->ready_count == 0u);
    pthread_mutex_unlock(&tc->mu);

    // 3. In-flight decode WITHOUT a retained blob (blob_seq == 0) still peeks as 0.
    dispatch_suspend(tc->q);
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)ep, elen, 352, 352, 80, 2.0f) == 0);
    assert(switchblade_thumbs_resolve(tc, mini_peek, (const uint8_t *)ep, elen, 352, 352, 80, 2.0f) == 0);
    dispatch_resume(tc->q);
    wait_thumbs_idle(tc);

    // 4. In-flight decode WITH a retained blob peeks as non-zero (slot 0) even after blob eviction,
    //    stays non-zero while sitting in ready[] before sync, and returns the exact handle after sync.
    assert(sb_clip_blob_put_persisted(ep, elen, (const uint8_t *)png.bytes, png.length));
    dispatch_suspend(tc->q);
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)ep, elen, 352, 352, 80, 2.0f) == 0);
    assert(sb_clip_blob_remove(ep, elen));
    uint64_t inflight_peek = switchblade_thumbs_resolve(tc, mini_peek, (const uint8_t *)ep, elen, 352, 352, 80, 2.0f);
    assert(inflight_peek == THUMB_PEEK_INFLIGHT_BLOB && (inflight_peek & 0xFFFFFFFFuLL) == 0uLL);
    dispatch_resume(tc->q);
    dispatch_sync(tc->q, ^{});
    assert(switchblade_thumbs_resolve(tc, mini_peek, (const uint8_t *)ep, elen, 352, 352, 80, 2.0f) == THUMB_PEEK_INFLIGHT_BLOB);
    switchblade_thumbs_sync(tc);
    uint64_t mini_hit = switchblade_thumbs_resolve(tc, mini_peek, (const uint8_t *)ep, elen, 352, 352, 80, 2.0f);
    assert((mini_hit & 0xFFFFFFFFuLL) != 0uLL);
    assert(mini_hit == switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)ep, elen, 352, 352, 80, 2.0f));
    assert(atomic_load(&g_uploads) == 1 && atomic_load(&g_img_src_calls) == 0);

    // 5. Preview is distinct from mini; hide cancels an in-flight preview's peek; scale/size/radius differ.
    assert(switchblade_thumbs_resolve(tc, prev_peek, (const uint8_t *)ep, elen, pw, ph, prad, 2.0f) == 0);
    assert(sb_clip_blob_put_persisted(ep, elen, (const uint8_t *)png.bytes, png.length));
    dispatch_suspend(tc->q);
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)ep, elen, pw, ph, prad, 2.0f) == 0);
    assert(switchblade_thumbs_resolve(tc, prev_peek, (const uint8_t *)ep, elen, pw, ph, prad, 2.0f) == THUMB_PEEK_INFLIGHT_BLOB);
    switchblade_thumbs_release_previews(tc);
    assert(switchblade_thumbs_resolve(tc, prev_peek, (const uint8_t *)ep, elen, pw, ph, prad, 2.0f) == 0);
    dispatch_resume(tc->q);
    dispatch_sync(tc->q, ^{});

    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_PREVIEW, (const uint8_t *)ep, elen, pw, ph, prad, 2.0f) == 0);
    wait_thumbs_idle(tc);
    uint64_t prev_hit = switchblade_thumbs_resolve(tc, prev_peek, (const uint8_t *)ep, elen, pw, ph, prad, 2.0f);
    assert((prev_hit & 0xFFFFFFFFuLL) != 0uLL && prev_hit != mini_hit);
    assert(switchblade_thumbs_resolve(tc, prev_peek, (const uint8_t *)ep, elen, pw, ph, prad, 3.0f) == 0);
    assert(switchblade_thumbs_resolve(tc, prev_peek, (const uint8_t *)ep, elen, pw, ph, 80u, 2.0f) == 0);
    assert(switchblade_thumbs_resolve(tc, prev_peek, (const uint8_t *)ep, elen, 300u * 16u, ph, prad, 2.0f) == 0);
    pthread_mutex_lock(&tc->mu);
    assert(tc->inflight_count == 0u);
    pthread_mutex_unlock(&tc->mu);

    // 6. Stale file: peek evicts the stale slot and returns 0 without queuing, so the immediately
    //    following resolve in the same frame does not return the stale slot inside the stat cooldown.
    const uint8_t enc_stub2[20] = { 'S', 'B', 'C', 'E', '1', 0, 2, 0, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2 };
    assert([[NSData dataWithBytes:enc_stub2 length:sizeof(enc_stub2)] writeToFile:enc_path atomically:YES]);
    atomic_fetch_add(&g_fake_now_ns, THUMB_STAT_COOLDOWN_NS + 1000000uLL);
    assert(switchblade_thumbs_resolve(tc, mini_peek, (const uint8_t *)ep, elen, 352, 352, 80, 2.0f) == 0);
    pthread_mutex_lock(&tc->mu);
    assert(tc->inflight_count == 0u && tc->failed_count == 0u);
    pthread_mutex_unlock(&tc->mu);
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)ep, elen, 352, 352, 80, 2.0f) == 0);
    wait_thumbs_idle(tc);
    assert((switchblade_thumbs_resolve(tc, mini_peek, (const uint8_t *)ep, elen, 352, 352, 80, 2.0f) & 0xFFFFFFFFuLL) != 0uLL);

    // 7. Failed decode of corrupt staged bytes: peek returns 0 without queuing; re-staging valid bytes recovers.
    NSString *bad_path = [clip_dir stringByAppendingPathComponent:@"clip-bad.png"];
    assert([enc_data writeToFile:bad_path atomically:YES]);
    const char *bp = bad_path.fileSystemRepresentation;
    const size_t blen = strlen(bp);
    const uint8_t junk[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
    assert(sb_clip_blob_put_persisted(bp, blen, junk, sizeof(junk)));
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)bp, blen, 352, 352, 80, 2.0f) == 0);
    wait_thumbs_idle(tc);
    assert(switchblade_thumbs_resolve(tc, mini_peek, (const uint8_t *)bp, blen, 352, 352, 80, 2.0f) == 0);
    pthread_mutex_lock(&tc->mu);
    assert(tc->inflight_count == 0u && tc->failed_count == 1u);
    pthread_mutex_unlock(&tc->mu);
    assert(sb_clip_blob_put_persisted(bp, blen, (const uint8_t *)png.bytes, png.length));
    assert(switchblade_thumbs_resolve(tc, SWITCHBLADE_THUMB_MINI, (const uint8_t *)bp, blen, 352, 352, 80, 2.0f) == 0);
    wait_thumbs_idle(tc);
    assert((switchblade_thumbs_resolve(tc, mini_peek, (const uint8_t *)bp, blen, 352, 352, 80, 2.0f) & 0xFFFFFFFFuLL) != 0uLL);

    switchblade_thumbs_destroy(tc);
    sb_clip_blob_clear();
    sb_clip_blob_set_capture(false);
}

int main(void) {
    @autoreleasepool {
        char tmpl[] = "/private/tmp/sb_thumb_mac_test.XXXXXX";
        char *base = mkdtemp(tmpl);
        assert(base != NULL);
        NSString *dir = @(base);
        test_favicon_retry(dir);
        test_favicon_host_sanitization(dir);
        test_edited_file_refreshes(dir);
        test_preview_sizing_and_hide(dir);
        test_byte_budget();
        test_encrypted_clip_blobs(dir);
        test_thumb_peek(dir);
        {
            NSString *cloud = [dir stringByAppendingPathComponent:@"cloud.png"];
            write_solid_png(cloud, 10, 20, 30, YES);
            const char *cp = cloud.fileSystemRepresentation;
            uint16_t ow = 0, oh = 0;
            int orig = getiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD);
            assert(setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD,
                                  IOPOL_MATERIALIZE_DATALESS_FILES_ON) == 0);
            atomic_store(&g_img_src_calls, 0);
            atomic_store(&g_fake_dataless, true);
            assert(decode_thumb_straight_rgba(SWITCHBLADE_THUMB_CARD, (const uint8_t *)cp, strlen(cp),
                                              32, 32, 0, 1.0f, &ow, &oh) == NULL);
            assert(atomic_load(&g_img_src_calls) == 0);
            assert(getiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD) ==
                   IOPOL_MATERIALIZE_DATALESS_FILES_ON);

            atomic_store(&g_fake_dataless, false);
            atomic_store(&g_img_src_policy, -1);
            uint8_t *rgba = decode_thumb_straight_rgba(SWITCHBLADE_THUMB_CARD, (const uint8_t *)cp, strlen(cp),
                                                       32, 32, 0, 1.0f, &ow, &oh);
            assert(rgba != NULL);
            free(rgba);
            assert(atomic_load(&g_img_src_calls) == 1);
            assert(atomic_load(&g_img_src_policy) == IOPOL_MATERIALIZE_DATALESS_FILES_OFF);
            assert(getiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD) ==
                   IOPOL_MATERIALIZE_DATALESS_FILES_ON);
            assert(setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD, orig) == 0);
        }
        [NSFileManager.defaultManager removeItemAtPath:dir error:nil];
        printf("thumb_mac_test: OK\n");
    }
    return 0;
}
