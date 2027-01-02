// Small C and Objective-C helpers the macOS shim's .m files share. Everything is static inline, so no
// object file comes to depend on another through this header.
#pragma once
#import <Cocoa/Cocoa.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreServices/CoreServices.h>
#import <ImageIO/ImageIO.h>
#import <Security/Security.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static inline double g2_clamp01(double v) {
    return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
}

static inline float g2_clampf01(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static inline uint64_t g2_mono_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0uLL;
    return (uint64_t)ts.tv_sec * 1000000000uLL + (uint64_t)ts.tv_nsec;
}

#define G2_FNV1A64_INIT  14695981039346656037uLL
#define G2_FNV1A64_PRIME 1099511628211uLL

static inline uint64_t g2_fnv1a64_update(uint64_t h, const void *bytes, size_t len) {
    const uint8_t *p = (const uint8_t *)bytes;
    for (size_t i = 0; i < len; i++) {
        h = (h ^ (uint64_t)p[i]) * G2_FNV1A64_PRIME;
    }
    return h;
}

static inline uint64_t g2_fnv1a64_nonzero(const void *bytes, size_t len) {
    uint64_t h = g2_fnv1a64_update(G2_FNV1A64_INIT, bytes, len);
    return h ? h : 1uLL;
}

// Copies non-empty NUL-free bytes into dst as a NUL-terminated C string; false on empty, overflow or embedded NUL.
static inline bool g2_copy_nul_bytes(char *dst, size_t dst_cap, const uint8_t *src, uint64_t len) {
    if (!dst || dst_cap == 0) return false;
    dst[0] = '\0';
    if (!src || len == 0 || len >= dst_cap || memchr(src, 0, (size_t)len) != NULL) return false;
    memcpy(dst, src, (size_t)len);
    dst[len] = '\0';
    return true;
}

// Heap-allocates a NUL-terminated copy of len bytes (empty allowed).
static inline char *g2_dup_nul_bytes(const uint8_t *src, uint64_t len) {
    char *p = (char *)malloc((size_t)len + 1u);
    if (!p) return NULL;
    if (src && len > 0) memcpy(p, src, (size_t)len);
    p[len] = '\0';
    return p;
}

// The bytes Blood passed, as an NSString; nil when they are empty or not valid UTF-8.
static inline NSString *g2_ns_from_utf8(const uint8_t *bytes, uint64_t len) {
    if (!bytes || len == 0) return nil;
    return [[NSString alloc] initWithBytes:bytes length:(NSUInteger)len encoding:NSUTF8StringEncoding];
}

// The longest prefix of len UTF-8 bytes that fits in max_len without splitting a code point.
static inline size_t g2_utf8_floor(const uint8_t *bytes, size_t len, size_t max_len) {
    if (max_len >= len) return len;
    size_t n = max_len;
    while (n > 0 && (bytes[n] & 0xC0u) == 0x80u) n--;
    return n;
}

// Longest UTF-8 prefix fitting in max_len; when row_aligned and truncated, trims back to the last '\n'
// (if one exists) so multi-row TSV payloads never deliver a half-cut trailing row.
static inline size_t g2_utf8_floor_rows(const uint8_t *bytes, size_t len, size_t max_len, bool row_aligned) {
    size_t n = g2_utf8_floor(bytes, len, max_len);
    if (row_aligned && n < len) {
        size_t nl = n;
        while (nl > 0 && bytes[nl - 1u] != '\n') nl--;
        if (nl > 0) n = nl;
    }
    return n;
}

// Strict UTF-8 first; lone surrogates from damaged metadata fall back to lossy encoding instead of nil.
static inline NSData *g2_utf8_data_lossy(NSString *s) {
    if (!s) return nil;
    NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding];
    if (!d) d = [s dataUsingEncoding:NSUTF8StringEncoding allowLossyConversion:YES];
    return d;
}

// Copies s as UTF-8 into buf and returns the byte count; a string longer than cap is cut on a code
// point boundary. lossy encodes with g2_utf8_data_lossy instead of failing on a lone surrogate.
static inline uint64_t g2_copy_utf8_out(NSString *s, uint8_t *buf, uint64_t cap, bool lossy) {
    if (!buf || cap == 0) return 0;
    NSData *d = lossy ? g2_utf8_data_lossy(s) : [s dataUsingEncoding:NSUTF8StringEncoding];
    if (d.length == 0) return 0;
    size_t n = g2_utf8_floor((const uint8_t *)d.bytes, (size_t)d.length, (size_t)cap);
    if (n > 0) memcpy(buf, d.bytes, n);
    return (uint64_t)n;
}

// Escapes backslashes, tabs, and line breaks (`\\`, `\t`, `\n`, `\r`) for lossless TSV wire fields.
static inline NSString *g2_tsv_escape(NSString *s) {
    if (!s || s.length == 0) return @"";
    NSString *out = [s stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"];
    out = [out stringByReplacingOccurrencesOfString:@"\t" withString:@"\\t"];
    out = [out stringByReplacingOccurrencesOfString:@"\n" withString:@"\\n"];
    return [out stringByReplacingOccurrencesOfString:@"\r" withString:@"\\r"];
}

// Copies UTF-8 C bytes into dst as one NUL-terminated TSV field: tabs, line breaks, and ASCII control
// characters become spaces, and a field longer than cap - 1 bytes is cut on a code point boundary.
static inline void g2_copy_tsv_cstr(const char *u, size_t len, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!u || len == 0) return;
    size_t n = g2_utf8_floor((const uint8_t *)u, len, cap - 1u);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)u[i];
        dst[i] = (c < 0x20u || c == 0x7Fu) ? ' ' : (char)c;
    }
    dst[n] = '\0';
}

// Copies src into dst as one NUL-terminated TSV field: tabs, line breaks, and controls become spaces,
// and a field longer than cap - 1 bytes is cut on a code point boundary.
static inline void g2_copy_tsv_field(NSString *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src || src.length == 0) return;
    NSData *d = g2_utf8_data_lossy(src);
    if (d.length == 0) return;
    g2_copy_tsv_cstr((const char *)d.bytes, (size_t)d.length, dst, cap);
}

// Returns src sanitized as one TSV field (up to max_bytes UTF-8 bytes, capped at 4095).
static inline NSString *g2_tsv_field_ns(NSString *src, size_t max_bytes) {
    if (!src || src.length == 0 || max_bytes == 0) return @"";
    char buf[4096];
    size_t cap = (max_bytes + 1u <= sizeof(buf)) ? (max_bytes + 1u) : sizeof(buf);
    g2_copy_tsv_field(src, buf, cap);
    return buf[0] ? ([NSString stringWithUTF8String:buf] ?: @"") : @"";
}

// Thread-safe last-wins TSV slot shared by async macOS host services (weather, stock, schedule,
// screen OCR, media, dictionary, browser tabs). Floors UTF-8 (and optionally whole '\n' rows) on
// both store and read so Blood never receives torn trailing UTF-8 bytes or half-cut rows.
typedef struct {
    pthread_mutex_t mu;
    char           *buf;
    size_t          cap;
    size_t          len;
    uint64_t        seq;
    bool            row_aligned;
} G2TsvSlot;

#define G2_TSV_SLOT_INIT(backing, align_rows) \
    { PTHREAD_MUTEX_INITIALIZER, (backing), sizeof(backing), 0u, 0u, (align_rows) }

static inline uint64_t g2_tsv_slot_next_seq(G2TsvSlot *s) {
    pthread_mutex_lock(&s->mu);
    uint64_t seq = ++s->seq;
    if (seq == 0u) seq = ++s->seq;
    pthread_mutex_unlock(&s->mu);
    return seq;
}

static inline bool g2_tsv_slot_is_current(G2TsvSlot *s, uint64_t seq) {
    if (!s || seq == 0u) return false;
    pthread_mutex_lock(&s->mu);
    bool cur = (s->seq == seq);
    pthread_mutex_unlock(&s->mu);
    return cur;
}

// Clear buffered bytes only while `seq` is still the latest generation, returning true when cleared
// so a failed store/allocation can notify the UI to unblock without serving a stale snapshot.
static inline bool g2_tsv_slot_clear_if_current(G2TsvSlot *s, uint64_t seq) {
    if (!s || !s->buf || s->cap == 0u || seq == 0u) return false;
    bool cleared = false;
    pthread_mutex_lock(&s->mu);
    if (s->seq == seq) {
        s->buf[0] = '\0';
        s->len = 0u;
        cleared = true;
    }
    pthread_mutex_unlock(&s->mu);
    return cleared;
}

static inline bool g2_tsv_slot_store(G2TsvSlot *s, uint64_t seq, NSString *tsv) {
    if (!s || !s->buf || s->cap < 2u || tsv.length == 0) return false;
    NSData *d = g2_utf8_data_lossy(tsv);
    if (d.length == 0) return false;
    const uint8_t *bytes = (const uint8_t *)d.bytes;
    size_t n = g2_utf8_floor_rows(bytes, (size_t)d.length, s->cap - 1u, s->row_aligned);
    if (n == 0) return false;
    bool stored = false;
    pthread_mutex_lock(&s->mu);
    if (seq == 0 || seq == s->seq) {
        memcpy(s->buf, bytes, n);
        s->buf[n] = '\0';
        s->len = n;
        stored = true;
    }
    pthread_mutex_unlock(&s->mu);
    return stored;
}

static inline uint64_t g2_tsv_slot_read(G2TsvSlot *s, uint8_t *out, uint64_t cap, bool consume) {
    if (!s || !s->buf || !out || cap == 0) return 0;
    pthread_mutex_lock(&s->mu);
    size_t n = g2_utf8_floor_rows((const uint8_t *)s->buf, s->len, (size_t)cap, s->row_aligned);
    if (n > 0) memcpy(out, s->buf, n);
    if (consume) s->len = 0;
    pthread_mutex_unlock(&s->mu);
    return (uint64_t)n;
}

// Bounded thread-safe FIFO of TSV wire records (drops oldest on overflow; UTF-8-floored drain).
typedef struct {
    pthread_mutex_t mu;
    NSMutableArray<NSString *> *items;
    NSUInteger cap;
} G2TsvFifo;

#define G2_TSV_FIFO_INIT(max_items) { PTHREAD_MUTEX_INITIALIZER, nil, (max_items) }

static inline void g2_tsv_fifo_push(G2TsvFifo *q, NSString *rec) {
    if (!q || rec.length == 0) return;
    pthread_mutex_lock(&q->mu);
    if (!q->items) q->items = [NSMutableArray arrayWithCapacity:q->cap];
    while (q->items.count >= q->cap) [q->items removeObjectAtIndex:0];
    [q->items addObject:rec];
    pthread_mutex_unlock(&q->mu);
}

static inline uint64_t g2_tsv_fifo_drain(G2TsvFifo *q, uint8_t *buf, uint64_t cap) {
    if (!q || !buf || cap == 0) return 0;
    @autoreleasepool {
        NSString *rec = nil;
        pthread_mutex_lock(&q->mu);
        if (q->items.count > 0) {
            rec = q->items.firstObject;
            [q->items removeObjectAtIndex:0];
        }
        pthread_mutex_unlock(&q->mu);
        return rec ? g2_copy_utf8_out(rec, buf, cap, true) : 0;
    }
}

// A serial queue at qos; QOS_CLASS_UNSPECIFIED gives it no QoS of its own.
static inline dispatch_queue_t g2_serial_queue(const char *label, dispatch_qos_class_t qos) {
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_autorelease_frequency(
        DISPATCH_QUEUE_SERIAL, DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM);
    if (qos != QOS_CLASS_UNSPECIFIED) attr = dispatch_queue_attr_make_with_qos_class(attr, qos, 0);
    return dispatch_queue_create(label, attr);
}

// Supported Chromium & WebKit browsers shared by tabs_mac.m and ctl_mac.m.
#define G2_BROWSER_COUNT 12u

typedef struct {
    const char *bundle_id;
    const char *app_name;
    bool webkit_syntax;
} G2BrowserSpec;

static inline const G2BrowserSpec *g2_browsers(void) {
    static const G2BrowserSpec kBrowsers[G2_BROWSER_COUNT] = {
        { "com.brave.Browser",                 "Brave Browser",             false },
        { "com.brave.Browser.beta",            "Brave Browser Beta",        false },
        { "com.google.Chrome",                 "Google Chrome",             false },
        { "com.google.Chrome.canary",          "Google Chrome Canary",      false },
        { "company.thebrowser.Browser",        "Arc",                       false },
        { "company.thebrowser.dia",            "Dia",                       false },
        { "com.microsoft.edgemac",             "Microsoft Edge",            false },
        { "com.vivaldi.Vivaldi",               "Vivaldi",                   false },
        { "org.chromium.Chromium",             "Chromium",                  false },
        { "com.apple.Safari",                  "Safari",                    true  },
        { "com.apple.SafariTechnologyPreview", "Safari Technology Preview", true  },
        { "com.kagi.kagimacOS",                "Orion",                     true  },
    };
    return kBrowsers;
}

static inline const G2BrowserSpec *g2_browser_spec_for_bundle(NSString *bid) {
    if (!bid || bid.length == 0) return NULL;
    const char *c = bid.UTF8String;
    if (!c) return NULL;
    const G2BrowserSpec *table = g2_browsers();
    for (size_t i = 0; i < G2_BROWSER_COUNT; i++) {
        if (strcmp(c, table[i].bundle_id) == 0) return &table[i];
    }
    return NULL;
}

static inline bool g2_bundle_is_running(NSString *bundle) {
    if (!bundle || bundle.length == 0) return false;
    for (NSRunningApplication *app in [NSRunningApplication runningApplicationsWithBundleIdentifier:bundle]) {
        if (!app.terminated) return true;
    }
    return false;
}

// Automation (Apple Events) preflight decision, kept pure so callers and unit tests share one
// policy without consulting TCC.
typedef enum {
    G2AeSkip = 0,   // Denied, not running, timed out, invalid target, or undetermined when prompting is disallowed.
    G2AeRun  = 1,   // Already granted (noErr): safe to send Apple Events silently.
    G2AeAsk  = 2,   // Undetermined (errAEEventWouldRequireUserConsent) and caller may prompt.
} G2AeDecision;

static inline G2AeDecision g2_ae_decide(OSStatus status, bool may_prompt) {
    if (status == noErr) return G2AeRun;
    if (status == errAEEventWouldRequireUserConsent && may_prompt) return G2AeAsk;
    return G2AeSkip;
}

// Topmost visible on-screen browser window in front-to-back z-order (excluding this process).
// Uses CGWindowListCopyWindowInfo metadata only (no Screen Recording prompt).
static inline const G2BrowserSpec *g2_topmost_browser_spec(pid_t *out_pid) {
    if (out_pid) *out_pid = 0;
    CFArrayRef wins = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID);
    if (!wins) return NULL;
    const G2BrowserSpec *found = NULL;
    pid_t self_pid = getpid();
    CFIndex cnt = CFArrayGetCount(wins);
    for (CFIndex i = 0; i < cnt; i++) {
        NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(wins, i);
        NSNumber *layer = info[(NSString *)kCGWindowLayer];
        if (layer && layer.intValue != 0) continue;
        NSNumber *pidNum = info[(NSString *)kCGWindowOwnerPID];
        if (!pidNum) continue;
        pid_t wpid = (pid_t)pidNum.intValue;
        if (wpid <= 0 || wpid == self_pid) continue;
        NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:wpid];
        const G2BrowserSpec *sp = g2_browser_spec_for_bundle(app.bundleIdentifier);
        if (sp) {
            found = sp;
            if (out_pid) *out_pid = wpid;
            break;
        }
    }
    CFRelease(wins);
    return found;
}

// Case-insensitive match against known password-manager app identifiers.
// Keep aligned with default_clip_ignored_apps_for() in src/clipboard/clip_policy.blood
// and os_lin_sel_is_password_manager() in libs/gui2/linux/os_linux_selection.h.
static inline bool g2_is_password_manager_app_id(NSString *bid) {
    if (!bid || bid.length == 0) return false;
    static NSString *const kExact[] = {
        @"com.1password",
        @"com.agilebits",
        @"com.bitwarden",
        @"com.apple.Passwords",
        @"com.apple.keychainaccess",
        @"org.keepassxc",
        @"org.keepassxc.keepassxc",
        @"pw.buttercup.desktop",
    };
    static NSString *const kPrefix[] = {
        @"com.1password.",
        @"com.agilebits.",
        @"com.bitwarden.",
        @"org.keepassxc.",
        @"anomaly.deadbolt",
        @"ly.anoma.deadbolt",
        @"com.anomaly.deadbolt",
        @"com.kitlangton.deadbolt",
        @"me.proton.pass",
        @"in.sinew.Enpass",
        @"com.dashlane.",
        @"com.lastpass.",
        @"com.keepersecurity.",
        @"com.nordpass.",
        @"com.nordsec.nordpass",
        @"com.SiberSystems.RoboForm",
        @"pw.buttercup.",
    };
    for (size_t i = 0; i < sizeof(kExact) / sizeof(kExact[0]); i++) {
        if ([bid caseInsensitiveCompare:kExact[i]] == NSOrderedSame) return true;
    }
    for (size_t i = 0; i < sizeof(kPrefix) / sizeof(kPrefix[0]); i++) {
        if ([bid rangeOfString:kPrefix[i] options:NSCaseInsensitiveSearch | NSAnchoredSearch].location == 0) {
            return true;
        }
    }
    return false;
}

static inline bool g2_pasteboard_type_blocks_paste(NSPasteboardType t) {
    return [t isEqualToString:@"org.nspasteboard.ConcealedType"] ||
           [t isEqualToString:@"org.nspasteboard.RestoredType"] ||
           [t isEqualToString:@"org.keepassxc.ClipboardEntry"] ||
           [t isEqualToString:@"de.petermaurer.TransientPasteboardType"] ||
           [t isEqualToString:@"com.typeit4me.clipping"] ||
           [t isEqualToString:@"com.agilebits.onepassword"] ||
           [t hasPrefix:@"com.agilebits.onepassword."] ||
           [t hasPrefix:@"com.lastpass."];
}

// Markers blocked even for explicit user Cmd+V into Switchblade's own fields.
// TransientType and AutoGeneratedType (used by dictation and text-expander apps)
// are allowed only when none of these markers are also present.
static inline bool g2_pasteboard_has_paste_block_marker(NSPasteboard *pb) {
    for (NSPasteboardType t in pb.types) {
        if (g2_pasteboard_type_blocks_paste(t)) return true;
    }
    return false;
}

static inline bool g2_pasteboard_has_concealed_marker(NSPasteboard *pb) {
    for (NSPasteboardType t in pb.types) {
        if (g2_pasteboard_type_blocks_paste(t) ||
            [t isEqualToString:@"org.nspasteboard.TransientType"] ||
            [t isEqualToString:@"org.nspasteboard.AutoGeneratedType"]) {
            return true;
        }
    }
    return false;
}

static inline bool g2_path_has_translocation(NSString *path) {
    if (!path || path.length == 0) return true;
    for (NSString *part in path.pathComponents) {
        if ([part isEqualToString:@"AppTranslocation"]) return true;
    }
    return false;
}

static inline NSString *g2_seccode_team_id(SecStaticCodeRef code) {
    if (!code) return @"";
    CFDictionaryRef info = NULL;
    if (SecCodeCopySigningInformation(code, kSecCSSigningInformation, &info) != errSecSuccess || !info) {
        if (info) CFRelease(info);
        return @"";
    }
    NSString *team = @"";
    CFTypeRef val = CFDictionaryGetValue(info, kSecCodeInfoTeamIdentifier);
    if (val && CFGetTypeID(val) == CFStringGetTypeID()) {
        NSString *s = (__bridge NSString *)val;
        if (s.length > 0) team = [s copy];
    }
    CFRelease(info);
    return team;
}

static inline NSString *g2_running_team_id(void) {
    SecCodeRef self_code = NULL;
    if (SecCodeCopySelf(kSecCSDefaultFlags, &self_code) != errSecSuccess || !self_code) {
        if (self_code) CFRelease(self_code);
        return @"";
    }
    NSString *team = g2_seccode_team_id((SecStaticCodeRef)self_code);
    CFRelease(self_code);
    return team;
}

static inline NSMutableData *g2_encode_cgimage(CGImageRef cg, CFStringRef uti) {
    NSMutableData *out = [NSMutableData data];
    if (!cg || !uti) return out;
    CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)out, uti, 1, NULL);
    bool ok = false;
    if (dst) {
        CGImageDestinationAddImage(dst, cg, NULL);
        ok = CGImageDestinationFinalize(dst);
        CFRelease(dst);
    }
    if (!ok) [out setLength:0];
    return out;
}

static inline bool g2_nscolor_to_srgb_u8(NSColor *col, uint8_t *r, uint8_t *g, uint8_t *b) {
    NSColor *srgb = [col colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
    if (!srgb) return false;
    CGFloat rf = 0, gf = 0, bf = 0, af = 1;
    [srgb getRed:&rf green:&gf blue:&bf alpha:&af];
    *r = (uint8_t)lround(fmin(fmax(rf * 255.0, 0.0), 255.0));
    *g = (uint8_t)lround(fmin(fmax(gf * 255.0, 0.0), 255.0));
    *b = (uint8_t)lround(fmin(fmax(bf * 255.0, 0.0), 255.0));
    return true;
}

static inline NSString *g2_ax_copy_nsstring(AXUIElementRef el, CFStringRef attr) {
    if (!el) return nil;
    CFTypeRef v = NULL;
    if (AXUIElementCopyAttributeValue(el, attr, &v) != kAXErrorSuccess || !v) return nil;
    NSString *out = nil;
    if (CFGetTypeID(v) == CFStringGetTypeID()) out = [(__bridge NSString *)v copy];
    else if (CFGetTypeID(v) == CFURLGetTypeID()) out = [(__bridge NSURL *)v absoluteString];
    CFRelease(v);
    return out;
}

typedef struct {
    int previous;
    bool restore;
} G2DatalessGuard;

static inline bool g2_flags_dataless(uint32_t flags) {
    return (flags & SF_DATALESS) != 0;
}

static inline bool g2_path_is_dataless(const char *path) {
    if (!path || path[0] == '\0') return false;
    struct stat st;
    return lstat(path, &st) == 0 && g2_flags_dataless(st.st_flags);
}

static inline bool g2_path_bytes_dataless(const uint8_t *bytes, size_t len) {
    char path[PATH_MAX];
    return g2_copy_nul_bytes(path, sizeof(path), bytes, (uint64_t)len) && g2_path_is_dataless(path);
}

// Disable dataless materialization on the calling thread only so an offloaded
// iCloud or File Provider item fails immediately (EDEADLK) instead of stalling.
// Spawned child processes inherit process scope, not thread scope, so user
// scripts keep the default policy. Pair with g2_dataless_leave on reused threads.
static inline G2DatalessGuard g2_dataless_enter(void) {
    int prev = getiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD);
    if (prev < 0 || prev == IOPOL_MATERIALIZE_DATALESS_FILES_OFF)
        return (G2DatalessGuard){ .previous = prev, .restore = false };
    if (setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD,
                       IOPOL_MATERIALIZE_DATALESS_FILES_OFF) != 0)
        return (G2DatalessGuard){ .previous = prev, .restore = false };
    return (G2DatalessGuard){ .previous = prev, .restore = true };
}

static inline void g2_dataless_leave(G2DatalessGuard guard) {
    if (!guard.restore) return;
    int saved = errno;
    (void)setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_THREAD, guard.previous);
    errno = saved;
}

// What Switchblade's floating panels share: a transparent, dark, unanimated panel that floats at level on
// every Space and over full-screen apps, and stays up when Switchblade is not the active app. The caller
// sets its shadow and whether its background drags it.
static inline void g2_hud_panel_configure(NSPanel *p, NSWindowLevel level, BOOL becomesKeyOnlyIfNeeded) {
    p.floatingPanel = YES;
    p.level = level;
    p.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                           NSWindowCollectionBehaviorFullScreenAuxiliary |
                           NSWindowCollectionBehaviorStationary |
                           NSWindowCollectionBehaviorIgnoresCycle;
    p.hidesOnDeactivate = NO;
    p.becomesKeyOnlyIfNeeded = becomesKeyOnlyIfNeeded;
    p.releasedWhenClosed = NO;
    p.canHide = NO;
    p.animationBehavior = NSWindowAnimationBehaviorNone;
    p.opaque = NO;
    p.backgroundColor = [NSColor clearColor];
    p.appearance = [NSAppearance appearanceNamed:NSAppearanceNameVibrantDark];
}