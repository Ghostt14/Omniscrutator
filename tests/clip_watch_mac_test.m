// Exercise the macOS clipboard changeCount watcher in desktop_clip_mac.m against a fake
// in-memory pasteboard. Never reads or writes the real system NSPasteboard.
#include "desktop_internal.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static NSInteger g_fake_cc = 10;
static NSString *g_fake_text = @"initial";
static bool g_fake_concealed = false;
static NSArray<NSPasteboardType> *g_fake_extra_types = nil;
static NSString *g_fake_front_bundle = nil;
static bool g_fake_front_is_pm = false;
static bool g_forbid_content_reads = false;
static unsigned g_cc_reads = 0;
static unsigned g_content_reads = 0;
static bool g_on_console = true;
static bool g_post_succeeds = true;
static unsigned g_wakes = 0;
static bool g_overlap_on_string_read = false;
static bool g_overlap_return_nil = true;
static NSString *g_overlap_text = nil;
static bool g_overlap_concealed = false;
static NSArray<NSPasteboardType> *g_overlap_extra_types = nil;
static bool g_overlap_on_image_save = false;
static bool g_overlap_on_rich_read = false;
static uint64_t g_fake_image_save_ret = 0;
static NSData *g_fake_image_data = nil;
static unsigned g_image_save_calls = 0;
static bool g_use_fake_items = false;
static NSArray<NSPasteboardItem *> *g_fake_items = nil;
static NSData *g_fake_fallback_html = nil;
static NSPasteboardItem *g_last_written_item = nil;

@interface FakeRunningApp : NSObject
@property (nonatomic, copy) NSString *bundleIdentifier;
@property (nonatomic, copy) NSString *localizedName;
@end
@implementation FakeRunningApp
@end

@interface FakePasteboard : NSObject
@end

@implementation FakePasteboard
- (NSInteger)changeCount {
    g_cc_reads++;
    return g_fake_cc;
}
- (NSArray<NSPasteboardItem *> *)pasteboardItems {
    assert(!g_forbid_content_reads);
    g_content_reads++;
    return g_use_fake_items ? g_fake_items : @[];
}
- (NSArray<NSPasteboardType> *)types {
    assert(!g_forbid_content_reads);
    g_content_reads++;
    NSMutableArray<NSPasteboardType> *out = [NSMutableArray array];
    if (g_use_fake_items) {
        for (NSPasteboardItem *item in g_fake_items) {
            for (NSPasteboardType t in item.types) {
                if (![out containsObject:t]) [out addObject:t];
            }
        }
    } else if (g_fake_text) {
        [out addObject:NSPasteboardTypeString];
    }
    if (g_fake_concealed) [out addObject:@"org.nspasteboard.ConcealedType"];
    if (g_fake_extra_types) [out addObjectsFromArray:g_fake_extra_types];
    return out;
}
- (NSPasteboardType)availableTypeFromArray:(NSArray<NSPasteboardType> *)types {
    assert(!g_forbid_content_reads);
    g_content_reads++;
    NSArray<NSPasteboardType> *cur = [self types];
    for (NSPasteboardType t in types) {
        if ([cur containsObject:t]) return t;
    }
    return nil;
}
- (NSString *)stringForType:(NSPasteboardType)type {
    assert(!g_forbid_content_reads);
    g_content_reads++;
    if (g_overlap_on_string_read) {
        g_overlap_on_string_read = false;
        NSString *stale = g_fake_text;
        g_fake_text = g_overlap_text;
        g_fake_concealed = g_overlap_concealed;
        g_fake_extra_types = g_overlap_extra_types;
        g_fake_cc++;
        return g_overlap_return_nil ? nil : stale;
    }
    if (g_use_fake_items) {
        NSMutableArray<NSString *> *parts = [NSMutableArray array];
        for (NSPasteboardItem *item in g_fake_items) {
            NSString *s = [item stringForType:type];
            if (s) [parts addObject:s];
        }
        return parts.count > 0 ? [parts componentsJoinedByString:@"\n"] : nil;
    }
    if ([type isEqualToString:NSPasteboardTypeString]) return g_fake_text;
    return nil;
}
- (NSData *)dataForType:(NSPasteboardType)type {
    assert(!g_forbid_content_reads);
    g_content_reads++;
    if (g_overlap_on_rich_read) {
        g_overlap_on_rich_read = false;
        g_fake_cc++;
    }
    if (g_use_fake_items) {
        for (NSPasteboardItem *item in g_fake_items) {
            NSData *d = [item dataForType:type];
            if (d) return d;
        }
        if (!g_fake_items && [type isEqualToString:NSPasteboardTypeHTML]) return g_fake_fallback_html;
    }
    if (([type isEqualToString:NSPasteboardTypePNG] || [type isEqualToString:NSPasteboardTypeTIFF]) &&
        g_fake_image_data) {
        return g_fake_image_data;
    }
    return nil;
}
- (NSInteger)clearContents {
    g_fake_text = nil;
    g_fake_concealed = false;
    g_fake_extra_types = nil;
    if (g_use_fake_items) {
        g_fake_items = @[];
        g_last_written_item = nil;
    }
    return ++g_fake_cc;
}
- (BOOL)setString:(NSString *)str forType:(NSPasteboardType)type {
    if ([type isEqualToString:NSPasteboardTypeString]) {
        g_fake_text = [str copy];
    } else if ([type isEqualToString:@"org.nspasteboard.ConcealedType"]) {
        g_fake_concealed = true;
    } else {
        NSMutableArray<NSPasteboardType> *next = g_fake_extra_types ? [g_fake_extra_types mutableCopy] : [NSMutableArray array];
        [next addObject:type];
        g_fake_extra_types = next;
    }
    return YES;
}
- (BOOL)writeObjects:(NSArray *)objects {
    if (!g_use_fake_items || objects.count != 1) return NO;
    g_last_written_item = objects.firstObject;
    g_fake_items = [objects copy];
    return YES;
}
@end

static FakePasteboard *g_fake_pb = nil;

@interface NSPasteboard (ClipWatchTest)
+ (NSPasteboard *)testGeneralPasteboard;
@end
@implementation NSPasteboard (ClipWatchTest)
+ (NSPasteboard *)testGeneralPasteboard {
    return (NSPasteboard *)g_fake_pb;
}
@end

@interface NSWorkspace (ClipWatchTest)
- (NSRunningApplication *)testFrontmostApplication;
@end
@implementation NSWorkspace (ClipWatchTest)
- (NSRunningApplication *)testFrontmostApplication {
    if (!g_fake_front_bundle) return nil;
    FakeRunningApp *app = [[FakeRunningApp alloc] init];
    app.bundleIdentifier = g_fake_front_bundle;
    app.localizedName = @"FakeApp";
    return (NSRunningApplication *)app;
}
@end

#define generalPasteboard testGeneralPasteboard
#define frontmostApplication testFrontmostApplication
#include "desktop_clip_mac.m"
#include "clip_rich_mac.m"

_Atomic(SwitchbladeDesktop *) g_desktop;

bool switchblade_session_on_console(void) { return g_on_console; }
bool ax_is_password_manager_bundle(NSString *bid) {
    return g_fake_front_is_pm && bid != nil && [bid isEqualToString:g_fake_front_bundle];
}
void *blood_mac_nswindow(uint64_t host) { (void)host; return NULL; }
void blood_mac_set_file_drop_handler(uint64_t host, UiFileDropFn fn, void *ctx) {
    (void)host; (void)fn; (void)ctx;
}
void switchblade_desktop_notify_host(uint64_t host, int32_t menu_a) {
    (void)host; (void)menu_a;
}
uint64_t switchblade_mac_write_private_file(const uint8_t *path, uint64_t path_len, const uint8_t *data, uint64_t data_len) {
    (void)path; (void)path_len; (void)data; (void)data_len;
    return 0;
}
uint64_t gui2_sys_write_pasteboard_image(const uint8_t *path, uint64_t path_len) {
    (void)path; (void)path_len;
    return 0;
}
uint64_t gui2_sys_save_pasteboard_image(NSPasteboard *pb, const uint8_t *dir, uint64_t dir_len, uint8_t *out_buf, uint64_t out_cap) {
    (void)pb; (void)dir; (void)dir_len;
    g_image_save_calls++;
    if (g_overlap_on_image_save) {
        g_overlap_on_image_save = false;
        g_fake_text = g_overlap_text;
        g_fake_concealed = g_overlap_concealed;
        g_fake_extra_types = g_overlap_extra_types;
        g_fake_cc++;
    }
    if (g_fake_image_save_ret > 0 && out_buf && out_cap >= g_fake_image_save_ret) {
        memset(out_buf, 'x', (size_t)g_fake_image_save_ret);
        return g_fake_image_save_ret;
    }
    return 0;
}
uint64_t desktop_run_paste_back_tx(uint64_t host, SwitchbladeDesktop *d, bool restore_on_fail, uint64_t cursor_back, bool (^write_pb)(NSPasteboard *pb)) {
    (void)host; (void)d; (void)restore_on_fail; (void)cursor_back; (void)write_pb;
    return 0;
}
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    assert(pthread_main_np());
    assert(host == 7u);
    assert(kind == SWITCHBLADE_EV_TICK && mods == 0u && a == SWITCHBLADE_TICK_CLIPBOARD && b == 0);
    if (!g_post_succeeds) return 0u;
    g_wakes++;
    return 1u;
}

static void reset_counters(void) {
    g_cc_reads = 0;
    g_content_reads = 0;
    g_wakes = 0;
}

int main(void) {
    @autoreleasepool {
        g_fake_pb = [[FakePasteboard alloc] init];
        assert(CLIP_WATCH_INTERVAL_NS == 500uLL * NSEC_PER_MSEC);
        assert(CLIP_WATCH_LEEWAY_NS == 100uLL * NSEC_PER_MSEC);

        SwitchbladeDesktop *d = (SwitchbladeDesktop *)calloc(1, sizeof(SwitchbladeDesktop));
        assert(d != NULL);
        d->host = 7u;
        atomic_store(&g_desktop, d);

        // 1. Headless mode never starts the watcher or reads changeCount.
        d->headless = true;
        reset_counters();
        assert(switchblade_mac_clipboard_watch(7u, 1u) == 0u);
        assert(!d->pb_watch_enabled && !d->pb_watch_timer && !d->pb_watch_activity);
        clip_watch_tick(7u);
        assert(g_cc_reads == 0 && g_content_reads == 0 && g_wakes == 0);
        d->headless = false;

        // 2. Sync seeds pb_last_change_count without starting the watcher (recording off stays idle).
        g_forbid_content_reads = true;
        assert(switchblade_mac_clipboard_sync(7u) == 1u);
        assert(d->pb_last_change_count == 10);
        assert(!d->pb_watch_enabled && !d->pb_watch_timer && !d->pb_watch_activity);
        reset_counters();
        g_fake_cc = 11;
        clip_watch_tick(7u);
        assert(g_cc_reads == 0 && g_content_reads == 0 && g_wakes == 0);

        // 3. Enabling while off-console stays paused until the session returns to the console.
        g_on_console = false;
        assert(switchblade_mac_clipboard_sync(7u) == 1u);
        assert(switchblade_mac_clipboard_watch(7u, 1u) == 1u);
        assert(d->pb_watch_enabled && !d->pb_watch_timer && !d->pb_watch_activity);
        reset_counters();
        g_fake_cc = 12;
        clip_watch_tick(7u);
        assert(g_cc_reads == 0 && g_content_reads == 0 && g_wakes == 0);

        // Returning to the console arms the timer and App Nap activity without re-calling watch.
        g_on_console = true;
        switchblade_clip_on_console(true);
        assert(d->pb_watch_enabled && d->pb_watch_timer != nil && d->pb_watch_activity != nil);

        // 4. Unchanged changeCount reads only the integer and posts no wake.
        assert(switchblade_mac_clipboard_sync(7u) == 1u);
        reset_counters();
        clip_watch_tick(7u);
        assert(g_cc_reads == 1 && g_content_reads == 0 && g_wakes == 0);

        // 5. Six consecutive copies each wake once, deduplicate repeated ticks before poll,
        //    and never read pasteboard contents/types inside the watcher tick.
        uint8_t buf[64];
        for (int i = 1; i <= 6; i++) {
            g_fake_text = [NSString stringWithFormat:@"item-%d", i];
            g_fake_cc++;
            g_forbid_content_reads = true;
            unsigned before = g_wakes;
            clip_watch_tick(7u);
            assert(g_wakes == before + 1);
            // Duplicate tick at the same changeCount before Blood polls must not re-post.
            clip_watch_tick(7u);
            assert(g_wakes == before + 1);

            g_forbid_content_reads = false;
            uint64_t n = switchblade_mac_clipboard_poll(7u, buf, sizeof(buf));
            char want[16];
            int wn = snprintf(want, sizeof(want), "item-%d", i);
            assert(n == (uint64_t)wn && memcmp(buf, want, (size_t)wn) == 0);
            assert(d->pb_last_change_count == g_fake_cc);
        }

        // 6. Concealed copy still gets skipped by clipboard_poll after the watcher wakes.
        g_fake_text = @"secret-value";
        g_fake_concealed = true;
        g_fake_cc++;
        g_forbid_content_reads = true;
        reset_counters();
        clip_watch_tick(7u);
        assert(g_wakes == 1 && g_content_reads == 0);
        g_forbid_content_reads = false;
        assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
        assert(d->pb_last_change_count == g_fake_cc);
        g_fake_concealed = false;

        // 7. Full inbox (post returns 0) leaves changeCount unnotified so the next tick retries.
        g_forbid_content_reads = true;
        g_fake_cc++;
        reset_counters();
        g_post_succeeds = false;
        clip_watch_tick(7u);
        assert(g_wakes == 0 && !d->pb_watch_notified_valid);
        g_post_succeeds = true;
        clip_watch_tick(7u);
        assert(g_wakes == 1 && d->pb_watch_notified_valid);
        assert(switchblade_mac_clipboard_sync(7u) == 1u);

        // 8. Self-write advances pb_last_change_count and does not trigger a wake.
        const uint8_t self_txt[] = "self";
        assert(switchblade_mac_write_clipboard(7u, self_txt, sizeof(self_txt) - 1) == 1u);
        reset_counters();
        clip_watch_tick(7u);
        assert(g_cc_reads == 1 && g_content_reads == 0 && g_wakes == 0);

        // 9. Fast user switch to background cancels timer and releases activity; return resumes.
        g_on_console = false;
        switchblade_clip_on_console(false);
        assert(d->pb_watch_enabled && !d->pb_watch_timer && !d->pb_watch_activity);
        g_on_console = true;
        switchblade_clip_on_console(true);
        assert(d->pb_watch_enabled && d->pb_watch_timer != nil && d->pb_watch_activity != nil);

        // 10. Real main-queue dispatch_source_t timer fires and wakes on changeCount bump.
        reset_counters();
        g_fake_cc++;
        for (int i = 0; i < 40 && g_wakes == 0; i++) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
        }
        assert(g_wakes == 1 && g_content_reads == 0);

        // 11. Disabling cancels timer, releases activity, and stops future wakes.
        assert(switchblade_mac_clipboard_watch(7u, 0u) == 1u);
        assert(!d->pb_watch_enabled && !d->pb_watch_timer && !d->pb_watch_activity);
        reset_counters();
        g_fake_cc++;
        clip_watch_tick(7u);
        assert(g_cc_reads == 0 && g_wakes == 0);

        // 12. Shutdown cleans up an active watcher and is idempotent / NULL-safe.
        assert(switchblade_mac_clipboard_watch(7u, 1u) == 1u);
        assert(d->pb_watch_timer != nil && d->pb_watch_activity != nil);
        switchblade_clip_watch_shutdown(d);
        assert(!d->pb_watch_enabled && !d->pb_watch_timer && !d->pb_watch_activity);
        switchblade_clip_watch_shutdown(d);
        switchblade_clip_watch_shutdown(NULL);

        // 13. TransientType / AutoGeneratedType are blocked for history polling and context reads,
        //     but allowed for explicit user paste unless paired with a concealed/password-manager marker.
        g_forbid_content_reads = false;
        g_fake_concealed = false;
        g_fake_front_bundle = nil;
        g_fake_front_is_pm = false;
        NSArray<NSArray<NSPasteboardType> *> *paste_allowed = @[
            @[@"org.nspasteboard.TransientType"],
            @[@"org.nspasteboard.AutoGeneratedType"],
            @[@"org.nspasteboard.TransientType", @"org.nspasteboard.AutoGeneratedType"],
        ];
        for (NSArray<NSPasteboardType> *markers in paste_allowed) {
            g_fake_text = @"dictated-sample";
            g_fake_extra_types = markers;
            g_fake_cc++;
            NSInteger cc_before = d->pb_last_change_count;
            assert(switchblade_mac_read_clipboard(7u, buf, sizeof(buf)) == 0u);
            uint64_t pn = switchblade_mac_read_clipboard_for_paste(7u, buf, sizeof(buf));
            assert(pn == 15u && memcmp(buf, "dictated-sample", 15u) == 0);
            assert(d->pb_last_change_count == cc_before);
            assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
            assert(d->pb_last_change_count == g_fake_cc);
        }

        // 14. ConcealedType and every password-manager / blocked marker stay blocked for BOTH
        //     history/context reads and explicit paste, alone and when paired with TransientType/AutoGeneratedType.
        NSArray<NSPasteboardType> *always_blocked = @[
            @"org.nspasteboard.ConcealedType",
            @"org.nspasteboard.RestoredType",
            @"org.keepassxc.ClipboardEntry",
            @"de.petermaurer.TransientPasteboardType",
            @"com.typeit4me.clipping",
            @"com.agilebits.onepassword",
            @"com.agilebits.onepassword.item",
            @"com.lastpass.password",
        ];
        for (NSPasteboardType marker in always_blocked) {
            NSArray<NSArray<NSPasteboardType> *> *combos = @[
                @[marker],
                @[@"org.nspasteboard.TransientType", marker],
                @[@"org.nspasteboard.AutoGeneratedType", marker],
                @[@"org.nspasteboard.TransientType", @"org.nspasteboard.AutoGeneratedType", marker],
            ];
            for (NSArray<NSPasteboardType> *markers in combos) {
                g_fake_text = @"blocked-sample";
                g_fake_extra_types = markers;
                g_fake_cc++;
                assert(switchblade_mac_read_clipboard(7u, buf, sizeof(buf)) == 0u);
                assert(switchblade_mac_read_clipboard_for_paste(7u, buf, sizeof(buf)) == 0u);
                assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
                assert(d->pb_last_change_count == g_fake_cc);
            }
        }

        // 15. Secret writes (ConcealedType + TransientType + AutoGeneratedType) stay blocked for paste too.
        const uint8_t secret_txt[] = "generated-secret";
        assert(switchblade_mac_clipboard_set_secret(secret_txt, sizeof(secret_txt) - 1) == 1u);
        assert(switchblade_mac_read_clipboard(7u, buf, sizeof(buf)) == 0u);
        assert(switchblade_mac_read_clipboard_for_paste(7u, buf, sizeof(buf)) == 0u);
        g_fake_concealed = false;

        // 16. Password-manager frontmost app blocks both history/context reads and explicit paste.
        g_fake_text = @"pm-sample";
        g_fake_extra_types = @[@"org.nspasteboard.TransientType", @"org.nspasteboard.AutoGeneratedType"];
        g_fake_front_bundle = @"com.1password.1password";
        g_fake_front_is_pm = true;
        g_fake_cc++;
        assert(switchblade_mac_read_clipboard(7u, buf, sizeof(buf)) == 0u);
        assert(switchblade_mac_read_clipboard_for_paste(7u, buf, sizeof(buf)) == 0u);
        assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
        g_fake_front_bundle = nil;
        g_fake_front_is_pm = false;

        // 17. Headless mode returns 0 for explicit paste reads as well.
        d->headless = true;
        assert(switchblade_mac_read_clipboard_for_paste(7u, buf, sizeof(buf)) == 0u);
        d->headless = false;
        g_fake_extra_types = nil;

        // 18. A copy arriving during clipboard_poll's stringForType: (or between poll and
        //     poll_image, or during poll_image) stays unseen and is captured on the next tick (#565).
        d->pb_watch_enabled = true;
        g_on_console = true;
        g_post_succeeds = true;
        g_fake_concealed = false;
        g_fake_extra_types = nil;
        for (int mode = 0; mode < 3; mode++) {
            // mode 0: control (copy arrives after poll); mode 1: overlap returns nil;
            // mode 2: overlap returns stale "old".
            reset_counters();
            g_image_save_calls = 0;
            g_fake_image_save_ret = 0;
            g_fake_cc = 10;
            assert(switchblade_mac_clipboard_sync(7u) == 1u);
            g_fake_cc = 11;
            g_fake_text = @"old";
            g_overlap_text = @"new";
            g_overlap_concealed = false;
            g_overlap_extra_types = nil;
            g_overlap_return_nil = (mode == 1);
            g_overlap_on_string_read = (mode > 0);

            clip_watch_tick(7u);
            assert(g_wakes == 1);
            uint64_t first = switchblade_mac_clipboard_poll(7u, buf, sizeof(buf));
            if (mode == 0) {
                assert(first == 3u && memcmp(buf, "old", 3u) == 0);
                assert(d->pb_last_change_count == 11);
                g_fake_text = @"new";
                g_fake_cc++;
            } else {
                assert(first == 0u);
                assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)".", 1u, buf, sizeof(buf)) == 0u);
                assert(g_image_save_calls == 0);
                assert(d->pb_last_change_count == 10);
            }
            unsigned before = g_wakes;
            clip_watch_tick(7u);
            assert(g_wakes == before + 1);
            uint64_t next = switchblade_mac_clipboard_poll(7u, buf, sizeof(buf));
            assert(next == 3u && memcmp(buf, "new", 3u) == 0);
            assert(d->pb_last_change_count == 12);
            assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
            before = g_wakes;
            clip_watch_tick(7u);
            assert(g_wakes == before);
        }

        // 18b. Overlapping concealed copy is discarded, re-checked on the next poll, and skipped.
        reset_counters();
        g_image_save_calls = 0;
        g_fake_cc = 20;
        assert(switchblade_mac_clipboard_sync(7u) == 1u);
        g_fake_cc = 21;
        g_fake_text = @"old";
        g_overlap_text = @"secret";
        g_overlap_concealed = true;
        g_overlap_extra_types = nil;
        g_overlap_return_nil = false;
        g_overlap_on_string_read = true;
        assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
        assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)".", 1u, buf, sizeof(buf)) == 0u);
        assert(d->pb_last_change_count == 20 && g_image_save_calls == 0);
        clip_watch_tick(7u);
        assert(g_wakes == 1);
        assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
        assert(d->pb_last_change_count == 22);
        g_fake_concealed = false;
        g_overlap_concealed = false;

        // 18c. Overlapping image-only copy is deferred past the fallback, then captured on the next tick.
        reset_counters();
        g_image_save_calls = 0;
        g_fake_image_save_ret = 4u;
        g_fake_image_data = [NSData dataWithBytes:"x" length:1];
        g_fake_cc = 30;
        assert(switchblade_mac_clipboard_sync(7u) == 1u);
        g_fake_cc = 31;
        g_fake_text = @"old";
        g_overlap_text = nil;
        g_overlap_extra_types = @[NSPasteboardTypePNG];
        g_overlap_return_nil = true;
        g_overlap_on_string_read = true;
        assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
        assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)".", 1u, buf, sizeof(buf)) == 0u);
        assert(d->pb_last_change_count == 30 && g_image_save_calls == 0);
        clip_watch_tick(7u);
        assert(g_wakes == 1);
        assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
        assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)".", 1u, buf, sizeof(buf)) == 4u);
        assert(d->pb_last_change_count == 32 && g_image_save_calls == 1);

        // 18d. A text copy arriving between clipboard_poll and clipboard_poll_image is not consumed.
        reset_counters();
        g_image_save_calls = 0;
        g_fake_image_save_ret = 0;
        g_fake_text = nil;
        g_fake_extra_types = @[@"public.file-url"];
        g_fake_cc = 40;
        assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
        assert(d->pb_last_change_count == 40);
        g_fake_extra_types = nil;
        g_fake_text = @"between";
        g_fake_cc = 41;
        assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)".", 1u, buf, sizeof(buf)) == 0u);
        assert(d->pb_last_change_count == 40 && g_image_save_calls == 0);
        clip_watch_tick(7u);
        assert(g_wakes == 1);
        assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 7u && memcmp(buf, "between", 7u) == 0);
        assert(d->pb_last_change_count == 41);

        // 18e. Empty string paired with a PNG still lets clipboard_poll_image capture the image.
        g_image_save_calls = 0;
        g_fake_image_save_ret = 4u;
        g_fake_text = @"";
        g_fake_extra_types = @[NSPasteboardTypePNG];
        g_fake_cc = 42;
        assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
        assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)".", 1u, buf, sizeof(buf)) == 4u);
        assert(d->pb_last_change_count == 42 && g_image_save_calls == 1);

        // 18f. A text copy arriving during gui2_sys_save_pasteboard_image stays unseen for the next tick.
        reset_counters();
        g_image_save_calls = 0;
        g_fake_image_save_ret = 4u;
        g_fake_text = nil;
        g_fake_extra_types = @[NSPasteboardTypePNG];
        g_fake_cc = 43;
        assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
        g_overlap_text = @"after-img";
        g_overlap_extra_types = nil;
        g_overlap_on_image_save = true;
        assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)".", 1u, buf, sizeof(buf)) == 0u);
        assert(d->pb_last_change_count == 42 && g_image_save_calls == 1);
        clip_watch_tick(7u);
        assert(g_wakes == 1);
        assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 9u && memcmp(buf, "after-img", 9u) == 0);
        assert(d->pb_last_change_count == 44);
        g_fake_image_save_ret = 0;
        g_fake_image_data = nil;
        g_overlap_text = nil;
        g_overlap_extra_types = nil;
        d->pb_watch_enabled = false;

        // 19. Rich flavor capture keeps RTF/HTML for a single item, skips multi-item boards so one
        //     item's RTF/HTML is never paired with joined plain text, and fails closed on nil (#566).
        g_use_fake_items = true;
        g_fake_extra_types = nil;
        g_fake_concealed = false;
        {
            uint8_t text[64], rtf[64], html[64];
            NSPasteboardItem *a = [[NSPasteboardItem alloc] init];
            NSPasteboardItem *b = [[NSPasteboardItem alloc] init];
            NSPasteboardItem *a_rich = [[NSPasteboardItem alloc] init];
            assert([a setString:@"Alpha" forType:NSPasteboardTypeString]);
            assert([b setString:@"Beta" forType:NSPasteboardTypeString]);
            assert([b setString:@"{\\rtf1 Beta}" forType:NSPasteboardTypeRTF]);
            assert([b setString:@"<b>Beta</b>" forType:NSPasteboardTypeHTML]);
            assert([a_rich setString:@"Alpha" forType:NSPasteboardTypeString]);
            assert([a_rich setString:@"<b>Alpha</b>" forType:NSPasteboardTypeHTML]);

            // Single-item control preserves both RTF and HTML.
            g_fake_items = @[b];
            g_fake_cc++;
            uint64_t tn = switchblade_mac_clipboard_poll(7u, text, sizeof(text));
            uint64_t rn = switchblade_mac_clipboard_read_rich(7u, 0u, rtf, sizeof(rtf));
            uint64_t hn = switchblade_mac_clipboard_read_rich(7u, 1u, html, sizeof(html));
            assert(tn == 4u && memcmp(text, "Beta", 4u) == 0);
            assert(rn == 12u && memcmp(rtf, "{\\rtf1 Beta}", 12u) == 0);
            assert(hn == 11u && memcmp(html, "<b>Beta</b>", 11u) == 0);
            assert(switchblade_mac_write_clipboard_rich(7u, text, tn, rtf, rn, html, hn) == 1u);
            assert([[g_last_written_item stringForType:NSPasteboardTypeString] isEqualToString:@"Beta"]);
            assert([[g_last_written_item stringForType:NSPasteboardTypeRTF] isEqualToString:@"{\\rtf1 Beta}"]);
            assert([[g_last_written_item stringForType:NSPasteboardTypeHTML] isEqualToString:@"<b>Beta</b>"]);

            // Two items where only the second has RTF/HTML: keep combined plain text, drop rich flavors.
            g_fake_items = @[a, b];
            g_fake_cc++;
            tn = switchblade_mac_clipboard_poll(7u, text, sizeof(text));
            rn = switchblade_mac_clipboard_read_rich(7u, 0u, rtf, sizeof(rtf));
            hn = switchblade_mac_clipboard_read_rich(7u, 1u, html, sizeof(html));
            assert(tn == 10u && memcmp(text, "Alpha\nBeta", 10u) == 0);
            assert(rn == 0u && hn == 0u);
            assert(switchblade_mac_write_clipboard_rich(7u, text, tn, rtf, rn, html, hn) == 1u);
            assert([[g_last_written_item stringForType:NSPasteboardTypeString] isEqualToString:@"Alpha\nBeta"]);
            assert([g_last_written_item stringForType:NSPasteboardTypeRTF] == nil);
            assert([g_last_written_item stringForType:NSPasteboardTypeHTML] == nil);

            // Two items where both offer HTML: dataForType: would return only the first, so skip HTML.
            g_fake_items = @[a_rich, b];
            g_fake_cc++;
            tn = switchblade_mac_clipboard_poll(7u, text, sizeof(text));
            hn = switchblade_mac_clipboard_read_rich(7u, 1u, html, sizeof(html));
            assert(tn == 10u && memcmp(text, "Alpha\nBeta", 10u) == 0);
            assert(hn == 0u);

            // nil pasteboardItems (read error) fails closed even if HTML is advertised and readable.
            g_fake_items = nil;
            g_fake_extra_types = @[NSPasteboardTypeHTML];
            g_fake_fallback_html = [@"<b>Beta</b>" dataUsingEncoding:NSUTF8StringEncoding];
            g_fake_cc++;
            d->pb_last_change_count = g_fake_cc;
            assert(switchblade_mac_clipboard_read_rich(7u, 1u, html, sizeof(html)) == 0u);
            g_fake_fallback_html = nil;
            g_fake_extra_types = nil;

            // Single item whose changeCount advances during dataForType: is discarded.
            g_fake_items = @[b];
            g_fake_cc++;
            assert(switchblade_mac_clipboard_poll(7u, text, sizeof(text)) == 4u);
            g_overlap_on_rich_read = true;
            assert(switchblade_mac_clipboard_read_rich(7u, 1u, html, sizeof(html)) == 0u);
        }
        g_use_fake_items = false;
        g_fake_items = nil;
        g_last_written_item = nil;

        // 20. #653: clipboard_poll never floors an oversized multi-byte copy down to cap.
        {
            const size_t max_bytes = 262144u;
            const size_t poll_cap = max_bytes + 5u;
            uint8_t *big = (uint8_t *)malloc(poll_cap);
            assert(big != NULL);
            NSString *exact = [@"" stringByPaddingToLength:max_bytes withString:@"a" startingAtIndex:0];

            g_fake_concealed = false;
            g_fake_extra_types = nil;
            g_fake_text = exact;
            g_fake_cc++;
            assert(switchblade_mac_clipboard_poll(7u, big, max_bytes + 1u) == max_bytes);

            // 262,144 'a' + U+00E9 (262,146 UTF-8 bytes) exceeds cap=262,145: rejected, not floored
            // to 262,144, and marked seen so a paired PNG is not captured instead.
            g_fake_text = [exact stringByAppendingString:@"\u00e9"];
            g_fake_extra_types = @[NSPasteboardTypePNG];
            g_fake_image_save_ret = 4u;
            g_fake_cc++;
            assert(switchblade_mac_clipboard_poll(7u, big, max_bytes + 1u) == 0u);
            assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)".", 1u, buf, sizeof(buf)) == 0u);
            g_fake_extra_types = nil;
            g_fake_image_save_ret = 0u;

            // With CLIP_POLL_CAP (262,149), 262,146 bytes surface (> 262,144) and 262,150 returns 0.
            g_fake_cc++;
            assert(switchblade_mac_clipboard_poll(7u, big, poll_cap) == max_bytes + 2u);
            g_fake_text = [exact stringByAppendingString:@"123456"];
            g_fake_cc++;
            assert(switchblade_mac_clipboard_poll(7u, big, poll_cap) == 0u);

            // Follow-up short copy still records.
            g_fake_text = @"ok";
            g_fake_cc++;
            assert(switchblade_mac_clipboard_poll(7u, big, poll_cap) == 2u && memcmp(big, "ok", 2u) == 0);
            free(big);
        }

        // 21. #1680: transiently empty changeCount retries, re-checks privacy, and resets on sync/write/new cc.
        {
            d->pb_watch_enabled = true;
            g_on_console = true;
            g_post_succeeds = true;
            g_fake_concealed = false;
            g_fake_extra_types = nil;
            g_fake_image_data = nil;
            g_fake_image_save_ret = 0u;
            assert(switchblade_mac_clipboard_sync(7u) == 1u);

            // 21a. clearContents -> empty poll -> setString (same cc) -> watcher re-wakes -> captured.
            NSInteger prev = d->pb_last_change_count;
            NSInteger cc = [g_fake_pb clearContents];
            reset_counters();
            clip_watch_tick(7u);
            assert(g_wakes == 1);
            assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
            assert(switchblade_mac_clipboard_poll_image(7u, (const uint8_t *)".", 1u, buf, sizeof(buf)) == 0u);
            assert(d->pb_last_change_count == prev && g_pb_retry_valid && g_pb_empty_retries == 1u);
            assert([g_fake_pb setString:@"late-text" forType:NSPasteboardTypeString]);
            assert(g_fake_cc == cc);
            clip_watch_tick(7u);
            assert(g_wakes == 2);
            assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 9u && memcmp(buf, "late-text", 9u) == 0);
            assert(d->pb_last_change_count == cc && !g_pb_retry_valid);
            clip_watch_tick(7u);
            assert(g_wakes == 2);

            // 21b. Concealed marker added between clearContents and retry is blocked and consumed.
            cc = [g_fake_pb clearContents];
            assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u && g_pb_retry_valid);
            assert([g_fake_pb setString:@"hidden" forType:NSPasteboardTypeString]);
            assert([g_fake_pb setString:@"" forType:@"org.nspasteboard.ConcealedType"]);
            assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
            assert(d->pb_last_change_count == cc && !g_pb_retry_valid);
            reset_counters();
            clip_watch_tick(7u);
            assert(g_wakes == 0);

            // 21c. Password-manager frontmost app on retry is blocked and consumed immediately.
            cc = [g_fake_pb clearContents];
            assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u && g_pb_retry_valid);
            assert([g_fake_pb setString:@"pm-late" forType:NSPasteboardTypeString]);
            g_fake_front_bundle = @"com.1password.1password";
            g_fake_front_is_pm = true;
            assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
            assert(d->pb_last_change_count == cc && !g_pb_retry_valid);
            g_fake_front_bundle = nil;
            g_fake_front_is_pm = false;

            // 21d. sync, write_clipboard, clipboard_set_secret, and write_clipboard_rich clear retry state.
            cc = [g_fake_pb clearContents];
            assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u && g_pb_retry_valid);
            assert(switchblade_mac_clipboard_sync(7u) == 1u && !g_pb_retry_valid && d->pb_last_change_count == cc);
            assert([g_fake_pb setString:@"skip-me" forType:NSPasteboardTypeString]);
            assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);

            (void)[g_fake_pb clearContents];
            assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u && g_pb_retry_valid);
            assert(switchblade_mac_write_clipboard(7u, (const uint8_t *)"w", 1u) == 1u && !g_pb_retry_valid);

            (void)[g_fake_pb clearContents];
            assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u && g_pb_retry_valid);
            assert(switchblade_mac_clipboard_set_secret((const uint8_t *)"s", 1u) == 1u && !g_pb_retry_valid);

            g_use_fake_items = true;
            (void)[g_fake_pb clearContents];
            assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u && g_pb_retry_valid);
            assert(switchblade_mac_write_clipboard_rich(7u, (const uint8_t *)"r", 1u, NULL, 0u, NULL, 0u) == 1u);
            assert(!g_pb_retry_valid);
            g_use_fake_items = false;
            g_fake_items = nil;
            g_last_written_item = nil;
            d->pb_watch_enabled = false;
        }

        atomic_store(&g_desktop, NULL);
        free(d);
        printf("clip_watch_mac_test: ok\n");
    }
    return 0;
}
