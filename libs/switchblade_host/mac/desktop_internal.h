// Internal state, inline accessors, and cross-unit helpers for Switchblade's macOS desktop glue
// (desktop_mac.m, desktop_ax_mac.m, desktop_clip_mac.m, desktop_chrome_mac.m, desktop_dispatch_mac.m, desktop_slots_mac.m).
#pragma once
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#import <Cocoa/Cocoa.h>
#import <Carbon/Carbon.h>
#import <ApplicationServices/ApplicationServices.h>
#import <QuartzCore/QuartzCore.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include "switchblade_color.h"
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"
#include "panel_placement_store_mac.h"

#define DESKTOP_INTERNAL __attribute__((visibility("hidden")))
#define SWITCHBLADE_AX_SEL_CAP 16384u
// A {cursor} placeholder moves the caret at most this many grapheme clusters left, and the arrow
// burst is posted this long after the paste so the receiving app has inserted the text first.
#define DESKTOP_CURSOR_BACK_MAX 1024uLL
#define DESKTOP_CURSOR_ARROW_DELAY_MS 50

typedef struct {
    uint64_t       seq;
    pid_t          pid;
    uint64_t       parent_seq; // palette refresh may inherit only this summon's constraints
    bool           command;
    bool           displaced; // a different external app became active during this invocation
    uint8_t        status; // AxResult in ax_selection.h (0 = none)
    char           bundle[128];
    char           app[128];
    char           win_title[256];
    char           doc_path[512];
    CFTypeRef      selection; // retained SBAXSelection, protected by ax_mu
} SwitchbladeAxSnapshot;

typedef struct SwitchbladeDesktop {
    uint64_t           host;
    bool               headless;
    bool               headless_daemon;
    _Atomic bool       visible;
    _Atomic bool       file_drag_active;
    float              corner_radius;
    uint32_t           w_pt;
    uint32_t           h_pt;
    float              scale;
    NSRect             automatic_frame;
    SBPanelSavedPlacement saved_placement;
    bool               placement_loaded;
    char               placement_path[PATH_MAX];
    _Atomic uint64_t   last_show_ns;
    DesktopPermGuard   perm_guard;
    uint64_t           summon_gen;
    // Bumped by every show and hide, so a focus check queued for an earlier show never posts.
    uint64_t           focus_check_gen;
    mach_timebase_info_data_t tb;

    const char        *headless_query;
    int                headless_down_steps;
    int                headless_up_steps;
    bool               headless_pin;
    bool               has_headless_ticks;
    int                headless_ticks;
    bool               headless_actions;
    const char        *headless_actions_query;
    int                script_step;

    void              *knobs_ctrl;
    bool               knobs_want_open;
    SwitchbladeGlassKnobs    knobs;
    uint8_t           *knobs_presets_tsv;
    size_t             knobs_presets_len;

    NSStatusItem      *status_item;
    id                 status_target;
    char               status_title[160];
    char               status_meeting[160];

    void              *camera_ctrl;
    _Atomic bool       camera_active;
    SwitchbladeThumbCache   *thumbs;

    NSInteger          pb_last_change_count;
    NSInteger          pb_watch_notified_cc;
    bool               pb_watch_notified_valid;
    bool               pb_watch_enabled;
    dispatch_source_t  pb_watch_timer;
    id                 pb_watch_activity;
    char               pb_src_bundle[128];
    char               pb_src_name[128];

    pthread_mutex_t    ax_mu;
    SwitchbladeAxSnapshot    ax;
    _Atomic int32_t    last_external_pid;

    id                 screen_obs;
    id                 key_obs;
    id                 ax_change_obs;
    id                 ax_active_obs;
    id                 ws_app_obs;
    id                 ws_wake_obs;
    id                 ws_session_resign_obs;
    id                 ws_session_active_obs;
    id                 appearance_obs;
} SwitchbladeDesktop;

extern DESKTOP_INTERNAL _Atomic(SwitchbladeDesktop *) g_desktop;
extern DESKTOP_INTERNAL _Atomic uint64_t g_active_host;
extern DESKTOP_INTERNAL _Atomic bool     g_ax_perm_prompt_active;
extern DESKTOP_INTERNAL _Atomic uint64_t g_ax_perm_prompt_gen;

static inline SwitchbladeDesktop *desktop_current(void) {
    return atomic_load(&g_desktop);
}

static inline bool desktop_is_headless(void) {
    SwitchbladeDesktop *d = atomic_load(&g_desktop);
    return d && d->headless;
}

static inline SwitchbladeDesktop *desktop_for(uint64_t host) {
    SwitchbladeDesktop *d = atomic_load(&g_desktop);
    if (!d) return NULL;
    if (host != 0 && d->host != host) return NULL;
    return d;
}

static inline bool desktop_post_synth_key(
    CGEventSourceRef src, CGKeyCode kc, CGEventFlags flags,
    const UniChar *uni, UniCharCount uni_len
) {
    // Prepare both events before posting either, so an allocation failure cannot leave a key down.
    CGEventRef down = CGEventCreateKeyboardEvent(src, kc, true);
    if (!down) return false;
    CGEventRef up = CGEventCreateKeyboardEvent(src, kc, false);
    if (!up) { CFRelease(down); return false; }
    for (int i = 0; i < 2; i++) {
        CGEventRef ev = i == 0 ? down : up;
        CGEventSetFlags(ev, flags);
        if (uni && uni_len > 0) CGEventKeyboardSetUnicodeString(ev, uni_len, uni);
        CGEventSetIntegerValueField(ev, kCGEventSourceUserData, (int64_t)SWITCHBLADE_SYNTH_EVENT_TAG);
        CGEventPost(kCGHIDEventTap, ev);
        CFRelease(ev);
    }
    return true;
}

static inline SwitchbladeDesktop *desktop_from_oc_ctx(void *host_ctx) {
    if (!host_ctx) return NULL;
    SwitchbladeDesktop *d = atomic_load(&g_desktop);
    if (!d) return NULL;
    if ((void *)d == host_ctx) return d;
    if (d->host != 0 && d->host == (uint64_t)(uintptr_t)host_ctx) return d;
    return NULL;
}

static inline uint64_t desktop_now_ns(const SwitchbladeDesktop *d) {
    uint64_t t = mach_absolute_time();
    uint64_t numer = d->tb.numer ? (uint64_t)d->tb.numer : 1uLL;
    uint64_t denom = d->tb.denom ? (uint64_t)d->tb.denom : 1uLL;
    return (t * numer) / denom;
}

static inline NSWindow *desktop_window(const SwitchbladeDesktop *d) {
    if (!d || d->headless || d->host == 0) return nil;
    void *raw = blood_mac_nswindow(d->host);
    return raw ? (__bridge NSWindow *)raw : nil;
}

static inline void desktop_post_menu(SwitchbladeDesktop *d, int32_t a, int32_t b) {
    if (!d || d->host == 0) return;
    (void)blood_ui_post_event(d->host, SWITCHBLADE_EV_MENU, 0u, a, b);
}

static inline NSRect launcher_card_screen_rect(const SwitchbladeDesktop *d) {
    NSWindow *win = desktop_window(d);
    if (!win) return NSMakeRect(200, 300, 750, 460);
    return win.frame;
}

static inline NSRect desktop_resolve_panel_frame(
    SwitchbladeDesktop *d, NSRect screen_frame, NSRect work, CGFloat scale, NSRect current
) {
    return panel_placement_store_apply(
        screen_frame, work, NSMakeSize(d->w_pt, d->h_pt), scale, current,
        &d->automatic_frame, &d->saved_placement, &d->placement_loaded, d->placement_path
    );
}

static inline void desktop_save_panel_placement(
    SwitchbladeDesktop *d, NSRect frame, NSRect work,
    bool snap_x, uint8_t snap_y, CGFloat anchor_h
) {
    if (!d) return;
    SBPanelSavedPlacement next = panel_placement_capture(frame, work, snap_x, snap_y, anchor_h);
    if (!next.valid) return;
    d->saved_placement = next;
    d->placement_loaded = true;
    if (d->placement_path[0] != '\0') {
        (void)panel_placement_store_save(d->placement_path, &next);
    }
}

static inline void desktop_reset_panel_placement(SwitchbladeDesktop *d) {
    if (!d) return;
    panel_placement_store_reset(
        &d->automatic_frame, &d->saved_placement, &d->placement_loaded, d->placement_path
    );
}

// ax_access_mac.m
DESKTOP_INTERNAL void ax_access_watch(SwitchbladeDesktop *d);
DESKTOP_INTERNAL void ax_access_unwatch(SwitchbladeDesktop *d);
DESKTOP_INTERNAL void ax_access_on_key(void);
DESKTOP_INTERNAL void ax_request_access(void);

// desktop_mac.m
DESKTOP_INTERNAL void     desktop_position_panel_on_active_screen(SwitchbladeDesktop *d);
DESKTOP_INTERNAL void     desktop_yield_window_for_system_ui(void);
DESKTOP_INTERNAL void     desktop_reassert_key(SwitchbladeDesktop *d, bool restore_status_level);
DESKTOP_INTERNAL void     on_async_data_ready(void *ctx, int32_t menu_a);
DESKTOP_INTERNAL void     pasteboard_restore_if_unchanged(SwitchbladeDesktop *d, NSInteger written_cc);
DESKTOP_INTERNAL bool     desktop_paste_verified_text(SwitchbladeDesktop *d, pid_t pid, uint64_t seq, NSString *answer);
typedef enum { PasteCancelled, PastePartial, PasteSent } PasteDispatch;
DESKTOP_INTERNAL PasteDispatch desktop_paste_verified(SwitchbladeDesktop *d, pid_t pid, uint64_t seq, NSString *answer);
DESKTOP_INTERNAL bool     desktop_prepare_paste_target(SwitchbladeDesktop *d, pid_t *out_prev_pid, uint64_t *out_expected_seq, bool *out_panel_visible);
DESKTOP_INTERNAL bool     desktop_paste_tx_write(SwitchbladeDesktop *d, bool restore_on_fail, NSInteger *out_written_cc, bool (^write_pb)(NSPasteboard *pb));
DESKTOP_INTERNAL int32_t desktop_paste_ticket(void);
DESKTOP_INTERNAL uint64_t desktop_run_paste_back_tx(uint64_t host, SwitchbladeDesktop *d, bool restore_on_fail, uint64_t cursor_back, bool (^write_pb)(NSPasteboard *pb));

// desktop_ax_mac.m
DESKTOP_INTERNAL void             ax_init_global_timeout(void);
DESKTOP_INTERNAL dispatch_queue_t ax_serial_queue(void);
DESKTOP_INTERNAL bool             ax_selection_matches(SwitchbladeDesktop *d, pid_t pid, uint64_t seq);
DESKTOP_INTERNAL uint64_t         ax_capture_metadata(SwitchbladeDesktop *d);
DESKTOP_INTERNAL void             ax_capture_after_show(SwitchbladeDesktop *d, uint64_t seq);
DESKTOP_INTERNAL CGKeyCode        layout_cmd_keycode_for_char(unichar target, CGKeyCode fallback);
DESKTOP_INTERNAL bool             desktop_target_still_focused(pid_t target_pid);
DESKTOP_INTERNAL bool             desktop_post_left_arrows(CGEventSourceRef src, pid_t target_pid, uint64_t cursor_back);

// desktop_clip_mac.m
DESKTOP_INTERNAL bool pasteboard_items_have_lazy_promises(NSArray<NSPasteboardItem *> *items);
DESKTOP_INTERNAL bool pasteboard_has_lazy_promises(NSPasteboard *pb);
DESKTOP_INTERNAL void switchblade_clip_mark_seen(SwitchbladeDesktop *d, NSInteger cc);
DESKTOP_INTERNAL void switchblade_clip_watch_shutdown(SwitchbladeDesktop *d);

// desktop_chrome_mac.m
DESKTOP_INTERNAL void     desktop_cancel_summon_motion(NSWindow *win, bool reset_alpha);
DESKTOP_INTERNAL void     desktop_begin_summon_lift(SwitchbladeDesktop *d, NSWindow *win);
DESKTOP_INTERNAL uint64_t desktop_open_pref_pane(NSString *spec);
DESKTOP_INTERNAL void     desktop_sync_keep_awake_status(bool active);
DESKTOP_INTERNAL void     desktop_drag_snap_cancel(void);

// system_mac.m
DESKTOP_INTERNAL bool     desktop_keep_awake_status(void);
DESKTOP_INTERNAL bool     desktop_keep_awake_disable(void);

// desktop_drag_mac.m
DESKTOP_INTERNAL void     desktop_drag_attach(uint64_t host);
DESKTOP_INTERNAL void     desktop_drag_detach(uint64_t host);

// desktop_dispatch_mac.m
DESKTOP_INTERNAL void     parse_headless_argv(SwitchbladeDesktop *d);
