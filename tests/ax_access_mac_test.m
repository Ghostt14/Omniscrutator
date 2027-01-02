// Exercise the real trust handoff and tap run loop using an inert Mach port.
// Never ask TCC, install a system tap or post a key.
#include "desktop_internal.h"
#include <assert.h>
#include <notify.h>

static _Atomic bool granted;
static _Atomic bool his_cache_enabled;
static _Atomic bool his_cache_valid;
static _Atomic bool his_cache_val;
static _Atomic unsigned probe_calls;
static _Atomic bool probe_pause;
static dispatch_semaphore_t probe_entered;
static dispatch_semaphore_t probe_release;
static int fake_notify_registered;
static int fake_notify_cancelled;
static _Atomic bool on_console = true;
static _Atomic bool session_dict_present = true;
static _Atomic unsigned hk_console_calls;
static _Atomic bool hk_last_console;
static _Atomic unsigned clip_console_calls;
static _Atomic bool clip_last_console;
static _Atomic bool hk_consuming;
static _Atomic unsigned hk_tap_true_calls;
static _Atomic unsigned hk_tap_false_calls;
static _Atomic bool tap_enabled = true;
static _Atomic bool strip_hid_keys = false;
static _Atomic bool strip_session_keys = false;
static _Atomic bool tap_list_empty = false;
static CGEventTapLocation last_tap_loc;
static CGEventMask last_registered_mask;
static unsigned wakes;
static unsigned hotkey_toggles;
static unsigned installs;
static _Atomic unsigned passive_installs;
static unsigned preflights, requests;

static CFDictionaryRef fake_session_dict(void) {
    if (!atomic_load(&session_dict_present)) return NULL;
    const void *keys[] = { kCGSessionOnConsoleKey };
    const void *vals[] = { atomic_load(&on_console) ? kCFBooleanTrue : kCFBooleanFalse };
    return CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 1,
                              &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

// Never register a real global monitor during the hidden-panel test.
@interface NSEvent (TestClickMonitor)
+ (id)testClicks:(NSEventMask)mask handler:(void (^)(NSEvent *))handler;
@end
@implementation NSEvent (TestClickMonitor)
+ (id)testClicks:(NSEventMask)mask handler:(void (^)(NSEvent *))handler {
    (void)mask; (void)handler;
    return nil;
}
@end
static CGEventType disable_reason;
static CGEventMask mask_seen;

static bool probe(void) {
    assert(!pthread_main_np());
    atomic_fetch_add(&probe_calls, 1);
    if (atomic_load(&probe_pause)) {
        bool snap = atomic_load(&granted);
        dispatch_semaphore_signal(probe_entered);
        dispatch_semaphore_wait(probe_release, DISPATCH_TIME_FOREVER);
        return snap;
    }
    if (atomic_load(&his_cache_enabled)) {
        // Mirror HIServices' no-TTL cache: a premature read latches the stale value
        // until the next com.apple.accessibility.api clears his_cache_valid.
        if (atomic_load(&his_cache_valid)) return atomic_load(&his_cache_val);
        bool val = atomic_load(&granted);
        atomic_store(&his_cache_val, val);
        atomic_store(&his_cache_valid, true);
        return val;
    }
    return atomic_load(&granted);
}

static uint32_t fake_notify_register(const char *name, int *out_token, dispatch_queue_t queue, notify_handler_t handler) {
    assert(strcmp(name, "com.apple.tcc.access.changed") == 0);
    (void)queue; (void)handler;
    *out_token = 42;
    fake_notify_registered++;
    return NOTIFY_STATUS_OK;
}

static uint32_t fake_notify_cancel(int token) {
    assert(token == 42);
    fake_notify_cancelled++;
    return NOTIFY_STATUS_OK;
}

static void no_messages(CFMachPortRef port, void *msg, CFIndex size, void *info) {
    (void)port; (void)msg; (void)size; (void)info;
    abort();
}

static CFMachPortRef fake_tap(CGEventTapLocation loc, CGEventTapOptions options, CGEventMask mask, CGEventTapCallBack callback) {
    assert(atomic_load(&granted));
    if (options == kCGEventTapOptionListenOnly) {
        assert(!pthread_main_np());
        atomic_fetch_add(&passive_installs, 1);
        return CFMachPortCreate(NULL, no_messages, NULL, NULL);
    }
    assert(!pthread_main_np());
    assert(CFRunLoopGetCurrent() != CFRunLoopGetMain());
    bool strip = (loc == kCGHIDEventTap) ? atomic_load(&strip_hid_keys) : atomic_load(&strip_session_keys);
    CGEventMask effective = strip ? (mask & ~(CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp))) : mask;
    if (effective == 0) return NULL;
    last_tap_loc = loc;
    last_registered_mask = effective;
    mask_seen = mask;
    installs++;
    if (disable_reason) CFRunLoopPerformBlock(CFRunLoopGetCurrent(), kCFRunLoopDefaultMode, ^{
        // Disabled notifications ignore both opaque arguments.
        callback((CGEventTapProxy)&installs, disable_reason, (CGEventRef)&mask_seen, NULL);
    });
    return CFMachPortCreate(NULL, no_messages, NULL, NULL);
}

static CGError fake_tap_list(uint32_t max_taps, CGEventTapInformation *list, uint32_t *count) {
    if (atomic_load(&tap_list_empty)) {
        if (count) *count = 0;
        return kCGErrorSuccess;
    }
    if (count) *count = 1;
    if (list && max_taps >= 1) {
        memset(&list[0], 0, sizeof(list[0]));
        list[0].tapPoint = last_tap_loc;
        list[0].options = kCGEventTapOptionDefault;
        list[0].eventsOfInterest = last_registered_mask;
        list[0].tappingProcess = getpid();
        list[0].enabled = atomic_load(&tap_enabled);
    }
    return kCGErrorSuccess;
}

#define AXIsProcessTrusted() probe()
#define AXIsProcessTrustedWithOptions(opts) ((void)(opts), probe())
#define CGRequestPostEventAccess() (++requests, true)
#define CGPreflightPostEventAccess() (++preflights, true)
#define addGlobalMonitorForEventsMatchingMask testClicks
#define CGEventTapCreate(loc, pos, opt, mask, cb, ctx) fake_tap(loc, opt, mask, cb)
#define CGEventTapEnable(port, enabled) assert(!(enabled))
#define CGEventTapIsEnabled(port) ((void)(port), atomic_load(&tap_enabled))
#define CGGetEventTapList(max, list, count) fake_tap_list((max), (list), (count))
#define CGEventPost(loc, event) abort()
#define IsSecureEventInputEnabled() false
#define CGEventSourceKeyState(src, key) false
#define CGSessionCopyCurrentDictionary() fake_session_dict()
#define notify_register_dispatch(name, tok, q, h) fake_notify_register((name), (tok), (q), (h))
#define notify_cancel(tok) fake_notify_cancel((tok))
#include "ax_access_mac.m"
#include "summon_keys_mac.m"
#include "snippets_mac.m"

bool ax_is_password_manager_bundle(NSString *bid) { (void)bid; abort(); }
void switchblade_desktop_expand_snippet_for_pid(pid_t pid, NSUInteger count, NSString *text, uint64_t back) {
    (void)pid; (void)count; (void)text; (void)back;
    abort();
}

_Atomic(SwitchbladeDesktop *) g_desktop;
_Atomic uint64_t g_active_host = 1;
_Atomic bool g_ax_perm_prompt_active = false;

bool switchblade_desktop_is_headless(void) { return false; }
uint64_t switchblade_desktop_live_host(uint64_t host) { return host; }
void switchblade_desktop_notify_host(uint64_t host, int32_t menu) { (void)host; (void)menu; abort(); }
void *blood_mac_nswindow(uint64_t host) { (void)host; return NULL; }
uint64_t blood_mac_set_shortcut_capture(uint64_t host, uint64_t enabled) { (void)host; return enabled; }
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    assert(pthread_main_np() && host == 1);
    if (kind == SWITCHBLADE_EV_HOTKEY) {
        assert(mods == 0 && a == 1 && b == 0);
        hotkey_toggles++;
        return 1;
    }
    (void)mods; (void)b;
    assert(a == SWITCHBLADE_TICK_AX_CHANGED && kind == SWITCHBLADE_EV_TICK);
    wakes++;
    return 1;
}
void switchblade_hyperkey_on_tap(bool live) {
    if (live) atomic_fetch_add(&hk_tap_true_calls, 1);
    else atomic_fetch_add(&hk_tap_false_calls, 1);
}
void switchblade_hyperkey_on_console(bool active) {
    atomic_store(&hk_last_console, active);
    atomic_fetch_add(&hk_console_calls, 1);
}
void switchblade_clip_on_console(bool active) {
    atomic_store(&clip_last_console, active);
    atomic_fetch_add(&clip_console_calls, 1);
}
bool switchblade_hyperkey_consuming(void) { return atomic_load(&hk_consuming); }
void switchblade_hyperkey_toggle_caps_lock(void) { abort(); }
void switchblade_hyperkey_shutdown(void) {}

static void refresh(bool value) {
    atomic_store(&granted, value);
    ax_access_on_key();
    // The serial queue posts its result to main before this fence.
    dispatch_sync(ax_access_queue(), ^{});
    __block bool done = false;
    dispatch_async(dispatch_get_main_queue(), ^{ done = true; });
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false);
    assert(done && switchblade_mac_ax_is_trusted() == value);
}

static void run_tap(CGEventType reason) {
    disable_reason = reason;
    atomic_store(&g_sk_running, true);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, sk_thread_main, NULL) == 0);
    assert(pthread_join(thread, NULL) == 0);
    assert(!atomic_load(&g_sk_running) && !atomic_load(&g_sk_live));
    assert(!sk_needed());
}

static void check_posting(bool expected, unsigned count) {
    dispatch_group_t done = dispatch_group_create();
    dispatch_group_async(done, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        ax_prompt();
        assert(ax_can_post_events() == expected);
    });
    assert(!dispatch_group_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(requests == count && preflights == count);
}

// Drive the same sync calls Blood sends on each edge. The ports and the global
// click monitor are fakes; the actual tap threads and handoff run here.
static void check_listeners(SwitchbladeDesktop *desktop) {
    const uint8_t rules[] = ";hi\thello\n";
    assert(!switchblade_mac_snippets_sync(1, rules, sizeof(rules) - 1));
    assert(!g_snip_tap && !atomic_load(&g_sk_running));
    atomic_store(&desktop->visible, false);
    for (unsigned round = 1; round <= 2; round++) {
        refresh(true);
        assert(switchblade_mac_snippets_sync(1, rules, sizeof(rules) - 1) == 1);
        for (int i = 0; i < 100 && (!g_snip_tap || !atomic_load(&g_sk_live)); i++)
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
        assert(g_snip_tap && CFMachPortIsValid(g_snip_tap));
        assert(atomic_load(&g_sk_live) && installs == round && atomic_load(&passive_installs) == round);
        check_posting(true, round);

        // A live revocation must win even before the cache learns of it.
        atomic_store(&granted, false);
        check_posting(false, round);
        refresh(false);
        switchblade_mac_snippets_sync(1, NULL, 0);
        for (int i = 0; i < 100 && atomic_load(&g_sk_running); i++)
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
        assert(!g_snip_tap && !g_snip_installing && !atomic_load(&g_sk_running));
    }
    atomic_store(&desktop->visible, true);
    installs = 0;
    wakes = 0;
}

static void check_console_switching(SwitchbladeDesktop *desktop) {
    const uint8_t rules[] = ";hi\thello\n";
    NSNotificationCenter *wsnc = NSWorkspace.sharedWorkspace.notificationCenter;

    // Missing session dictionary or kCGSessionOnConsoleKey == false stays off-console at launch.
    atomic_store(&session_dict_present, false);
    assert(!ax_query_on_console());
    atomic_store(&session_dict_present, true);

    ax_access_unwatch(desktop);
    atomic_store(&on_console, false);
    atomic_store(&desktop->visible, false);
    ax_access_watch(desktop);
    assert(!switchblade_session_on_console());
    refresh(true);
    // Rules stay registered while paused so returning to the console reinstalls without a re-sync.
    assert(switchblade_mac_snippets_sync(1, rules, sizeof(rules) - 1) == 1);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
    assert(!sk_needed() && !atomic_load(&g_sk_running) && !g_snip_tap && !g_snip_installing);

    // Becoming active on-console installs both taps and notifies Hyperkey.
    unsigned hk_before = atomic_load(&hk_console_calls);
    unsigned clip_before = atomic_load(&clip_console_calls);
    unsigned installs_before = installs;
    unsigned passive_before = atomic_load(&passive_installs);
    atomic_store(&on_console, true);
    [wsnc postNotificationName:NSWorkspaceSessionDidBecomeActiveNotification object:nil];
    for (int i = 0; i < 100 && (!g_snip_tap || !atomic_load(&g_sk_live)); i++)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
    assert(switchblade_session_on_console() && g_snip_tap && atomic_load(&g_sk_live));
    assert(installs == installs_before + 1 && atomic_load(&passive_installs) == passive_before + 1);
    assert(atomic_load(&hk_console_calls) == hk_before + 1 && atomic_load(&hk_last_console));
    assert(atomic_load(&clip_console_calls) == clip_before + 1 && atomic_load(&clip_last_console));

    // Seed a held key and a held Hyperkey; resigning must drop both without posting (CGEventPost aborts).
    CGEventRef held = CGEventCreateKeyboardEvent(NULL, 0, true);
    assert(held);
    pthread_mutex_lock(&g_sk_mu);
    sk_arm(&g_sk, 49, SK_MOD_CMD);
    uint32_t fx = SK_FX_NONE;
    (void)sk_on_input(&g_sk, &(SkInput){ .kind = SK_IN_KEY_DOWN, .keycode = 49, .mods = SK_MOD_CMD, .t_ns = 1 }, false, false, 0, &fx);
    SkVerdict v = sk_on_input(&g_sk, &(SkInput){ .kind = SK_IN_KEY_DOWN, .keycode = 0, .mods = 0, .t_ns = 2 }, false, false, 0, &fx);
    assert(g_sk.capturing && sk_queued_payload(v, fx));
    sk_set_last_payload(&g_sk, (uintptr_t)held);
    g_sk.hyper_held = true;
    pthread_mutex_unlock(&g_sk_mu);

    atomic_store(&on_console, false);
    [wsnc postNotificationName:NSWorkspaceSessionDidResignActiveNotification object:nil];
    for (int i = 0; i < 100 && (switchblade_session_on_console() || atomic_load(&g_sk_running)); i++)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
    assert(!switchblade_session_on_console() && !sk_needed());
    assert(!atomic_load(&g_sk_running) && !atomic_load(&g_sk_live));
    assert(!g_snip_tap && !g_snip_installing);
    assert(!atomic_load(&hk_last_console));
    assert(atomic_load(&clip_console_calls) == clip_before + 2 && !atomic_load(&clip_last_console));
    uintptr_t leftover = 0;
    pthread_mutex_lock(&g_sk_mu);
    assert(!g_sk.capturing && !g_sk.hyper_held && !sk_take(&g_sk, &leftover));
    pthread_mutex_unlock(&g_sk_mu);

    // A queued repost batch while off-console must release instead of posting.
    CGEventRef queued = CGEventCreateKeyboardEvent(NULL, 0, true);
    assert(queued);
    SkBatch batch = { .events = { (uintptr_t)queued }, .count = 1 };
    sk_finish_batch(batch, true);
    dispatch_sync(g_sk_output, ^{});

    // Even during the brief teardown window while g_sk_live is still true, the callback passes keys straight through.
    CGEventRef hotkey = CGEventCreateKeyboardEvent(NULL, 49, true);
    assert(hotkey);
    CGEventSetFlags(hotkey, kCGEventFlagMaskCommand);
    atomic_store(&g_sk_live, true);
    atomic_store(&g_sk_safe_until, UINT64_MAX);
    assert(sk_tap_cb(NULL, kCGEventKeyDown, hotkey, NULL) == hotkey);
    atomic_store(&g_sk_live, false);
    CFRelease(hotkey);
    pthread_mutex_lock(&g_sk_mu);
    assert(!g_sk.capturing);
    pthread_mutex_unlock(&g_sk_mu);

    // Returning to the console reinstalls both taps cleanly.
    atomic_store(&on_console, true);
    [wsnc postNotificationName:NSWorkspaceSessionDidBecomeActiveNotification object:nil];
    for (int i = 0; i < 100 && (!g_snip_tap || !atomic_load(&g_sk_live)); i++)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
    assert(switchblade_session_on_console() && g_snip_tap && atomic_load(&g_sk_live));
    assert(atomic_load(&hk_last_console));

    refresh(false);
    switchblade_mac_snippets_sync(1, NULL, 0);
    for (int i = 0; i < 100 && atomic_load(&g_sk_running); i++)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
    assert(!g_snip_tap && !atomic_load(&g_sk_running));
    atomic_store(&desktop->visible, true);
    installs = 0;
    wakes = 0;
}

static void drain_main(void) {
    __block bool done = false;
    dispatch_async(dispatch_get_main_queue(), ^{ done = true; });
    for (int i = 0; i < 50 && !done; i++)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    assert(done);
}

static void check_hyper_quick_summon(void) {
    NSNotificationCenter *wsnc = NSWorkspace.sharedWorkspace.notificationCenter;
    assert(switchblade_session_on_console());
    hotkey_toggles = 0;
    atomic_store(&g_sk_trusted, true);
    atomic_store(&g_sk_live, true);
    atomic_store(&g_sk_safe_until, UINT64_MAX);
    atomic_store(&hk_consuming, true);

    // Unknown quick-press modes clamp to SK_QUICK_NONE; SK_QUICK_SUMMON arms cleanly.
    assert(switchblade_summon_keys_set_hyper(true, false, 4u));
    pthread_mutex_lock(&g_sk_mu);
    assert(g_sk.hyper_quick == SK_QUICK_NONE);
    pthread_mutex_unlock(&g_sk_mu);
    assert(switchblade_summon_keys_set_hyper(true, false, (uint32_t)SK_QUICK_SUMMON));

    CGEventRef f18_down = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)SK_KEY_F18, true);
    CGEventRef f18_up = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)SK_KEY_F18, false);
    CGEventRef k_down = CGEventCreateKeyboardEvent(NULL, 40, true);
    CGEventRef k_up = CGEventCreateKeyboardEvent(NULL, 40, false);
    assert(f18_down && f18_up && k_down && k_up);

    // Tap alone posts the summon toggle event (SWITCHBLADE_EV_HOTKEY, id 1).
    assert(sk_tap_cb(NULL, kCGEventKeyDown, f18_down, NULL) == NULL);
    assert(sk_tap_cb(NULL, kCGEventKeyUp, f18_up, NULL) == NULL);
    drain_main();
    assert(hotkey_toggles == 1);

    // Chorded Hyper+K does not toggle.
    assert(sk_tap_cb(NULL, kCGEventKeyDown, f18_down, NULL) == NULL);
    assert(sk_tap_cb(NULL, kCGEventKeyDown, k_down, NULL) == k_down);
    assert(sk_tap_cb(NULL, kCGEventKeyUp, k_up, NULL) == k_up);
    assert(sk_tap_cb(NULL, kCGEventKeyUp, f18_up, NULL) == NULL);
    drain_main();
    assert(hotkey_toggles == 1);

    // Long hold past SK_HYPER_QUICK_NS does not toggle.
    assert(sk_tap_cb(NULL, kCGEventKeyDown, f18_down, NULL) == NULL);
    pthread_mutex_lock(&g_sk_mu);
    assert(g_sk.hyper_down_ns > SK_HYPER_QUICK_NS);
    g_sk.hyper_down_ns -= SK_HYPER_QUICK_NS + 1uLL;
    pthread_mutex_unlock(&g_sk_mu);
    assert(sk_tap_cb(NULL, kCGEventKeyUp, f18_up, NULL) == NULL);
    drain_main();
    assert(hotkey_toggles == 1);

    // Going off-console suppresses queued and new quick-summon taps and refuses arming.
    sk_request_quick(SK_QUICK_SUMMON);
    atomic_store(&on_console, false);
    [wsnc postNotificationName:NSWorkspaceSessionDidResignActiveNotification object:nil];
    drain_main();
    assert(!switchblade_session_on_console() && hotkey_toggles == 1);
    assert(!switchblade_summon_keys_set_hyper(true, false, (uint32_t)SK_QUICK_SUMMON));
    atomic_store(&g_sk_live, true);
    pthread_mutex_lock(&g_sk_mu);
    sk_set_hyper(&g_sk, true, false, SK_QUICK_SUMMON);
    pthread_mutex_unlock(&g_sk_mu);
    assert(sk_tap_cb(NULL, kCGEventKeyDown, f18_down, NULL) == f18_down);
    assert(sk_tap_cb(NULL, kCGEventKeyUp, f18_up, NULL) == f18_up);
    sk_request_quick(SK_QUICK_SUMMON);
    drain_main();
    assert(hotkey_toggles == 1);

    CFRelease(f18_down);
    CFRelease(f18_up);
    CFRelease(k_down);
    CFRelease(k_up);
    atomic_store(&hk_consuming, false);
    atomic_store(&g_sk_live, false);
    atomic_store(&g_sk_trusted, false);
    pthread_mutex_lock(&g_sk_mu);
    sk_set_hyper(&g_sk, false, false, SK_QUICK_NONE);
    pthread_mutex_unlock(&g_sk_mu);
    atomic_store(&on_console, true);
    [wsnc postNotificationName:NSWorkspaceSessionDidBecomeActiveNotification object:nil];
    drain_main();
    assert(switchblade_session_on_console() && !atomic_load(&g_sk_running));
}

int main(void) {
    @autoreleasepool {
        SwitchbladeDesktop desktop = { .host = 1 };
        atomic_store(&desktop.visible, true);
        atomic_store(&g_desktop, &desktop);
        atomic_store(&g_sk_hot_key, 49);
        ax_access_watch(&desktop);
        refresh(false);
        check_posting(false, 0);
        check_listeners(&desktop);
        check_console_switching(&desktop);
        check_hyper_quick_summon();
        refresh(true);
        refresh(true);
        assert(wakes == 1 && !atomic_load(&g_sk_running));
        refresh(false);
        assert(wakes == 2 && !sk_needed());
        refresh(true);
        assert(wakes == 3 && sk_needed());
        run_tap(kCGEventTapDisabledByTimeout);
        assert(installs == 1 && atomic_load(&g_sk_retry) != UINT64_MAX);
        assert(mask_seen == (CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp)));
        atomic_store(&g_sk_cmd_tab_on, true);
        assert(sk_event_mask(false) == (mask_seen | CGEventMaskBit(kCGEventFlagsChanged)));
        atomic_store(&g_sk_cmd_tab_on, false);
        atomic_store(&g_sk_retry, 0);
        atomic_store(&g_sk_hyper_requested, true);
        run_tap(kCGEventTapDisabledByUserInput);
        assert(installs == 2 && atomic_load(&g_sk_retry) == UINT64_MAX);
        assert(mask_seen & CGEventMaskBit(kCGEventFlagsChanged));
        assert(mask_seen & CGEventMaskBit(kCGEventLeftMouseDown));
        assert(!(mask_seen & CGEventMaskBit(kCGEventMouseMoved)));

        // Early-login WindowServer race: CGEventTapCreate strips KeyDown/KeyUp instead of returning
        // NULL when Hyperkey also asks for flagsChanged/clicks. Reject key-blind taps without pulsing
        // a live Hyperkey heartbeat so Caps Lock is never remapped to F18 behind a deaf tap.
        disable_reason = 0;
        atomic_store(&g_sk_retry, 0);
        atomic_store(&hk_tap_true_calls, 0);
        atomic_store(&hk_tap_false_calls, 0);
        atomic_store(&strip_hid_keys, true);
        atomic_store(&strip_session_keys, true);
        unsigned installs_before_strip = installs;
        atomic_store(&g_sk_running, true);
        pthread_t strip_thread;
        assert(pthread_create(&strip_thread, NULL, sk_thread_main, NULL) == 0);
        for (int i = 0; i < 50 && atomic_load(&g_sk_running); i++) usleep(10000);
        assert(!atomic_load(&g_sk_running) && !atomic_load(&g_sk_live));
        assert(pthread_join(strip_thread, NULL) == 0);
        assert(installs == installs_before_strip + 2 && atomic_load(&hk_tap_true_calls) == 0);

        // An empty CGGetEventTapList result does not falsely reject a created tap.
        atomic_store(&tap_list_empty, true);
        assert(sk_tap_keeps_keys(kCGHIDEventTap));
        atomic_store(&tap_list_empty, false);

        // If only the HID tap loses key bits, fall back to the session tap that kept them.
        atomic_store(&strip_session_keys, false);
        atomic_store(&g_sk_running, true);
        assert(pthread_create(&strip_thread, NULL, sk_thread_main, NULL) == 0);
        for (int i = 0; i < 50 && atomic_load(&hk_tap_true_calls) == 0; i++) usleep(10000);
        assert(atomic_load(&g_sk_live) && last_tap_loc == kCGSessionEventTap && atomic_load(&hk_tap_true_calls) > 0);

        // Silently disabled tap (no kCGEventTapDisabled* callback): stop pulsing heartbeats, notify
        // Hyperkey to restore Caps Lock, and honor tap_guard.h's 5s cooldown (then UINT64_MAX on repeat).
        atomic_store(&strip_hid_keys, false);
        atomic_store(&hk_tap_false_calls, 0);
        atomic_store(&tap_enabled, false);
        for (int i = 0; i < 80 && atomic_load(&g_sk_running); i++) usleep(10000);
        assert(!atomic_load(&g_sk_running) && !atomic_load(&g_sk_live));
        assert(pthread_join(strip_thread, NULL) == 0);
        assert(atomic_load(&hk_tap_false_calls) == 1);
        uint64_t first_retry = atomic_load(&g_sk_retry);
        assert(first_retry > 0 && first_retry != UINT64_MAX);

        // A tap already disabled on entry never sends a live heartbeat; a repeat within 60s latches UINT64_MAX.
        atomic_store(&g_sk_retry, sk_now_ns() - 1);
        atomic_store(&hk_tap_true_calls, 0);
        atomic_store(&hk_tap_false_calls, 0);
        run_tap(0);
        assert(atomic_load(&hk_tap_true_calls) == 0 && atomic_load(&hk_tap_false_calls) == 1);
        assert(atomic_load(&g_sk_retry) == UINT64_MAX);

        // If a queued kCGEventTapDisabledByUserInput accompanies !CGEventTapIsEnabled, drain it so
        // explicit user disable still latches UINT64_MAX on the very first occurrence.
        atomic_store(&g_sk_retry, 0);
        run_tap(kCGEventTapDisabledByUserInput);
        assert(atomic_load(&g_sk_retry) == UINT64_MAX);
        atomic_store(&tap_enabled, true);
        disable_reason = 0;

        // Grant via the immediate-delivery observer waits past the pre-commit window so it
        // cannot poison HIServices' no-TTL cache, bypasses cooldown, clears the prompt guard,
        // and ends the bounded App Nap wait activity.
        refresh(false);
        assert([desktop.ax_change_obs isKindOfClass:[SwitchbladeAxObserver class]]);
        SwitchbladeAxObserver *obs = (SwitchbladeAxObserver *)desktop.ax_change_obs;
        atomic_store(&g_ax_perm_prompt_active, true);
        ax_begin_wait_activity();
        assert(ax_wait_activity != nil);
        // Still-untrusted probe keeps the prompt guard active.
        refresh(false);
        assert(atomic_load(&g_ax_perm_prompt_active) && ax_wait_activity != nil);

        atomic_store(&his_cache_enabled, true);
        atomic_store(&his_cache_val, false);
        atomic_store(&his_cache_valid, true);

        // 1. OFF -> ON: com.apple.accessibility.api arrives before tccd commits.
        unsigned wakes_before = wakes;
        unsigned probes_before = atomic_load(&probe_calls);
        atomic_store(&ax_next_probe, UINT64_MAX);
        atomic_store(&his_cache_valid, false); // HIServices' apiNotifyCallback cleared its cache.
        [obs onAccessibilityChanged:nil];
        // Neither a fallback poll nor a forced focus probe may query during the settle window.
        assert(switchblade_mac_ax_is_trusted() == 0);
        ax_access_on_key();
        dispatch_sync(ax_access_queue(), ^{});
        drain_main();
        assert(atomic_load(&probe_calls) == probes_before && !atomic_load(&his_cache_valid));
        assert(wakes == wakes_before);
        // tccd commits 50 ms later and posts com.apple.tcc.access.changed.
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
        atomic_store(&granted, true);
        ax_on_tcc_changed();
        for (int i = 0; i < 30 && switchblade_mac_ax_is_trusted() == 0; i++)
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
        assert(switchblade_mac_ax_is_trusted() == 1);
        assert(wakes == wakes_before + 1);
        assert(!atomic_load(&g_ax_perm_prompt_active) && ax_wait_activity == nil);

        // 2. ON -> OFF with slow tccd (> AX_NOTIFY_MIN_SETTLE_MS): must wait for tcc.access.changed
        //    rather than latching the stale true at 250 ms.
        wakes_before = wakes;
        probes_before = atomic_load(&probe_calls);
        atomic_store(&his_cache_valid, false);
        [obs onAccessibilityChanged:nil];
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.35, false);
        dispatch_sync(ax_access_queue(), ^{});
        drain_main();
        assert(atomic_load(&probe_calls) == probes_before && !atomic_load(&his_cache_valid));
        atomic_store(&granted, false);
        ax_on_tcc_changed();
        for (int i = 0; i < 20 && switchblade_mac_ax_is_trusted() == 1; i++)
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
        assert(switchblade_mac_ax_is_trusted() == 0 && wakes == wakes_before + 1);

        // 3. ON -> OFF while ax_trusted was still false and granted is transiently true at t = 0:
        //    must never flash Granted or emit a wake.
        wakes_before = wakes;
        atomic_store(&granted, true);
        atomic_store(&his_cache_valid, false);
        [obs onAccessibilityChanged:nil];
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
        atomic_store(&granted, false);
        ax_on_tcc_changed();
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.35, false);
        dispatch_sync(ax_access_queue(), ^{});
        drain_main();
        assert(switchblade_mac_ax_is_trusted() == 0 && wakes == wakes_before);

        // 4. tcc.access.changed arriving right before com.apple.accessibility.api still skips t = 0
        //    and settles on the fast path (< 600 ms, before the 1000 ms cap).
        wakes_before = wakes;
        probes_before = atomic_load(&probe_calls);
        atomic_store(&granted, true);
        ax_on_tcc_changed();
        atomic_store(&his_cache_valid, false);
        [obs onAccessibilityChanged:nil];
        dispatch_sync(ax_access_queue(), ^{});
        drain_main();
        assert(atomic_load(&probe_calls) == probes_before && !atomic_load(&his_cache_valid));
        for (int i = 0; i < 30 && switchblade_mac_ax_is_trusted() == 0; i++)
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
        assert(switchblade_mac_ax_is_trusted() == 1 && wakes == wakes_before + 1);

        // 5. Rapid double-toggle (ON -> OFF -> ON) does not reuse the first tcc.access.changed.
        wakes_before = wakes;
        atomic_store(&his_cache_valid, false);
        [obs onAccessibilityChanged:nil];
        atomic_store(&granted, false);
        ax_on_tcc_changed();
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
        atomic_store(&his_cache_valid, false);
        [obs onAccessibilityChanged:nil];
        // Still waiting for the second toggle's commit; must not latch false at 300 ms.
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.32, false);
        dispatch_sync(ax_access_queue(), ^{});
        drain_main();
        assert(!atomic_load(&his_cache_valid) && switchblade_mac_ax_is_trusted() == 1);
        atomic_store(&granted, true);
        ax_on_tcc_changed();
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.25, false);
        dispatch_sync(ax_access_queue(), ^{});
        drain_main();
        assert(switchblade_mac_ax_is_trusted() == 1 && wakes == wakes_before);

        // 6. Fallback cap: if com.apple.tcc.access.changed never arrives, still updates past 1000 ms.
        wakes_before = wakes;
        atomic_store(&his_cache_valid, false);
        [obs onAccessibilityChanged:nil];
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
        atomic_store(&granted, false);
        for (int i = 0; i < 70 && switchblade_mac_ax_is_trusted() == 1; i++)
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
        assert(switchblade_mac_ax_is_trusted() == 0 && wakes == wakes_before + 1);

        // 7. An in-flight probe overtaken by com.apple.accessibility.api is dropped without publishing.
        atomic_store(&his_cache_enabled, false);
        probe_entered = dispatch_semaphore_create(0);
        probe_release = dispatch_semaphore_create(0);
        wakes_before = wakes;
        atomic_store(&granted, true);
        atomic_store(&probe_pause, true);
        ax_access_on_key();
        assert(dispatch_semaphore_wait(probe_entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
        atomic_store(&granted, false);
        [obs onAccessibilityChanged:nil];
        atomic_store(&probe_pause, false);
        dispatch_semaphore_signal(probe_release);
        dispatch_sync(ax_access_queue(), ^{});
        drain_main();
        assert(switchblade_mac_ax_is_trusted() == 0 && wakes == wakes_before);

        // Unwatch also releases any still-active wait activity and cancels the Darwin observer.
        ax_begin_wait_activity();
        assert(ax_wait_activity != nil);
        int cancelled_before = fake_notify_cancelled;
        ax_access_unwatch(&desktop);
        assert(ax_wait_activity == nil && fake_notify_registered > 0 && fake_notify_cancelled == cancelled_before + 1);
        puts("Accessibility: posting guard, grant, revoke, console switching, listener reinstall and tap teardown passed");
    }
}
