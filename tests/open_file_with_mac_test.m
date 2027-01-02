// Standalone regression test for switchblade_mac_open_file_with (#551) and
// switchblade_mac_open_url (#552) in libs/switchblade_host/mac/desktop_dispatch_mac.m.
//
// Compile & run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework Carbon -framework ApplicationServices \
//     -framework QuartzCore -framework CoreGraphics \
//     tests/open_file_with_mac_test.m -o /tmp/sb_open_file_with_mac_test && /tmp/sb_open_file_with_mac_test
#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define DESKTOP_OPEN_FILE_WAIT_NS (80LL * (int64_t)NSEC_PER_MSEC)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "desktop_dispatch_mac.m"
#pragma clang diagnostic pop

_Atomic(SwitchbladeDesktop *) g_desktop = NULL;
_Atomic uint64_t g_active_host = 0;
_Atomic bool g_ax_perm_prompt_active = false;
_Atomic uint64_t g_ax_perm_prompt_gen = 0;

void *blood_mac_nswindow(uint64_t host) { (void)host; return NULL; }
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    (void)host; (void)kind; (void)mods; (void)a; (void)b; return 0;
}
uint64_t blood_ui_evict_icon(uint64_t host, const uint8_t *key, uint64_t key_len) {
    (void)host; (void)key; (void)key_len; return 0;
}
uint64_t switchblade_thumbs_evict(SwitchbladeThumbCache *tc, const uint8_t *path, uint64_t path_len) {
    (void)tc; (void)path; (void)path_len; return 0;
}
void desktop_reassert_key(SwitchbladeDesktop *d, bool restore_status_level) {
    (void)d; (void)restore_status_level;
}
void on_async_data_ready(void *ctx, int32_t menu_a) { (void)ctx; (void)menu_a; }
uint64_t gui2_sys_quicklook(const uint8_t *p, uint64_t n, bool h, void *ctx, void (*cb)(void *)) {
    (void)p; (void)n; (void)h; (void)ctx; (void)cb; return 0;
}
uint64_t gui2_scripts_run_async(void *ctx, void (*cb)(void *, int32_t), bool h,
    const uint8_t *p, uint64_t pn, uint64_t mc, const uint8_t *a, uint64_t an,
    const uint8_t *s, uint64_t sn, const uint8_t *c, uint64_t cn, const uint8_t *sel, uint64_t seln) {
    (void)ctx; (void)cb; (void)h; (void)p; (void)pn; (void)mc; (void)a; (void)an;
    (void)s; (void)sn; (void)c; (void)cn; (void)sel; (void)seln; return 0;
}
uint64_t gui2_ctl_read_active_browser_tab(pid_t pid, uint8_t *buf, uint64_t cap) {
    (void)pid; (void)buf; (void)cap; return 0;
}
uint64_t gui2_sys_pick_color(void *ctx, void (*cb)(void *, bool, uint8_t, uint8_t, uint8_t), bool h) {
    (void)ctx; (void)cb; (void)h; return 0;
}
void gui2_sys_running_apps_refresh(void) {}
uint64_t gui2_watch_start(void *ctx, void (*cb)(void *, int32_t),
    void (*ev)(void *, const uint8_t *, uint32_t), void (*wipe)(void *),
    const uint8_t *h, uint64_t hn, const uint8_t *r, uint64_t rn,
    const uint8_t *c, uint64_t cn, bool headless) {
    (void)ctx; (void)cb; (void)ev; (void)wipe; (void)h; (void)hn;
    (void)r; (void)rn; (void)c; (void)cn; (void)headless; return 0;
}

static _Atomic int g_toast_calls = 0;
static char g_last_toast[256];
uint64_t switchblade_mac_ai_toast(uint64_t host, const uint8_t *text, uint64_t text_len, uint64_t ttl_ms) {
    (void)host; (void)ttl_ms;
    size_t n = text && text_len < sizeof(g_last_toast) ? (size_t)text_len : sizeof(g_last_toast) - 1u;
    if (text && n > 0) memcpy(g_last_toast, text, n);
    g_last_toast[text ? n : 0] = '\0';
    atomic_fetch_add(&g_toast_calls, 1);
    return 1uLL;
}

static _Atomic int g_relaunch_calls = 0;

@interface FakeRestartApp : NSObject {
@public
    _Atomic bool gone;
}
@end
@implementation FakeRestartApp
- (pid_t)processIdentifier { return getpid(); }
- (BOOL)isTerminated { return atomic_load(&gone) ? YES : NO; }
@end

typedef enum {
    OpenModeSuccessAsync,
    OpenModeFailErrAsync,
    OpenModeFailErrSync,
    OpenModeFailNilBoth,
    OpenModeFailAppAndErr,
    OpenModeHold,
} OpenMode;

static _Atomic int g_open_mode = OpenModeSuccessAsync;
static _Atomic int g_open_calls = 0;
static _Atomic bool g_open_on_main = false;
static void (^g_held_handler)(NSRunningApplication * _Nullable, NSError * _Nullable) = nil;

static _Atomic int g_url_calls = 0;
static _Atomic bool g_url_return = true;
static _Atomic int g_handler_calls = 0;
static NSURL *g_handler_url = nil;
static NSString *g_last_url = nil;

@interface NSWorkspace (SwitchbladeOpenTest)
- (void)sb_test_openURLs:(NSArray<NSURL *> *)urls
    withApplicationAtURL:(NSURL *)applicationURL
           configuration:(NSWorkspaceOpenConfiguration *)configuration
       completionHandler:(void (^)(NSRunningApplication * _Nullable, NSError * _Nullable))completionHandler;
- (BOOL)sb_test_openURL:(NSURL *)url;
- (NSURL * _Nullable)sb_test_URLForApplicationToOpenURL:(NSURL *)url;
- (void)sb_test_openApplicationAtURL:(NSURL *)applicationURL
                       configuration:(NSWorkspaceOpenConfiguration *)configuration
                   completionHandler:(void (^)(NSRunningApplication * _Nullable, NSError * _Nullable))completionHandler;
@end

@implementation NSWorkspace (SwitchbladeOpenTest)
- (void)sb_test_openURLs:(NSArray<NSURL *> *)urls
    withApplicationAtURL:(NSURL *)applicationURL
           configuration:(NSWorkspaceOpenConfiguration *)configuration
       completionHandler:(void (^)(NSRunningApplication * _Nullable, NSError * _Nullable))completionHandler {
    (void)urls;
    (void)applicationURL;
    (void)configuration;
    atomic_fetch_add(&g_open_calls, 1);
    atomic_store(&g_open_on_main, [NSThread isMainThread]);
    int mode = atomic_load(&g_open_mode);
    NSRunningApplication *selfApp = [NSRunningApplication currentApplication];
    NSError *err = [NSError errorWithDomain:NSCocoaErrorDomain code:NSFileReadCorruptFileError userInfo:nil];
    if (mode == OpenModeHold) {
        g_held_handler = [completionHandler copy];
        return;
    }
    if (mode == OpenModeFailErrSync) {
        completionHandler(nil, err);
        return;
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (mode == OpenModeSuccessAsync) completionHandler(selfApp, nil);
        else if (mode == OpenModeFailErrAsync) completionHandler(nil, err);
        else if (mode == OpenModeFailNilBoth) completionHandler(nil, nil);
        else completionHandler(selfApp, err);
    });
}

- (BOOL)sb_test_openURL:(NSURL *)url {
    atomic_fetch_add(&g_url_calls, 1);
    g_last_url = [url.absoluteString copy];
    return atomic_load(&g_url_return) ? YES : NO;
}

- (NSURL * _Nullable)sb_test_URLForApplicationToOpenURL:(NSURL *)url {
    (void)url;
    atomic_fetch_add(&g_handler_calls, 1);
    return g_handler_url;
}

- (void)sb_test_openApplicationAtURL:(NSURL *)applicationURL
                       configuration:(NSWorkspaceOpenConfiguration *)configuration
                   completionHandler:(void (^)(NSRunningApplication * _Nullable, NSError * _Nullable))completionHandler {
    (void)applicationURL; (void)configuration; (void)completionHandler;
    atomic_fetch_add(&g_relaunch_calls, 1);
}
@end

static void swizzle(SEL orig, SEL repl) {
    Method m1 = class_getInstanceMethod([NSWorkspace class], orig);
    Method m2 = class_getInstanceMethod([NSWorkspace class], repl);
    assert(m1 && m2);
    method_exchangeImplementations(m1, m2);
}

static uint64_t call_open_with(NSString *file, NSString *app) {
    const char *fp = file.UTF8String;
    const char *ap = app.UTF8String;
    return switchblade_mac_open_file_with((const uint8_t *)fp, strlen(fp), (const uint8_t *)ap, strlen(ap));
}

int main(void) {
    @autoreleasepool {
        swizzle(@selector(openURLs:withApplicationAtURL:configuration:completionHandler:),
                @selector(sb_test_openURLs:withApplicationAtURL:configuration:completionHandler:));
        swizzle(@selector(openURL:), @selector(sb_test_openURL:));
        swizzle(@selector(URLForApplicationToOpenURL:), @selector(sb_test_URLForApplicationToOpenURL:));
        swizzle(@selector(openApplicationAtURL:configuration:completionHandler:),
                @selector(sb_test_openApplicationAtURL:configuration:completionHandler:));

        NSFileManager *fm = [NSFileManager defaultManager];
        NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:
            [NSString stringWithFormat:@"sb_open_test_%d", getpid()]];
        [fm removeItemAtPath:dir error:nil];
        NSString *app = [dir stringByAppendingPathComponent:@"Fake.app"];
        NSString *missing = [dir stringByAppendingPathComponent:@"Missing.app"];
        NSString *file = [dir stringByAppendingPathComponent:@"sample.txt"];
        assert([fm createDirectoryAtPath:app withIntermediateDirectories:YES attributes:nil error:nil]);
        assert([@"hello\n" writeToFile:file atomically:YES encoding:NSUTF8StringEncoding error:nil]);

        // Missing app path fails before calling NSWorkspace.
        atomic_store(&g_open_calls, 0);
        assert(call_open_with(file, missing) == 0uLL);
        assert(atomic_load(&g_open_calls) == 0);

        // Existing paths: async success returns 1; every failure completion returns 0.
        atomic_store(&g_open_mode, OpenModeSuccessAsync);
        assert(call_open_with(file, app) == 1uLL);
        assert(atomic_load(&g_open_calls) == 1);

        atomic_store(&g_open_mode, OpenModeFailErrAsync);
        assert(call_open_with(file, app) == 0uLL);

        atomic_store(&g_open_mode, OpenModeFailErrSync);
        assert(call_open_with(file, app) == 0uLL);

        atomic_store(&g_open_mode, OpenModeFailNilBoth);
        assert(call_open_with(file, app) == 0uLL);

        atomic_store(&g_open_mode, OpenModeFailAppAndErr);
        assert(call_open_with(file, app) == 0uLL);

        // Timeout returns 0 and a late completion does not crash.
        atomic_store(&g_open_mode, OpenModeHold);
        assert(call_open_with(file, app) == 0uLL);
        assert(g_held_handler != nil);
        g_held_handler([NSRunningApplication currentApplication], nil);
        g_held_handler = nil;

        // Off-main caller dispatches onto the main queue and still observes completion outcome.
        __block _Atomic int bg_ok = -1;
        __block _Atomic int bg_fail = -1;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            atomic_store(&g_open_on_main, false);
            atomic_store(&g_open_mode, OpenModeSuccessAsync);
            atomic_store(&bg_ok, (int)call_open_with(file, app));
            assert(atomic_load(&g_open_on_main));
            atomic_store(&g_open_mode, OpenModeFailErrAsync);
            atomic_store(&bg_fail, (int)call_open_with(file, app));
        });
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:2.0];
        while (atomic_load(&bg_fail) < 0 && [deadline timeIntervalSinceNow] > 0) {
            [[NSRunLoop mainRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
        }
        assert(atomic_load(&bg_ok) == 1 && atomic_load(&bg_fail) == 0);

        // switchblade_mac_open_url boundary: 4095 bytes accepted intact, 4096 rejected before AppKit.
        const char *prefix = "https://example.com/";
        size_t plen = strlen(prefix);
        char url[4097];
        memcpy(url, prefix, plen);
        memset(url + plen, 'a', 4096u - plen);
        url[4095] = '\0';

        atomic_store(&g_url_calls, 0);
        atomic_store(&g_url_return, true);
        assert(switchblade_mac_open_url((const uint8_t *)url, 4095u) == 1uLL);
        assert(atomic_load(&g_url_calls) == 1);
        assert(g_last_url.length == 4095u && strcmp(g_last_url.UTF8String, url) == 0);

        atomic_store(&g_url_return, false);
        assert(switchblade_mac_open_url((const uint8_t *)url, 4095u) == 0uLL);
        assert(atomic_load(&g_url_calls) == 2);

        url[4095] = 'a';
        url[4096] = '\0';
        atomic_store(&g_url_return, true);
        assert(switchblade_mac_open_url((const uint8_t *)url, 4096u) == 0uLL);
        assert(atomic_load(&g_url_calls) == 2);

        // opencode:// checks URLForApplicationToOpenURL: before calling openURL: (#1169).
        const char *oc_url = "opencode://session/ses_switchblade_quick_3";
        const char *oc_mixed = "OpenCode://session/ses_switchblade_quick_3";
        const char *prefs_url = "x-apple.systempreferences:com.apple.LoginItems-Settings.extension";
        g_handler_url = nil;
        atomic_store(&g_handler_calls, 0);
        atomic_store(&g_url_calls, 0);
        atomic_store(&g_url_return, true);
        assert(switchblade_mac_open_url((const uint8_t *)oc_url, strlen(oc_url)) == 0uLL);
        assert(atomic_load(&g_handler_calls) == 1);
        assert(atomic_load(&g_url_calls) == 0);
        assert(switchblade_mac_open_url((const uint8_t *)oc_mixed, strlen(oc_mixed)) == 0uLL);
        assert(atomic_load(&g_handler_calls) == 2);
        assert(atomic_load(&g_url_calls) == 0);

        // Other allowed schemes still pass straight through to openURL:.
        assert(switchblade_mac_open_url((const uint8_t *)prefs_url, strlen(prefs_url)) == 1uLL);
        assert(atomic_load(&g_handler_calls) == 2);
        assert(atomic_load(&g_url_calls) == 1);

        // When a handler app is registered, opencode:// calls openURL: and returns its result.
        g_handler_url = [NSURL fileURLWithPath:app];
        assert(switchblade_mac_open_url((const uint8_t *)oc_url, strlen(oc_url)) == 1uLL);
        assert(atomic_load(&g_handler_calls) == 3);
        assert(atomic_load(&g_url_calls) == 2);
        assert(strcmp(g_last_url.UTF8String, oc_url) == 0);
        atomic_store(&g_url_return, false);
        assert(switchblade_mac_open_url((const uint8_t *)oc_url, strlen(oc_url)) == 0uLL);
        assert(atomic_load(&g_url_calls) == 3);
        g_handler_url = nil;

        // Restart keeps waiting past 4 s and reports a timeout toast when it gives up (#1020).
        assert(DESKTOP_RESTART_WAIT_MS == 60000u);
        NSURL *editorURL = [NSURL fileURLWithPath:[dir stringByAppendingPathComponent:@"Editor.app"]];
        FakeRestartApp *slowApp = [FakeRestartApp new];
        atomic_store(&slowApp->gone, false);
        atomic_store(&g_relaunch_calls, 0);
        atomic_store(&g_toast_calls, 0);
        desktop_restart_poll((NSArray<NSRunningApplication *> *)@[ slowApp ], editorURL, @"Editor", 5000u);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 80LL * (int64_t)NSEC_PER_MSEC),
                       dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
            atomic_store(&slowApp->gone, true);
        });
        for (int i = 0; i < 40 && atomic_load(&g_relaunch_calls) == 0; i++) {
            [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
        }
        assert(atomic_load(&g_relaunch_calls) == 1);
        assert(atomic_load(&g_toast_calls) == 0);

        SwitchbladeDesktop fakeDesktop = { .host = 1uLL, .headless = false };
        atomic_store(&g_desktop, &fakeDesktop);
        FakeRestartApp *stuckApp = [FakeRestartApp new];
        atomic_store(&stuckApp->gone, false);
        atomic_store(&g_relaunch_calls, 0);
        atomic_store(&g_toast_calls, 0);
        g_last_toast[0] = '\0';
        desktop_restart_poll((NSArray<NSRunningApplication *> *)@[ stuckApp ], editorURL, @"Editor",
                             DESKTOP_RESTART_WAIT_MS - 50u);
        for (int i = 0; i < 40 && atomic_load(&g_toast_calls) == 0; i++) {
            [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
        }
        atomic_store(&g_desktop, NULL);
        assert(atomic_load(&g_relaunch_calls) == 0);
        assert(atomic_load(&g_toast_calls) == 1);
        assert(strcmp(g_last_toast, "Restart timed out: Editor is still running") == 0);

        [fm removeItemAtPath:dir error:nil];
        printf("open_file_with_mac_test: ok\n");
    }
    return 0;
}
