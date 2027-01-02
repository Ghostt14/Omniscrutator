// Global macOS snippet auto-expansion over a listen-only CGEventTap (libs/switchblade_host/mac/snippets_mac.m).
// - Never runs in headless mode or without Accessibility trust; never logs typed characters.
// - Clears its 64-UTF16 buffer immediately under Carbon Secure Event Input, password managers, or Switchblade focus.
// - Hands matched templates to Blood via snippets_pending / snippets_take / snippets_apply so
//   src/snippet_format.blood is the sole placeholder and {cursor} expander, then pastes via
//   desktop_ax_mac.m's transient snapshot/restore transaction, stepping the caret back for {cursor}.
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#import <Cocoa/Cocoa.h>
#import <Carbon/Carbon.h>
#import <ApplicationServices/ApplicationServices.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "switchblade_internal.h"
#include "tap_guard.h"
#include "switchblade_mac_util.h"

#define SNIP_RING_UTF16_CAP    64u
#define SNIP_KW_MAX_UTF16      32u
#define SNIP_MAX_TEMPLATE_UTF8 16384u
#define SNIP_AUTOEXPAND_MAX    (262144u + SNIP_MAX_TEMPLATE_UTF8)
#define SNIP_MAX_RULES         512u
#define SNIP_IDLE_RESET_NS     5000000000uLL
#define SNIP_PENDING_TTL_NS    2000000000uLL
#define SNIP_CURSOR_MAX        1024uLL

static inline bool snip_is_word_char(UTF32Char c) {
    if (c < 0x80u) return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    return CFCharacterSetIsLongCharacterMember(CFCharacterSetGetPredefined(kCFCharacterSetAlphaNumeric), c);
}

static inline bool snip_utf16_ends_word(const unichar *buf, uint32_t len) {
    if (len == 0u) return false;
    UTF32Char c = buf[len - 1u];
    if (len >= 2u && CFStringIsSurrogateLowCharacter((UniChar)c) &&
        CFStringIsSurrogateHighCharacter(buf[len - 2u])) {
        c = CFStringGetLongCharacterForSurrogatePair(buf[len - 2u], (UniChar)c);
    }
    return snip_is_word_char(c);
}

@interface SwitchbladeSnippetRule : NSObject
@property (nonatomic, copy) NSData *templateUtf8;
@property (nonatomic, assign) NSUInteger kwLen;
@property (nonatomic, assign) bool requiresWordBoundary;
- (const unichar *)kwChars;
@end

@implementation SwitchbladeSnippetRule {
    unichar _kwBuf[SNIP_KW_MAX_UTF16];
}

- (instancetype)initWithKeyword:(NSString *)kw templateUtf8:(NSData *)tplUtf8 {
    self = [super init];
    if (self) {
        _templateUtf8 = [tplUtf8 copy];
        _kwLen = kw.length;
        [kw getCharacters:_kwBuf range:NSMakeRange(0, _kwLen)];
        UTF32Char c0 = _kwBuf[0];
        if (_kwLen >= 2u && CFStringIsSurrogateHighCharacter(_kwBuf[0]) &&
            CFStringIsSurrogateLowCharacter(_kwBuf[1])) {
            c0 = CFStringGetLongCharacterForSurrogatePair(_kwBuf[0], _kwBuf[1]);
        }
        _requiresWordBoundary = snip_is_word_char(c0);
    }
    return self;
}

- (const unichar *)kwChars {
    return _kwBuf;
}
@end

typedef struct {
    bool     active;
    pid_t    pid;
    uint32_t kw_len;
    uint64_t epoch;
    uint64_t at_ns;
    char    *tpl;
    uint32_t tpl_len;
} SnipPending;

typedef struct {
    bool     active;
    pid_t    pid;
    uint32_t kw_len;
    uint64_t epoch;
    uint64_t at_ns;
} SnipInFlight;

static _Atomic uint64_t g_snip_host = 0uLL;
static _Atomic bool     g_snip_panel_visible = false;
static _Atomic uint64_t g_snip_epoch = 0uLL;
static _Atomic bool     g_snip_has_pending = false;
static pthread_mutex_t  g_snip_mu = PTHREAD_MUTEX_INITIALIZER;
static NSArray<SwitchbladeSnippetRule *> *g_snip_rules = nil;
static unichar          g_snip_buf[SNIP_RING_UTF16_CAP];
static uint32_t         g_snip_buf_len = 0u;
static bool             g_snip_boundary_before = true;
static uint64_t         g_snip_last_key_ns = 0uLL;
static SnipPending      g_snip_pending;
static SnipInFlight     g_snip_in_flight;
static CFMachPortRef    g_snip_tap = NULL;
static CFRunLoopSourceRef g_snip_rl_src = NULL;
static id               g_snip_ws_obs = nil;
static uint64_t         g_snip_generation;
static uint64_t         g_snip_retry;
static bool             g_snip_installing;
static void snip_teardown_on_main(void);
static bool snip_install_on_main(void);


static uint64_t snip_now_ns(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) {
        if (mach_timebase_info(&tb) != KERN_SUCCESS || tb.numer == 0 || tb.denom == 0) {
            tb.numer = 1;
            tb.denom = 1;
        }
    }
    return (mach_absolute_time() * (uint64_t)tb.numer) / (uint64_t)tb.denom;
}

static inline bool snip_is_stale(uint64_t at_ns, uint64_t now_ns) {
    return at_ns == 0uLL || now_ns < at_ns || (now_ns - at_ns) > SNIP_PENDING_TTL_NS;
}

static void snip_clear_pending_locked(void) {
    if (g_snip_pending.tpl) {
        memset(g_snip_pending.tpl, 0, (size_t)g_snip_pending.tpl_len);
        free(g_snip_pending.tpl);
    }
    memset(&g_snip_pending, 0, sizeof(g_snip_pending));
    atomic_store_explicit(&g_snip_has_pending, false, memory_order_release);
}

static inline void snip_clear_in_flight_locked(void) {
    memset(&g_snip_in_flight, 0, sizeof(g_snip_in_flight));
}

static inline void snip_cancel_candidates_locked(void) {
    snip_clear_pending_locked();
    snip_clear_in_flight_locked();
    atomic_fetch_add_explicit(&g_snip_epoch, 1uLL, memory_order_acq_rel);
}

static inline void snip_clear_buffer_locked(void) {
    if (g_snip_buf_len > 0u) {
        memset(g_snip_buf, 0, sizeof(g_snip_buf));
        g_snip_buf_len = 0u;
    }
    g_snip_boundary_before = true;
    snip_cancel_candidates_locked();
}

static inline void snip_reset_if_idle_locked(uint64_t now_ns) {
    if (g_snip_last_key_ns == 0uLL || now_ns <= g_snip_last_key_ns ||
        (now_ns - g_snip_last_key_ns) <= SNIP_IDLE_RESET_NS) return;
    bool boundary = (g_snip_buf_len > 0u)
        ? !snip_utf16_ends_word(g_snip_buf, g_snip_buf_len)
        : g_snip_boundary_before;
    snip_clear_buffer_locked();
    g_snip_boundary_before = boundary;
}

static void snip_clear_buffer(void) {
    pthread_mutex_lock(&g_snip_mu);
    snip_clear_buffer_locked();
    pthread_mutex_unlock(&g_snip_mu);
}

static bool snip_target_is_safe(pid_t expected_pid) {
    if (expected_pid <= 0 || expected_pid == getpid()) return false;
    if (!switchblade_session_on_console()) return false;
    if (atomic_load_explicit(&g_snip_panel_visible, memory_order_acquire)) return false;
    if (IsSecureEventInputEnabled()) return false;
    if ([NSRunningApplication currentApplication].active) return false;
    NSRunningApplication *front = [NSWorkspace sharedWorkspace].frontmostApplication;
    if (!front || front.terminated || front.processIdentifier != expected_pid) return false;
    if (ax_is_password_manager_bundle(front.bundleIdentifier)) return false;
    return true;
}

static NSString *snip_unescape_tsv(NSString *raw) {
    if (!raw || raw.length == 0) return @"";
    if ([raw rangeOfString:@"\\"].location == NSNotFound) return raw;
    NSUInteger n = raw.length;
    unichar *in = (unichar *)malloc(n * sizeof(unichar));
    unichar *out = (unichar *)malloc(n * sizeof(unichar));
    if (!in || !out) {
        free(in);
        free(out);
        return raw;
    }
    [raw getCharacters:in range:NSMakeRange(0, n)];
    NSUInteger o = 0;
    for (NSUInteger i = 0; i < n; i++) {
        if (in[i] == '\\' && i + 1u < n) {
            unichar nx = in[++i];
            if (nx == 't') out[o++] = '\t';
            else if (nx == 'n') out[o++] = '\n';
            else if (nx == 'r') out[o++] = '\r';
            else if (nx == '\\') out[o++] = '\\';
            else {
                out[o++] = '\\';
                out[o++] = nx;
            }
        } else {
            out[o++] = in[i];
        }
    }
    NSString *res = [[NSString alloc] initWithCharacters:out length:o];
    free(in);
    free(out);
    return res ?: @"";
}

static NSArray<SwitchbladeSnippetRule *> *snip_parse_tsv(const uint8_t *tsv, uint64_t tsv_len) {
    if (!tsv || tsv_len == 0) return @[];
    NSString *raw = g2_ns_from_utf8(tsv, tsv_len);
    if (!raw || raw.length == 0) return @[];

    NSMutableArray<SwitchbladeSnippetRule *> *rules = [NSMutableArray array];
    NSCharacterSet *ws = [NSCharacterSet whitespaceAndNewlineCharacterSet];
    for (NSString *rawLine in [raw componentsSeparatedByString:@"\n"]) {
        if (rules.count >= SNIP_MAX_RULES) break;
        NSString *line = [rawLine hasSuffix:@"\r"]
            ? [rawLine substringToIndex:(rawLine.length - 1u)]
            : rawLine;
        NSString *trimmed = [line stringByTrimmingCharactersInSet:ws];
        if (trimmed.length == 0 || [trimmed hasPrefix:@"#"]) continue;
        if ([trimmed isEqualToString:@"SWITCHBLADE_SNIPPETS_V1"] ||
            [trimmed isEqualToString:@"KNIFE_SNIPPETS_V1"]) {
            continue;
        }
        NSArray<NSString *> *cols = [line componentsSeparatedByString:@"\t"];
        if (cols.count < 2) continue;

        NSString *kw = [snip_unescape_tsv(cols[0]) stringByTrimmingCharactersInSet:ws];
        if (kw.length < 2u || kw.length > SNIP_KW_MAX_UTF16) continue;

        NSString *tpl = nil;
        if (cols.count == 2 || cols.count == 3) {
            tpl = snip_unescape_tsv(cols[1]);
        } else {
            NSMutableString *joined = [NSMutableString stringWithString:snip_unescape_tsv(cols[3])];
            for (NSUInteger k = 4; k < cols.count; k++) {
                [joined appendString:@"\t"];
                [joined appendString:snip_unescape_tsv(cols[k])];
            }
            tpl = joined;
        }
        if (!tpl || tpl.length == 0) continue;
        NSData *tplData = [tpl dataUsingEncoding:NSUTF8StringEncoding];
        if (!tplData || tplData.length == 0u || tplData.length > SNIP_MAX_TEMPLATE_UTF8) continue;
        [rules addObject:[[SwitchbladeSnippetRule alloc] initWithKeyword:kw templateUtf8:tplData]];
    }

    [rules sortUsingComparator:^NSComparisonResult(SwitchbladeSnippetRule *a, SwitchbladeSnippetRule *b) {
        if (a.kwLen != b.kwLen) return (b.kwLen > a.kwLen) ? NSOrderedDescending : NSOrderedAscending;
        return NSOrderedSame;
    }];
    return rules;
}

static CGEventRef snip_event_tap_cb(CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *refcon) {
    (void)proxy;
    (void)refcon;

    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        snip_clear_buffer();
        g_snip_retry = tap_retry_deadline(g_snip_retry, snip_now_ns(), type == kCGEventTapDisabledByTimeout);
        uint64_t generation = g_snip_generation;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (generation != g_snip_generation) return;
            snip_teardown_on_main();
            if (atomic_load(&g_snip_host)) snip_install_on_main();
        });
        return event;
    }

    if (!event) return event;
    if ((uint64_t)CGEventGetIntegerValueField(event, kCGEventSourceUserData) == SWITCHBLADE_SYNTH_EVENT_TAG) {
        return event;
    }

    if (type == kCGEventLeftMouseDown || type == kCGEventRightMouseDown || type == kCGEventOtherMouseDown) {
        snip_clear_buffer();
        return event;
    }

    if (type != kCGEventKeyDown) return event;

    if (!switchblade_session_on_console() ||
        atomic_load_explicit(&g_snip_panel_visible, memory_order_acquire) ||
        IsSecureEventInputEnabled()) {
        snip_clear_buffer();
        return event;
    }

    pid_t front_pid = 0;
    @autoreleasepool {
        if ([NSRunningApplication currentApplication].active) {
            snip_clear_buffer();
            return event;
        }
        NSRunningApplication *front = [NSWorkspace sharedWorkspace].frontmostApplication;
        if (!front || ax_is_password_manager_bundle(front.bundleIdentifier)) {
            snip_clear_buffer();
            return event;
        }
        front_pid = front.processIdentifier;
    }

    CGEventFlags flags = CGEventGetFlags(event);
    if ((flags & (kCGEventFlagMaskCommand | kCGEventFlagMaskControl)) != 0) {
        snip_clear_buffer();
        return event;
    }

    CGKeyCode kc = (CGKeyCode)CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
    uint64_t now_ns = snip_now_ns();

    if (CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat) != 0) {
        UniChar rep[4];
        UniCharCount rep_len = 0;
        CGEventKeyboardGetUnicodeString(event, 4, &rep_len, rep);
        bool boundary = (kc == (CGKeyCode)51) || !snip_utf16_ends_word(rep, (uint32_t)rep_len);
        pthread_mutex_lock(&g_snip_mu);
        snip_clear_buffer_locked();
        g_snip_boundary_before = boundary;
        g_snip_last_key_ns = now_ns;
        pthread_mutex_unlock(&g_snip_mu);
        return event;
    }

    // Plain Backspace pops one character (or UTF-16 surrogate pair). Modified Backspace
    // (Option+Delete, Shift+Delete, Fn+Delete) deletes an app-defined span or forward, so clear.
    if (kc == (CGKeyCode)51) {
        const CGEventFlags mod_delete = kCGEventFlagMaskAlternate |
                                        kCGEventFlagMaskShift |
                                        kCGEventFlagMaskSecondaryFn;
        pthread_mutex_lock(&g_snip_mu);
        if ((flags & mod_delete) != 0) {
            snip_clear_buffer_locked();
        } else {
            if (g_snip_buf_len > 0u) {
                g_snip_buf_len--;
                if (g_snip_buf_len > 0u &&
                    g_snip_buf[g_snip_buf_len] >= 0xDC00u && g_snip_buf[g_snip_buf_len] <= 0xDFFFu &&
                    g_snip_buf[g_snip_buf_len - 1u] >= 0xD800u && g_snip_buf[g_snip_buf_len - 1u] <= 0xDBFFu) {
                    g_snip_buf_len--;
                }
            }
            snip_reset_if_idle_locked(now_ns);
            snip_cancel_candidates_locked();
        }
        g_snip_last_key_ns = now_ns;
        pthread_mutex_unlock(&g_snip_mu);
        return event;
    }

    // Escape, Return, Enter, Tab, Forward Delete, Home/End/Page/Arrows reset the buffer.
    if (kc == 53 || kc == 36 || kc == 76 || kc == 48 || kc == 117 ||
        kc == 115 || kc == 119 || kc == 116 || kc == 121 ||
        (kc >= 123 && kc <= 126)) {
        snip_clear_buffer();
        return event;
    }

    UniChar typed[16];
    UniCharCount typed_len = 0;
    CGEventKeyboardGetUnicodeString(event, 16, &typed_len, typed);
    if (typed_len == 0) return event;
    if (typed[0] < 0x20u || typed[0] == 0x7Fu || (typed[0] >= 0xF700u && typed[0] <= 0xF8FFu)) {
        snip_clear_buffer();
        return event;
    }
    if (typed_len > SNIP_RING_UTF16_CAP) {
        snip_clear_buffer();
        return event;
    }

    NSData *matched_tpl = nil;
    uint32_t matched_kw_len = 0u;
    uint64_t matched_epoch = 0uLL;

    pthread_mutex_lock(&g_snip_mu);
    snip_reset_if_idle_locked(now_ns);
    g_snip_last_key_ns = now_ns;

    uint32_t add_n = (uint32_t)typed_len;
    if (g_snip_buf_len + add_n > SNIP_RING_UTF16_CAP) {
        uint32_t drop = (g_snip_buf_len + add_n) - SNIP_RING_UTF16_CAP;
        g_snip_boundary_before = !snip_utf16_ends_word(g_snip_buf, drop);
        memmove(g_snip_buf, g_snip_buf + drop, (size_t)(g_snip_buf_len - drop) * sizeof(unichar));
        g_snip_buf_len -= drop;
    }
    memcpy(g_snip_buf + g_snip_buf_len, typed, (size_t)add_n * sizeof(unichar));
    g_snip_buf_len += add_n;

    for (SwitchbladeSnippetRule *rule in g_snip_rules) {
        uint32_t klen = (uint32_t)rule.kwLen;
        if (klen < 2u || klen > g_snip_buf_len) continue;
        uint32_t start = g_snip_buf_len - klen;
        if (memcmp(g_snip_buf + start, [rule kwChars], (size_t)klen * sizeof(unichar)) != 0) continue;
        if (rule.requiresWordBoundary) {
            bool at_boundary = (start == 0u)
                ? g_snip_boundary_before
                : !snip_utf16_ends_word(g_snip_buf, start);
            if (!at_boundary) continue;
        }
        matched_tpl = rule.templateUtf8;
        matched_kw_len = klen;
        snip_clear_buffer_locked();
        matched_epoch = atomic_load_explicit(&g_snip_epoch, memory_order_acquire);
        break;
    }
    if (!matched_tpl) {
        snip_cancel_candidates_locked();
    }
    pthread_mutex_unlock(&g_snip_mu);

    if (matched_tpl && matched_kw_len >= 2u && matched_kw_len <= SNIP_KW_MAX_UTF16) {
        NSData *tpl_copy = matched_tpl;
        uint32_t kw_len = matched_kw_len;
        uint64_t epoch = matched_epoch;
        dispatch_after(
            dispatch_time(DISPATCH_TIME_NOW, (int64_t)(10 * NSEC_PER_MSEC)),
            dispatch_get_main_queue(),
            ^{
                if (atomic_load_explicit(&g_snip_epoch, memory_order_acquire) != epoch) return;
                uint64_t saved_host = atomic_load_explicit(&g_snip_host, memory_order_acquire);
                uint64_t live = (saved_host != 0uLL) ? switchblade_desktop_live_host(saved_host) : 0uLL;
                if (live == 0uLL || !switchblade_mac_ax_is_trusted()) return;
                @autoreleasepool {
                    if (!snip_target_is_safe(front_pid)) return;
                    NSUInteger tlen = tpl_copy.length;
                    if (tlen == 0u || tlen > SNIP_MAX_TEMPLATE_UTF8) return;
                    char *buf = (char *)malloc((size_t)tlen + 1u);
                    if (!buf) return;
                    memcpy(buf, tpl_copy.bytes, (size_t)tlen);
                    buf[tlen] = '\0';

                    bool queued = false;
                    pthread_mutex_lock(&g_snip_mu);
                    if (atomic_load_explicit(&g_snip_epoch, memory_order_acquire) == epoch &&
                        atomic_load_explicit(&g_snip_host, memory_order_acquire) == saved_host &&
                        !atomic_load_explicit(&g_snip_panel_visible, memory_order_acquire)) {
                        snip_clear_pending_locked();
                        snip_clear_in_flight_locked();
                        g_snip_pending.active = true;
                        g_snip_pending.pid = front_pid;
                        g_snip_pending.kw_len = kw_len;
                        g_snip_pending.epoch = epoch;
                        g_snip_pending.at_ns = snip_now_ns();
                        g_snip_pending.tpl = buf;
                        g_snip_pending.tpl_len = (uint32_t)tlen;
                        atomic_store_explicit(&g_snip_has_pending, true, memory_order_release);
                        buf = NULL;
                        queued = true;
                    }
                    pthread_mutex_unlock(&g_snip_mu);
                    if (buf) {
                        memset(buf, 0, (size_t)tlen);
                        free(buf);
                    }
                    if (queued) {
                        switchblade_desktop_notify_host(live, 0);
                    }
                }
            }
        );
    }

    return event;
}

static void snip_close_tap(CFMachPortRef tap) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        CFMachPortInvalidate(tap);
        CFRelease(tap);
    });
}

static void snip_teardown_on_main(void) {
    g_snip_generation++;
    g_snip_installing = false;
    if (g_snip_ws_obs) {
        [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:g_snip_ws_obs];
        g_snip_ws_obs = nil;
    }
    if (g_snip_rl_src) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), g_snip_rl_src, kCFRunLoopCommonModes);
        CFRelease(g_snip_rl_src);
        g_snip_rl_src = NULL;
    }
    if (g_snip_tap) {
        snip_close_tap(g_snip_tap);
        g_snip_tap = NULL;
    }
    snip_clear_buffer();
}

// This tap only receives copies. Keep delivery with the AppKit focus and
// password-manager guards so no unvetted keystrokes queue up in the app.
// Port creation (which checks access) and destruction run off main.
static bool snip_install_on_main(void) {
    if (g_snip_tap || g_snip_installing) return true;
    if (!switchblade_mac_ax_is_trusted() || g_snip_retry == UINT64_MAX) return false;
    // Keep synced rules while off-console so returning to the console reinstalls the tap.
    if (!switchblade_session_on_console()) return true;
    g_snip_installing = true;
    uint64_t generation = ++g_snip_generation;
    uint64_t now = snip_now_ns();
    if (now < g_snip_retry) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(g_snip_retry - now)), dispatch_get_main_queue(), ^{
            if (generation != g_snip_generation) return;
            g_snip_installing = false;
            if (atomic_load(&g_snip_host)) snip_install_on_main();
        });
        return true;
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventLeftMouseDown) |
                           CGEventMaskBit(kCGEventRightMouseDown) | CGEventMaskBit(kCGEventOtherMouseDown);
        CFMachPortRef tap = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap,
                                             kCGEventTapOptionListenOnly, mask, snip_event_tap_cb, NULL);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (generation != g_snip_generation) {
                if (tap) snip_close_tap(tap);
                return;
            }
            g_snip_installing = false;
            if (!tap) return;
            if (!atomic_load(&g_snip_host) || !switchblade_mac_ax_is_trusted() || !switchblade_session_on_console()) {
                snip_close_tap(tap);
                return;
            }
            g_snip_rl_src = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0);
            if (!g_snip_rl_src) {
                snip_close_tap(tap);
                return;
            }
            g_snip_tap = tap;
            CFRunLoopAddSource(CFRunLoopGetMain(), g_snip_rl_src, kCFRunLoopCommonModes);
            NSNotificationCenter *wsnc = NSWorkspace.sharedWorkspace.notificationCenter;
            g_snip_ws_obs = [wsnc addObserverForName:NSWorkspaceDidActivateApplicationNotification
                                              object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
                (void)note;
                snip_clear_buffer();
            }];
        });
    });
    return true;
}

void switchblade_snippets_on_console(bool on_console) {
    if (!on_console) {
        atomic_fetch_add_explicit(&g_snip_epoch, 1uLL, memory_order_acq_rel);
        snip_teardown_on_main();
        return;
    }
    if (atomic_load_explicit(&g_snip_host, memory_order_acquire)) {
        (void)snip_install_on_main();
    }
}

void switchblade_snippets_on_panel_visible(bool visible) {
    if (visible) {
        atomic_fetch_add_explicit(&g_snip_epoch, 1uLL, memory_order_acq_rel);
        atomic_store_explicit(&g_snip_panel_visible, true, memory_order_release);
        snip_clear_buffer();
    } else {
        atomic_store_explicit(&g_snip_panel_visible, false, memory_order_release);
    }
}

void switchblade_snippets_shutdown(void) {
    pthread_mutex_lock(&g_snip_mu);
    atomic_store_explicit(&g_snip_host, 0uLL, memory_order_release);
    g_snip_rules = nil;
    snip_clear_buffer_locked();
    pthread_mutex_unlock(&g_snip_mu);

    if ([NSThread isMainThread]) {
        snip_teardown_on_main();
    } else {
        dispatch_sync(dispatch_get_main_queue(), ^{
            snip_teardown_on_main();
        });
    }
}

uint64_t switchblade_mac_snippets_sync(uint64_t host, const uint8_t *tsv, uint64_t tsv_len) {
    if (host == 0uLL) return 0uLL;
    uint64_t live = switchblade_desktop_live_host(host);
    if (live == 0uLL) {
        if (switchblade_desktop_is_headless()) switchblade_snippets_shutdown();
        return 0uLL;
    }
    @autoreleasepool {
        if (!tsv || tsv_len == 0uLL || !switchblade_mac_ax_is_trusted()) {
            switchblade_snippets_shutdown();
            return 0uLL;
        }

        NSArray<SwitchbladeSnippetRule *> *rules = snip_parse_tsv(tsv, tsv_len);
        if (rules.count == 0u) {
            switchblade_snippets_shutdown();
            return 0uLL;
        }

        pthread_mutex_lock(&g_snip_mu);
        atomic_store_explicit(&g_snip_host, live, memory_order_release);
        g_snip_rules = rules;
        snip_clear_buffer_locked();
        pthread_mutex_unlock(&g_snip_mu);

        __block bool active = false;
        if ([NSThread isMainThread]) {
            active = snip_install_on_main();
        } else {
            dispatch_sync(dispatch_get_main_queue(), ^{
                active = snip_install_on_main();
            });
        }
        if (!active) {
            pthread_mutex_lock(&g_snip_mu);
            atomic_store_explicit(&g_snip_host, 0uLL, memory_order_release);
            g_snip_rules = nil;
            snip_clear_buffer_locked();
            pthread_mutex_unlock(&g_snip_mu);
            return 0uLL;
        }
        return (uint64_t)rules.count;
    }
}

// Fast-path check for a queued snippet candidate before Blood allocates a take buffer.
uint64_t switchblade_mac_snippets_pending(uint64_t host) {
    if (host == 0uLL || !atomic_load_explicit(&g_snip_has_pending, memory_order_acquire)) {
        return 0uLL;
    }
    uint64_t saved_host = atomic_load_explicit(&g_snip_host, memory_order_acquire);
    if (saved_host == 0uLL || host != saved_host || switchblade_desktop_live_host(host) == 0uLL) {
        return 0uLL;
    }

    pid_t pid = 0;
    uint64_t epoch = 0uLL;
    pthread_mutex_lock(&g_snip_mu);
    if (atomic_load_explicit(&g_snip_host, memory_order_acquire) != host) {
        pthread_mutex_unlock(&g_snip_mu);
        return 0uLL;
    }
    if (!g_snip_pending.active || snip_is_stale(g_snip_pending.at_ns, snip_now_ns()) ||
        atomic_load_explicit(&g_snip_epoch, memory_order_acquire) != g_snip_pending.epoch) {
        snip_clear_pending_locked();
        pthread_mutex_unlock(&g_snip_mu);
        return 0uLL;
    }
    pid = g_snip_pending.pid;
    epoch = g_snip_pending.epoch;
    pthread_mutex_unlock(&g_snip_mu);

    @autoreleasepool {
        if (atomic_load_explicit(&g_snip_epoch, memory_order_acquire) != epoch ||
            !AXIsProcessTrusted() || !snip_target_is_safe(pid)) {
            pthread_mutex_lock(&g_snip_mu);
            if (g_snip_pending.active && g_snip_pending.epoch == epoch) {
                snip_clear_pending_locked();
            }
            pthread_mutex_unlock(&g_snip_mu);
            return 0uLL;
        }
    }
    return 1uLL;
}

// Move the pending candidate into g_snip_in_flight and emit "<kw_utf16_len>\n<template_utf8>".
uint64_t switchblade_mac_snippets_take(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (host == 0uLL || !buf || cap == 0uLL) return 0uLL;
    uint64_t saved_host = atomic_load_explicit(&g_snip_host, memory_order_acquire);
    if (saved_host == 0uLL || host != saved_host || switchblade_desktop_live_host(host) == 0uLL) {
        return 0uLL;
    }

    pthread_mutex_lock(&g_snip_mu);
    uint64_t now_ns = snip_now_ns();
    if (atomic_load_explicit(&g_snip_host, memory_order_acquire) != host) {
        pthread_mutex_unlock(&g_snip_mu);
        return 0uLL;
    }
    if (!g_snip_pending.active || !g_snip_pending.tpl ||
        g_snip_pending.tpl_len == 0u || g_snip_pending.tpl_len > SNIP_MAX_TEMPLATE_UTF8 ||
        g_snip_pending.kw_len < 2u || g_snip_pending.kw_len > SNIP_KW_MAX_UTF16 ||
        snip_is_stale(g_snip_pending.at_ns, now_ns) ||
        atomic_load_explicit(&g_snip_epoch, memory_order_acquire) != g_snip_pending.epoch) {
        snip_clear_pending_locked();
        pthread_mutex_unlock(&g_snip_mu);
        return 0uLL;
    }

    char hdr[4];
    uint32_t hlen = 0u;
    if (g_snip_pending.kw_len >= 10u) hdr[hlen++] = (char)('0' + (g_snip_pending.kw_len / 10u) % 10u);
    hdr[hlen++] = (char)('0' + g_snip_pending.kw_len % 10u);
    uint64_t need = (uint64_t)hlen + 1uLL + (uint64_t)g_snip_pending.tpl_len;
    if (need > cap) {
        snip_clear_pending_locked();
        pthread_mutex_unlock(&g_snip_mu);
        return 0uLL;
    }

    memcpy(buf, hdr, (size_t)hlen);
    buf[hlen] = '\n';
    memcpy(buf + hlen + 1u, g_snip_pending.tpl, (size_t)g_snip_pending.tpl_len);

    g_snip_in_flight.active = true;
    g_snip_in_flight.pid = g_snip_pending.pid;
    g_snip_in_flight.kw_len = g_snip_pending.kw_len;
    g_snip_in_flight.epoch = g_snip_pending.epoch;
    g_snip_in_flight.at_ns = g_snip_pending.at_ns;
    pid_t pid = g_snip_in_flight.pid;
    uint64_t epoch = g_snip_in_flight.epoch;
    snip_clear_pending_locked();
    pthread_mutex_unlock(&g_snip_mu);

    @autoreleasepool {
        if (atomic_load_explicit(&g_snip_epoch, memory_order_acquire) != epoch ||
            !AXIsProcessTrusted() || !snip_target_is_safe(pid)) {
            pthread_mutex_lock(&g_snip_mu);
            if (g_snip_in_flight.active && g_snip_in_flight.epoch == epoch) {
                snip_clear_in_flight_locked();
            }
            pthread_mutex_unlock(&g_snip_mu);
            memset(buf, 0, (size_t)need);
            return 0uLL;
        }
    }
    return need;
}

// Consume g_snip_in_flight, re-check every focus and safety guard, and paste into the saved PID.
uint64_t switchblade_mac_snippets_apply(uint64_t host, const uint8_t *text, uint64_t text_len, uint64_t cursor_back) {
    if (host == 0uLL) return 0uLL;
    uint64_t saved_host = atomic_load_explicit(&g_snip_host, memory_order_acquire);
    if (saved_host == 0uLL || host != saved_host) return 0uLL;

    SnipInFlight inflight;
    memset(&inflight, 0, sizeof(inflight));
    pthread_mutex_lock(&g_snip_mu);
    if (atomic_load_explicit(&g_snip_host, memory_order_acquire) == host) {
        inflight = g_snip_in_flight;
        snip_clear_in_flight_locked();
    }
    pthread_mutex_unlock(&g_snip_mu);

    if (!inflight.active || switchblade_desktop_live_host(host) == 0uLL) return 0uLL;
    if (!text || text_len == 0uLL || text_len > SNIP_AUTOEXPAND_MAX) return 0uLL;
    if (inflight.kw_len < 2u || inflight.kw_len > SNIP_KW_MAX_UTF16 ||
        snip_is_stale(inflight.at_ns, snip_now_ns()) ||
        atomic_load_explicit(&g_snip_epoch, memory_order_acquire) != inflight.epoch) {
        return 0uLL;
    }
    if (!ax_can_post_events()) return 0uLL;

    @autoreleasepool {
        if (!snip_target_is_safe(inflight.pid)) return 0uLL;
        NSString *expanded = g2_ns_from_utf8(text, text_len);
        if (!expanded || expanded.length == 0u) return 0uLL;
        if (atomic_load_explicit(&g_snip_epoch, memory_order_acquire) != inflight.epoch ||
            !snip_target_is_safe(inflight.pid)) {
            return 0uLL;
        }
        uint64_t step_back = (cursor_back <= SNIP_CURSOR_MAX) ? cursor_back : 0uLL;
        switchblade_desktop_expand_snippet_for_pid(inflight.pid, (NSUInteger)inflight.kw_len, expanded, step_back);
        return 1uLL;
    }
}
