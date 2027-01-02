// Summon key capture (libs/switchblade_host/mac/summon_keys_mac.m): keys typed right after the
// summon hotkey reach the panel instead of the app the user came from, however long the summon
// takes. summon_keys_core.h decides; this file runs it:
// - an active keyboard event tap at the HID level, on its own thread with its own run loop, so a
//   busy main thread never delays it. It needs Accessibility trust; without it, or in headless
//   mode, nothing is installed and the hotkey works as before;
// - held events are copied CGEvents. Main delivers them to the panel via NSApp's normal key path
//   (input methods, key equivalents). A serial worker returns unclaimed events to the system
//   tagged SWITCHBLADE_SYNTH_EVENT_TAG so no tap takes them twice;
// - it never logs which keys were typed;
// - Hyperkey rides the same tap: while its F18 is held the tap adds ⌃⌥⌘ (⇧) to each event's flags
//   before anything else sees it, and a quick press posts Escape, flips Caps Lock, or toggles Switchblade. Installing the
//   tap publishes a heartbeat; the HID worker verifies the keyboard mapping before arming F18.
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#import <Cocoa/Cocoa.h>
#import <Carbon/Carbon.h>
#import <ApplicationServices/ApplicationServices.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <pthread/qos.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "desktop_internal.h"
#include "double_tap_core.h"
#include "summon_keys_core.h"
#include "tap_guard.h"
#include "../../ui/mac/shortcut_mac.h"

_Static_assert(SB_DT_MOD_CMD == SK_MOD_CMD && SB_DT_MOD_SHIFT == SK_MOD_SHIFT
               && SB_DT_MOD_ALT == SK_MOD_OPT && SB_DT_MOD_CTRL == SK_MOD_CTRL,
               "SB_DT_MOD_* must match SK_MOD_*");

static pthread_mutex_t    g_sk_mu = PTHREAD_MUTEX_INITIALIZER;
static SkCore             g_sk = { .hot_key = SK_NO_KEY };
// The detached tap thread alone owns the port. Lifecycle requests never wait on
// WindowServer or join a thread that may itself be waiting for the main queue.
static _Atomic uint64_t   g_sk_retry;
static _Atomic bool       g_sk_trusted;
static id                 g_sk_click_obs;
static _Atomic bool       g_sk_running = false;
static _Atomic bool       g_sk_live = false;
static _Atomic bool       g_sk_visible = false;
static _Atomic bool       g_sk_hyper_requested = false;
static _Atomic bool       g_sk_shutdown = false;
static id                 g_sk_key_obs = nil;
static id                 g_sk_active_obs = nil;
static _Atomic bool       g_sk_pump_queued = false;
static _Atomic uint16_t   g_sk_hot_key = SK_NO_KEY;
static _Atomic bool       g_sk_cmd_tab_on = false;
static _Atomic uint64_t   g_sk_recorder = 0uLL;
static _Atomic uint64_t   g_sk_host = 0uLL;
static uint64_t sk_now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static uint32_t sk_mods(CGEventFlags flags) {
    uint32_t m = 0u;
    if (flags & kCGEventFlagMaskCommand) m |= SK_MOD_CMD;
    if (flags & kCGEventFlagMaskShift) m |= SK_MOD_SHIFT;
    if (flags & kCGEventFlagMaskAlternate) m |= SK_MOD_OPT;
    if (flags & kCGEventFlagMaskControl) m |= SK_MOD_CTRL;
    return m;
}

// Posts a held event back to the system, in order, marked as Switchblade's own. Takes ownership.
static void sk_repost(CGEventRef ev) {
    CGEventSetIntegerValueField(ev, kCGEventSourceUserData, (int64_t)SWITCHBLADE_SYNTH_EVENT_TAG);
    CGEventPost(kCGHIDEventTap, ev);
    CFRelease(ev);
}

// A quick Hyperkey press set to Escape: one plain Escape down and up, marked as Switchblade's own.
static void sk_post_escape(void) {
    for (int i = 0; i < 2; i++) {
        CGEventRef ev = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)SK_KEY_ESCAPE, i == 0);
        if (!ev) return;
        CGEventSetFlags(ev, 0);
        sk_repost(ev);
    }
}

// Move ownership while locked, but never call WindowServer or AppKit with the
// tap mutex held.
static size_t sk_drain_locked(uintptr_t events[SK_CAP]) {
    size_t n = 0;
    while (n < SK_CAP && sk_take(&g_sk, &events[n])) n++;
    return n;
}

// Carbon and physical-key queries may cross process boundaries. Sample them
// independently; if the worker stalls, stop intercepting keys. Secure Event
// Input also suppresses keyboard delivery at the OS boundary.
static _Atomic uint64_t g_sk_safe_until;
static _Atomic uint64_t g_sk_session;
static uint64_t g_sk_confirmed_down;
static uint64_t g_sk_missed_release;

static void sk_sample_input(uint64_t session) {
    if (session != atomic_load(&g_sk_session)) return;
    uint64_t now = sk_now_ns();
    bool secure = IsSecureEventInputEnabled();
    pthread_mutex_lock(&g_sk_mu);
    uint64_t press = g_sk.hyper_held ? g_sk.hyper_down_ns : 0;
    pthread_mutex_unlock(&g_sk_mu);
    bool down = press && CGEventSourceKeyState(kCGEventSourceStateHIDSystemState, SK_KEY_F18);
    if (session != atomic_load(&g_sk_session)) return;
    if (press) {
        pthread_mutex_lock(&g_sk_mu);
        if (down) g_sk_confirmed_down = press;
        else if (g_sk_confirmed_down == press) g_sk_missed_release = press;
        pthread_mutex_unlock(&g_sk_mu);
    }
    atomic_store(&g_sk_safe_until, secure ? 0 : now + 500 * NSEC_PER_MSEC);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (press ? 50 : 200) * NSEC_PER_MSEC),
                   dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        sk_sample_input(session);
    });
}

// Transfer ownership to one serial queue. Even the buffer-full path must
// never post recursively into the HID stream from inside its callback.
typedef struct {
    uintptr_t events[SK_CAP + 1];
    size_t count;
} SkBatch;

static dispatch_queue_t g_sk_output;

static void sk_finish_batch(SkBatch batch, bool repost) {
    if (!batch.count) return;
    dispatch_async(g_sk_output, ^{
        bool send = repost && atomic_load(&g_sk_trusted) && switchblade_session_on_console() &&
                    !atomic_load(&g_sk_shutdown) && !IsSecureEventInputEnabled();
        for (size_t i = 0; i < batch.count; i++) {
            CGEventRef ev = (CGEventRef)batch.events[i];
            if (send) sk_repost(ev);
            else CFRelease(ev);
        }
    });
}

static void sk_post_summon(void) {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!atomic_load(&g_sk_trusted) || !switchblade_session_on_console() ||
            atomic_load(&g_sk_shutdown) || IsSecureEventInputEnabled()) return;
        SwitchbladeDesktop *d = desktop_current();
        uint64_t host = (d && !d->headless) ? d->host : 0uLL;
        if (host) (void)blood_ui_post_event(host, SWITCHBLADE_EV_HOTKEY, 0u, 1, 0);
    });
}

static void sk_request_quick(SkQuick quick) {
    if (quick == SK_QUICK_SUMMON) {
        sk_post_summon();
        return;
    }
    dispatch_async(g_sk_output, ^{
        if (!atomic_load(&g_sk_trusted) || !switchblade_session_on_console() ||
            atomic_load(&g_sk_shutdown) || IsSecureEventInputEnabled()) return;
        if (quick == SK_QUICK_ESCAPE) sk_post_escape();
        if (quick == SK_QUICK_CAPS_LOCK) switchblade_hyperkey_toggle_caps_lock();
    });
}

// Wraps a held HID CGEvent into an NSEvent bound to `win` so `blood_ui_poll`'s window-keyed
// dispatch routes it through the exact same menu-equivalent, IME, and text path as live keys.
// `[NSEvent eventWithCGEvent:]` alone leaves `window == nil`, which `blood_ui_poll` drops.
static NSEvent *sk_nsevent_for_window(CGEventRef ev, NSWindow *win) {
    NSEvent *raw = [NSEvent eventWithCGEvent:ev];
    if (!raw) return nil;
    if ((raw.type == NSEventTypeKeyDown || raw.type == NSEventTypeKeyUp) && win) {
        return [NSEvent keyEventWithType:raw.type
                                location:NSZeroPoint
                           modifierFlags:raw.modifierFlags
                               timestamp:raw.timestamp
                            windowNumber:win.windowNumber
                                 context:nil
                              characters:raw.characters ?: @""
             charactersIgnoringModifiers:raw.charactersIgnoringModifiers ?: @""
                               isARepeat:raw.isARepeat
                                 keyCode:raw.keyCode];
    }
    return raw;
}

static void sk_request_pump(void);
static void sk_drop_capture(void);

// Main thread: decide what happens to the held keys now.
static void sk_pump_main(void) {
    if (![NSThread isMainThread]) {
        sk_request_pump();
        return;
    }
    atomic_store(&g_sk_pump_queued, false);
    if (!switchblade_session_on_console()) {
        sk_drop_capture();
        return;
    }
    @autoreleasepool {
        SwitchbladeDesktop *d = desktop_current();
        NSWindow *win = d ? desktop_window(d) : nil;
        bool shown = d && atomic_load(&d->visible) && win && win.isVisible;
        bool panel_key = shown && win.isKeyWindow;
        // A non-activating key panel (#74) owns the keyboard while another app stays active, so key
        // alone ends the capture; waiting for NSApp.isActive would hold keys until SK_MAX_NS.
        bool nonactivating = win && (win.styleMask & NSWindowStyleMaskNonactivatingPanel) != 0;
        bool active = NSApp.isActive || (nonactivating && panel_key);

        pthread_mutex_lock(&g_sk_mu);
        SkPlan plan = sk_plan(&g_sk, sk_now_ns(), shown, panel_key, active);
        bool deliver = plan == SK_PLAN_DELIVER || plan == SK_PLAN_DELIVER_FINISH;
        SkBatch batch;
        batch.count = deliver || plan == SK_PLAN_REPOST_FINISH ? sk_drain_locked(batch.events) : 0;
        pthread_mutex_unlock(&g_sk_mu);
        if (!deliver) {
            sk_finish_batch(batch, true);
            return;
        }
        for (size_t i = 0; i < batch.count; i++) {
            CGEventRef ev = (CGEventRef)batch.events[i];
            NSEvent *ne = sk_nsevent_for_window(ev, win);
            if (ne) [NSApp postEvent:ne atStart:NO];
            CFRelease(ev);
        }
    }
}

static void sk_request_pump(void) {
    if (atomic_exchange(&g_sk_pump_queued, true)) return;
    dispatch_async(dispatch_get_main_queue(), ^{ sk_pump_main(); });
}

static void sk_pump_after(uint64_t ns) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)ns), dispatch_get_main_queue(), ^{ sk_pump_main(); });
}

// Only local CGEvent fields, the core's leaf lock and asynchronous handoff.
// No WindowServer posts, TCC, AppKit, driver reads or logging here.
static CGEventRef sk_tap_cb(CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *refcon) {
    (void)proxy;
    (void)refcon;
    SkInput in = { .t_ns = sk_now_ns() };
    switch (type) {
    case kCGEventTapDisabledByTimeout:
    case kCGEventTapDisabledByUserInput:
        atomic_store(&g_sk_live, false);
        atomic_store(&g_sk_retry, tap_retry_deadline(atomic_load(&g_sk_retry), in.t_ns,
                                                    type == kCGEventTapDisabledByTimeout));
        return event;
    case kCGEventKeyDown: in.kind = SK_IN_KEY_DOWN; break;
    case kCGEventKeyUp: in.kind = SK_IN_KEY_UP; break;
    case kCGEventFlagsChanged: in.kind = SK_IN_FLAGS; break;
    case kCGEventLeftMouseDown:
    case kCGEventRightMouseDown:
    case kCGEventOtherMouseDown:
        in.kind = SK_IN_MOUSE_DOWN;
        break;
    default: return event;
    }
    if (!event || !atomic_load(&g_sk_live) || !atomic_load(&g_sk_trusted) ||
        !switchblade_session_on_console() || atomic_load(&g_sk_shutdown)) return event;
    if ((uint64_t)CGEventGetIntegerValueField(event, kCGEventSourceUserData) == SWITCHBLADE_SYNTH_EVENT_TAG) return event;
    in.mods = sk_mods(CGEventGetFlags(event));
    if (in.kind != SK_IN_MOUSE_DOWN) {
        int64_t kc = CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
        in.keycode = (kc >= 0 && kc < 128) ? (uint16_t)kc : (uint16_t)SK_NO_KEY;
        in.autorepeat = in.kind == SK_IN_KEY_DOWN && CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat) != 0;
    }
    bool visible = atomic_load(&g_sk_visible);
    uint32_t fx = SK_FX_NONE;
    SkQuick quick = SK_QUICK_NONE;
    pthread_mutex_lock(&g_sk_mu);
    bool was_held = g_sk.hyper_held;
    if (g_sk.hyper_on && !switchblade_hyperkey_consuming()) sk_set_hyper(&g_sk, false, false, SK_QUICK_NONE);
    if (in.t_ns >= atomic_load(&g_sk_safe_until) || !switchblade_session_on_console()) {
        sk_hyper_reset(&g_sk);
        sk_cmd_tab_reset(&g_sk);
        sk_cancel(&g_sk);
        SkBatch drop;
        drop.count = sk_drain_locked(drop.events);
        pthread_mutex_unlock(&g_sk_mu);
        sk_finish_batch(drop, false);
        return event;
    }
    // A remapped modifier can arrive as alternating flagsChanged edges.
    in.hyper_down = !g_sk.hyper_held;
    in.hyper_released = g_sk.hyper_held && g_sk_missed_release == g_sk.hyper_down_ns;
    SkVerdict v = sk_on_input(&g_sk, &in, visible, false, 0u, &fx);
    if (fx & SK_FX_HYPER_MODS) CGEventSetFlags(event, CGEventGetFlags(event) | ui_shortcut_flags(sk_hyper_mods(&g_sk)));
    uint64_t recorder = visible ? atomic_load(&g_sk_recorder) : 0;
    uint32_t held_mods = 0;
    bool edge = recorder && sk_recorder_edge(&g_sk, was_held, &in, &held_mods);
    if (!recorder && (fx & SK_FX_HYPER_QUICK)) quick = g_sk.hyper_quick;
    SkBatch batch;
    batch.count = 0;
    if (fx & (SK_FX_SPILL | SK_FX_CANCELED)) {
        batch.count = sk_drain_locked(batch.events);
        if (fx & SK_FX_SPILL) {
            CGEventRef copy = CGEventCreateCopy(event);
            if (copy) batch.events[batch.count++] = (uintptr_t)copy;
            else v = SK_PASS;
        }
    } else if (sk_queued_payload(v, fx)) {
        CGEventRef copy = CGEventCreateCopy(event);
        if (copy) sk_set_last_payload(&g_sk, (uintptr_t)copy);
        else {
            sk_drop_last(&g_sk);
            v = SK_PASS;
        }
    }
    pthread_mutex_unlock(&g_sk_mu);
    if (batch.count) sk_finish_batch(batch, (fx & SK_FX_SPILL) != 0);
    if (edge) dispatch_async(dispatch_get_main_queue(), ^{
        if (atomic_load(&g_sk_recorder) == recorder && !atomic_load(&g_sk_shutdown))
            (void)blood_ui_post_event(recorder, SWITCHBLADE_EV_MODS, held_mods, 0, 0);
    });
    uint64_t target_host = atomic_load(&g_sk_host);
    // No desktop pointer crosses shutdown; the main queue resolves the host.
    if (target_host && (fx & (SK_FX_CMD_TAB_SWALLOW | SK_FX_CMD_TAB_COMMIT))) dispatch_async(dispatch_get_main_queue(), ^{
        if (fx & SK_FX_CMD_TAB_NEXT)     switchblade_desktop_notify_host(target_host, SWITCHBLADE_MENU_CMD_TAB_NEXT);
        if (fx & SK_FX_CMD_TAB_PREV)     switchblade_desktop_notify_host(target_host, SWITCHBLADE_MENU_CMD_TAB_PREV);
        if (fx & SK_FX_CMD_TAB_APP)      switchblade_desktop_notify_host(target_host, SWITCHBLADE_MENU_CMD_TAB_APP);
        if (fx & SK_FX_CMD_TAB_APP_PREV) switchblade_desktop_notify_host(target_host, SWITCHBLADE_MENU_CMD_TAB_APP_PREV);
        if (fx & SK_FX_CMD_TAB_COMMIT)   switchblade_desktop_notify_host(target_host, SWITCHBLADE_MENU_CMD_TAB_COMMIT);
        if (fx & SK_FX_CMD_TAB_CANCEL)   switchblade_desktop_notify_host(target_host, SWITCHBLADE_MENU_CMD_TAB_CANCEL);
    });

    if (fx & SK_FX_STARTED) dispatch_async(dispatch_get_main_queue(), ^{
        sk_pump_after(SK_SOFT_NS);
        sk_pump_after(SK_HARD_NS);
    });
    if (fx & SK_FX_PUMP) sk_request_pump();
    if (quick != SK_QUICK_NONE) sk_request_quick(quick);
    return v == SK_SWALLOW ? NULL : event;
}

static bool sk_needed(void) {
    if (atomic_load(&g_sk_shutdown) || !atomic_load(&g_sk_trusted) ||
        !switchblade_session_on_console() || sk_now_ns() < atomic_load(&g_sk_retry)) return false;
    return atomic_load(&g_sk_hot_key) != SK_NO_KEY || atomic_load(&g_sk_cmd_tab_on) || atomic_load(&g_sk_hyper_requested);
}

static CGEventMask sk_event_mask(bool hyper) {
    CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp);
    // Only the switcher and Hyperkey need modifier edges. Summon observes clicks passively.
    if (hyper || atomic_load(&g_sk_cmd_tab_on)) mask |= CGEventMaskBit(kCGEventFlagsChanged);
    if (hyper) mask |= CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventRightMouseDown) |
                       CGEventMaskBit(kCGEventOtherMouseDown);
    return mask;
}

// CGEventTapCreate strips KeyDown/KeyUp instead of returning NULL when non-key bits remain and
// WindowServer has not yet granted key-monitoring trust (e.g. early login). Reject key-blind taps
// so Hyperkey never remaps Caps Lock -> F18 behind a tap that cannot see F18.
static bool sk_tap_keeps_keys(CGEventTapLocation loc) {
    uint32_t count = 0, got = 0;
    if (CGGetEventTapList(0, NULL, &count) != kCGErrorSuccess || count == 0) return true;
    uint32_t cap = count + 8u;
    CGEventTapInformation *list = calloc(cap, sizeof(*list));
    if (!list) return true;
    CGError err = CGGetEventTapList(cap, list, &got);
    CGEventMask need = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp);
    pid_t self = getpid();
    bool saw_self = false, ok = false;
    for (uint32_t i = 0; err == kCGErrorSuccess && i < got && i < cap; i++) {
        if (list[i].tappingProcess != self || list[i].tapPoint != loc ||
            list[i].options != kCGEventTapOptionDefault || list[i].processBeingTapped != 0) continue;
        saw_self = true;
        if ((list[i].eventsOfInterest & need) == need) { ok = true; break; }
    }
    free(list);
    return err != kCGErrorSuccess || !saw_self || ok;
}

static CFMachPortRef sk_create_tap(CGEventTapLocation loc, CGEventMask mask) {
    CFMachPortRef tap = CGEventTapCreate(loc, kCGHeadInsertEventTap, kCGEventTapOptionDefault, mask, sk_tap_cb, NULL);
    CGEventMask keys = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp);
    if (tap && mask != keys && !sk_tap_keeps_keys(loc)) {
        CFMachPortInvalidate(tap);
        CFRelease(tap);
        return NULL;
    }
    return tap;
}

static void sk_start(void);

static void *sk_thread_main(void *arg) {
    (void)arg;
    pthread_setname_np("switchblade.summon-keys");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    if (!sk_needed()) {
        atomic_store(&g_sk_running, false);
        sk_start();
        return NULL;
    }
    bool hyper = atomic_load(&g_sk_hyper_requested);
    CGEventMask mask = sk_event_mask(hyper);
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        g_sk_output = g2_serial_queue("com.anomaly.switchblade.key-output", QOS_CLASS_USER_INITIATED);
    });
    // The HID tap sees the hotkey before macOS dispatches it; a session tap is the fallback.
    CFMachPortRef tap = sk_create_tap(kCGHIDEventTap, mask);
    if (!tap) tap = sk_create_tap(kCGSessionEventTap, mask);
    CFRunLoopSourceRef src = tap ? CFMachPortCreateRunLoopSource(kCFAllocatorDefault, tap, 0) : NULL;
    if (!src) {
        if (tap) { CFMachPortInvalidate(tap); CFRelease(tap); }
        atomic_store(&g_sk_running, false);
        return NULL;
    }
    uint64_t session = atomic_fetch_add(&g_sk_session, 1) + 1;
    atomic_store(&g_sk_safe_until, 0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ sk_sample_input(session); });
    CFRunLoopAddSource(CFRunLoopGetCurrent(), src, kCFRunLoopCommonModes);
    atomic_store(&g_sk_live, true);
    bool reconfigure = false;
    while (atomic_load(&g_sk_live) && CFMachPortIsValid(tap)) {
        if (!CGEventTapIsEnabled(tap)) {
            // Drain any queued disable event first so explicit user disable keeps UINT64_MAX.
            @autoreleasepool { (void)CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, false); }
            if (atomic_exchange(&g_sk_live, false))
                atomic_store(&g_sk_retry, tap_retry_deadline(atomic_load(&g_sk_retry), sk_now_ns(), true));
            break;
        }
        if (!sk_needed() || mask != sk_event_mask(atomic_load(&g_sk_hyper_requested))) {
            reconfigure = true;
            break;
        }
        if (hyper) switchblade_hyperkey_on_tap(true);
        @autoreleasepool {
            if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.2, false) == kCFRunLoopRunFinished) break;
        }
    }
    atomic_store(&g_sk_live, false);
    atomic_fetch_add(&g_sk_session, 1);
    switchblade_hyperkey_on_tap(false);
    CGEventTapEnable(tap, false);
    CFRunLoopRemoveSource(CFRunLoopGetCurrent(), src, kCFRunLoopCommonModes);
    CFRelease(src);
    CFMachPortInvalidate(tap);
    CFRelease(tap);
    uint32_t fx;
    pthread_mutex_lock(&g_sk_mu);
    sk_on_input(&g_sk, &(SkInput){ .kind = SK_IN_TAP_DISABLED }, false, false, 0, &fx);
    pthread_mutex_unlock(&g_sk_mu);
    if (fx & SK_FX_PUMP) sk_request_pump();

    uint64_t retry = atomic_load(&g_sk_retry);
    atomic_store(&g_sk_running, false);
    if (retry == UINT64_MAX) return NULL;
    uint64_t now = sk_now_ns();
    if (retry > now) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(retry - now)), dispatch_get_main_queue(), ^{ sk_start(); });
    } else if (reconfigure) sk_start();
    return NULL;
}

static void sk_start(void) {
    if (!sk_needed() || atomic_exchange(&g_sk_running, true)) return;
    pthread_t thread;
    if (pthread_create(&thread, NULL, sk_thread_main, NULL) == 0) pthread_detach(thread);
    else atomic_store(&g_sk_running, false);
}

static void sk_drop_capture(void) {
    uintptr_t events[SK_CAP];
    pthread_mutex_lock(&g_sk_mu);
    sk_cmd_tab_reset(&g_sk);
    sk_cancel(&g_sk);
    size_t n = sk_drain_locked(events);
    pthread_mutex_unlock(&g_sk_mu);
    for (size_t i = 0; i < n; i++) CFRelease((CGEventRef)events[i]);
}

static void sk_uninstall_on_main(void) {
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    if (g_sk_key_obs) { [nc removeObserver:g_sk_key_obs]; g_sk_key_obs = nil; }
    if (g_sk_active_obs) { [nc removeObserver:g_sk_active_obs]; g_sk_active_obs = nil; }
    if (g_sk_click_obs) { [NSEvent removeMonitor:g_sk_click_obs]; g_sk_click_obs = nil; }
    sk_drop_capture();
}

static void sk_install_on_main(void) {
    if (switchblade_desktop_is_headless() || !sk_needed()) return;
    sk_start();
    if (g_sk_key_obs) return;
    NSEventMask clicks = NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown | NSEventMaskOtherMouseDown;
    g_sk_click_obs = [NSEvent addGlobalMonitorForEventsMatchingMask:clicks handler:^(NSEvent *ev) {
        (void)ev;
        pthread_mutex_lock(&g_sk_mu);
        sk_cmd_tab_reset(&g_sk);
        bool pump = g_sk.capturing;
        if (pump) g_sk.click = true;
        pthread_mutex_unlock(&g_sk_mu);
        if (pump) sk_pump_main();
    }];
    // `queue:nil` delivers synchronously on the main thread inside `makeKeyAndOrderFront:` so held
    // keys land in NSApp's queue before the next `blood_ui_poll` without an extra runloop hop.
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    g_sk_key_obs = [nc addObserverForName:NSWindowDidBecomeKeyNotification
                                   object:nil
                                    queue:nil
                               usingBlock:^(NSNotification * _Nonnull note) { (void)note; sk_pump_main(); }];
    g_sk_active_obs = [nc addObserverForName:NSApplicationDidBecomeActiveNotification
                                      object:NSApp
                                       queue:nil
                                  usingBlock:^(NSNotification * _Nonnull note) { (void)note; sk_pump_main(); }];
}

static void sk_on_main(void (^block)(void)) {
    if ([NSThread isMainThread]) block();
    else dispatch_sync(dispatch_get_main_queue(), block);
}

static void sk_sync_tap_on_main(void) {
    pthread_mutex_lock(&g_sk_mu);
    bool needed = g_sk.armed || g_sk.cmd_tab_enabled || g_sk.hyper_on;
    pthread_mutex_unlock(&g_sk_mu);
    if (needed || atomic_load(&g_sk_hyper_requested)) sk_install_on_main();
    else sk_uninstall_on_main();
}

// Opt-in double-tap modifier hotkeys (#765, #1157). Uses passive NSEvent global + local monitors
// installed only while at least one double-tap binding is active. Global flagsChanged and
// mouse-down monitors work without Accessibility; keyDown is watched globally when trusted,
// locally always, and via CGEventSourceCounterForEventType so chords like Cmd+C cancel cleanly
// even without Accessibility (and without ever inspecting which key was pressed).
static _Atomic uint32_t g_dt_mask = 0u;
static SbDoubleTapMap   g_dt_map;
static SbDoubleTapBank  g_dt;
static uint32_t         g_dt_key_count;
static id               g_dt_global_obs = nil;
static id               g_dt_local_obs = nil;
static bool             g_dt_global_has_keydown = false;

static uint32_t dt_ns_mods(NSEventModifierFlags flags) {
    uint32_t m = 0u;
    if (flags & NSEventModifierFlagCommand) m |= SB_DT_MOD_CMD;
    if (flags & NSEventModifierFlagShift)   m |= SB_DT_MOD_SHIFT;
    if (flags & NSEventModifierFlagOption)  m |= SB_DT_MOD_ALT;
    if (flags & NSEventModifierFlagControl) m |= SB_DT_MOD_CTRL;
    return m;
}

static uint32_t dt_key_down_counter(void) {
    return CGEventSourceCounterForEventType(kCGEventSourceStateCombinedSessionState, kCGEventKeyDown);
}

static void dt_uninstall_on_main(void) {
    if (g_dt_global_obs) { [NSEvent removeMonitor:g_dt_global_obs]; g_dt_global_obs = nil; }
    if (g_dt_local_obs) { [NSEvent removeMonitor:g_dt_local_obs]; g_dt_local_obs = nil; }
    g_dt_global_has_keydown = false;
    sb_double_tap_bank_reset(&g_dt);
}

static void dt_handle_event_on_main(NSEvent *ev) {
    if (atomic_load(&g_dt_mask) == 0u || atomic_load(&g_sk_shutdown) ||
        !switchblade_session_on_console() || IsSecureEventInputEnabled() ||
        atomic_load(&g_sk_recorder) != 0uLL) {
        sb_double_tap_bank_reset(&g_dt);
        return;
    }
    CGEventRef cg = ev.CGEvent;
    if (cg && (uint64_t)CGEventGetIntegerValueField(cg, kCGEventSourceUserData) == SWITCHBLADE_SYNTH_EVENT_TAG) {
        sb_double_tap_bank_cancel(&g_dt);
        return;
    }
    if (ev.type != NSEventTypeFlagsChanged || ev.keyCode == kVK_CapsLock || ev.keyCode == kVK_Function) {
        sb_double_tap_bank_cancel(&g_dt);
        return;
    }
    sb_double_tap_bank_on_key_counter(&g_dt, &g_dt_key_count, dt_key_down_counter());
    NSEventModifierFlags flags = ev.modifierFlags;
    uint32_t mods = dt_ns_mods(flags);
    if ((flags & NSEventModifierFlagFunction) != 0) {
        sb_double_tap_bank_on_extra_mod(&g_dt, mods);
        return;
    }
    uint32_t fired = sb_double_tap_bank_on_mods(&g_dt, &g_dt_map, mods, sk_now_ns() / NSEC_PER_MSEC);
    if (fired != 0u) {
        SwitchbladeDesktop *d = desktop_current();
        uint64_t host = (d && !d->headless) ? d->host : 0uLL;
        if (host) (void)blood_ui_post_event(host, SWITCHBLADE_EV_HOTKEY, 0u, (int64_t)fired, 0);
    }
}

static bool dt_sync_on_main(void) {
    uint32_t mask = sb_double_tap_map_mask(&g_dt_map);
    atomic_store(&g_dt_mask, mask);
    sb_double_tap_bank_reset(&g_dt);
    if (mask == 0u || switchblade_desktop_is_headless() || atomic_load(&g_sk_shutdown)) {
        dt_uninstall_on_main();
        return false;
    }
    NSEventMask base = NSEventMaskFlagsChanged | NSEventMaskLeftMouseDown |
                       NSEventMaskRightMouseDown | NSEventMaskOtherMouseDown;
    bool want_kd = atomic_load(&g_sk_trusted);
    if (g_dt_global_obs && g_dt_global_has_keydown != want_kd) {
        [NSEvent removeMonitor:g_dt_global_obs];
        g_dt_global_obs = nil;
        g_dt_global_has_keydown = false;
    }
    if (!g_dt_global_obs) {
        NSEventMask gmask = want_kd ? (base | NSEventMaskKeyDown) : base;
        g_dt_global_obs = [NSEvent addGlobalMonitorForEventsMatchingMask:gmask handler:^(NSEvent *ev) {
            dt_handle_event_on_main(ev);
        }];
        g_dt_global_has_keydown = g_dt_global_obs != nil && want_kd;
    }
    if (!g_dt_local_obs) {
        g_dt_local_obs = [NSEvent addLocalMonitorForEventsMatchingMask:(base | NSEventMaskKeyDown)
                                                               handler:^NSEvent *(NSEvent *ev) {
            dt_handle_event_on_main(ev);
            return ev;
        }];
    }
    if (!g_dt_global_obs || !g_dt_local_obs) {
        dt_uninstall_on_main();
        return false;
    }
    g_dt_key_count = dt_key_down_counter();
    return true;
}

static bool dt_bind_on_main(uint32_t hotkey_id, uint32_t dt_mod) {
    SbDoubleTapMap prev = g_dt_map;
    if (!sb_double_tap_map_bind(&g_dt_map, hotkey_id, dt_mod)) return false;
    if (dt_sync_on_main()) return true;
    g_dt_map = prev;
    atomic_store(&g_dt_mask, sb_double_tap_map_mask(&g_dt_map));
    return false;
}

uint64_t switchblade_mac_set_double_tap_hotkey(uint64_t host, uint64_t hotkey_id, uint64_t mods) {
    if (hotkey_id == 0uLL || hotkey_id > 0x7FFFFFFFuLL) return 0uLL;
    if (mods == 0uLL) {
        if (atomic_load(&g_dt_mask) == 0u) return 0uLL;
        __block bool changed = false;
        @autoreleasepool {
            sk_on_main(^{
                changed = sb_double_tap_map_unbind(&g_dt_map, (uint32_t)hotkey_id);
                if (changed) (void)dt_sync_on_main();
            });
        }
        return changed ? 1uLL : 0uLL;
    }
    uint32_t dt_mod = sb_double_tap_target(SB_SUMMON_KEY_DOUBLE_TAP, mods);
    if (host == 0uLL || dt_mod == 0u || mods != (uint64_t)dt_mod) return 0uLL;
    atomic_store(&g_sk_host, host);
    __block bool ok = false;
    @autoreleasepool {
        sk_on_main(^{ ok = dt_bind_on_main((uint32_t)hotkey_id, dt_mod); });
    }
    return ok ? 1uLL : 0uLL;
}

uint64_t switchblade_mac_set_summon_keys(uint64_t host, uint64_t key_code, uint64_t mods) {
    if (host) atomic_store(&g_sk_host, host);
    uint32_t dt_mod = sb_double_tap_target(key_code, mods);
    bool arm = key_code < 128uLL;
    uint16_t hk = arm ? (uint16_t)key_code : (uint16_t)SK_NO_KEY;
    atomic_store(&g_sk_hot_key, hk);
    pthread_mutex_lock(&g_sk_mu);
    sk_arm(&g_sk, hk, (uint32_t)(mods & SK_MOD_MASK));
    pthread_mutex_unlock(&g_sk_mu);
    if (host == 0uLL && !arm && dt_mod == 0u && !atomic_load(&g_sk_live) &&
        atomic_load(&g_dt_mask) == 0u && atomic_load(&g_sk_host) == 0uLL) return 0uLL;
    __block bool live = false;
    @autoreleasepool {
        sk_on_main(^{
            sk_sync_tap_on_main();
            if (dt_mod != 0u) {
                live = dt_bind_on_main(SB_DT_SUMMON_ID, dt_mod);
            } else {
                if (sb_double_tap_map_unbind(&g_dt_map, SB_DT_SUMMON_ID)) (void)dt_sync_on_main();
                live = atomic_load(&g_sk_live);
            }
        });
    }
    return live ? 1uLL : 0uLL;
}

// No system registration changes here. The recorder suspends the custom
// Carbon slots, while the tap keeps translating the configured physical key.
uint64_t switchblade_mac_set_hotkey_recorder(uint64_t host, uint64_t enabled) {
    if (!blood_mac_set_shortcut_capture(host, enabled)) return 0;
    atomic_store(&g_sk_recorder, enabled ? host : 0);
    return 1;
}

uint64_t switchblade_mac_read_summon_hotkey(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host; (void)buf; (void)cap;
    return 0uLL;
}

uint64_t switchblade_mac_read_hotkey_trigger(uint64_t host, uint64_t id, uint8_t *buf, uint64_t cap) {
    (void)host; (void)id; (void)buf; (void)cap;
    return 0uLL;
}

uint64_t switchblade_mac_set_cmd_tab_switcher(uint64_t host, uint64_t flags) {
    if (host) atomic_store(&g_sk_host, host);
    bool on = (flags & SWITCHBLADE_CMD_TAB_ON) != 0uLL;
    bool grave = on && (flags & SWITCHBLADE_CMD_TAB_GRAVE) != 0uLL;
    atomic_store(&g_sk_cmd_tab_on, on);
    pthread_mutex_lock(&g_sk_mu);
    sk_set_cmd_tab(&g_sk, on, grave);
    pthread_mutex_unlock(&g_sk_mu);
    __block bool live = false;
    @autoreleasepool {
        sk_on_main(^{
            sk_sync_tap_on_main();
            live = on && (atomic_load(&g_sk_live) || (atomic_load(&g_sk_running) && atomic_load(&g_sk_trusted)));
        });
    }
    return live ? 1uLL : 0uLL;
}

void switchblade_summon_keys_request_hyper(bool on) {
    atomic_store(&g_sk_hyper_requested, on);
    if (on) sk_start();
}

bool switchblade_summon_keys_set_hyper(bool on, bool shift, uint32_t quick) {
    on = on && atomic_load(&g_sk_live) && switchblade_session_on_console() && !atomic_load(&g_sk_shutdown);
    pthread_mutex_lock(&g_sk_mu);
    sk_set_hyper(&g_sk, on, shift, quick <= (uint32_t)SK_QUICK_SUMMON ? (SkQuick)quick : SK_QUICK_NONE);
    pthread_mutex_unlock(&g_sk_mu);
    return on;
}

void switchblade_summon_keys_on_console(bool on_console) {
    sb_double_tap_bank_reset(&g_dt);
    if (!on_console) {
        pthread_mutex_lock(&g_sk_mu);
        sk_hyper_reset(&g_sk);
        pthread_mutex_unlock(&g_sk_mu);
        sk_uninstall_on_main();
        return;
    }
    if (!atomic_load(&g_sk_trusted)) return;
    SwitchbladeDesktop *d = desktop_current();
    bool visible = d && atomic_load(&d->visible);
    atomic_store(&g_sk_visible, visible);
    if (!visible || atomic_load(&g_sk_cmd_tab_on) || atomic_load(&g_sk_hyper_requested)) sk_install_on_main();
}

void switchblade_summon_keys_on_trust(bool trusted) {
    atomic_store(&g_sk_trusted, trusted);
    if (atomic_load(&g_dt_mask) != 0u) (void)dt_sync_on_main();
    if (!trusted) {
        sk_uninstall_on_main();
        return;
    }
    // Summon capture is useful only while hidden. A first grant during
    // onboarding need not install an active tap until the panel goes away.
    SwitchbladeDesktop *d = desktop_current();
    bool visible = d && atomic_load(&d->visible);
    atomic_store(&g_sk_visible, visible);
    if (!visible || atomic_load(&g_sk_cmd_tab_on) || atomic_load(&g_sk_hyper_requested)) sk_install_on_main();
}

void switchblade_summon_keys_on_visible(bool visible) {
    atomic_store(&g_sk_visible, visible);
    if (visible) {
        sk_pump_main();
        // `on_set_visible(1)` runs just before `ui.WindowHost.set_visible(1)`; schedule one pump
        // right after it so even a window that was already key drains held keys immediately.
        sk_request_pump();
        return;
    }
    sk_drop_capture();
    // Accessibility may have been granted since boot.
    sk_install_on_main();
}

void switchblade_summon_keys_shutdown(void) {
    atomic_store(&g_sk_shutdown, true);
    switchblade_hyperkey_shutdown();
    atomic_store(&g_dt_mask, 0u);
    @autoreleasepool {
        sk_on_main(^{
            sb_double_tap_map_clear(&g_dt_map);
            dt_uninstall_on_main();
            sk_uninstall_on_main();
        });
    }
}
