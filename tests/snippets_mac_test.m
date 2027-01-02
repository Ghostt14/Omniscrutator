// Regression tests for macOS global snippet auto-expansion key buffering (#771).
// Feeds synthetic CGEventRef key-down events directly to snip_event_tap_cb with
// fake workspace/app objects, a deterministic clock, and captured dispatch_after
// blocks. Never installs a real CGEventTap, touches TCC, or posts system events.
//
// Compile & run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework Carbon -framework ApplicationServices \
//     tests/snippets_mac_test.m -o /tmp/snippets_mac_test && /tmp/snippets_mac_test
#import <Cocoa/Cocoa.h>
#import <Carbon/Carbon.h>
#import <ApplicationServices/ApplicationServices.h>
#include <mach/mach_time.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "switchblade_internal.h"
#include "tap_guard.h"
#include "switchblade_mac_util.h"

@interface FakeRunningApp : NSObject
@property (nonatomic, assign) BOOL active;
@property (nonatomic, assign) BOOL terminated;
@property (nonatomic, assign) pid_t processIdentifier;
@property (nonatomic, copy) NSString *bundleIdentifier;
+ (instancetype)currentApplication;
@end

static FakeRunningApp *g_fake_self_app;
static FakeRunningApp *g_fake_front_app;

@implementation FakeRunningApp
+ (instancetype)currentApplication {
    return g_fake_self_app;
}
@end

@interface FakeWorkspace : NSObject
@property (nonatomic, strong) FakeRunningApp *frontmostApplication;
@property (nonatomic, strong) NSNotificationCenter *notificationCenter;
+ (instancetype)sharedWorkspace;
@end

static FakeWorkspace *g_fake_ws;

@implementation FakeWorkspace
+ (instancetype)sharedWorkspace {
    return g_fake_ws;
}
@end

static uint64_t g_fake_now_ns = 1000000000uLL;
static NSMutableArray<dispatch_block_t> *g_deferred_blocks;
static unsigned g_notify_count = 0;

static kern_return_t fake_timebase_info(mach_timebase_info_t info) {
    info->numer = 1;
    info->denom = 1;
    return KERN_SUCCESS;
}

static void fake_dispatch_after(dispatch_time_t when, dispatch_queue_t queue, dispatch_block_t block) {
    (void)when;
    (void)queue;
    [g_deferred_blocks addObject:[block copy]];
}

#define NSRunningApplication FakeRunningApp
#define NSWorkspace FakeWorkspace
#define IsSecureEventInputEnabled() false
#define AXIsProcessTrusted() true
#define mach_timebase_info(tb) fake_timebase_info(tb)
#define mach_absolute_time() g_fake_now_ns
#define dispatch_after(when, queue, block) fake_dispatch_after((when), (queue), (block))
#define CGEventTapCreate(loc, pos, opt, mask, cb, ctx) ((void)(loc), (void)(pos), (void)(opt), (void)(mask), (void)(cb), (void)(ctx), (CFMachPortRef)NULL)
#include "snippets_mac.m"
#undef CGEventTapCreate
#undef dispatch_after
#undef mach_absolute_time
#undef mach_timebase_info
#undef AXIsProcessTrusted
#undef IsSecureEventInputEnabled
#undef NSWorkspace
#undef NSRunningApplication

bool switchblade_desktop_is_headless(void) { return false; }
bool switchblade_session_on_console(void) { return true; }
bool ax_can_post_events(void) { return true; }
bool ax_is_password_manager_bundle(NSString *bid) { (void)bid; return false; }
uint64_t switchblade_mac_ax_is_trusted(void) { return 1uLL; }
uint64_t switchblade_desktop_live_host(uint64_t host) { return host; }
void switchblade_desktop_notify_host(uint64_t host, int32_t menu_a) {
    (void)host;
    (void)menu_a;
    g_notify_count++;
}
static unsigned g_expand_count = 0;
static NSUInteger g_last_expand_len = 0;
static uint64_t g_last_expand_back = 0;

void switchblade_desktop_expand_snippet_for_pid(pid_t pid, NSUInteger count, NSString *text, uint64_t back) {
    (void)pid; (void)count;
    g_expand_count++;
    g_last_expand_len = text.length;
    g_last_expand_back = back;
}

static void reset_state(const char *tsv) {
    [g_deferred_blocks removeAllObjects];
    g_notify_count = 0;
    g_expand_count = 0;
    g_last_expand_len = 0;
    g_last_expand_back = 0;
    g_fake_now_ns += 60uLL * NSEC_PER_SEC;
    atomic_store_explicit(&g_snip_host, 1uLL, memory_order_release);
    atomic_store_explicit(&g_snip_panel_visible, false, memory_order_release);
    pthread_mutex_lock(&g_snip_mu);
    g_snip_rules = snip_parse_tsv((const uint8_t *)tsv, (uint64_t)strlen(tsv));
    snip_clear_buffer_locked();
    g_snip_last_key_ns = 0uLL;
    pthread_mutex_unlock(&g_snip_mu);
}

static void send_key_u16(CGKeyCode kc, CGEventFlags flags, const UniChar *chars, UniCharCount len, bool repeat) {
    g_fake_now_ns += 100uLL * NSEC_PER_MSEC;
    CGEventRef ev = CGEventCreateKeyboardEvent(NULL, kc, true);
    assert(ev != NULL);
    CGEventSetFlags(ev, flags);
    CGEventSetIntegerValueField(ev, kCGKeyboardEventAutorepeat, repeat ? 1 : 0);
    if (len > 0) {
        CGEventKeyboardSetUnicodeString(ev, len, chars);
    }
    assert(snip_event_tap_cb(NULL, kCGEventKeyDown, ev, NULL) == ev);
    CFRelease(ev);
}

static void send_key(CGKeyCode kc, CGEventFlags flags, UniChar ch) {
    send_key_u16(kc, flags, &ch, 1, false);
}

static void send_ascii(const char *s) {
    for (const char *p = s; *p; p++) {
        send_key(0, 0, (UniChar)(unsigned char)*p);
    }
}

static uint32_t flush_match(char *tpl_out, size_t tpl_cap) {
    NSArray<dispatch_block_t> *batch = [g_deferred_blocks copy];
    [g_deferred_blocks removeAllObjects];
    for (dispatch_block_t b in batch) b();

    uint32_t kw_len = 0;
    if (tpl_out && tpl_cap > 0) tpl_out[0] = '\0';
    pthread_mutex_lock(&g_snip_mu);
    if (g_snip_pending.active) {
        kw_len = g_snip_pending.kw_len;
        if (tpl_out && tpl_cap > 0) {
            size_t n = g_snip_pending.tpl_len < tpl_cap - 1 ? g_snip_pending.tpl_len : tpl_cap - 1;
            memcpy(tpl_out, g_snip_pending.tpl, n);
            tpl_out[n] = '\0';
        }
        snip_clear_pending_locked();
    }
    pthread_mutex_unlock(&g_snip_mu);
    return kw_len;
}

static bool is_ascii_alnum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

// Replay a simple text-field model: '<' is plain Delete, '~' is Option+Delete.
static void expect_field(const char *tsv, const char *keys, const char *want) {
    reset_state(tsv);
    char field[256] = {0};
    for (const char *s = keys; *s; s++) {
        size_t n = strlen(field);
        if (*s == '<') {
            if (n > 0) field[n - 1] = '\0';
            send_key((CGKeyCode)kVK_Delete, 0, 0x7Fu);
        } else if (*s == '~') {
            while (n > 0 && !is_ascii_alnum(field[n - 1])) field[--n] = '\0';
            while (n > 0 && is_ascii_alnum(field[n - 1])) field[--n] = '\0';
            send_key((CGKeyCode)kVK_Delete, kCGEventFlagMaskAlternate, 0x7Fu);
        } else {
            assert(n + 1 < sizeof(field));
            field[n] = *s;
            field[n + 1] = '\0';
            send_key(0, 0, (UniChar)(unsigned char)*s);
        }
        char tpl[64];
        uint32_t matched = flush_match(tpl, sizeof(tpl));
        if (matched > 0) {
            n = strlen(field);
            field[n > matched ? n - matched : 0] = '\0';
            assert(strlen(field) + strlen(tpl) < sizeof(field));
            strcat(field, tpl);
        }
    }
    if (strcmp(field, want) != 0) {
        fprintf(stderr, "FAIL keys=\"%s\" got=\"%s\" want=\"%s\"\n", keys, field, want);
        abort();
    }
}

static void expect_chord_resets_buffer(const char *label, CGKeyCode kc, CGEventFlags flags, UniChar ch) {
    const char *tsv = "brb\t[X]\n";
    char tpl[64];

    // Partial retype after the chord must not combine with stale "br".
    reset_state(tsv);
    send_ascii("Hello brx");
    assert(flush_match(tpl, sizeof(tpl)) == 0);
    send_key(kc, flags, ch);
    assert(g_snip_buf_len == 0u);
    assert(g_snip_boundary_before);
    send_ascii("b");
    if (flush_match(tpl, sizeof(tpl)) != 0) {
        fprintf(stderr, "FAIL chord %s did not clear buffer before 'b'\n", label);
        abort();
    }

    // Full retype after the chord must still match at the reset word boundary.
    reset_state(tsv);
    send_ascii("Hello brx");
    send_key(kc, flags, ch);
    send_ascii("brb");
    if (flush_match(tpl, sizeof(tpl)) != 3u || strcmp(tpl, "[X]") != 0) {
        fprintf(stderr, "FAIL chord %s blocked full retype of 'brb'\n", label);
        abort();
    }
}

static void send_ns(NSString *s) {
    for (NSUInteger i = 0; i < s.length; i++) {
        unichar c = [s characterAtIndex:i];
        if (i + 1u < s.length && CFStringIsSurrogateHighCharacter(c) &&
            CFStringIsSurrogateLowCharacter([s characterAtIndex:i + 1u])) {
            UniChar pair[2] = { c, [s characterAtIndex:i + 1u] };
            send_key_u16(0, 0, pair, 2, false);
            i++;
        } else {
            send_key(0, 0, c);
        }
    }
}

static bool match_after_pause(const char *tsv, NSString *before, uint64_t pause_s, NSString *after) {
    reset_state(tsv);
    send_ns(before);
    g_fake_now_ns += pause_s * NSEC_PER_SEC;
    send_ns(after);
    char tpl[64];
    return flush_match(tpl, sizeof(tpl)) > 0u;
}

static uint64_t apply_due_with_size(size_t text_len, uint64_t cursor_back) {
    reset_state(";due\tFollow up {cursor} {clipboard}\n");
    send_ascii(";due");
    NSArray<dispatch_block_t> *batch = [g_deferred_blocks copy];
    [g_deferred_blocks removeAllObjects];
    for (dispatch_block_t b in batch) b();
    uint8_t payload[256];
    uint64_t taken = switchblade_mac_snippets_take(1uLL, payload, sizeof(payload));
    assert(taken > 0uLL);
    uint8_t *text = (uint8_t *)malloc(text_len);
    assert(text != NULL);
    memset(text, 'x', text_len);
    g_expand_count = 0;
    g_last_expand_len = 0;
    g_last_expand_back = UINT64_MAX;
    uint64_t ok = switchblade_mac_snippets_apply(1uLL, text, (uint64_t)text_len, cursor_back);
    free(text);
    return ok;
}

static void test_apply_limits_1002(void) {
    assert(apply_due_with_size(1100u, 1024uLL) == 1uLL);
    assert(g_expand_count == 1u && g_last_expand_len == 1100u && g_last_expand_back == 1024uLL);

    // Past SNIP_CURSOR_MAX, still paste the snippet and skip stepping the caret back.
    assert(apply_due_with_size(1100u, 1025uLL) == 1uLL);
    assert(g_expand_count == 1u && g_last_expand_len == 1100u && g_last_expand_back == 0uLL);

    // Expansions above the old 32 KiB cap up to 256 KiB clipboard + 16 KiB template paste.
    assert(apply_due_with_size(32768u, 0uLL) == 1uLL && g_expand_count == 1u);
    assert(apply_due_with_size(32769u, 0uLL) == 1uLL && g_expand_count == 1u);
    assert(apply_due_with_size(SNIP_AUTOEXPAND_MAX, 0uLL) == 1uLL && g_expand_count == 1u);
    assert(apply_due_with_size(SNIP_AUTOEXPAND_MAX + 1u, 0uLL) == 0uLL && g_expand_count == 0u);
}

static void test_unicode_boundaries_1003(void) {
    const char *me = "me\tMy Company Ltd\n";
    assert(match_after_pause(me, @" ", 0, @"me"));
    assert(!match_after_pause(me, @"sa", 0, @"me"));
    assert(!match_after_pause(me, @"m\u00ea", 0, @"me"));
    assert(!match_after_pause(me, @"me\u0302", 0, @"me"));
    assert(!match_after_pause(me, @"\u043f", 0, @"me"));
    assert(!match_after_pause(me, @"\u03b1", 0, @"me"));
    assert(!match_after_pause(me, @"\u4e2d", 0, @"me"));
    assert(!match_after_pause(me, @"\uff21", 0, @"me"));
    assert(!match_after_pause(me, @"\U0001D41A", 0, @"me"));

    // Non-ASCII whitespace, punctuation, and emoji still count as word boundaries.
    assert(match_after_pause(me, @"\u00ab", 0, @"me"));
    assert(match_after_pause(me, @"\u2019", 0, @"me"));
    assert(match_after_pause(me, @"\u00a0", 0, @"me"));
    assert(match_after_pause(me, @"\U0001F600", 0, @"me"));

    // Keywords starting with a non-ASCII letter also require a word boundary.
    const char *ete = "\xc3\xa9t\xc3\xa9\tsummer\n";
    assert(match_after_pause(ete, @" ", 0, @"\u00e9t\u00e9"));
    assert(!match_after_pause(ete, @"b", 0, @"\u00e9t\u00e9"));

    // Autorepeated non-ASCII letter leaves the caret inside a word.
    reset_state(me);
    const UniChar e_circ = 0x00EAu;
    send_key_u16(0, 0, &e_circ, 1, true);
    send_ascii("me");
    char tpl[64];
    assert(flush_match(tpl, sizeof(tpl)) == 0u);
}

static void test_idle_pause_boundary_1004(void) {
    const char *rules = "me\tMy Company Ltd\n;sig\tBest\n";
    assert(!match_after_pause(rules, @"sa", 4, @"me"));
    assert(!match_after_pause(rules, @"sa", 6, @"me"));
    assert(!match_after_pause(rules, @"m\u00ea", 6, @"me"));
    assert(match_after_pause(rules, @"sa ", 6, @"me"));
    assert(match_after_pause(rules, @"sa", 6, @" me"));
    assert(match_after_pause(rules, @"sa", 6, @";sig"));
    // Idle pause still clears a partial keyword so "m" + 6s + "e" does not expand.
    assert(!match_after_pause(rules, @"m", 6, @"e"));

    // Navigation/Return after a pause still resets the word boundary.
    char tpl[64];
    reset_state(rules);
    send_ascii("sa");
    g_fake_now_ns += 6uLL * NSEC_PER_SEC;
    send_key((CGKeyCode)kVK_Return, 0, 0x0Du);
    send_ascii("me");
    assert(flush_match(tpl, sizeof(tpl)) == 2u);

    // Autorepeated letter followed by an idle pause stays inside a word.
    reset_state(rules);
    const UniChar a = 'a';
    send_key_u16(0, 0, &a, 1, true);
    g_fake_now_ns += 6uLL * NSEC_PER_SEC;
    send_ascii("me");
    assert(flush_match(tpl, sizeof(tpl)) == 0u);
}

static bool run_pause_backspace_script(const char *rules, const char *script) {
    reset_state(rules);
    for (const char *p = script; *p; p++) {
        if (*p == '<') send_key((CGKeyCode)kVK_Delete, 0, 0x7Fu);
        else if (*p == '_') g_fake_now_ns += 6uLL * NSEC_PER_SEC;
        else send_key(0, 0, (UniChar)(unsigned char)*p);
    }
    char tpl[64];
    return flush_match(tpl, sizeof(tpl)) > 0u;
}

static void test_idle_pause_backspace_1278(void) {
    const char *rules = "me\tMy Company Ltd\n;sig\tBest\n";
    assert(run_pause_backspace_script(rules, " me"));
    assert(!run_pause_backspace_script(rules, "sa_me"));
    assert(!run_pause_backspace_script(rules, "sad<me"));
    // Backspace after a pause must not invent a word boundary inside a word.
    assert(!run_pause_backspace_script(rules, "sad_<me"));
    assert(!run_pause_backspace_script(rules, "sa_n<me"));
    assert(!run_pause_backspace_script(rules, "sa_ <me"));
    assert(!run_pause_backspace_script(rules, "sa _<me"));
    // Partial keyword before a pause stays cleared after Backspace.
    assert(!run_pause_backspace_script(rules, "mx_<e"));
    // Backspace leaving a space or start-of-field boundary still allows expansion.
    assert(run_pause_backspace_script(rules, " x_<me"));
    assert(run_pause_backspace_script(rules, "sa  _<me"));
    assert(run_pause_backspace_script(rules, "sa _n<me"));
    assert(run_pause_backspace_script(rules, "a_<me"));
    // Symbol-prefixed keywords still expand without a word boundary.
    assert(run_pause_backspace_script(rules, "sad_<;sig"));
}

int main(void) {
    @autoreleasepool {
        g_deferred_blocks = [NSMutableArray array];
        g_fake_self_app = [[FakeRunningApp alloc] init];
        g_fake_self_app.active = NO;
        g_fake_self_app.processIdentifier = getpid();
        g_fake_self_app.bundleIdentifier = @"com.example.switchblade";

        g_fake_front_app = [[FakeRunningApp alloc] init];
        g_fake_front_app.active = YES;
        g_fake_front_app.terminated = NO;
        g_fake_front_app.processIdentifier = getpid() + 100;
        g_fake_front_app.bundleIdentifier = @"com.apple.TextEdit";

        g_fake_ws = [[FakeWorkspace alloc] init];
        g_fake_ws.frontmostApplication = g_fake_front_app;
        g_fake_ws.notificationCenter = [[NSNotificationCenter alloc] init];

        // #771 reproduction cases and plain-Delete controls.
        const char *rules = "brb\t[X]\naddr\t[X]\n";
        expect_field(rules, "Hello brb", "Hello [X]");
        expect_field(rules, "Hello brn<b", "Hello [X]");
        expect_field(rules, "Hello brn~brb", "Hello [X]");
        expect_field(rules, "Hello brx~b", "Hello b");
        expect_field(rules, "my adrs~addr", "my [X]");

        // Caps Lock and NonCoalesced on plain Delete still pop one character.
        char tpl[64];
        reset_state(rules);
        send_ascii("Hello brn");
        send_key((CGKeyCode)kVK_Delete, kCGEventFlagMaskAlphaShift | kCGEventFlagMaskNonCoalesced, 0x7Fu);
        send_ascii("b");
        assert(flush_match(tpl, sizeof(tpl)) == 3u && strcmp(tpl, "[X]") == 0);

        // Plain Delete still pops a full UTF-16 surrogate pair.
        reset_state(rules);
        send_ascii("Hello br");
        const UniChar grin[2] = { 0xD83Du, 0xDE00u };
        send_key_u16(0, 0, grin, 2, false);
        send_key((CGKeyCode)kVK_Delete, 0, 0x7Fu);
        send_ascii("b");
        assert(flush_match(tpl, sizeof(tpl)) == 3u && strcmp(tpl, "[X]") == 0);

        // Modified Backspace, line/word-kill chords, forward delete, and navigation all reset.
        expect_chord_resets_buffer("Option+Delete", kVK_Delete, kCGEventFlagMaskAlternate, 0x7Fu);
        expect_chord_resets_buffer("Option+Shift+Delete", kVK_Delete, kCGEventFlagMaskAlternate | kCGEventFlagMaskShift, 0x7Fu);
        expect_chord_resets_buffer("Shift+Delete", kVK_Delete, kCGEventFlagMaskShift, 0x7Fu);
        expect_chord_resets_buffer("Fn+Delete", kVK_Delete, kCGEventFlagMaskSecondaryFn, 0x7Fu);
        expect_chord_resets_buffer("Cmd+Delete", kVK_Delete, kCGEventFlagMaskCommand, 0x7Fu);
        expect_chord_resets_buffer("Ctrl+Delete", kVK_Delete, kCGEventFlagMaskControl, 0x7Fu);
        expect_chord_resets_buffer("Ctrl+W", kVK_ANSI_W, kCGEventFlagMaskControl, 0x17u);
        expect_chord_resets_buffer("Ctrl+U", kVK_ANSI_U, kCGEventFlagMaskControl, 0x15u);
        expect_chord_resets_buffer("Ctrl+K", kVK_ANSI_K, kCGEventFlagMaskControl, 0x0Bu);
        expect_chord_resets_buffer("Ctrl+H", kVK_ANSI_H, kCGEventFlagMaskControl, 0x08u);
        expect_chord_resets_buffer("ForwardDelete", kVK_ForwardDelete, 0, 0xF728u);
        expect_chord_resets_buffer("Option+ForwardDelete", kVK_ForwardDelete, kCGEventFlagMaskAlternate, 0xF728u);
        expect_chord_resets_buffer("Option+Left", kVK_LeftArrow, kCGEventFlagMaskAlternate, 0xF702u);
        expect_chord_resets_buffer("Shift+Left", kVK_LeftArrow, kCGEventFlagMaskShift, 0xF702u);
        expect_chord_resets_buffer("Right", kVK_RightArrow, 0, 0xF703u);
        expect_chord_resets_buffer("Home", kVK_Home, 0, 0xF729u);
        expect_chord_resets_buffer("End", kVK_End, 0, 0xF72Bu);
        expect_chord_resets_buffer("Escape", kVK_Escape, 0, 0x1Bu);
        expect_chord_resets_buffer("Return", kVK_Return, 0, 0x0Du);
        expect_chord_resets_buffer("Tab", kVK_Tab, 0, 0x09u);

        // Autorepeat Option+Delete clears the buffer and keeps the word boundary.
        reset_state(rules);
        send_ascii("Hello brx");
        const UniChar del = 0x7Fu;
        send_key_u16((CGKeyCode)kVK_Delete, kCGEventFlagMaskAlternate, &del, 1, true);
        assert(g_snip_buf_len == 0u && g_snip_boundary_before);

        // Option+Delete before the 10 ms dispatch_after fires cancels the pending expansion.
        reset_state(rules);
        send_ascii("Hello brb");
        assert(g_deferred_blocks.count == 1u);
        send_key((CGKeyCode)kVK_Delete, kCGEventFlagMaskAlternate, 0x7Fu);
        assert(flush_match(tpl, sizeof(tpl)) == 0u);
        assert(g_notify_count == 0u);

        // Option + printable character (e.g. UK layout Option+3 -> '#') does not clear the buffer.
        reset_state(";#t\t[TAG]\n");
        send_ascii(";");
        send_key((CGKeyCode)kVK_ANSI_3, kCGEventFlagMaskAlternate, '#');
        send_ascii("t");
        assert(flush_match(tpl, sizeof(tpl)) == 3u && strcmp(tpl, "[TAG]") == 0);

        test_apply_limits_1002();
        test_unicode_boundaries_1003();
        test_idle_pause_boundary_1004();
        test_idle_pause_backspace_1278();

        printf("snippets_mac_test: ok\n");
    }
    return 0;
}
