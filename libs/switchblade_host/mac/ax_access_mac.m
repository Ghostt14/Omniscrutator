// Accessibility status is shared by onboarding, Settings and the input hooks.
// Only explicit paste/expansion operations also require Quartz posting access.
#include "desktop_internal.h"
#include <notify.h>

// HIServices caches AXIsProcessTrusted() (and AXIsProcessTrustedWithOptions())
// in-process with no TTL and clears that cache only on com.apple.accessibility.api.
// System Settings posts com.apple.accessibility.api before tccd finishes committing
// the new toggle, so probing at t = 0 re-populates HIServices' cache with the old
// value until the next toggle (making the status stay one toggle behind / inverted).
// Hold off all probes until tccd commits (com.apple.tcc.access.changed) plus a short
// settle window, bounded by AX_NOTIFY_MAX_SETTLE_MS if the Darwin note is absent.
static const uint64_t AX_NOTIFY_MIN_SETTLE_MS = 250;
static const uint64_t AX_NOTIFY_MAX_SETTLE_MS = 1000;
static const uint64_t AX_TCC_SETTLE_MS = 100;
static const uint64_t AX_TCC_RECENT_MS = 500;
static const uint64_t AX_TIMER_SLACK_MS = 20;

static _Atomic bool ax_trusted;
static _Atomic bool ax_on_console;
static _Atomic uint64_t ax_next_probe;
static _Atomic uint64_t ax_generation;
static _Atomic uint64_t ax_notify_seq;
static _Atomic uint64_t ax_settle_until;
static _Atomic bool ax_queued;

// Main-thread-only coordination between com.apple.accessibility.api and
// tccd's com.apple.tcc.access.changed Darwin notification.
static int ax_tcc_token = NOTIFY_TOKEN_INVALID;
static uint64_t ax_awaiting_tcc_seq;
static uint64_t ax_last_api_ns;
static uint64_t ax_last_tcc_ns;

static bool ax_query_on_console(void) {
    CFDictionaryRef dict = CGSessionCopyCurrentDictionary();
    if (!dict) return false;
    CFTypeRef val = CFDictionaryGetValue(dict, kCGSessionOnConsoleKey);
    bool on = val && CFGetTypeID(val) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)val);
    CFRelease(dict);
    return on;
}

static void ax_set_on_console(bool on_console) {
    if (atomic_exchange_explicit(&ax_on_console, on_console, memory_order_acq_rel) == on_console) return;
    switchblade_summon_keys_on_console(on_console);
    switchblade_snippets_on_console(on_console);
    switchblade_hyperkey_on_console(on_console);
    switchblade_clip_on_console(on_console);
}

bool switchblade_session_on_console(void) {
    return atomic_load_explicit(&ax_on_console, memory_order_acquire);
}

static dispatch_queue_t ax_access_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = g2_serial_queue("com.anomaly.switchblade.ax-access", QOS_CLASS_USER_INITIATED);
    });
    return queue;
}

// Main-thread-only activity keeping App Nap from stalling the 500 ms fallback poll
// while the deactivated, occluded panel waits for the user in System Settings.
static id<NSObject> ax_wait_activity;
static uint64_t ax_wait_activity_gen;

static void ax_end_wait_activity(void) {
    if (!ax_wait_activity) return;
    [NSProcessInfo.processInfo endActivity:ax_wait_activity];
    ax_wait_activity = nil;
}

static void ax_begin_wait_activity(void) {
    uint64_t gen = ++ax_wait_activity_gen;
    if (!ax_wait_activity) {
        ax_wait_activity = [NSProcessInfo.processInfo
            beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep
                              reason:@"Waiting for Accessibility permission"];
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(60 * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
        if (ax_wait_activity_gen == gen) ax_end_wait_activity();
    });
}

// Resolve the desktop only on main. A late TCC reply must not wake a replaced panel.
static void ax_probe_access(bool force) {
    uint64_t host = atomic_load(&g_active_host);
    if (!host) return;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    // Never query inside a post-notification settle window (even on forced focus
    // probes): the observer already has delayed probes scheduled once tccd commits.
    if (now < atomic_load(&ax_settle_until)) return;
    if (force) {
        atomic_store(&ax_next_probe, now + 500 * NSEC_PER_MSEC);
    } else {
        uint64_t next = atomic_load(&ax_next_probe);
        if (now < next) return;
        if (!atomic_compare_exchange_strong(&ax_next_probe, &next, now + 500 * NSEC_PER_MSEC)) return;
    }
    // A stuck TCC call can have at most one follow-up queued behind it.
    if (atomic_exchange(&ax_queued, true)) return;
    uint64_t generation = atomic_load(&ax_generation);
    dispatch_async(ax_access_queue(), ^{
        atomic_store(&ax_queued, false);
        if (generation != atomic_load(&ax_generation)) return;
        // Read ax_notify_seq before ax_settle_until (onAccessibilityChanged: writes
        // them in the opposite order) so a queued follow-up stays valid after the
        // window ends, while a probe overtaken by a newer toggle is skipped or dropped.
        uint64_t seq = atomic_load(&ax_notify_seq);
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < atomic_load(&ax_settle_until)) return;
        if (seq != atomic_load(&ax_notify_seq)) return;
        bool trusted = AXIsProcessTrusted();
        dispatch_async(dispatch_get_main_queue(), ^{
            if (generation != atomic_load(&ax_generation) ||
                seq != atomic_load(&ax_notify_seq) ||
                !switchblade_desktop_live_host(host)) return;
            if (atomic_exchange(&ax_trusted, trusted) == trusted) return;
            if (trusted) {
                atomic_store(&g_ax_perm_prompt_active, false);
                ax_end_wait_activity();
            }
            switchblade_summon_keys_on_trust(trusted);
            (void)blood_ui_post_event(host, SWITCHBLADE_EV_TICK, 0, SWITCHBLADE_TICK_AX_CHANGED, 0);
        });
    });
}

static void ax_schedule_probe_after(uint64_t generation, uint64_t seq, uint64_t delay_ms) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delay_ms * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
        if (generation != atomic_load(&ax_generation) || seq != atomic_load(&ax_notify_seq)) return;
        ax_probe_access(true);
    });
}

static void ax_on_tcc_changed(void) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t seq = ax_awaiting_tcc_seq;
    if (seq == 0 || seq != atomic_load(&ax_notify_seq)) {
        ax_last_tcc_ns = now;
        return;
    }
    // Consume this commit notification for the pending toggle so a rapid second
    // toggle cannot reuse it.
    ax_awaiting_tcc_seq = 0;
    ax_last_tcc_ns = 0;
    uint64_t min_api = ax_last_api_ns + AX_NOTIFY_MIN_SETTLE_MS * NSEC_PER_MSEC;
    uint64_t min_tcc = now + AX_TCC_SETTLE_MS * NSEC_PER_MSEC;
    uint64_t target = min_api > min_tcc ? min_api : min_tcc;
    uint64_t cur = atomic_load(&ax_settle_until);
    if (target < cur) atomic_store(&ax_settle_until, target);
    else target = cur;
    uint64_t wait_ms = target > now ? (target - now + NSEC_PER_MSEC - 1) / NSEC_PER_MSEC : 0;
    uint64_t generation = atomic_load(&ax_generation);
    ax_schedule_probe_after(generation, seq, wait_ms + AX_TIMER_SLACK_MS);
    ax_schedule_probe_after(generation, seq, wait_ms + 350);
}

@interface SwitchbladeAxObserver : NSObject
- (void)onAccessibilityChanged:(NSNotification *)note;
@end

@implementation SwitchbladeAxObserver
- (void)onAccessibilityChanged:(NSNotification *)note {
    (void)note;
    // Publish the settle deadline before bumping ax_notify_seq so any concurrent
    // poll or queued probe is blocked immediately, even before hopping to main.
    uint64_t api_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t max_until = api_ns + AX_NOTIFY_MAX_SETTLE_MS * NSEC_PER_MSEC;
    atomic_store(&ax_settle_until, max_until);
    uint64_t seq = atomic_fetch_add(&ax_notify_seq, 1) + 1;
    void (^schedule)(void) = ^{
        if (seq != atomic_load(&ax_notify_seq)) return;
        uint64_t generation = atomic_load(&ax_generation);
        ax_last_api_ns = api_ns;
        bool tcc_recent = ax_last_tcc_ns != 0 &&
                          api_ns >= ax_last_tcc_ns &&
                          (api_ns - ax_last_tcc_ns) <= AX_TCC_RECENT_MS * NSEC_PER_MSEC;
        if (tcc_recent) {
            ax_last_tcc_ns = 0;
            ax_awaiting_tcc_seq = 0;
            uint64_t min_until = api_ns + AX_NOTIFY_MIN_SETTLE_MS * NSEC_PER_MSEC;
            atomic_store(&ax_settle_until, min_until);
            ax_schedule_probe_after(generation, seq, AX_NOTIFY_MIN_SETTLE_MS + AX_TIMER_SLACK_MS);
            ax_schedule_probe_after(generation, seq, 600);
            ax_schedule_probe_after(generation, seq, 1500);
        } else {
            ax_awaiting_tcc_seq = seq;
            ax_schedule_probe_after(generation, seq, AX_NOTIFY_MAX_SETTLE_MS + AX_TIMER_SLACK_MS);
            ax_schedule_probe_after(generation, seq, 1500);
        }
    };
    if ([NSThread isMainThread]) schedule();
    else dispatch_async(dispatch_get_main_queue(), schedule);
}
@end

// Quartz can remember a pre-grant denial until relaunch. Check live AX trust
// first, even when the UI cache still says granted during revocation.
bool ax_can_post_events(void) {
    return AXIsProcessTrusted() && CGPreflightPostEventAccess();
}

uint64_t switchblade_mac_ax_is_trusted(void) {
    if (switchblade_desktop_is_headless()) return 0;
    ax_probe_access(false);
    return atomic_load(&ax_trusted);
}

void ax_access_watch(SwitchbladeDesktop *d) {
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    d->ax_active_obs = [nc addObserverForName:NSApplicationDidBecomeActiveNotification
                                      object:NSApp queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        (void)note;
        ax_probe_access(true);
    }];
    // Deliver immediately even while deactivated: the launcher yields behind System Settings
    // and stays inactive, where the default coalescing behavior suspends delivery.
    SwitchbladeAxObserver *ax_obs = [[SwitchbladeAxObserver alloc] init];
    [NSDistributedNotificationCenter.defaultCenter
        addObserver:ax_obs
           selector:@selector(onAccessibilityChanged:)
               name:@"com.apple.accessibility.api"
             object:nil
        suspensionBehavior:NSNotificationSuspensionBehaviorDeliverImmediately];
    d->ax_change_obs = ax_obs;
    if (ax_tcc_token == NOTIFY_TOKEN_INVALID) {
        int token = NOTIFY_TOKEN_INVALID;
        uint32_t rc = notify_register_dispatch("com.apple.tcc.access.changed", &token,
                                               dispatch_get_main_queue(), ^(int t) {
            (void)t;
            ax_on_tcc_changed();
        });
        if (rc == NOTIFY_STATUS_OK) ax_tcc_token = token;
    }
    // Observe fast user switching before sampling the initial state so a transition
    // during startup cannot slip between the query and observer registration.
    uint64_t watch_gen = atomic_load(&ax_generation);
    NSNotificationCenter *wsnc = NSWorkspace.sharedWorkspace.notificationCenter;
    d->ws_session_resign_obs = [wsnc addObserverForName:NSWorkspaceSessionDidResignActiveNotification
                                                 object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        (void)note;
        if (watch_gen == atomic_load(&ax_generation)) ax_set_on_console(false);
    }];
    d->ws_session_active_obs = [wsnc addObserverForName:NSWorkspaceSessionDidBecomeActiveNotification
                                                 object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        (void)note;
        if (watch_gen == atomic_load(&ax_generation)) ax_set_on_console(true);
    }];
    ax_set_on_console(ax_query_on_console());
    ax_probe_access(true);
}

void ax_access_unwatch(SwitchbladeDesktop *d) {
    atomic_fetch_add(&ax_generation, 1);
    atomic_fetch_add(&ax_notify_seq, 1);
    ax_wait_activity_gen++;
    ax_end_wait_activity();
    if (ax_tcc_token != NOTIFY_TOKEN_INVALID) {
        (void)notify_cancel(ax_tcc_token);
        ax_tcc_token = NOTIFY_TOKEN_INVALID;
    }
    ax_awaiting_tcc_seq = 0;
    ax_last_api_ns = 0;
    ax_last_tcc_ns = 0;
    if (d->ax_active_obs) [NSNotificationCenter.defaultCenter removeObserver:d->ax_active_obs];
    if (d->ax_change_obs) [NSDistributedNotificationCenter.defaultCenter removeObserver:d->ax_change_obs];
    NSNotificationCenter *wsnc = NSWorkspace.sharedWorkspace.notificationCenter;
    if (d->ws_session_resign_obs) [wsnc removeObserver:d->ws_session_resign_obs];
    if (d->ws_session_active_obs) [wsnc removeObserver:d->ws_session_active_obs];
    d->ax_active_obs = d->ax_change_obs = nil;
    d->ws_session_resign_obs = d->ws_session_active_obs = nil;
    atomic_store(&ax_queued, false);
    atomic_store(&ax_trusted, false);
    atomic_store(&ax_on_console, false);
    atomic_store(&ax_next_probe, 0);
    atomic_store(&ax_settle_until, 0);
}

void ax_access_on_key(void) {
    ax_probe_access(true);
}

static void ax_prompt(void) {
    NSDictionary *opts = @{ (__bridge id)kAXTrustedCheckOptionPrompt: @YES };
    if (AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opts)) {
        (void)CGRequestPostEventAccess();
    }
}

void ax_request_access(void) {
    if ([NSThread isMainThread]) ax_begin_wait_activity();
    else dispatch_async(dispatch_get_main_queue(), ^{ ax_begin_wait_activity(); });
    // A prompt can wait for the user. Keep the status queue free to observe
    // the grant even if the posting request is still pending.
    uint64_t generation = atomic_load(&ax_generation);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (generation != atomic_load(&ax_generation)) return;
        @autoreleasepool { ax_prompt(); }
        if (generation == atomic_load(&ax_generation)) ax_probe_access(true);
    });
}
