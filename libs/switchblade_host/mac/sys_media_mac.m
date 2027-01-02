// Quick Look, NSColorSampler eyedropper, clipboard image bomb-safe probe/PNG capture & Vision OCR
// (libs/switchblade_host/mac/sys_media_mac.m).
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#import <Cocoa/Cocoa.h>
#import <ImageIO/ImageIO.h>
#import <Quartz/Quartz.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <Vision/Vision.h>
#include <CommonCrypto/CommonDigest.h>
#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <malloc/malloc.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "switchblade_internal.h"
#include "clip_blob_mem_mac.h"
#include "switchblade_mac_util.h"
#import "screenshot_search.h"
#import "screen_capture_mac.h"

@interface Gui2QLItem : NSObject <QLPreviewItem>
@property (nonatomic, strong) NSURL *previewItemURL;
@end
@implementation Gui2QLItem
@end

@interface Gui2QLController : NSObject <QLPreviewPanelDataSource, QLPreviewPanelDelegate>
@property (nonatomic, strong) Gui2QLItem *item;
@property (nonatomic, assign) void *closeCtx;
@property (nonatomic, assign) Gui2QuickLookCloseCb onClose;
@property (nonatomic, weak) QLPreviewPanel *observedPanel;
@end

@implementation Gui2QLController
- (void)fireClose {
    Gui2QuickLookCloseCb cb = self.onClose;
    void *ctx = self.closeCtx;
    if (cb) cb(ctx);
}
- (void)onPanelClose:(NSNotification *)n {
    (void)n;
    [self fireClose];
}
- (NSInteger)numberOfPreviewItemsInPreviewPanel:(QLPreviewPanel *)panel {
    (void)panel;
    return self.item ? 1 : 0;
}
- (id<QLPreviewItem>)previewPanel:(QLPreviewPanel *)panel previewItemAtIndex:(NSInteger)index {
    (void)panel; (void)index;
    return self.item;
}
- (BOOL)previewPanel:(QLPreviewPanel *)panel handleEvent:(NSEvent *)event {
    if (event.type == NSEventTypeKeyDown) {
        NSEventModifierFlags flags = event.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask;
        NSString *chars = event.charactersIgnoringModifiers.lowercaseString;
        if ((flags == NSEventModifierFlagCommand && [chars isEqualToString:@"y"]) ||
            (flags == 0 && event.keyCode == 49)) {
            [panel orderOut:nil];
            [self fireClose];
            return YES;
        }
    }
    return NO;
}
@end

static Gui2QLController *g_ql_ctrl = nil;

bool gui2_sys_quicklook_visible(void) {
    return [QLPreviewPanel sharedPreviewPanelExists] && [[QLPreviewPanel sharedPreviewPanel] isVisible];
}

void gui2_sys_quicklook_close(void) {
    if ([QLPreviewPanel sharedPreviewPanelExists]) {
        QLPreviewPanel *panel = [QLPreviewPanel sharedPreviewPanel];
        if (panel.isVisible) {
            [panel orderOut:nil];
            if (g_ql_ctrl) [g_ql_ctrl fireClose];
        }
    }
}

// Opens (or toggles closed) Quick Look above Switchblade's status-level panel; on_close(ctx) runs on the main
// thread when the panel closes so the shell can hand key focus back to Switchblade.
uint64_t gui2_sys_quicklook(const uint8_t *path, uint64_t path_len, bool headless, void *ctx, Gui2QuickLookCloseCb on_close) {
    if (headless || !path || path_len == 0) return 0;
    @autoreleasepool {
        NSString *pstr = g2_ns_from_utf8(path, path_len);
        if (!pstr || ![[NSFileManager defaultManager] fileExistsAtPath:pstr]) return 0;
        NSURL *url = [NSURL fileURLWithPath:pstr];
        QLPreviewPanel *panel = [QLPreviewPanel sharedPreviewPanel];
        if (!g_ql_ctrl) g_ql_ctrl = [[Gui2QLController alloc] init];
        g_ql_ctrl.closeCtx = ctx;
        g_ql_ctrl.onClose = on_close;
        if (panel.isVisible && g_ql_ctrl.item && [g_ql_ctrl.item.previewItemURL isEqual:url]) {
            // orderOut posts no will-close notification, so refocus Switchblade directly.
            [panel orderOut:nil];
            [g_ql_ctrl fireClose];
            return 1;
        }
        if (g_ql_ctrl.observedPanel != panel) {
            NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
            if (g_ql_ctrl.observedPanel) {
                [nc removeObserver:g_ql_ctrl name:NSWindowWillCloseNotification object:g_ql_ctrl.observedPanel];
            }
            [nc addObserver:g_ql_ctrl selector:@selector(onPanelClose:) name:NSWindowWillCloseNotification object:panel];
            g_ql_ctrl.observedPanel = panel;
        }
        Gui2QLItem *it = [[Gui2QLItem alloc] init];
        it.previewItemURL = url;
        g_ql_ctrl.item = it;
        panel.dataSource = g_ql_ctrl;
        panel.delegate = g_ql_ctrl;
        panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
        panel.hidesOnDeactivate = NO;
        [panel reloadData];
        // Quick Look is an ordinary panel: it only takes Space, ⌘Y and Esc once Switchblade is the
        // active app, which the non-activating launcher panel no longer makes it.
        [NSApp activateIgnoringOtherApps:YES];
        [panel makeKeyAndOrderFront:nil];
        // QLPreviewPanel resets its own level inside makeKeyAndOrderFront:; assert above Switchblade both now and next tick.
        panel.level = NSStatusWindowLevel + 2;
        [panel orderFrontRegardless];
        dispatch_async(dispatch_get_main_queue(), ^{
            if (panel.isVisible) {
                panel.level = NSStatusWindowLevel + 2;
                [panel orderFrontRegardless];
            }
        });
        return 1;
    }
}

uint64_t gui2_sys_pick_color(void *ctx, Gui2ColorPickCb cb, bool headless) {
    if (headless) {
        if (cb) cb(ctx, true, 0x2Eu, 0x34u, 0x40u);
        return 1;
    }
    @autoreleasepool {
        NSColorSampler *sampler = [[NSColorSampler alloc] init];
        [sampler showSamplerWithSelectionHandler:^(NSColor * _Nullable selectedColor) {
            if (!cb) return;
            uint8_t r = 0, g = 0, b = 0;
            if (selectedColor && g2_nscolor_to_srgb_u8(selectedColor, &r, &g, &b)) {
                cb(ctx, true, r, g, b);
            } else {
                cb(ctx, false, 0, 0, 0);
            }
        }];
        return 1;
    }
}

#define CLIP_IMG_MAX_COMPRESSED_BYTES (16u * 1024u * 1024u)
#define CLIP_IMG_MAX_SIDE_PX          8192uLL
#define CLIP_IMG_MAX_TOTAL_PX         33554432uLL // 33,554,432 px = 128 MiB RGBA decode cap

// Inspects image header metadata via ImageIO without decoding pixel buffers, rejecting corrupt or
// decompression-bomb images (> 8192 px on either side or > 33,554,432 total pixels).
static bool sys_probe_safe_image_dims(NSData *data, NSInteger *out_w, NSInteger *out_h, bool *out_is_png) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_is_png) *out_is_png = false;
    if (!data || data.length == 0 || data.length > CLIP_IMG_MAX_COMPRESSED_BYTES) return false;

    NSDictionary *opts = @{ (__bridge NSString *)kCGImageSourceShouldCache: @NO };
    CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, (__bridge CFDictionaryRef)opts);
    if (!src) return false;
    if (CGImageSourceGetCount(src) == 0) {
        CFRelease(src);
        return false;
    }
    CFStringRef uti = CGImageSourceGetType(src);
    bool is_png = (uti != NULL &&
                   CFStringCompare(uti, (__bridge CFStringRef)UTTypePNG.identifier, 0) == kCFCompareEqualTo);
    CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
    CFRelease(src);
    if (!props) return false;

    int64_t w = 0, h = 0;
    CFTypeRef w_ref = CFDictionaryGetValue(props, kCGImagePropertyPixelWidth);
    CFTypeRef h_ref = CFDictionaryGetValue(props, kCGImagePropertyPixelHeight);
    bool got_w = (w_ref && CFGetTypeID(w_ref) == CFNumberGetTypeID() &&
                  CFNumberGetValue((CFNumberRef)w_ref, kCFNumberSInt64Type, &w));
    bool got_h = (h_ref && CFGetTypeID(h_ref) == CFNumberGetTypeID() &&
                  CFNumberGetValue((CFNumberRef)h_ref, kCFNumberSInt64Type, &h));
    CFRelease(props);
    if (!got_w || !got_h || w <= 0 || h <= 0) return false;
    if ((uint64_t)w > CLIP_IMG_MAX_SIDE_PX ||
        (uint64_t)h > CLIP_IMG_MAX_SIDE_PX ||
        (uint64_t)w * (uint64_t)h > CLIP_IMG_MAX_TOTAL_PX) {
        return false;
    }
    if (out_w) *out_w = (NSInteger)w;
    if (out_h) *out_h = (NSInteger)h;
    if (out_is_png) *out_is_png = is_png;
    return true;
}

static int sys_image_source_orientation(CGImageSourceRef src, CFDictionaryRef opts) {
    CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(src, 0, opts);
    if (!props) return 1;
    CFTypeRef ref = CFDictionaryGetValue(props, kCGImagePropertyOrientation);
    if (!ref) {
        CFTypeRef tiff = CFDictionaryGetValue(props, kCGImagePropertyTIFFDictionary);
        if (tiff && CFGetTypeID(tiff) == CFDictionaryGetTypeID()) {
            ref = CFDictionaryGetValue((CFDictionaryRef)tiff, kCGImagePropertyTIFFOrientation);
        }
    }
    int orient = 1;
    if (ref && CFGetTypeID(ref) == CFNumberGetTypeID()) {
        int val = 1;
        if (CFNumberGetValue((CFNumberRef)ref, kCFNumberIntType, &val) && val >= 1 && val <= 8) {
            orient = val;
        }
    }
    CFRelease(props);
    return orient;
}

static NSData *sys_encode_first_frame_png(NSData *src_data, NSInteger *out_w, NSInteger *out_h) {
    if (!src_data || src_data.length == 0) return nil;
    NSDictionary *opts = @{ (__bridge NSString *)kCGImageSourceShouldCache: @NO };
    CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)src_data, (__bridge CFDictionaryRef)opts);
    if (!src) return nil;
    // Bake EXIF/TIFF orientations 2-8 into the decoded pixels so the stored PNG stays upright in
    // history and on re-copy; decode orientation 1 directly to keep existing output unchanged.
    int orient = sys_image_source_orientation(src, (__bridge CFDictionaryRef)opts);
    CGImageRef cg = NULL;
    if (orient >= 2 && orient <= 8) {
        NSDictionary *thumb_opts = @{
            (__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
            (__bridge NSString *)kCGImageSourceCreateThumbnailWithTransform: @YES,
            (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize: @(CLIP_IMG_MAX_SIDE_PX),
            (__bridge NSString *)kCGImageSourceShouldCache: @NO,
            (__bridge NSString *)kCGImageSourceShouldCacheImmediately: @NO,
        };
        cg = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)thumb_opts);
    } else {
        cg = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
    }
    CFRelease(src);
    if (!cg) return nil;
    size_t iw = CGImageGetWidth(cg);
    size_t ih = CGImageGetHeight(cg);
    if (iw == 0 || ih == 0 ||
        (uint64_t)iw > CLIP_IMG_MAX_SIDE_PX ||
        (uint64_t)ih > CLIP_IMG_MAX_SIDE_PX ||
        (uint64_t)iw * (uint64_t)ih > CLIP_IMG_MAX_TOTAL_PX) {
        CGImageRelease(cg);
        return nil;
    }
    NSData *png = g2_encode_cgimage(cg, (__bridge CFStringRef)UTTypePNG.identifier);
    CGImageRelease(cg);
    if (png.length == 0) return nil;
    if (out_w) *out_w = (NSInteger)iw;
    if (out_h) *out_h = (NSInteger)ih;
    return png;
}

uint64_t gui2_sys_save_pasteboard_image(
    NSPasteboard *pb,
    const uint8_t *dir,
    uint64_t dir_len,
    uint8_t *out_buf,
    uint64_t out_cap
) {
    if (!pb || !dir || dir_len == 0 || !out_buf || out_cap == 0) return 0;
    NSData *png_data = [pb dataForType:NSPasteboardTypePNG];
    NSData *tiff_data = png_data ? nil : [pb dataForType:NSPasteboardTypeTIFF];
    if (!png_data && !tiff_data) return 0;

    NSInteger pw = 0;
    NSInteger ph = 0;
    bool is_png = false;
    if (png_data) {
        if (!sys_probe_safe_image_dims(png_data, &pw, &ph, &is_png)) return 0;
        if (!is_png) png_data = sys_encode_first_frame_png(png_data, &pw, &ph);
    } else if (tiff_data) {
        if (!sys_probe_safe_image_dims(tiff_data, &pw, &ph, &is_png)) return 0;
        png_data = sys_encode_first_frame_png(tiff_data, &pw, &ph);
    }
    if (!png_data || png_data.length == 0 || png_data.length > CLIP_IMG_MAX_COMPRESSED_BYTES) return 0;
    if (pw <= 0 || ph <= 0) return 0;

    NSString *dir_str = g2_ns_from_utf8(dir, dir_len);
    if (dir_str.length == 0) return 0;

    // Content-addressed name: copying the same image again maps to the same file, so the history
    // dedupes it and moves it to the top instead of storing another copy.
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(png_data.bytes, (CC_LONG)png_data.length, digest);
    char hex[17];
    for (int i = 0; i < 8; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    NSString *full = [dir_str stringByAppendingPathComponent:[NSString stringWithFormat:@"clip-%s.png", hex]];
    const char *full_fs = full.fileSystemRepresentation;
    if (!full_fs) return 0;
    NSString *resp = [NSString stringWithFormat:@"%@\t%ld\t%ld", full, (long)pw, (long)ph];
    NSData *utf8 = [resp dataUsingEncoding:NSUTF8StringEncoding];
    if (!utf8 || utf8.length > out_cap) return 0;
    struct stat st;
    if (!(lstat(full_fs, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)) {
        if (!sb_clip_blob_save_or_write(full_fs, png_data.bytes, png_data.length)) return 0;
    }
    memcpy(out_buf, utf8.bytes, utf8.length);
    return (uint64_t)utf8.length;
}

uint64_t gui2_sys_write_pasteboard_image(const uint8_t *path, uint64_t path_len) {
    if (!path || path_len == 0) return 0;
    @autoreleasepool {
        NSString *pstr = g2_ns_from_utf8(path, path_len);
        if (!pstr) return 0;
        NSData *png = sb_clip_blob_copy_ns(pstr) ?: [NSData dataWithContentsOfFile:pstr];
        if (!sys_probe_safe_image_dims(png, NULL, NULL, NULL)) return 0;
        NSImage *img = [[NSImage alloc] initWithData:png];
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb setData:png forType:NSPasteboardTypePNG];
        if (img) {
            NSData *tiff = [img TIFFRepresentation];
            if (tiff) [pb setData:tiff forType:NSPasteboardTypeTIFF];
        }
        return 1;
    }
}

// -----------------------------------------------------------------------------
// Local Apple Vision OCR on clipboard images (serial utility queue, FIFO of "<path>\t<text>" records)
// -----------------------------------------------------------------------------

#define OCR_QUEUE_CAP 256u
#define OCR_TEXT_MAX 2048u

static G2TsvFifo g_ocr_fifo = G2_TSV_FIFO_INIT(OCR_QUEUE_CAP);
static _Atomic uint32_t g_ocr_pending = 0u;

static dispatch_queue_t ocr_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = g2_serial_queue("com.kitlangton.switchblade.ocr", QOS_CLASS_UTILITY);
    });
    return q;
}

// Tabs, newlines and control characters become single spaces; runs of spaces collapse; trimmed; cut on a
// composed-character boundary at OCR_TEXT_MAX UTF-16 units.
static NSString *ocr_sanitize(NSString *s) {
    if (!s || s.length == 0) return @"";
    NSUInteger n = s.length;
    unichar *in = malloc(n * sizeof(unichar));
    unichar *buf = malloc(n * sizeof(unichar));
    if (!in || !buf) { free(in); free(buf); return @""; }
    [s getCharacters:in range:NSMakeRange(0, n)];
    // Only C0/C1 controls and whitespace collapse; format characters like ZWJ stay so sequences survive.
    NSCharacterSet *ws = [NSCharacterSet whitespaceAndNewlineCharacterSet];
    NSUInteger o = 0;
    bool last_space = true;
    for (NSUInteger i = 0; i < n; i++) {
        unichar c = in[i];
        bool space = c < 0x20u || (c >= 0x7Fu && c <= 0x9Fu) || [ws characterIsMember:c];
        if (space) {
            if (!last_space) buf[o++] = ' ';
            last_space = true;
        } else {
            buf[o++] = c;
            last_space = false;
        }
    }
    NSString *clean = [[NSString alloc] initWithCharacters:buf length:o];
    free(in);
    free(buf);
    clean = [clean stringByTrimmingCharactersInSet:ws];
    if (clean.length > OCR_TEXT_MAX) {
        NSRange last = [clean rangeOfComposedCharacterSequenceAtIndex:OCR_TEXT_MAX];
        clean = [[clean substringToIndex:last.location] stringByTrimmingCharactersInSet:ws];
    }
    return clean;
}

// Accurate Vision OCR of the image file at path: each recognized line's top candidate, joined by
// joinSep in reading order. Empty when the file is missing, undecodable or holds no text.
static NSString *vision_ocr_file(NSString *path, NSString *joinSep) {
    if (path.length == 0) return @"";
    CGImageRef cg = NULL;
    const char *fs = path.fileSystemRepresentation;
    if (!fs || g2_path_is_dataless(fs)) return @"";
    G2DatalessGuard dl = g2_dataless_enter();
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)fs, (CFIndex)strlen(fs), false);
    if (url) {
        NSDictionary *src_opts = @{ (__bridge NSString *)kCGImageSourceShouldCache: @NO };
        CGImageSourceRef src = CGImageSourceCreateWithURL(url, (__bridge CFDictionaryRef)src_opts);
        CFRelease(url);
        if (src) {
            NSDictionary *thumb_opts = @{
                (__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
                (__bridge NSString *)kCGImageSourceCreateThumbnailWithTransform: @YES,
                (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize: @3072,
                (__bridge NSString *)kCGImageSourceShouldCache: @NO,
                (__bridge NSString *)kCGImageSourceShouldCacheImmediately: @NO,
            };
            cg = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)thumb_opts);
            CFRelease(src);
        }
    }
    g2_dataless_leave(dl);
    if (!cg) return @"";
    NSString *text = @"";
    VNRecognizeTextRequest *req = [[VNRecognizeTextRequest alloc] init];
    req.recognitionLevel = VNRequestTextRecognitionLevelAccurate;
    req.usesLanguageCorrection = YES;
    if (@available(macOS 13.0, *)) {
        req.automaticallyDetectsLanguage = YES;
    }
    VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:cg options:@{}];
    NSError *err = nil;
    if ([handler performRequests:@[ req ] error:&err]) {
        NSMutableArray<NSString *> *parts = [NSMutableArray array];
        for (VNRecognizedTextObservation *obs in req.results) {
            NSString *line = [obs topCandidates:1].firstObject.string;
            if (line.length > 0) [parts addObject:line];
        }
        text = [parts componentsJoinedByString:joinSep];
    }
    CGImageRelease(cg);
    return text;
}

#define OCR_WORKER_MAX_BYTES 262144u
#define OCR_WORKER_TIMEOUT_MS 30000uLL
#define OCR_WORKER_REAP_GRACE_MS 1000uLL

// Entry point for the short-lived `--ocr-worker <space|newline> <path>` child process so
// Vision/Espresso/ANE runtime buffers are reclaimed on exit instead of staying in the host.
uint64_t switchblade_mac_ocr_worker(const uint8_t *path, uint64_t path_len, uint64_t join_newline) {
    @autoreleasepool {
        NSString *pstr = g2_ns_from_utf8(path, path_len);
        if (!pstr || pstr.length == 0) return 2;
        NSString *text = vision_ocr_file(pstr, join_newline ? @"\n" : @" ");
        NSData *data = g2_utf8_data_lossy(text ?: @"");
        if (data.length > 0) {
            const uint8_t *bytes = (const uint8_t *)data.bytes;
            size_t total = g2_utf8_floor(bytes, (size_t)data.length, OCR_WORKER_MAX_BYTES);
            size_t off = 0;
            while (off < total) {
                ssize_t w = write(STDOUT_FILENO, bytes + off, total - off);
                if (w < 0) {
                    if (errno == EINTR) continue;
                    return 1;
                }
                if (w == 0) return 1;
                off += (size_t)w;
            }
        }
        return 0;
    }
}

static NSString *ocr_worker_executable_path(void) {
    NSString *exe = [NSBundle mainBundle].executablePath;
    if (exe.length > 0) return exe;
    uint32_t sz = 0;
    (void)_NSGetExecutablePath(NULL, &sz);
    if (sz == 0) return nil;
    char *buf = (char *)malloc(sz);
    if (!buf) return nil;
    NSString *out = nil;
    if (_NSGetExecutablePath(buf, &sz) == 0) {
        out = [[NSFileManager defaultManager] stringWithFileSystemRepresentation:buf length:strlen(buf)];
    }
    free(buf);
    return out;
}

static char **ocr_worker_build_envp(void) {
    static const char kPrefix[] = "SWITCHBLADE_OCR_INPROC=";
    char **src = *_NSGetEnviron();
    size_t count = 0;
    if (src) {
        while (src[count]) count++;
    }
    char **envp = (char **)malloc((count + 2u) * sizeof(char *));
    if (!envp) return NULL;
    size_t out = 0;
    for (size_t i = 0; i < count; i++) {
        if (strncmp(src[i], kPrefix, sizeof(kPrefix) - 1u) == 0) continue;
        envp[out++] = src[i];
    }
    envp[out++] = (char *)"SWITCHBLADE_OCR_INPROC=1";
    envp[out] = NULL;
    return envp;
}

// Reaps pid without hanging: polls WNOHANG until deadline_ns, then sends SIGKILL and blocks.
// Returns true only when pid exited before we had to kill it.
static bool ocr_worker_reap(pid_t pid, uint64_t deadline_ns, bool killed, int *status_out) {
    int status = 0;
    if (!killed) {
        for (;;) {
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid) { *status_out = status; return true; }
            if (r < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline_ns) break;
            usleep(5000);
        }
        (void)kill(pid, SIGKILL);
        killed = true;
    }
    for (;;) {
        pid_t r = waitpid(pid, &status, 0);
        if (r == pid) { *status_out = status; return !killed; }
        if (r < 0 && errno == EINTR) continue;
        return false;
    }
}

// Runs vision_ocr_file in a short-lived self-spawned `--ocr-worker` subprocess when running as
// `switchblade` or `switchblade-dev`, so Vision never warms inside the long-lived app process.
static NSString *vision_ocr_file_isolated(NSString *path, BOOL join_newline) {
    if (path.length == 0) return @"";
    const char *path_fs = path.fileSystemRepresentation;
    if (!path_fs || path_fs[0] == '\0' || access(path_fs, R_OK) != 0) return @"";
    if (getenv("SWITCHBLADE_OCR_INPROC") != NULL) {
        return vision_ocr_file(path, join_newline ? @"\n" : @" ");
    }
    NSString *exe = ocr_worker_executable_path();
    NSString *base = exe.lastPathComponent;
    if (!([base isEqualToString:@"switchblade"] || [base isEqualToString:@"switchblade-dev"])) {
        return vision_ocr_file(path, join_newline ? @"\n" : @" ");
    }
    const char *exe_fs = exe.fileSystemRepresentation;
    if (!exe_fs || exe_fs[0] == '\0') return @"";

    int fds[2] = { -1, -1 };
    if (pipe(fds) != 0) return @"";
    (void)fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    int fl = fcntl(fds[0], F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fds[0], F_SETFL, fl | O_NONBLOCK);

    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0) {
        close(fds[0]);
        close(fds[1]);
        return @"";
    }
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) != 0) {
        (void)posix_spawn_file_actions_destroy(&fa);
        close(fds[0]);
        close(fds[1]);
        return @"";
    }
    int rc = posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (rc == 0) rc = posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
    if (rc == 0) rc = posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (rc == 0) rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);

    char **envp = (rc == 0) ? ocr_worker_build_envp() : NULL;
    char *argv[] = {
        (char *)exe_fs,
        (char *)"--ocr-worker",
        (char *)(join_newline ? "newline" : "space"),
        (char *)path_fs,
        NULL,
    };
    pid_t pid = -1;
    int sp = (rc == 0 && envp) ? posix_spawn(&pid, exe_fs, &fa, &attr, argv, envp) : -1;
    close(fds[1]);
    (void)posix_spawnattr_destroy(&attr);
    (void)posix_spawn_file_actions_destroy(&fa);
    free(envp);
    if (sp != 0) {
        close(fds[0]);
        return @"";
    }

    uint64_t deadline_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + OCR_WORKER_TIMEOUT_MS * NSEC_PER_MSEC;
    NSMutableData *data = [NSMutableData data];
    uint8_t buf[8192];
    bool timed_out = false;
    bool capped = false;
    bool done = false;
    while (!done) {
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (now >= deadline_ns) { timed_out = true; break; }
        uint64_t rem_ms = (deadline_ns - now + NSEC_PER_MSEC - 1uLL) / NSEC_PER_MSEC;
        int wait_ms = rem_ms > (uint64_t)INT_MAX ? INT_MAX : (int)rem_ms;
        struct pollfd pfd = { .fd = fds[0], .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) { timed_out = true; break; }
        if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
            for (;;) {
                size_t avail = OCR_WORKER_MAX_BYTES - (size_t)data.length;
                if (avail == 0) { capped = true; done = true; break; }
                size_t want = avail < sizeof(buf) ? avail : sizeof(buf);
                ssize_t r = read(fds[0], buf, want);
                if (r > 0) {
                    [data appendBytes:buf length:(NSUInteger)r];
                    if ((size_t)data.length >= OCR_WORKER_MAX_BYTES) { capped = true; done = true; break; }
                    continue;
                }
                if (r == 0) { done = true; break; }
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    if (pfd.revents & (POLLHUP | POLLERR)) done = true;
                    break;
                }
                done = true;
                break;
            }
        } else if (pfd.revents & POLLNVAL) {
            break;
        }
    }
    close(fds[0]);
    if (timed_out) (void)kill(pid, SIGKILL);
    uint64_t reap_deadline = deadline_ns;
    if (capped && !timed_out) {
        uint64_t grace = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + OCR_WORKER_REAP_GRACE_MS * NSEC_PER_MSEC;
        if (grace < reap_deadline) reap_deadline = grace;
    }
    int status = 0;
    bool reaped_ok = ocr_worker_reap(pid, reap_deadline, timed_out, &status);
    if (timed_out || !reaped_ok || !WIFEXITED(status) || WEXITSTATUS(status) != 0) return @"";
    if (data.length == 0) return @"";
    const uint8_t *raw = (const uint8_t *)data.bytes;
    NSUInteger len = data.length;
    NSString *out = [[NSString alloc] initWithBytes:raw length:len encoding:NSUTF8StringEncoding];
    for (NSUInteger trim = 1; !out && trim <= 3 && trim < len; trim++) {
        out = [[NSString alloc] initWithBytes:raw length:(len - trim) encoding:NSUTF8StringEncoding];
    }
    return out ?: @"";
}

uint64_t switchblade_mac_ocr_image(uint64_t host, const uint8_t *path, uint64_t path_len) {
    uint64_t h = switchblade_desktop_live_host(host);
    if (!h || !path || path_len == 0) return 0;
    @autoreleasepool {
        NSString *pstr = g2_ns_from_utf8(path, path_len);
        if (!pstr) return 0;
        (void)atomic_fetch_add_explicit(&g_ocr_pending, 1u, memory_order_relaxed);
        dispatch_async(ocr_queue(), ^{
            @autoreleasepool {
                // A missing or undecodable image still reports "<path>\t" so Blood marks it done.
                NSString *text = ocr_sanitize(vision_ocr_file_isolated(pstr, NO));
                NSString *rec = [NSString stringWithFormat:@"%@\t%@", g2_tsv_field_ns(pstr, PATH_MAX - 1u), text ?: @""];
                g2_tsv_fifo_push(&g_ocr_fifo, rec);
                switchblade_desktop_notify_host(h, SWITCHBLADE_MENU_CLIP_OCR_READY);
            }
            if (atomic_fetch_sub_explicit(&g_ocr_pending, 1u, memory_order_acq_rel) == 1u) {
                (void)malloc_zone_pressure_relief(NULL, 0);
            }
        });
        return 1;
    }
}

// Pops the oldest OCR record into buf (cut on a UTF-8 boundary if it doesn't fit); 0 when empty.
uint64_t switchblade_mac_ocr_drain(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return g2_tsv_fifo_drain(&g_ocr_fifo, buf, cap);
}

// -----------------------------------------------------------------------------
// Screen OCR: interactive screencapture of a region, Vision OCR with line breaks kept, temp file removed
// -----------------------------------------------------------------------------

// The selection's text is cut on a composed-character boundary here, under Blood's 64 KiB read buffer.
#define SCREEN_OCR_TEXT_MAX 60000u

static char g_screen_ocr_buf[65536];
static G2TsvSlot g_screen_ocr_slot = G2_TSV_SLOT_INIT(g_screen_ocr_buf, false);
static atomic_bool g_screen_ocr_busy = false;

// Trims each line's edges and the whole text, drops blank lines, and turns tabs and other controls
// into spaces in one UTF-16 buffer pass, so the record's first tab is its only separator.
static NSString *screen_ocr_clean(NSString *raw) {
    if (!raw || raw.length == 0) return @"";
    NSCharacterSet *ws = [NSCharacterSet whitespaceCharacterSet];
    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    for (NSString *line in [raw componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
        NSUInteger n = line.length;
        if (n == 0) continue;
        unichar *buf = (unichar *)malloc(n * sizeof(unichar));
        if (!buf) continue;
        [line getCharacters:buf range:NSMakeRange(0, n)];
        for (NSUInteger i = 0; i < n; i++) {
            unichar c = buf[i];
            if (c < 0x20u || (c >= 0x7Fu && c <= 0x9Fu)) buf[i] = ' ';
        }
        NSString *s = [[NSString alloc] initWithCharacters:buf length:n];
        free(buf);
        NSString *t = [s stringByTrimmingCharactersInSet:ws];
        if (t.length > 0) [lines addObject:t];
    }
    NSString *text = [lines componentsJoinedByString:@"\n"];
    if (text.length > SCREEN_OCR_TEXT_MAX) {
        NSRange last = [text rangeOfComposedCharacterSequenceAtIndex:SCREEN_OCR_TEXT_MAX];
        text = [text substringToIndex:last.location];
    }
    return text;
}

uint64_t switchblade_mac_screen_ocr(uint64_t host) {
    uint64_t h = switchblade_desktop_live_host(host);
    if (!h || atomic_exchange(&g_screen_ocr_busy, true)) return 0;
    uint64_t seq = g2_tsv_slot_next_seq(&g_screen_ocr_slot);
    NSString *tmp = nil;
    @autoreleasepool {
        tmp = [NSTemporaryDirectory() stringByAppendingPathComponent:
               [NSString stringWithFormat:@"switchblade-ocr-%d-%llu.png", (int)getpid(), (unsigned long long)seq]];
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        bool ran_ocr = false;
        @autoreleasepool {
            NSTask *task = [[NSTask alloc] init];
            task.executableURL = [NSURL fileURLWithPath:@"/usr/sbin/screencapture"];
            task.arguments = @[ @"-i", @"-x", tmp ];
            NSError *err = nil;
            int status = -1;
            if ([task launchAndReturnError:&err]) {
                [task waitUntilExit];
                status = task.terminationStatus;
            }
            NSFileManager *fm = [NSFileManager defaultManager];
            NSString *rec = @"CANCEL\n";
            if (status == 0 && [fm fileExistsAtPath:tmp]) {
                ran_ocr = true;
                NSString *text = screen_ocr_clean(vision_ocr_file_isolated(tmp, YES));
                rec = text.length > 0 ? [@"OK\t" stringByAppendingString:text] : @"EMPTY\n";
            }
            [fm removeItemAtPath:tmp error:nil];
            (void)g2_tsv_slot_store(&g_screen_ocr_slot, seq, rec);
            atomic_store(&g_screen_ocr_busy, false);
            switchblade_desktop_notify_host(h, SWITCHBLADE_MENU_SCREEN_OCR_READY);
        }
        if (ran_ocr) (void)malloc_zone_pressure_relief(NULL, 0);
    });
    return 1;
}

// Takes the stored result into buf (cut on a UTF-8 boundary if it doesn't fit); 0 when none is ready.
uint64_t switchblade_mac_screen_ocr_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return g2_tsv_slot_read(&g_screen_ocr_slot, buf, cap, true);
}

uint64_t switchblade_mac_screen_capture(uint64_t host, uint64_t mode, const uint8_t *dir, uint64_t dir_len) {
    return sc_capture_start(host, mode, dir, dir_len);
}

uint64_t switchblade_mac_screen_capture_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return g2_tsv_slot_read(&g_sc_slot, buf, cap, true);
}

// Async Spotlight search over kMDItemIsScreenCapture == 1 screenshots on disk; seq == 0 cancels.
uint64_t switchblade_mac_screenshots_search(uint64_t host, uint64_t seq, const uint8_t *query, uint64_t query_len) {
    return ss_search_start(host, seq, query, query_len);
}

uint64_t switchblade_mac_screenshots_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return g2_tsv_slot_read(&g_ss_slot, buf, cap, true);
}
