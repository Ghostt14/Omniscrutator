// In-process native macOS Shell for ui (libs/ui/mac/shell_mac.m):
// - Real NSWindow (fullSizeContentView, unified transparent titlebar, native traffic lights, native
//   full screen) titled with the caller's title, or a borderless non-activating floating NSPanel
// - Carbon system-wide hotkeys, delivered as UI_EV_HOTKEY events
// - Real NSVisualEffectView behind the leading `sidebar_w` points the host presents with (none at 0)
// - Native glass behind the whole window (blood_ui_set_glass): NSGlassEffectView on macOS 26 and
//   later, found at run time so any SDK builds it, a behind-window NSVisualEffectView before, and a
//   frosted NSVisualEffectView under it
// - External texture slots an app binds live textures to (blood_mac_set_external_texture)
// - Real NSMenu named for the app: Quit <title> (Cmd+Q) and View > Enter Full Screen (Ctrl+Cmd+F)
// - inLiveResize synchronous presentsWithTransaction = YES (steady state async)
// - CADisplayLink paused automatically when any_active == false (0 wakeups idle!)
// - Headless offscreen Metal mode (--headless-render <png> [--frames N]) driven by a fixed input
//   script, for proving a window without a screen (never wakes displays!)
//
// G5 landed, but an @export takes scalars only and cannot reach the Blood host it steps (ui.md G9),
// so the Blood-owned poll loop drains this inbox; NSWindow/NSView callbacks will call
// blood_ui_step(host) once G9 lands. HostEvent, QuadInst, ImageInst and TextRun keep the layouts
// ui_types.h derives from libs/ui/gpu_abi.blood.
#if !__has_feature(objc_arc)
#error "libs/ui/mac requires -fobjc-arc"
#endif
#import <Cocoa/Cocoa.h>
#import <Carbon/Carbon.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CADisplayLink.h>
#import <QuartzCore/CATransaction.h>
#include <crt_externs.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "ui_abi.h"
#include "shortcut_mac.h"
#include "../ui_ime.h"

#define INBOX_CAP 256
#define BENCH_MAX 512
#define MAX_HOTKEYS 96
// 'BlUI': the signature on every hotkey a shell registers.
#define HOTKEY_SIGNATURE 0x426C5549u

@class UiAppDelegate;
@class UiWinDelegate;
@class UiFrostView;

// One registered hotkey; a headless host keeps the id with no Carbon ref.
typedef struct HotkeySlot {
    bool           used;
    uint32_t       id;
    EventHotKeyRef ref;
} HotkeySlot;

typedef struct MacShell {
    bool               headless;
    bool               custom_headless;
    const char        *png_path;
    int                script_step;
    // How many events the headless script runs before it quits.
    int                script_len;
    bool               headless_daemon;

    uint64_t           handle;
    bool               is_panel;
    bool               is_overlay;
    bool               no_key;
    bool               ignores_mouse;
    bool               activating;
    uint32_t           window_level;
    bool               has_saved_panel_behavior;
    NSWindowCollectionBehavior saved_panel_behavior;
    atomic_bool        visible;
    // An async icon landed while hidden: the next show replays one paint so it never shows stale.
    bool               icon_ready_while_hidden;
    int32_t            launch_prev_pid;
    bool               changing_policy;
    bool               screen_share_private;
    bool               dock_icon_visible;
    bool               has_origin;
    float              win_x;
    float              win_y;
    // NSWindow.delegate does not own it: this field does, until blood_ui_close.
    UiWinDelegate     *delegate;
    NSWindow          *window;
    NSVisualEffectView *vibrancy;
    NSView            *content_bg;
    NSView            *metal_view;
    // Lazily created transparent CAMetalLayer above hosted sibling NSViews (captures hits while visible).
    NSView            *overlay_metal_view;
    // Left-button drag owner latched at LeftMouseDown (main thread only): 0 none, 1 Blood, 2 hosted sibling, 3 panel resize.
    uint8_t            left_drag_owner;
    // Opt-in edge/corner drag resizing for borderless floating panels (main thread only).
    bool               panel_resizable;
    bool               has_saved_panel_frame;
    NSRect             saved_panel_frame;
    uint32_t           panel_base_w_pt;
    uint32_t           panel_base_h_pt;
    uint8_t            resize_edges;
    NSPoint            resize_start_mouse;
    NSRect             resize_start_frame;
    // Optional file-URL drag-and-drop hook (main thread only).
    UiFileDropFn       drop_fn;
    void              *drop_ctx;
    bool               drag_hovering;
    // Native glass and frost behind the whole window, made the first time blood_ui_set_glass asks
    // for them; glass_native says glass_view is an NSGlassEffectView rather than its fallback.
    NSView            *glass_view;
    UiFrostView       *frost_view;
    NSView            *tint_view;
    bool               glass_native;
    GlassKnobs         glass;
    UiMetal         *metal;
    // CADisplayLink instance on macOS 14.0+ (typed as id for pre-14 deployment-target safety).
    id                 display_link;
    bool               link_running;
    bool               in_live_resize;
    bool               in_set_frame_size;
    atomic_bool        sync_next_present;
    bool               shadow_dirty;
    bool               resizing_programmatic;
    float              scale;
    float              ui_scale;
    float              min_w_pt;
    float              min_h_pt;
    uint32_t           w_pt;
    uint32_t           h_pt;
    // The leading width the vibrancy view covers, as the last present asked.
    float              side_w;

    pthread_mutex_t    mu;
    pthread_cond_t     cv;
    bool               closing;
    HostEvent      inbox[INBOX_CAP];
    uint32_t           inbox_head;
    uint32_t           inbox_tail;

    mach_timebase_info_data_t tb;

    EventHandlerRef    hotkey_handler;
    bool               shortcut_capture;
    HotkeySlot         hotkeys[MAX_HOTKEYS];

    // SIGTERM/SIGINT become a quit event, and a key panel watches for focus moving to
    // another app (app resign, workspace activation, a click outside) to emit UI_EV_BLUR.
    dispatch_source_t  sigterm_src;
    dispatch_source_t  sigint_src;
    // One-shot main-queue timer that trims transient Metal resources after staying hidden.
    dispatch_source_t  hide_trim_timer;
    uint64_t           hide_trim_gen;
    id                 app_resign_obs;
    id                 app_active_obs;
    id                 ws_activate_obs;
    id                 global_mouse_mon;
    // The app a non-activating panel was last shown over (0 when hidden, or shown while this app
    // was frontmost): only that app activating again is not focus leaving the panel.
    pid_t              shown_over_pid;

    UiMacA11y         *a11y;
    UiImeCursor        ime_cursor;
    char               ime_preedit[UI_IME_BUF_CAP];
    uint32_t           ime_preedit_len;
    uint32_t           ime_preedit_sel_start;
    uint32_t           ime_preedit_sel_end;
    UiImeCommitQueue   ime_commits;
    bool               ime_handled_key;
    bool               ime_in_key;
    bool               ime_had_preedit;

    // Headless telemetry: frames by kind, and Metal submit samples (microseconds).
    uint32_t           paint_n;
    uint32_t           relayout_n;
    uint32_t           rebuild_n;
    uint64_t           metal_us[BENCH_MAX];
    uint32_t           metal_n;
    uint32_t           last_quads;
    uint32_t           last_tris;
    uint32_t           last_icons;
    uint32_t           last_runs;
    uint32_t           last_strokes;
    uint32_t           last_images;
} MacShell;

static pthread_mutex_t g_shells_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_shells_cv = PTHREAD_COND_INITIALIZER;
static MacShell       *g_shells[UI_MAX_WINDOWS] = { 0 };
static uint32_t        g_shell_in_flight[UI_MAX_WINDOWS] = { 0 };
static bool            g_shell_closing[UI_MAX_WINDOWS] = { 0 };
static bool            g_shell_close_deferred[UI_MAX_WINDOWS] = { 0 };
static pthread_t       g_shell_closer[UI_MAX_WINDOWS];
static uint32_t        g_shell_next_gen = 1u;
static UiAppDelegate  *g_app_delegate = nil;
static bool            g_app_inited = false;
static int32_t         g_launch_prev_pid = 0;
static atomic_bool     g_wake_pending = false;
#define UI_MAX_QUIT_AE 8u
static atomic_bool     g_quit_requested = false;
static atomic_bool     g_launch_ae_checked = false;
static pthread_mutex_t g_quit_ae_mu = PTHREAD_MUTEX_INITIALIZER;
static NSAppleEventManagerSuspensionID g_quit_ae_susp[UI_MAX_QUIT_AE] = { 0 };
static uint32_t        g_quit_ae_count = 0u;
static pthread_mutex_t g_sig_mu = PTHREAD_MUTEX_INITIALIZER;
static MacShell       *g_sig_shell = NULL;

static _Thread_local uint32_t tl_shell_borrows[UI_MAX_WINDOWS] = { 0 };

static void finish_close_shell(MacShell *s);
static void enqueue_quit_event(MacShell *s);

typedef struct LivePollScope {
    UiLiveEventFn fn;
    uint64_t      ctx;
    bool          active;
    bool          in_appkit_send;
    bool          in_callback;
} LivePollScope;

static _Thread_local LivePollScope tl_live_poll = { 0 };

static bool decode_shell_slot(uint64_t host, uint32_t *slot_out) {
    uint32_t gen = (uint32_t)(host >> 32);
    uint32_t low = (uint32_t)(host & 0xFFFFFFFFuLL);
    if (gen == 0u || low == 0u || low > UI_MAX_WINDOWS) return false;
    *slot_out = low - 1u;
    return true;
}

static uint64_t alloc_shell_slot(MacShell *s) {
    uint64_t handle = 0;
    pthread_mutex_lock(&g_shells_mu);
    for (uint32_t i = 0; i < UI_MAX_WINDOWS; i++) {
        if (!g_shells[i] && !g_shell_closing[i] && g_shell_in_flight[i] == 0u) {
            uint32_t gen = g_shell_next_gen++;
            if (gen == 0u) gen = g_shell_next_gen++;
            handle = ((uint64_t)gen << 32) | (uint64_t)(i + 1u);
            g_shells[i] = s;
            g_shell_in_flight[i] = 0u;
            g_shell_closing[i] = false;
            g_shell_close_deferred[i] = false;
            s->handle = handle;
            if (atomic_load_explicit(&g_quit_requested, memory_order_acquire)) {
                enqueue_quit_event(s);
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_shells_mu);
    return handle;
}

// Acquires a scoped borrow on slot `host`, preventing blood_ui_close from destroying `s`
// while cross-thread callers (post_event, reload_shaders, shader_reload_status, etc.) run.
static MacShell *borrow_shell(uint64_t host) {
    uint32_t slot = 0;
    if (!decode_shell_slot(host, &slot)) return NULL;
    pthread_mutex_lock(&g_shells_mu);
    MacShell *s = g_shells[slot];
    if (s && s->handle == host && !g_shell_closing[slot]) {
        g_shell_in_flight[slot]++;
        tl_shell_borrows[slot]++;
    } else {
        s = NULL;
    }
    pthread_mutex_unlock(&g_shells_mu);
    return s;
}

static void end_shell_borrow(MacShell *s) {
    if (!s) return;
    uint32_t slot = 0;
    if (!decode_shell_slot(s->handle, &slot)) return;
    MacShell *deferred = NULL;
    pthread_mutex_lock(&g_shells_mu);
    if (g_shell_in_flight[slot] > 0u) {
        g_shell_in_flight[slot]--;
        if (tl_shell_borrows[slot] > 0u) tl_shell_borrows[slot]--;
        if (g_shell_in_flight[slot] == 0u && g_shell_closing[slot]) {
            pthread_cond_broadcast(&g_shells_cv);
        }
        if (g_shell_close_deferred[slot] && tl_shell_borrows[slot] == 0u &&
            pthread_equal(pthread_self(), g_shell_closer[slot])) {
            while (g_shell_in_flight[slot] > 0u) {
                pthread_cond_wait(&g_shells_cv, &g_shells_mu);
            }
            deferred = g_shells[slot];
            g_shells[slot] = NULL;
            g_shell_closing[slot] = false;
            g_shell_close_deferred[slot] = false;
        }
    }
    pthread_mutex_unlock(&g_shells_mu);
    if (deferred) finish_close_shell(deferred);
}

static inline void shell_borrow_cleanup(MacShell **sp) {
    if (sp && *sp) {
        end_shell_borrow(*sp);
        *sp = NULL;
    }
}

#define BORROW_SHELL(var, host) \
    MacShell *var __attribute__((cleanup(shell_borrow_cleanup))) = borrow_shell(host)

static MacShell *release_shell_slot(uint64_t host) {
    uint32_t slot = 0;
    if (!decode_shell_slot(host, &slot)) return NULL;
    pthread_mutex_lock(&g_shells_mu);
    MacShell *s = g_shells[slot];
    if (!s || s->handle != host || g_shell_closing[slot]) {
        pthread_mutex_unlock(&g_shells_mu);
        return NULL;
    }
    g_shell_closing[slot] = true;
    // Wake any headless thread blocked inside blood_ui_poll on this shell before draining.
    pthread_mutex_lock(&s->mu);
    s->closing = true;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
    if (tl_shell_borrows[slot] > 0u) {
        // Re-entrant close while this thread holds BORROW_SHELL (e.g. inside post_pass_fn):
        // defer teardown until the outermost borrow on this thread ends to avoid self-deadlock.
        g_shell_close_deferred[slot] = true;
        g_shell_closer[slot] = pthread_self();
        pthread_mutex_unlock(&g_shells_mu);
        return NULL;
    }
    while (g_shell_in_flight[slot] > 0u) {
        pthread_cond_wait(&g_shells_cv, &g_shells_mu);
    }
    g_shells[slot] = NULL;
    g_shell_closing[slot] = false;
    g_shell_close_deferred[slot] = false;
    pthread_mutex_unlock(&g_shells_mu);
    return s;
}

static bool any_live_inbox_pending(void) {
    bool pending = false;
    pthread_mutex_lock(&g_shells_mu);
    for (uint32_t i = 0; i < UI_MAX_WINDOWS; i++) {
        MacShell *cand = g_shells[i];
        if (!cand || g_shell_closing[i] || cand->headless) continue;
        pthread_mutex_lock(&cand->mu);
        pending = (cand->inbox_head != cand->inbox_tail);
        pthread_mutex_unlock(&cand->mu);
        if (pending) break;
    }
    pthread_mutex_unlock(&g_shells_mu);
    return pending;
}

// Acquires an active borrow on the live shell owning win and outputs its generation handle.
// Callers must drop the borrow before re-entrant AppKit dispatch and re-borrow by handle afterward.
static MacShell *borrow_shell_for_nswindow(NSWindow *win, uint64_t *handle_out) {
    if (handle_out) *handle_out = 0uLL;
    if (!win) return NULL;
    MacShell *found = NULL;
    pthread_mutex_lock(&g_shells_mu);
    for (uint32_t i = 0; i < UI_MAX_WINDOWS; i++) {
        MacShell *cand = g_shells[i];
        if (cand && !g_shell_closing[i] && !cand->headless && cand->window == win) {
            g_shell_in_flight[i]++;
            tl_shell_borrows[i]++;
            if (handle_out) *handle_out = cand->handle;
            found = cand;
            break;
        }
    }
    pthread_mutex_unlock(&g_shells_mu);
    return found;
}

static inline uint64_t shell_now_ns(const MacShell *s) {
    uint64_t t = mach_absolute_time();
    // An unreadable timebase must not divide by zero: a timestamp is still a clock, so a ratio of
    // 0/0 reads as nanoseconds being Mach ticks rather than crashing the poll loop.
    uint64_t numer = s->tb.numer ? (uint64_t)s->tb.numer : 1u;
    uint64_t denom = s->tb.denom ? (uint64_t)s->tb.denom : 1u;
    return (t * numer) / denom;
}

static bool inbox_push_locked(MacShell *s, HostEvent ev) {
    if (s->inbox_head != s->inbox_tail) {
        if (ev.kind == 2u) {
            for (uint32_t idx = s->inbox_head; idx != s->inbox_tail; idx = (idx + 1u) % INBOX_CAP) {
                if (s->inbox[idx].kind == 2u && s->inbox[idx].mods == ev.mods) {
                    s->inbox[idx].a = ev.a;
                    s->inbox[idx].b = ev.b;
                    s->inbox[idx].t_ns = ev.t_ns;
                    pthread_cond_signal(&s->cv);
                    return true;
                }
            }
        } else if (ev.kind == 1u) {
            uint32_t last = (s->inbox_tail + INBOX_CAP - 1u) % INBOX_CAP;
            HostEvent *prev = &s->inbox[last];
            if (prev->kind == 1u && prev->mods == ev.mods && prev->a == ev.a && prev->b == ev.b) {
                prev->t_ns = ev.t_ns;
                pthread_cond_signal(&s->cv);
                return true;
            }
        } else if (ev.kind == 3u) {
            uint32_t last = (s->inbox_tail + INBOX_CAP - 1u) % INBOX_CAP;
            HostEvent *prev = &s->inbox[last];
            if (prev->kind == 3u && prev->mods == ev.mods) {
                prev->a = ev.a;
                prev->b = ev.b;
                prev->t_ns = ev.t_ns;
                pthread_cond_signal(&s->cv);
                return true;
            }
        }
    }
    uint32_t next = (s->inbox_tail + 1u) % INBOX_CAP;
    if (next == s->inbox_head) return false;
    s->inbox[s->inbox_tail] = ev;
    s->inbox_tail = next;
    pthread_cond_signal(&s->cv);
    return true;
}

static void inbox_drop_resize_locked(MacShell *s) {
    uint32_t dst = s->inbox_head;
    for (uint32_t src = s->inbox_head; src != s->inbox_tail; src = (src + 1u) % INBOX_CAP) {
        if (s->inbox[src].kind != 2u) {
            if (dst != src) s->inbox[dst] = s->inbox[src];
            dst = (dst + 1u) % INBOX_CAP;
        }
    }
    s->inbox_tail = dst;
}

static void inbox_push(MacShell *s, HostEvent ev) {
    pthread_mutex_lock(&s->mu);
    (void)inbox_push_locked(s, ev);
    pthread_mutex_unlock(&s->mu);
}

static void dispatch_live_modal_event(MacShell **sp, HostEvent ev) {
    MacShell *s = sp ? *sp : NULL;
    if (!s) return;
    if (tl_live_poll.active && tl_live_poll.fn && !tl_live_poll.in_callback &&
        (s->in_live_resize || tl_live_poll.in_appkit_send)) {
        uint64_t target_handle = s->handle;
        UiLiveEventFn cb = tl_live_poll.fn;
        uint64_t cb_ctx = tl_live_poll.ctx;
        if (ev.kind == 2u) {
            pthread_mutex_lock(&s->mu);
            inbox_drop_resize_locked(s);
            pthread_mutex_unlock(&s->mu);
        }
        end_shell_borrow(s);
        *sp = NULL;
        tl_live_poll.in_callback = true;
        uint64_t handled = cb(target_handle, &ev, cb_ctx);
        tl_live_poll.in_callback = false;
        if (handled != 0u) return;
        BORROW_SHELL(after_s, target_handle);
        if (after_s) inbox_push(after_s, ev);
        return;
    }
    inbox_push(s, ev);
}

static void post_wakeup_event(void) {
    if (atomic_exchange_explicit(&g_wake_pending, true, memory_order_acq_rel)) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        atomic_store_explicit(&g_wake_pending, false, memory_order_release);
        if (!NSApp) return;
        NSEvent *wake = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                           location:NSZeroPoint
                                      modifierFlags:0
                                          timestamp:0
                                       windowNumber:0
                                            context:nil
                                            subtype:0
                                              data1:0
                                              data2:0];
        if (wake) [NSApp postEvent:wake atStart:NO];
    });
}

static void sync_metal_view_layer(const MacShell *s, NSView *view) {
    if (!s || s->headless || !view) return;
    CALayer *ml = view.layer;
    if ([ml isKindOfClass:[CAMetalLayer class]]) {
        NSSize bsz = view.bounds.size;
        CGFloat pw = round(bsz.width * (CGFloat)s->scale);
        CGFloat ph = round(bsz.height * (CGFloat)s->scale);
        if (pw >= 1.0 && ph >= 1.0) {
            ((CAMetalLayer *)ml).drawableSize = CGSizeMake(pw, ph);
        }
        ml.contentsScale = (CGFloat)s->scale;
    }
}

static void sync_metal_scale(MacShell *s) {
    if (!s || !s->metal) return;
    float ui_sc = s->ui_scale > 0.0f ? s->ui_scale : 1.0f;
    float eff_scale = s->scale * ui_sc;
    ui_metal_resize(s->metal, s->w_pt, s->h_pt, eff_scale);
    sync_metal_view_layer(s, s->metal_view);
    sync_metal_view_layer(s, s->overlay_metal_view);
}

// The vibrancy view covers the leading side_w points and the opaque backing the rest.
static void layout_backdrop(MacShell *s, NSSize size) {
    float ui_sc = s->ui_scale > 0.0f ? s->ui_scale : 1.0f;
    CGFloat side = (CGFloat)(s->side_w * ui_sc);
    if (side > size.width) side = size.width;
    if (side < 0.0) side = 0.0;
    if (s->vibrancy) {
        s->vibrancy.frame = NSMakeRect(0, 0, side, size.height);
        s->vibrancy.hidden = side <= 0.0;
    }
    if (s->content_bg) s->content_bg.frame = NSMakeRect(side, 0, size.width - side, size.height);
}

static CGFloat clamp01(float v) { return !(v > 0.0f) ? 0.0 : (v >= 1.0f ? 1.0 : (CGFloat)v); }

// The frost under the glass: a behind-window NSVisualEffectView whose blur radius follows the frost
// knob. AppKit builds the material as a CABackdropLayer with a "gaussianBlur" filter fixed at 30 pt
// and builds it again whenever the material, appearance or state changes, so this view sets its
// radius again after each pass. The backdrop is this view's own layer content, so the content
// view's continuous-corner mask clips the deeper blur exactly as it clips everything else. A
// window-level blur (CGSSetWindowBackgroundBlurRadius) is a window-server effect no layer mask
// reaches, which would leave blurred square corners outside a rounded transparent panel.
@interface UiFrostView : NSVisualEffectView
// The blur radius in points; 0 keeps AppKit's own.
@property (nonatomic) CGFloat blurRadius;
- (void)applyBlurRadius;
@end

static CALayer *frost_backdrop_layer(CALayer *layer, int depth) {
    static Class cls;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ cls = NSClassFromString(@"CABackdropLayer"); });
    if (!layer || !cls || depth > 4) return nil;
    if ([layer isKindOfClass:cls]) return layer;
    for (CALayer *sub in layer.sublayers) {
        CALayer *hit = frost_backdrop_layer(sub, depth + 1);
        if (hit) return hit;
    }
    return nil;
}

@implementation UiFrostView
// Looked up by name and guarded: on a macOS that builds the material another way this finds no
// filter and the frost keeps AppKit's radius.
- (void)applyBlurRadius {
    if (!(self.blurRadius > 0.0)) return;
    CALayer *backdrop = frost_backdrop_layer(self.layer, 0);
    if (!backdrop) return;
    @try {
        for (id filter in backdrop.filters) {
            if (![[filter valueForKey:@"name"] isEqual:@"gaussianBlur"]) continue;
            NSNumber *cur = [filter valueForKey:@"inputRadius"];
            if (![cur isKindOfClass:[NSNumber class]] || fabs(cur.doubleValue - self.blurRadius) > 0.25) {
                [backdrop setValue:@(self.blurRadius) forKeyPath:@"filters.gaussianBlur.inputRadius"];
            }
            break;
        }
    } @catch (NSException *e) {
        (void)e;
    }
}
- (void)updateLayer { [super updateLayer]; [self applyBlurRadius]; }
- (void)layout { [super layout]; [self applyBlurRadius]; }
- (void)viewDidMoveToWindow { [super viewDidMoveToWindow]; [self applyBlurRadius]; }
@end

// A partially transparent blur reintroduces a sharp copy of every letter
// underneath. Reach full coverage before the built-in frost range; above
// that point vary diffusion only. Tint and sheet still control translucency.
static CGFloat frost_coverage(CGFloat f) {
    CGFloat inv = 1.0 - fmin(1.0, f / 0.75);
    return 1.0 - inv * inv * inv;
}

static CGFloat frost_blur_radius(CGFloat f) { return 16.0 + 56.0 * f; }

// Native glass is optional and its setters vary between SDKs.
static void set_glass_kvc_safe(NSView *gv, id value, NSString *key, NSString *setter_name) {
    if (!gv || !key || !setter_name) return;
    SEL setter = NSSelectorFromString(setter_name);
    if (!setter || ![gv respondsToSelector:setter]) return;
    @try {
        [gv setValue:value forKey:key];
    } @catch (NSException *ex) {
        (void)ex;
    }
}

static NSView *make_glass_view(NSRect frame, bool *native) {
    if (@available(macOS 26.0, *)) {
        Class cls = NSClassFromString(@"NSGlassEffectView");
        if (cls && [cls isSubclassOfClass:[NSView class]]) {
            @try {
                NSView *gv = (NSView *)[[cls alloc] initWithFrame:frame];
                if (gv) {
                    *native = true;
                    return gv;
                }
            } @catch (NSException *ex) {
                (void)ex;
            }
        }
    }
    *native = false;
    NSVisualEffectView *v = [[NSVisualEffectView alloc] initWithFrame:frame];
    v.material = NSVisualEffectMaterialPopover;
    v.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    v.state = NSVisualEffectStateActive;
    return v;
}

static void set_content_bg_color(NSView *cbg, bool light) {
    if (!cbg) return;
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!srgb) return;
    CGFloat dark_rgba[4]  = {  22.0 / 255.0,  22.0 / 255.0,  24.0 / 255.0, 1.0 };
    CGFloat light_rgba[4] = { 236.0 / 255.0, 236.0 / 255.0, 236.0 / 255.0, 1.0 };
    CGColorRef bg_col = CGColorCreate(srgb, light ? light_rgba : dark_rgba);
    cbg.layer.backgroundColor = bg_col;
    CGColorRelease(bg_col);
    CGColorSpaceRelease(srgb);
}

// Syncs NSWindow chrome (Aqua/DarkAqua), backdrop vibrancy views (VibrantLight/VibrantDark),
// and the opaque content backing to light. Returns true when the window appearance changed.
static bool apply_appearance(MacShell *s, bool light) {
    if (!s || s->headless || !s->window) return false;
    NSAppearanceName win_name = light ? NSAppearanceNameAqua : NSAppearanceNameDarkAqua;
    NSAppearanceName vib_name = light ? NSAppearanceNameVibrantLight : NSAppearanceNameVibrantDark;
    NSAppearance *win_ap = [NSAppearance appearanceNamed:win_name];
    NSAppearance *vib_ap = [NSAppearance appearanceNamed:vib_name];
    bool changed = ![s->window.appearance.name isEqualToString:win_name];
    if (changed) s->window.appearance = win_ap;
    if (s->vibrancy && ![s->vibrancy.appearance.name isEqualToString:vib_name]) s->vibrancy.appearance = vib_ap;
    if (s->frost_view && ![s->frost_view.appearance.name isEqualToString:vib_name]) s->frost_view.appearance = vib_ap;
    if (s->glass_view && ![s->glass_view.appearance.name isEqualToString:vib_name]) s->glass_view.appearance = vib_ap;
    if (s->content_bg && (changed || !s->content_bg.layer.backgroundColor)) {
        set_content_bg_color(s->content_bg, light);
    }
    return changed;
}

// When the glass is hidden, the tint still belongs on top of the frost.
// As native glass takes over, let it supply that share of the tint.
static void apply_glass_to_root(MacShell *s, NSView *root) {
    const GlassKnobs *k = &s->glass;
    CGFloat gop = clamp01(k->glass_opacity);
    CGFloat fop = clamp01(k->frost_opacity);
    bool want_frost = fop > 0.002;
    bool want_glass = gop > 0.002;
    bool want = want_glass || want_frost;
    if (!root || (!want && !s->glass_view && !s->frost_view)) return;
    NSRect full = root.bounds;
    if (!s->frost_view && want_frost) {
        UiFrostView *fv = [[UiFrostView alloc] initWithFrame:full];
        fv.material = NSVisualEffectMaterialHUDWindow;
        fv.blendingMode = NSVisualEffectBlendingModeBehindWindow;
        fv.state = NSVisualEffectStateActive;
        fv.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        NSView *above = s->glass_view ? s->glass_view : (s->tint_view ? s->tint_view : s->metal_view);
        [root addSubview:fv positioned:NSWindowBelow relativeTo:above];
        s->frost_view = fv;
    }
    if (!s->glass_view && want_glass) {
        bool native = false;
        NSView *gv = make_glass_view(full, &native);
        gv.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [root addSubview:gv positioned:NSWindowBelow relativeTo:(s->tint_view ? s->tint_view : s->metal_view)];
        s->glass_view = gv;
        s->glass_native = native;
    }
    if (!s->tint_view && want) {
        NSView *tv = [[NSView alloc] initWithFrame:full];
        tv.wantsLayer = YES;
        tv.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [root addSubview:tv positioned:NSWindowBelow relativeTo:s->metal_view];
        s->tint_view = tv;
    }
    bool is_light = k->appearance == GlassAppearance_Light;
    NSAppearanceName prev_frost_ap = s->frost_view.appearance.name;
    // Only sync appearance while glass/frost is active so GlassKnobs.off() preserves the prior appearance.
    bool ap_changed = want && apply_appearance(s, is_light);
    if (want && !s->window) {
        NSAppearanceName vib_name = is_light ? NSAppearanceNameVibrantLight : NSAppearanceNameVibrantDark;
        NSAppearance *vib_ap = [NSAppearance appearanceNamed:vib_name];
        if (s->frost_view && ![s->frost_view.appearance.name isEqualToString:vib_name]) s->frost_view.appearance = vib_ap;
        if (s->glass_view && ![s->glass_view.appearance.name isEqualToString:vib_name]) s->glass_view.appearance = vib_ap;
    }
    float ui_sc = s->ui_scale > 0.0f ? s->ui_scale : 1.0f;
    CGFloat radius = (isfinite(k->corner_radius) && k->corner_radius > 0.0f) ? (CGFloat)(k->corner_radius * ui_sc) : 0.0;
    root.wantsLayer = YES;
    root.layer.cornerRadius = radius;
    root.layer.cornerCurve = kCACornerCurveContinuous;
    root.layer.masksToBounds = radius > 0.0;

    UiFrostView *frost = s->frost_view;
    if (frost) {
        CGFloat blur = want_frost ? frost_blur_radius(fop) : 0.0;
        NSAppearanceName cur_frost_ap = frost.appearance.name;
        bool frost_ap_changed = prev_frost_ap != cur_frost_ap && ![prev_frost_ap isEqualToString:cur_frost_ap];
        bool retuned = frost_ap_changed || fabs(frost.blurRadius - blur) > 0.01;
        frost.alphaValue = frost_coverage(fop);
        frost.hidden = !want_frost;
        frost.blurRadius = blur;
        [frost applyBlurRadius];
        // AppKit may build the backdrop only on the display pass a new appearance asks for, after
        // this call: when the frost changed, set the radius once more behind that pass.
        if (retuned) dispatch_async(dispatch_get_main_queue(), ^{ [frost applyBlurRadius]; });
    }

    NSColor *tint = nil;
    if (k->tint_alpha > 0.002f) {
        uint32_t rgb = k->tint_rgb;
        tint = [NSColor colorWithSRGBRed:(CGFloat)((rgb >> 16) & 0xFFu) / 255.0
                                   green:(CGFloat)((rgb >> 8) & 0xFFu) / 255.0
                                    blue:(CGFloat)(rgb & 0xFFu) / 255.0
                                   alpha:clamp01(k->tint_alpha)];
    }
    NSView *gv = s->glass_view;
    if (gv) {
        gv.alphaValue = gop;
        gv.hidden = !want_glass;
        if (s->glass_native) {
            // NSGlassEffectView's own properties, set via guarded KVC so no SDK has to declare them
            // and a renamed property never throws an uncaught NSUnknownKeyException.
            Class glass_cls = NSClassFromString(@"NSGlassEffectView");
            if (glass_cls && [gv isKindOfClass:glass_cls]) {
                set_glass_kvc_safe(gv, @(k->style == GlassStyle_Clear ? 1 : 0), @"style", @"setStyle:");
                set_glass_kvc_safe(gv, @(radius), @"cornerRadius", @"setCornerRadius:");
                set_glass_kvc_safe(gv, tint, @"tintColor", @"setTintColor:");
            }
        } else {
            gv.wantsLayer = YES;
            gv.layer.backgroundColor = tint ? tint.CGColor : NULL;
        }
    }
    if (s->tint_view) {
        CGFloat laid = (tint && want) ? clamp01(k->tint_alpha) * (1.0 - gop) : 0.0;
        s->tint_view.layer.backgroundColor = laid > 0.002 ? [tint colorWithAlphaComponent:laid].CGColor : NULL;
        s->tint_view.hidden = laid <= 0.002;
    }
    if (s->vibrancy) s->vibrancy.hidden = want || s->side_w <= 0.0f;
    if (s->content_bg) s->content_bg.hidden = want;
    if (s->is_panel || ap_changed) [s->window invalidateShadow];
}

#ifdef UI_METAL_TEST
static bool cg_color_red_near(CGColorRef col, CGFloat expected) {
    if (!col || CGColorGetNumberOfComponents(col) < 3) return false;
    return fabs(CGColorGetComponents(col)[0] - expected) < 0.005;
}

// Offscreen Metal captures exclude the AppKit backdrop. Exercise the real
// hierarchy on a detached root and a deferred, never-ordered window.
bool ui_shell_test_frost(void) {
    NSRect r = NSMakeRect(0, 0, 240, 160);
    NSView *root = [[NSView alloc] initWithFrame:r];
    MacShell s = {0};
    s.content_bg = [[NSView alloc] initWithFrame:r];
    s.metal_view = [[NSView alloc] initWithFrame:r];
    [root addSubview:s.content_bg];
    [root addSubview:s.metal_view];
    s.glass = (GlassKnobs){ .frost_opacity = 0.80f, .tint_alpha = 0.22f,
                            .tint_rgb = 0x141414u, .corner_radius = 24.0f };
    apply_glass_to_root(&s, root);
    UiFrostView *frost = s.frost_view;
    NSView *tint = s.tint_view;
    if (!frost || !tint || s.glass_view != nil || frost.hidden || tint.hidden || !s.content_bg.hidden ||
        ![frost.appearance.name isEqualToString:NSAppearanceNameVibrantDark] ||
        frost.blendingMode != NSVisualEffectBlendingModeBehindWindow || frost.state != NSVisualEffectStateActive ||
        frost.alphaValue != 1.0 || fabs(frost.blurRadius - 60.8) > 0.01 ||
        !tint.layer.backgroundColor || fabs(CGColorGetAlpha(tint.layer.backgroundColor) - 0.22) > 0.001 ||
        !root.layer.masksToBounds || root.layer.cornerRadius != 24.0 ||
        [root.subviews indexOfObject:frost] >= [root.subviews indexOfObject:tint] ||
        [root.subviews indexOfObject:tint] >= [root.subviews indexOfObject:s.metal_view]) return false;

    s.glass.glass_opacity = 0.5f;
    s.glass.frost_opacity = 0.375f;
    s.glass.appearance = GlassAppearance_Light;
    apply_glass_to_root(&s, root);
    if (s.frost_view != frost || s.tint_view != tint || s.glass_view == nil || s.glass_view.hidden ||
        ![frost.appearance.name isEqualToString:NSAppearanceNameVibrantLight] ||
        ![s.glass_view.appearance.name isEqualToString:NSAppearanceNameVibrantLight] ||
        [root.subviews indexOfObject:frost] >= [root.subviews indexOfObject:s.glass_view] ||
        [root.subviews indexOfObject:s.glass_view] >= [root.subviews indexOfObject:tint] ||
        [root.subviews indexOfObject:tint] >= [root.subviews indexOfObject:s.metal_view] ||
        fabs(frost.alphaValue - 0.875) > 0.001 || fabs(frost.blurRadius - 37.0) > 0.01 ||
        !tint.layer.backgroundColor || fabs(CGColorGetAlpha(tint.layer.backgroundColor) - 0.11) > 0.001) return false;

    s.glass.glass_opacity = 1.0f;
    s.glass.frost_opacity = 0.0f;
    apply_glass_to_root(&s, root);
    if (!tint.hidden || !frost.hidden || frost.blurRadius != 0.0 || !s.content_bg.hidden || s.glass_view.hidden) return false;
    s.glass.glass_opacity = 0.0f;
    apply_glass_to_root(&s, root);
    if (!s.glass_view.hidden || !frost.hidden || !tint.hidden || s.content_bg.hidden) return false;

    // Reverse lazy order: glass first, then frost still lands behind glass and tint.
    NSView *root2 = [[NSView alloc] initWithFrame:r];
    MacShell s2 = {0};
    s2.metal_view = [[NSView alloc] initWithFrame:r];
    [root2 addSubview:s2.metal_view];
    s2.glass = (GlassKnobs){ .glass_opacity = 0.5f, .appearance = GlassAppearance_Dark };
    apply_glass_to_root(&s2, root2);
    if (s2.frost_view != nil || s2.glass_view == nil || s2.tint_view == nil) return false;
    s2.glass.frost_opacity = 0.8f;
    apply_glass_to_root(&s2, root2);
    if (s2.frost_view == nil ||
        [root2.subviews indexOfObject:s2.frost_view] >= [root2.subviews indexOfObject:s2.glass_view] ||
        [root2.subviews indexOfObject:s2.glass_view] >= [root2.subviews indexOfObject:s2.tint_view] ||
        [root2.subviews indexOfObject:s2.tint_view] >= [root2.subviews indexOfObject:s2.metal_view]) return false;

    if (apply_appearance(&s, true)) return false;

    // Deferred, never-ordered window verifies NSWindow/vibrancy/frost/glass/content_bg sync.
    if (!NSApp) {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    }
    NSWindow *win = [[NSWindow alloc] initWithContentRect:r
                                                styleMask:NSWindowStyleMaskBorderless
                                                  backing:NSBackingStoreBuffered
                                                    defer:YES];
    win.releasedWhenClosed = NO;
    win.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    NSView *root3 = [[NSView alloc] initWithFrame:r];
    win.contentView = root3;
    MacShell s3 = {0};
    s3.window = win;
    s3.is_panel = true;
    s3.vibrancy = [[NSVisualEffectView alloc] initWithFrame:r];
    s3.vibrancy.appearance = [NSAppearance appearanceNamed:NSAppearanceNameVibrantDark];
    s3.content_bg = [[NSView alloc] initWithFrame:r];
    s3.content_bg.wantsLayer = YES;
    set_content_bg_color(s3.content_bg, false);
    s3.metal_view = [[NSView alloc] initWithFrame:r];
    [root3 addSubview:s3.vibrancy];
    [root3 addSubview:s3.content_bg];
    [root3 addSubview:s3.metal_view];

    s3.glass = (GlassKnobs){ .frost_opacity = 0.86f, .corner_radius = 24.0f, .appearance = GlassAppearance_Light };
    apply_glass_to_root(&s3, root3);
    bool ok = s3.glass_view == nil && s3.frost_view != nil &&
              [win.appearance.name isEqualToString:NSAppearanceNameAqua] &&
              [s3.vibrancy.appearance.name isEqualToString:NSAppearanceNameVibrantLight] &&
              [s3.frost_view.appearance.name isEqualToString:NSAppearanceNameVibrantLight] &&
              cg_color_red_near(s3.content_bg.layer.backgroundColor, 236.0 / 255.0);

    // Turning glass/frost off keeps the light appearance rather than reverting to dark.
    s3.glass = (GlassKnobs){0};
    apply_glass_to_root(&s3, root3);
    ok = ok && [win.appearance.name isEqualToString:NSAppearanceNameAqua] &&
         !s3.content_bg.hidden && cg_color_red_near(s3.content_bg.layer.backgroundColor, 236.0 / 255.0);

    s3.glass = (GlassKnobs){ .frost_opacity = 0.86f, .glass_opacity = 0.5f, .appearance = GlassAppearance_Dark };
    apply_glass_to_root(&s3, root3);
    ok = ok && s3.glass_view != nil &&
         [win.appearance.name isEqualToString:NSAppearanceNameDarkAqua] &&
         [s3.vibrancy.appearance.name isEqualToString:NSAppearanceNameVibrantDark] &&
         [s3.frost_view.appearance.name isEqualToString:NSAppearanceNameVibrantDark] &&
         [s3.glass_view.appearance.name isEqualToString:NSAppearanceNameVibrantDark] &&
         cg_color_red_near(s3.content_bg.layer.backgroundColor, 22.0 / 255.0);

    s3.headless = true;
    ok = ok && !apply_appearance(&s3, true);
    [win close];
    return ok;
}
#endif

static void apply_glass(MacShell *s) {
    if (!s || s->headless || !s->window || !s->metal_view) return;
    apply_glass_to_root(s, s->window.contentView);
}

static void on_icon_ready(void *ctx) {
    MacShell *s = (MacShell *)ctx;
    if (!s || s->headless) return;
    if (!atomic_load_explicit(&s->visible, memory_order_acquire)) {
        s->icon_ready_while_hidden = true;
        return;
    }
    inbox_push(s, (HostEvent){ .kind = 1u, .mods = 0, .a = 0, .b = 0, .t_ns = shell_now_ns(s) });
    post_wakeup_event();
}

static void on_unix_quit_signal(void) {
    atomic_store_explicit(&g_quit_requested, true, memory_order_release);
    pthread_mutex_lock(&g_sig_mu);
    MacShell *s = g_sig_shell;
    if (s) {
        pthread_mutex_lock(&s->mu);
        s->custom_headless = true;
        (void)inbox_push_locked(s, (HostEvent){ .kind = 10u, .mods = 0, .a = 0, .b = 0, .t_ns = shell_now_ns(s) });
        pthread_mutex_unlock(&s->mu);
        if (!s->headless) post_wakeup_event();
    }
    pthread_mutex_unlock(&g_sig_mu);
}

// The first shell opened turns SIGTERM and SIGINT into a quit event, so the host saves state and
// exits through its own loop instead of dying mid-write.
static void install_quit_signals(MacShell *s) {
    if (!s) return;
    pthread_mutex_lock(&g_sig_mu);
    if (g_sig_shell) {
        pthread_mutex_unlock(&g_sig_mu);
        return;
    }
    g_sig_shell = s;
    signal(SIGTERM, SIG_IGN);
    signal(SIGINT, SIG_IGN);
    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
    s->sigterm_src = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, q);
    if (s->sigterm_src) {
        dispatch_source_set_event_handler(s->sigterm_src, ^{ on_unix_quit_signal(); });
        dispatch_resume(s->sigterm_src);
    }
    s->sigint_src = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, q);
    if (s->sigint_src) {
        dispatch_source_set_event_handler(s->sigint_src, ^{ on_unix_quit_signal(); });
        dispatch_resume(s->sigint_src);
    }
    pthread_mutex_unlock(&g_sig_mu);
}

static void teardown_quit_signals(MacShell *s) {
    if (!s) return;
    pthread_mutex_lock(&g_sig_mu);
    if (g_sig_shell == s) {
        g_sig_shell = NULL;
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
    }
    if (s->sigterm_src) { dispatch_source_cancel(s->sigterm_src); s->sigterm_src = nil; }
    if (s->sigint_src)  { dispatch_source_cancel(s->sigint_src);  s->sigint_src  = nil; }
    pthread_mutex_unlock(&g_sig_mu);
}

static void on_shader_ready(void *ctx) {
    MacShell *s = (MacShell *)ctx;
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    s->custom_headless = true;
    (void)inbox_push_locked(s, (HostEvent){ .kind = 1u, .mods = 0, .a = 0, .b = 0, .t_ns = shell_now_ns(s) });
    pthread_mutex_unlock(&s->mu);
    if (!s->headless) post_wakeup_event();
}

static void set_display_link_active(MacShell *s, bool active) {
    if (!s || s->headless || !s->display_link) return;
    if (@available(macOS 14.0, *)) {
        CADisplayLink *dl = (CADisplayLink *)s->display_link;
        if (active && !s->link_running) {
            s->link_running = true;
            dl.paused = NO;
        } else if (!active && s->link_running) {
            s->link_running = false;
            dl.paused = YES;
        }
    }
}

enum {
    UI_EDGE_LEFT   = 1u,
    UI_EDGE_RIGHT  = 2u,
    UI_EDGE_TOP    = 4u,
    UI_EDGE_BOTTOM = 8u,
};
static const CGFloat UI_PANEL_RESIZE_INSET_PT  = 16.0; // 32 pt total margin per axis.
static const CGFloat UI_PANEL_RESIZE_BAND_PT   = 8.0;
static const CGFloat UI_PANEL_RESIZE_CORNER_PT = 18.0;

static NSRect panel_screen_visible_frame(NSWindow *win) {
    NSScreen *scr = (win && win.screen) ? win.screen : [NSScreen mainScreen];
    return scr ? scr.visibleFrame : NSZeroRect;
}

static void panel_resize_bounds(
    NSRect visible_frame, uint32_t min_w_pt, uint32_t min_h_pt, float ui_sc,
    NSSize *out_min, NSSize *out_max, NSRect *out_limit
) {
    float sc = (isfinite(ui_sc) && ui_sc > 0.0f) ? ui_sc : 1.0f;
    CGFloat min_w = fmax(16.0, round((CGFloat)min_w_pt * (CGFloat)sc));
    CGFloat min_h = fmax(16.0, round((CGFloat)min_h_pt * (CGFloat)sc));
    NSSize max_sz = NSMakeSize(16384.0, 16384.0);
    NSRect limit = NSZeroRect;
    if (!NSIsEmptyRect(visible_frame)) {
        CGFloat margin = UI_PANEL_RESIZE_INSET_PT * 2.0;
        CGFloat avail_w = fmax(min_w, floor(NSWidth(visible_frame) - margin));
        CGFloat avail_h = fmax(min_h, floor(NSHeight(visible_frame) - margin));
        max_sz = NSMakeSize(avail_w, avail_h);
        CGFloat lx = NSWidth(visible_frame) > margin
            ? NSMinX(visible_frame) + UI_PANEL_RESIZE_INSET_PT
            : NSMinX(visible_frame);
        CGFloat ly = NSHeight(visible_frame) > margin
            ? NSMinY(visible_frame) + UI_PANEL_RESIZE_INSET_PT
            : NSMinY(visible_frame);
        CGFloat lw = fmax(min_w, NSWidth(visible_frame) - margin);
        CGFloat lh = fmax(min_h, NSHeight(visible_frame) - margin);
        limit = NSMakeRect(lx, ly, lw, lh);
    }
    if (out_min) *out_min = NSMakeSize(min_w, min_h);
    if (out_max) *out_max = max_sz;
    if (out_limit) *out_limit = limit;
}

// Hit-test the outer 8 pt rim (plus 8 pt outside for AppKit's outer border) in unflipped window
// coordinates (y = 0 at bottom). Corners are L-shaped inside the 8 pt rim so inset HUD pills stay clear.
static uint8_t panel_resize_edge_at(NSSize win_size, NSPoint loc) {
    CGFloat w = win_size.width;
    CGFloat h = win_size.height;
    CGFloat b = UI_PANEL_RESIZE_BAND_PT;
    CGFloat c = UI_PANEL_RESIZE_CORNER_PT;
    if (w <= b * 2.0 || h <= b * 2.0) return 0u;
    if (loc.x < -b || loc.x > w + b || loc.y < -b || loc.y > h + b) return 0u;
    bool on_l = loc.x <= b;
    bool on_r = loc.x >= w - b;
    bool on_b = loc.y <= b;
    bool on_t = loc.y >= h - b;
    if (!(on_l || on_r || on_b || on_t)) return 0u;
    if (on_l || on_r) {
        if (loc.y <= c) on_b = true;
        else if (loc.y >= h - c) on_t = true;
    }
    if (on_t || on_b) {
        if (loc.x <= c) on_l = true;
        else if (loc.x >= w - c) on_r = true;
    }
    uint8_t mask = 0u;
    if (on_l) mask |= UI_EDGE_LEFT;
    if (on_r) mask |= UI_EDGE_RIGHT;
    if (on_t) mask |= UI_EDGE_TOP;
    if (on_b) mask |= UI_EDGE_BOTTOM;
    return mask;
}

static NSRect panel_resize_frame_for_drag(
    NSRect start, uint8_t edges, CGFloat dx, CGFloat dy,
    NSSize min_sz, NSSize max_sz, NSRect limit
) {
    CGFloat left = NSMinX(start);
    CGFloat right = NSMaxX(start);
    CGFloat bottom = NSMinY(start);
    CGFloat top = NSMaxY(start);
    bool has_lim = !NSIsEmptyRect(limit);
    if (edges & UI_EDGE_RIGHT) {
        right = fmin(fmax(right + dx, left + min_sz.width), left + max_sz.width);
        if (has_lim && right > NSMaxX(limit)) right = fmax(left + min_sz.width, NSMaxX(limit));
    }
    if (edges & UI_EDGE_LEFT) {
        left = fmax(fmin(left + dx, right - min_sz.width), right - max_sz.width);
        if (has_lim && left < NSMinX(limit)) left = fmin(right - min_sz.width, NSMinX(limit));
    }
    if (edges & UI_EDGE_TOP) {
        top = fmin(fmax(top + dy, bottom + min_sz.height), bottom + max_sz.height);
        if (has_lim && top > NSMaxY(limit)) top = fmax(bottom + min_sz.height, NSMaxY(limit));
    }
    if (edges & UI_EDGE_BOTTOM) {
        bottom = fmax(fmin(bottom + dy, top - min_sz.height), top - max_sz.height);
        if (has_lim && bottom < NSMinY(limit)) bottom = fmin(top - min_sz.height, NSMinY(limit));
    }
    left = round(left);
    right = round(right);
    bottom = round(bottom);
    top = round(top);
    CGFloat w = fmin(fmax(right - left, min_sz.width), max_sz.width);
    CGFloat h = fmin(fmax(top - bottom, min_sz.height), max_sz.height);
    if ((edges & UI_EDGE_LEFT) && !(edges & UI_EDGE_RIGHT)) left = right - w;
    if ((edges & UI_EDGE_BOTTOM) && !(edges & UI_EDGE_TOP)) bottom = top - h;
    return NSMakeRect(left, bottom, w, h);
}

static NSRect panel_resize_restore_frame(
    NSRect saved, NSRect current, bool has_saved, NSSize phys_sz, NSRect visible_frame
) {
    bool use_saved = has_saved && !NSIsEmptyRect(saved);
    if (use_saved && !NSIsEmptyRect(visible_frame) &&
        !NSPointInRect(NSMakePoint(NSMidX(saved), NSMidY(saved)), visible_frame)) {
        use_saved = false;
    }
    NSRect anchor = use_saved ? saved : current;
    CGFloat x = round(NSMidX(anchor) - phys_sz.width * 0.5);
    CGFloat y = round(NSMaxY(anchor) - phys_sz.height);
    if (!NSIsEmptyRect(visible_frame)) {
        CGFloat max_x = fmax(NSMinX(visible_frame), NSMaxX(visible_frame) - phys_sz.width);
        CGFloat max_y = fmax(NSMinY(visible_frame), NSMaxY(visible_frame) - phys_sz.height);
        x = fmin(fmax(x, NSMinX(visible_frame)), max_x);
        y = fmin(fmax(y, NSMinY(visible_frame)), max_y);
    }
    return NSMakeRect(x, y, phys_sz.width, phys_sz.height);
}

static NSCursor *panel_resize_cursor(uint8_t edges) {
    if (@available(macOS 15.0, *)) {
        NSCursorFrameResizePosition pos = 0;
        if (edges & UI_EDGE_TOP) pos |= NSCursorFrameResizePositionTop;
        if (edges & UI_EDGE_BOTTOM) pos |= NSCursorFrameResizePositionBottom;
        if (edges & UI_EDGE_LEFT) pos |= NSCursorFrameResizePositionLeft;
        if (edges & UI_EDGE_RIGHT) pos |= NSCursorFrameResizePositionRight;
        if (pos != 0) {
            return [NSCursor frameResizeCursorFromPosition:pos inDirections:NSCursorFrameResizeDirectionsAll];
        }
    }
    if ((edges & (UI_EDGE_LEFT | UI_EDGE_RIGHT)) && !(edges & (UI_EDGE_TOP | UI_EDGE_BOTTOM))) {
        return [NSCursor resizeLeftRightCursor];
    }
    if ((edges & (UI_EDGE_TOP | UI_EDGE_BOTTOM)) && !(edges & (UI_EDGE_LEFT | UI_EDGE_RIGHT))) {
        return [NSCursor resizeUpDownCursor];
    }
    return [NSCursor arrowCursor];
}

static void panel_apply_resize_limits(MacShell *s, NSRect vf) {
    if (!s || s->headless || !s->window || !s->panel_resizable) return;
    float ui_sc = s->ui_scale > 0.0f ? s->ui_scale : 1.0f;
    NSSize min_sz = NSZeroSize, max_sz = NSZeroSize;
    panel_resize_bounds(vf, s->panel_base_w_pt, s->panel_base_h_pt, ui_sc, &min_sz, &max_sz, NULL);
    s->window.contentMinSize = min_sz;
    s->window.contentMaxSize = max_sz;
    s->window.minSize = min_sz;
    s->window.maxSize = max_sz;
}

static void panel_step_resize_drag(MacShell *s, NSPoint mouse_screen, NSRect vf_override) {
    if (!s || !s->panel_resizable || s->resize_edges == 0u || !s->window) return;
    float ui_sc = s->ui_scale > 0.0f ? s->ui_scale : 1.0f;
    NSRect vf = !NSIsEmptyRect(vf_override) ? vf_override : panel_screen_visible_frame(s->window);
    NSSize min_sz = NSZeroSize, max_sz = NSZeroSize;
    NSRect limit = NSZeroRect;
    panel_resize_bounds(vf, s->panel_base_w_pt, s->panel_base_h_pt, ui_sc, &min_sz, &max_sz, &limit);
    CGFloat dx = mouse_screen.x - s->resize_start_mouse.x;
    CGFloat dy = mouse_screen.y - s->resize_start_mouse.y;
    NSRect next_f = panel_resize_frame_for_drag(s->resize_start_frame, s->resize_edges, dx, dy, min_sz, max_sz, limit);
    NSRect cur_f = s->window.frame;
    if (fabs(next_f.origin.x - cur_f.origin.x) < 0.5 &&
        fabs(next_f.origin.y - cur_f.origin.y) < 0.5 &&
        fabs(next_f.size.width - cur_f.size.width) < 0.5 &&
        fabs(next_f.size.height - cur_f.size.height) < 0.5) {
        return;
    }
    uint32_t nw = (uint32_t)lround(next_f.size.width / (double)ui_sc);
    uint32_t nh = (uint32_t)lround(next_f.size.height / (double)ui_sc);
    if (nw < s->panel_base_w_pt) nw = s->panel_base_w_pt;
    if (nh < s->panel_base_h_pt) nh = s->panel_base_h_pt;
    s->w_pt = nw;
    s->h_pt = nh;
    [CATransaction setDisableActions:YES];
    s->resizing_programmatic = true;
    s->sync_next_present = true;
    s->shadow_dirty = true;
    [s->window setFrame:next_f display:NO];
    s->resizing_programmatic = false;
    float bs = (float)s->window.backingScaleFactor;
    if (bs >= 1.0f) s->scale = bs;
    if (s->metal_view) layout_backdrop(s, s->metal_view.bounds.size);
    sync_metal_scale(s);
    inbox_push(s, (HostEvent){
        .kind = 2u, .mods = 0,
        .a = (int32_t)(s->w_pt * 16u),
        .b = (int32_t)(s->h_pt * 16u),
        .t_ns = shell_now_ns(s),
    });
}

static uint64_t apply_panel_resizable(MacShell *s, bool enable, uint32_t min_w_pt, uint32_t min_h_pt, NSRect vf_override) {
    if (!s || !s->is_panel || s->is_overlay) return 0u;
    uint32_t base_w = min_w_pt >= 10u ? min_w_pt : (s->panel_base_w_pt >= 10u ? s->panel_base_w_pt : 750u);
    uint32_t base_h = min_h_pt >= 10u ? min_h_pt : (s->panel_base_h_pt >= 10u ? s->panel_base_h_pt : 460u);
    float ui_sc = s->ui_scale > 0.0f ? s->ui_scale : 1.0f;
    if (enable) {
        s->panel_base_w_pt = base_w;
        s->panel_base_h_pt = base_h;
        s->min_w_pt = (float)base_w;
        s->min_h_pt = (float)base_h;
        if (!s->panel_resizable) {
            s->panel_resizable = true;
            if (s->window) {
                s->saved_panel_frame = s->window.frame;
                s->has_saved_panel_frame = true;
            }
        }
        if (s->headless || !s->window) {
            if (s->w_pt < base_w) s->w_pt = base_w;
            if (s->h_pt < base_h) s->h_pt = base_h;
            if (s->metal) ui_metal_resize(s->metal, s->w_pt, s->h_pt, s->scale * ui_sc);
            return 1u;
        }
        NSRect vf = !NSIsEmptyRect(vf_override) ? vf_override : panel_screen_visible_frame(s->window);
        NSWindowStyleMask cur_mask = s->window.styleMask;
        if ((cur_mask & NSWindowStyleMaskResizable) == 0) {
            s->window.styleMask = cur_mask | NSWindowStyleMaskResizable;
            s->window.opaque = NO;
            s->window.backgroundColor = [NSColor clearColor];
            apply_glass(s);
            if (!s->no_key && s->metal_view && s->window.isKeyWindow) {
                [s->window makeFirstResponder:s->metal_view];
            }
        }
        panel_apply_resize_limits(s, vf);
        NSSize min_sz = NSZeroSize;
        panel_resize_bounds(vf, base_w, base_h, ui_sc, &min_sz, NULL, NULL);
        NSRect cur_f = s->window.frame;
        if (cur_f.size.width + 0.5 < min_sz.width || cur_f.size.height + 0.5 < min_sz.height) {
            NSSize target = NSMakeSize(fmax(cur_f.size.width, min_sz.width), fmax(cur_f.size.height, min_sz.height));
            NSRect next_f = panel_resize_restore_frame(cur_f, cur_f, true, target, vf);
            if (s->w_pt < base_w) s->w_pt = base_w;
            if (s->h_pt < base_h) s->h_pt = base_h;
            [CATransaction setDisableActions:YES];
            s->resizing_programmatic = true;
            s->sync_next_present = true;
            s->shadow_dirty = true;
            [s->window setFrame:next_f display:NO];
            s->resizing_programmatic = false;
            if (s->metal_view) layout_backdrop(s, s->metal_view.bounds.size);
            sync_metal_scale(s);
        }
        if (s->metal_view) [s->window invalidateCursorRectsForView:s->metal_view];
        return 1u;
    }

    bool was_dragging = s->resize_edges != 0u;
    s->resize_edges = 0u;
    if (s->left_drag_owner == 3u) s->left_drag_owner = 0u;
    if (!s->panel_resizable && !s->has_saved_panel_frame) return 1u;
    s->panel_resizable = false;
    s->min_w_pt = 0.0f;
    s->min_h_pt = 0.0f;
    bool had_saved = s->has_saved_panel_frame;
    NSRect saved = s->saved_panel_frame;
    s->has_saved_panel_frame = false;
    s->saved_panel_frame = NSZeroRect;
    s->w_pt = base_w;
    s->h_pt = base_h;
    if (s->headless || !s->window) {
        if (s->metal) ui_metal_resize(s->metal, s->w_pt, s->h_pt, s->scale * ui_sc);
        return 1u;
    }
    s->window.contentMinSize = NSZeroSize;
    s->window.contentMaxSize = NSMakeSize(CGFLOAT_MAX, CGFLOAT_MAX);
    s->window.minSize = NSZeroSize;
    s->window.maxSize = NSMakeSize(CGFLOAT_MAX, CGFLOAT_MAX);
    NSWindowStyleMask cur_mask = s->window.styleMask;
    if ((cur_mask & NSWindowStyleMaskResizable) != 0) {
        s->window.styleMask = cur_mask & ~NSWindowStyleMaskResizable;
        s->window.opaque = NO;
        s->window.backgroundColor = [NSColor clearColor];
    }
    NSSize phys_sz = NSMakeSize(fmax(16.0, round((CGFloat)base_w * (CGFloat)ui_sc)),
                                fmax(16.0, round((CGFloat)base_h * (CGFloat)ui_sc)));
    NSRect vf = !NSIsEmptyRect(vf_override) ? vf_override : panel_screen_visible_frame(s->window);
    NSRect next_f = panel_resize_restore_frame(saved, s->window.frame, had_saved, phys_sz, vf);
    if (s->has_origin) {
        s->win_x = (float)next_f.origin.x;
        s->win_y = (float)next_f.origin.y;
    }
    [CATransaction setDisableActions:YES];
    s->resizing_programmatic = true;
    s->sync_next_present = true;
    s->shadow_dirty = true;
    [s->window setFrame:next_f display:NO];
    s->resizing_programmatic = false;
    float bs = (float)s->window.backingScaleFactor;
    if (bs >= 1.0f) s->scale = bs;
    if (s->metal_view) {
        layout_backdrop(s, s->metal_view.bounds.size);
        [s->window invalidateCursorRectsForView:s->metal_view];
        if (!s->no_key && s->window.isKeyWindow) [s->window makeFirstResponder:s->metal_view];
    }
    sync_metal_scale(s);
    apply_glass(s);
    if (was_dragging) [[NSCursor arrowCursor] set];
    return 1u;
}

// A borderless panel takes key when allowsKey is YES (default), or stays non-key when NO
// (UI_WINDOW_NO_KEY / OverlayHud); it never becomes the app's main window.
@interface UiPanel : NSPanel
@property (nonatomic, assign) BOOL allowsKey;
@end

@implementation UiPanel
- (instancetype)initWithContentRect:(NSRect)contentRect
                          styleMask:(NSWindowStyleMask)style
                            backing:(NSBackingStoreType)backingStoreType
                              defer:(BOOL)flag {
    self = [super initWithContentRect:contentRect styleMask:style backing:backingStoreType defer:flag];
    if (self) _allowsKey = YES;
    return self;
}
- (BOOL)canBecomeKeyWindow { return self.allowsKey; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

static int hotkey_slot(const MacShell *s, uint32_t id) {
    for (int i = 0; i < MAX_HOTKEYS; i++) if (s->hotkeys[i].used && s->hotkeys[i].id == id) return i;
    return -1;
}

static OSStatus on_hotkey(EventHandlerCallRef next, EventRef ev, void *user_data) {
    (void)next;
    MacShell *s = (MacShell *)user_data;
    EventHotKeyID hk;
    memset(&hk, 0, sizeof(hk));
    if (!s || GetEventParameter(ev, kEventParamDirectObject, typeEventHotKeyID, NULL, sizeof(hk), NULL, &hk) != noErr) return eventNotHandledErr;
    // Every shell installs a handler on the one application target: a hotkey another shell (or
    // anything else in the process) registered passes on to the next handler untouched.
    if (hk.signature != HOTKEY_SIGNATURE || hotkey_slot(s, hk.id) < 0) return eventNotHandledErr;
    inbox_push(s, (HostEvent){ .kind = UI_EV_HOTKEY, .a = (int32_t)hk.id, .t_ns = shell_now_ns(s) });
    post_wakeup_event();
    return noErr;
}

static uint32_t first_scalar(NSString *str);

static void on_a11y_action(void *ctx, uint32_t action, uint64_t node_id) {
    MacShell *s = (MacShell *)ctx;
    if (!s || node_id == 0uLL) return;
    HostEvent ev = {
        .kind = UI_EV_A11Y_ACTION,
        .mods = action,
        .a = (int32_t)(uint32_t)(node_id & 0xFFFFFFFFuLL),
        .b = (int32_t)(uint32_t)(node_id >> 32),
        .t_ns = shell_now_ns(s),
    };
    inbox_push(s, ev);
    if (!s->headless) post_wakeup_event();
}

// Encodes an NSString into valid RFC-3629 UTF-8 inside out[0..cap], preserving embedded NULs,
// replacing unpaired UTF-16 surrogates with U+FFFD (1 UTF-16 code unit -> 1 UTF-16 code unit),
// and stopping cleanly before exceeding cap without splitting a multi-byte scalar.
static size_t nsstring_to_utf8(NSString *str, uint8_t *out, size_t cap) {
    if (!str || !out || cap == 0u) return 0u;
    NSUInteger n = str.length;
    size_t pos = 0u;
    for (NSUInteger i = 0; i < n; i++) {
        unichar u = [str characterAtIndex:i];
        uint32_t cp = (uint32_t)u;
        if (u >= 0xD800u && u <= 0xDBFFu) {
            if (i + 1u < n) {
                unichar lo = [str characterAtIndex:i + 1u];
                if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                    cp = 0x10000u + (((uint32_t)u - 0xD800u) << 10) + ((uint32_t)lo - 0xDC00u);
                    i++;
                } else {
                    cp = 0xFFFDu;
                }
            } else {
                cp = 0xFFFDu;
            }
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            cp = 0xFFFDu;
        }
        if (cp < 0x80u) {
            if (pos + 1u > cap) break;
            out[pos++] = (uint8_t)cp;
        } else if (cp < 0x800u) {
            if (pos + 2u > cap) break;
            out[pos++] = (uint8_t)(0xC0u | (cp >> 6));
            out[pos++] = (uint8_t)(0x80u | (cp & 0x3Fu));
        } else if (cp < 0x10000u) {
            if (pos + 3u > cap) break;
            out[pos++] = (uint8_t)(0xE0u | (cp >> 12));
            out[pos++] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
            out[pos++] = (uint8_t)(0x80u | (cp & 0x3Fu));
        } else {
            if (pos + 4u > cap) break;
            out[pos++] = (uint8_t)(0xF0u | (cp >> 18));
            out[pos++] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
            out[pos++] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
            out[pos++] = (uint8_t)(0x80u | (cp & 0x3Fu));
        }
    }
    return ui_utf8_clamp(out, pos, cap);
}

// Decodes one RFC-3629 UTF-8 scalar at bytes[i..limit); returns byte length (0 if invalid/incomplete)
// and sets *u16_out to 1 (BMP) or 2 (supplementary surrogate pair).
static uint32_t utf8_scalar_step(const uint8_t *bytes, uint32_t limit, uint32_t i, NSUInteger *u16_out) {
    uint8_t b0 = bytes[i];
    if (b0 < 0x80u) { *u16_out = 1u; return 1u; }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if (i + 2u <= limit && (bytes[i + 1u] & 0xC0u) == 0x80u) { *u16_out = 1u; return 2u; }
        return 0u;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu) {
        if (i + 3u <= limit) {
            uint8_t b1 = bytes[i + 1u], b2 = bytes[i + 2u];
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u &&
                !((b0 == 0xE0u && b1 < 0xA0u) || (b0 == 0xEDu && b1 >= 0xA0u))) {
                *u16_out = 1u; return 3u;
            }
        }
        return 0u;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u && i + 4u <= limit) {
        uint8_t b1 = bytes[i + 1u], b2 = bytes[i + 2u], b3 = bytes[i + 3u];
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u &&
            !((b0 == 0xF0u && b1 < 0x90u) || (b0 == 0xF4u && b1 >= 0x90u))) {
            *u16_out = 2u; return 4u;
        }
    }
    return 0u;
}

static NSUInteger utf8_byte_offset_to_utf16(const uint8_t *bytes, uint32_t len, uint32_t byte_off) {
    if (!bytes || len == 0u || byte_off == 0u) return 0u;
    uint32_t limit = byte_off < len ? byte_off : len;
    NSUInteger u16 = 0u, step_u16 = 0u;
    for (uint32_t i = 0u; i < limit; ) {
        uint32_t step_b = utf8_scalar_step(bytes, limit, i, &step_u16);
        if (step_b == 0u) break;
        i += step_b;
        u16 += step_u16;
    }
    return u16;
}

static uint32_t utf16_offset_to_utf8(const uint8_t *bytes, uint32_t len, NSUInteger u16_off) {
    if (!bytes || len == 0u || u16_off == 0u) return 0u;
    NSUInteger u16 = 0u, step_u16 = 0u;
    uint32_t i = 0u;
    while (i < len && u16 < u16_off) {
        uint32_t step_b = utf8_scalar_step(bytes, len, i, &step_u16);
        if (step_b == 0u || u16 + step_u16 > u16_off) break;
        i += step_b;
        u16 += step_u16;
    }
    return i;
}

typedef struct ImePreeditSnap {
    UiImeCursor cursor;
    uint8_t     bytes[UI_IME_BUF_CAP];
    uint32_t    len;
    uint32_t    sel_start;
    uint32_t    sel_end;
} ImePreeditSnap;

static void snapshot_ime_preedit(MacShell *s, ImePreeditSnap *out) {
    pthread_mutex_lock(&s->mu);
    out->cursor = s->ime_cursor;
    uint32_t len = s->ime_preedit_len;
    if (len >= UI_IME_BUF_CAP) len = UI_IME_BUF_CAP - 1u;
    out->len = len;
    if (len > 0u) memcpy(out->bytes, s->ime_preedit, len);
    out->sel_start = s->ime_preedit_sel_start <= len ? s->ime_preedit_sel_start : len;
    out->sel_end = s->ime_preedit_sel_end <= len ? s->ime_preedit_sel_end : len;
    if (out->sel_end < out->sel_start) out->sel_end = out->sel_start;
    pthread_mutex_unlock(&s->mu);
}

static NSString *plain_string_from_ime(id string) {
    if ([string isKindOfClass:[NSAttributedString class]]) {
        return [(NSAttributedString *)string string] ?: @"";
    }
    if ([string isKindOfClass:[NSString class]]) {
        return (NSString *)string;
    }
    return @"";
}

@interface UiOverlayMetalView : NSView
@end

@implementation UiOverlayMetalView
- (CALayer *)makeBackingLayer { return [CAMetalLayer layer]; }
- (BOOL)isFlipped { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
- (NSView *)hitTest:(NSPoint)point {
    if (self.isHidden) return nil;
    return NSPointInRect(point, self.frame) ? self : nil;
}
@end

static bool shell_has_sibling_above_metal(const MacShell *s);
static bool hosted_sibling_for_view(const MacShell *s, NSView *v);
static NSView *shell_hit_view(const MacShell *s, NSPoint win_pt);

// Converts `e.locationInWindow` into `s->window` coordinates. Windowless events
// (e.window == nil) carry screen coordinates per AppKit's NSEvent contract.
static NSPoint shell_event_window_point(const MacShell *s, NSEvent *e) {
    NSWindow *ew = e.window;
    if (!s || !s->window || ew == s->window) return e.locationInWindow;
    NSPoint screen_pt = ew ? [ew convertPointToScreen:e.locationInWindow] : e.locationInWindow;
    return [s->window convertPointFromScreen:screen_pt];
}

static void shell_push_pointer_move(MacShell *s, NSPoint win_pt, uint64_t ts) {
    if (!s || !s->metal_view) return;
    double inv_ui = (s->ui_scale > 0.0f) ? (1.0 / (double)s->ui_scale) : 1.0;
    NSPoint pt = [s->metal_view convertPoint:win_pt fromView:nil];
    inbox_push(s, (HostEvent){
        .kind = 3u,
        .a = (int32_t)lround(pt.x * inv_ui * 16.0),
        .b = (int32_t)lround(pt.y * inv_ui * 16.0),
        .t_ns = ts,
    });
}

@interface UiMetalView : NSView <NSTextInputClient> {
    NSTrackingArea *_trackingArea;
}
@property (nonatomic, assign) uint64_t shellHandle;
@end


@implementation UiMetalView
- (CALayer *)makeBackingLayer { return [CAMetalLayer layer]; }
- (BOOL)isFlipped { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent *)e { (void)e; return YES; }

- (void)flagsChanged:(NSEvent *)e {
    if (self.inputContext && [self.inputContext handleEvent:e]) return;
    [super flagsChanged:e];
}

- (void)keyDown:(NSEvent *)e {
    // Only reached when the poll loop forwards an input-source or otherwise
    // unhandled key event to AppKit; offer it to the input context without NSBeep.
    if (self.inputContext) (void)[self.inputContext handleEvent:e];
}

- (void)mouseDown:(NSEvent *)e {
    {
        BORROW_SHELL(s, self.shellHandle);
        if (s && !s->is_panel) {
            double inv_ui = (s->ui_scale > 0.0f) ? (1.0 / (double)s->ui_scale) : 1.0;
            NSPoint pt = [self convertPoint:e.locationInWindow fromView:nil];
            inbox_push(s, (HostEvent){
                .kind = 4u,
                .mods = translate_mods(e.modifierFlags),
                .a = (int32_t)lround(pt.x * inv_ui * 16.0),
                .b = (int32_t)lround(pt.y * inv_ui * 16.0),
                .t_ns = shell_now_ns(s),
            });
        }
    }
    [super mouseDown:e];
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    // NSTrackingInVisibleRect lets AppKit keep the rect synced automatically;
    // removing and re-adding it drops the active tracking area while hovered.
    if (_trackingArea) return;
    NSTrackingAreaOptions opts = NSTrackingMouseEnteredAndExited |
                                 NSTrackingMouseMoved |
                                 NSTrackingActiveAlways |
                                 NSTrackingInVisibleRect;
    _trackingArea = [[NSTrackingArea alloc] initWithRect:NSZeroRect options:opts owner:self userInfo:nil];
    [self addTrackingArea:_trackingArea];
}

- (void)handleHoverEvent:(NSEvent *)e {
    BORROW_SHELL(s, self.shellHandle);
    if (!s || !s->window || s->ignores_mouse) return;
    if (s->left_drag_owner != 0u || ([NSEvent pressedMouseButtons] & 1u) != 0u) return;
    NSPoint win_pt = shell_event_window_point(s, e);
    bool overlay_active = s->overlay_metal_view && !s->overlay_metal_view.isHidden;
    if (!overlay_active && shell_has_sibling_above_metal(s) &&
        hosted_sibling_for_view(s, shell_hit_view(s, win_pt))) {
        return;
    }
    NSPoint pt = [self convertPoint:win_pt fromView:nil];
    if (!NSPointInRect(pt, self.bounds)) return;
    shell_push_pointer_move(s, win_pt, shell_now_ns(s));
    if (!tl_live_poll.in_appkit_send) post_wakeup_event();
}

- (void)mouseEntered:(NSEvent *)e {
    [self handleHoverEvent:e];
}

- (void)mouseMoved:(NSEvent *)e {
    [self handleHoverEvent:e];
}

- (void)mouseExited:(NSEvent *)e {
    (void)e;
    BORROW_SHELL(s, self.shellHandle);
    if (!s) return;
    if (s->left_drag_owner != 0u || ([NSEvent pressedMouseButtons] & 1u) != 0u) return;
    inbox_push(s, (HostEvent){ .kind = 3u, .a = -16, .b = -16, .t_ns = shell_now_ns(s) });
    post_wakeup_event();
}

- (void)viewWillStartLiveResize {
    [super viewWillStartLiveResize];
    BORROW_SHELL(s, self.shellHandle);
    if (s) s->in_live_resize = true;
}

- (void)viewDidEndLiveResize {
    [super viewDidEndLiveResize];
    NSWindow *shadow_win = nil;
    {
        BORROW_SHELL(s, self.shellHandle);
        if (!s) return;
        s->in_live_resize = false;
        s->sync_next_present = false;
        if (s->shadow_dirty && s->window) {
            s->shadow_dirty = false;
            shadow_win = s->window;
        }
    }
    if (shadow_win) [shadow_win invalidateShadow];
}

- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    BORROW_SHELL(s, self.shellHandle);
    if (!s || !s->metal) return;
    // Dragging the window between a 1x and a 2x display keeps its point size but doubles its
    // pixel count: hand the renderer the new backing scale so its rasters and glyph atlas match
    // the screen the window is on now.
    float prev_scale = s->scale;
    float scale = s->window ? (float)s->window.backingScaleFactor : s->scale;
    if (scale < 1.0f) scale = 2.0f;
    s->scale = scale;
    sync_metal_scale(s);
    if (fabsf(scale - prev_scale) > 0.001f) {
        s->sync_next_present = true;
        HostEvent ev = {
            .kind = 2u, .mods = 0,
            .a = (int32_t)(s->w_pt * 16u),
            .b = (int32_t)(s->h_pt * 16u),
            .t_ns = shell_now_ns(s),
        };
        uint64_t target_handle = s->handle;
        dispatch_live_modal_event(&s, ev);
        if (!s) s = borrow_shell(target_handle);
        if (s && !s->in_live_resize && !tl_live_poll.in_appkit_send) post_wakeup_event();
    }
}

- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    BORROW_SHELL(s, self.shellHandle);
    if (!s || !s->metal || newSize.width < 10 || newSize.height < 10) return;
    float ui_sc = s->ui_scale > 0.0f ? s->ui_scale : 1.0f;
    if (s->window) {
        float bs = (float)s->window.backingScaleFactor;
        if (bs >= 1.0f) s->scale = bs;
    }
    if (s->resizing_programmatic) {
        s->sync_next_present = true;
        s->shadow_dirty = true;
        layout_backdrop(s, newSize);
        sync_metal_scale(s);
        return;
    }
    uint32_t nw = (uint32_t)lround(newSize.width / (double)ui_sc);
    uint32_t nh = (uint32_t)lround(newSize.height / (double)ui_sc);
    if (s->is_panel && !s->panel_resizable && fabs(newSize.width - round((double)s->w_pt * (double)ui_sc)) <= 1.0) {
        nw = s->w_pt;
    }
    if (s->is_panel && !s->panel_resizable && fabs(newSize.height - round((double)s->h_pt * (double)ui_sc)) <= 1.0) {
        nh = s->h_pt;
    }
    if (s->panel_resizable) {
        if (nw < s->panel_base_w_pt) nw = s->panel_base_w_pt;
        if (nh < s->panel_base_h_pt) nh = s->panel_base_h_pt;
    }
    if (nw != s->w_pt || nh != s->h_pt) {
        s->sync_next_present = true;
        s->shadow_dirty = true;
    }
    s->w_pt = nw;
    s->h_pt = nh;
    layout_backdrop(s, newSize);
    sync_metal_scale(s);
    float ev_w = s->is_panel ? (float)s->w_pt : ((float)newSize.width / ui_sc);
    float ev_h = s->is_panel ? (float)s->h_pt : ((float)newSize.height / ui_sc);
    HostEvent ev = {
        .kind = 2u, .mods = 0,
        .a = (int32_t)roundf(ev_w * 16.0f),
        .b = (int32_t)roundf(ev_h * 16.0f),
        .t_ns = shell_now_ns(s),
    };
    uint64_t target_handle = s->handle;
    bool prev_in_set = s->in_set_frame_size;
    s->in_set_frame_size = true;
    dispatch_live_modal_event(&s, ev);
    if (!s) s = borrow_shell(target_handle);
    if (s) s->in_set_frame_size = prev_in_set;
}

// --- Accessibility container forwarding (reads cached UiMacA11y, never touches mut App) ---
- (BOOL)isAccessibilityElement { return NO; }

- (void)resetCursorRects {
    [super resetCursorRects];
    BORROW_SHELL(s, self.shellHandle);
    if (s && s->a11y) ui_mac_a11y_reset_cursor_rects(s->a11y);
    if (s && s->panel_resizable) {
        // UiMetalView is flipped: y = 0 is the top edge, y = h - b is the bottom edge.
        CGFloat w = self.bounds.size.width;
        CGFloat h = self.bounds.size.height;
        CGFloat b = UI_PANEL_RESIZE_BAND_PT;
        CGFloat c = UI_PANEL_RESIZE_CORNER_PT;
        if (w > c * 2.0 && h > c * 2.0) {
            [self addCursorRect:NSMakeRect(c, 0, w - c * 2.0, b) cursor:panel_resize_cursor(UI_EDGE_TOP)];
            [self addCursorRect:NSMakeRect(c, h - b, w - c * 2.0, b) cursor:panel_resize_cursor(UI_EDGE_BOTTOM)];
            [self addCursorRect:NSMakeRect(0, c, b, h - c * 2.0) cursor:panel_resize_cursor(UI_EDGE_LEFT)];
            [self addCursorRect:NSMakeRect(w - b, c, b, h - c * 2.0) cursor:panel_resize_cursor(UI_EDGE_RIGHT)];
            NSCursor *tl = panel_resize_cursor(UI_EDGE_TOP | UI_EDGE_LEFT);
            NSCursor *tr = panel_resize_cursor(UI_EDGE_TOP | UI_EDGE_RIGHT);
            NSCursor *bl = panel_resize_cursor(UI_EDGE_BOTTOM | UI_EDGE_LEFT);
            NSCursor *br = panel_resize_cursor(UI_EDGE_BOTTOM | UI_EDGE_RIGHT);
            [self addCursorRect:NSMakeRect(0, 0, c, b) cursor:tl];
            [self addCursorRect:NSMakeRect(0, b, b, c - b) cursor:tl];
            [self addCursorRect:NSMakeRect(w - c, 0, c, b) cursor:tr];
            [self addCursorRect:NSMakeRect(w - b, b, b, c - b) cursor:tr];
            [self addCursorRect:NSMakeRect(0, h - b, c, b) cursor:bl];
            [self addCursorRect:NSMakeRect(0, h - c, b, c - b) cursor:bl];
            [self addCursorRect:NSMakeRect(w - c, h - b, c, b) cursor:br];
            [self addCursorRect:NSMakeRect(w - b, h - c, b, c - b) cursor:br];
        }
    }
}

- (NSArray *)accessibilityChildren {
    BORROW_SHELL(s, self.shellHandle);
    if (!s || !s->a11y) return @[];
    NSArray *kids = (__bridge NSArray *)ui_mac_a11y_root_children(s->a11y);
    return kids ? [kids copy] : @[];
}

- (id)accessibilityFocusedUIElement {
    {
        BORROW_SHELL(s, self.shellHandle);
        if (s && s->a11y) {
            id el = (__bridge id)ui_mac_a11y_focused_element(s->a11y);
            if (el) return el;
        }
    }
    return [super accessibilityFocusedUIElement];
}

- (id)accessibilityHitTest:(NSPoint)point {
    {
        BORROW_SHELL(s, self.shellHandle);
        if (s && s->a11y) {
            id hit = (__bridge id)ui_mac_a11y_hit_test(s->a11y, (float)point.x, (float)point.y);
            if (hit) return hit;
        }
    }
    return [super accessibilityHitTest:point];
}

// --- NSTextInputClient (CJK / dead-key IME; queries read committed s->ime_cursor snapshot) ---
// Press-and-hold accent selection replaces the plain character(s) immediately before a collapsed
// caret via replacementRange. Emit Backspace events before the new preedit or commit so every
// text field drops the replaced text without changing the HostEvent ABI.
static void ime_push_replacement_deletes_locked(MacShell *s, NSRange range, uint64_t ts) {
    if (range.location == NSNotFound || range.length == 0u || range.length > 64u) return;
    if (s->ime_preedit_len > 0u || s->ime_had_preedit || s->ime_cursor.active == 0u) return;
    uint32_t sel_s = s->ime_cursor.sel_start;
    uint32_t sel_e = s->ime_cursor.sel_end >= sel_s ? s->ime_cursor.sel_end : sel_s;
    if (sel_s != sel_e || range.location >= (NSUInteger)sel_s) return;
    if (range.length != (NSUInteger)sel_s - range.location) return;
    for (NSUInteger i = 0; i < range.length; i++) {
        if (!inbox_push_locked(s, (HostEvent){
            .kind = 7u,
            .mods = 0u,
            .a = UI_KEY_BACKSPACE,
            .b = (int32_t)kVK_Delete,
            .t_ns = ts,
        })) break;
        s->ime_cursor.sel_start--;
        s->ime_cursor.sel_end--;
    }
}

- (void)insertText:(id)string replacementRange:(NSRange)replacementRange {
    BORROW_SHELL(s, self.shellHandle);
    if (!s) return;
    NSString *str = plain_string_from_ime(string);
    uint8_t utf8[UI_IME_BUF_CAP];
    size_t raw_len = nsstring_to_utf8(str, utf8, UI_IME_BUF_CAP - 1u);
    uint64_t ts = shell_now_ns(s);
    uint32_t scalar = first_scalar(str);
    pthread_mutex_lock(&s->mu);
    ime_push_replacement_deletes_locked(s, replacementRange, ts);
    bool composed = s->ime_preedit_len > 0u || s->ime_had_preedit;
    s->ime_had_preedit = false;
    if (s->ime_preedit_len > 0u) {
        s->ime_preedit_len = 0u;
        s->ime_preedit_sel_start = 0u;
        s->ime_preedit_sel_end = 0u;
        s->ime_preedit[0] = '\0';
        (void)inbox_push_locked(s, (HostEvent){ .kind = UI_EV_PREEDIT, .mods = 0u, .a = 0, .b = 0, .t_ns = ts });
    }
    if (raw_len > 0u) {
        uint32_t queued = ui_ime_commit_queue_push(&s->ime_commits, utf8, raw_len);
        if (queued > 0u) {
            if (!inbox_push_locked(s, (HostEvent){
                .kind = UI_EV_COMMIT,
                .mods = composed ? UI_COMMIT_COMPOSED : 0u,
                .a = (int32_t)queued,
                .b = (int32_t)scalar,
                .t_ns = ts,
            })) {
                ui_ime_commit_queue_unpush(&s->ime_commits);
            }
        }
    }
    s->ime_handled_key = true;
    pthread_mutex_unlock(&s->mu);
}

- (void)doCommandBySelector:(SEL)selector {
    (void)selector;
    BORROW_SHELL(s, self.shellHandle);
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    s->ime_handled_key = false;
    pthread_mutex_unlock(&s->mu);
}

- (void)setMarkedText:(id)string selectedRange:(NSRange)selectedRange replacementRange:(NSRange)replacementRange {
    BORROW_SHELL(s, self.shellHandle);
    if (!s) return;
    NSString *str = plain_string_from_ime(string);
    uint8_t utf8[UI_IME_BUF_CAP];
    uint32_t copy_len = (uint32_t)nsstring_to_utf8(str, utf8, UI_IME_BUF_CAP - 1u);
    uint32_t sel_s = 0u;
    uint32_t sel_e = 0u;
    if (selectedRange.location != NSNotFound && copy_len > 0u) {
        NSUInteger end_u16 = selectedRange.length > (NSUIntegerMax - selectedRange.location)
            ? NSUIntegerMax
            : selectedRange.location + selectedRange.length;
        sel_s = utf16_offset_to_utf8(utf8, copy_len, selectedRange.location);
        sel_e = utf16_offset_to_utf8(utf8, copy_len, end_u16);
        if (sel_s > sel_e) { uint32_t tmp = sel_s; sel_s = sel_e; sel_e = tmp; }
    }
    uint64_t ts = shell_now_ns(s);
    pthread_mutex_lock(&s->mu);
    ime_push_replacement_deletes_locked(s, replacementRange, ts);
    if (copy_len > 0u) memcpy(s->ime_preedit, utf8, copy_len);
    s->ime_preedit[copy_len] = '\0';
    s->ime_preedit_len = copy_len;
    if (s->ime_in_key && copy_len > 0u) s->ime_had_preedit = true;
    s->ime_preedit_sel_start = sel_s;
    s->ime_preedit_sel_end = sel_e;
    (void)inbox_push_locked(s, (HostEvent){
        .kind = UI_EV_PREEDIT,
        .mods = copy_len,
        .a = (int32_t)sel_s,
        .b = (int32_t)sel_e,
        .t_ns = ts,
    });
    s->ime_handled_key = true;
    pthread_mutex_unlock(&s->mu);
}

- (void)unmarkText {
    BORROW_SHELL(s, self.shellHandle);
    if (!s) return;
    uint64_t ts = shell_now_ns(s);
    pthread_mutex_lock(&s->mu);
    bool had = s->ime_preedit_len > 0u;
    s->ime_preedit_len = 0u;
    s->ime_preedit_sel_start = 0u;
    s->ime_preedit_sel_end = 0u;
    s->ime_preedit[0] = '\0';
    if (had) {
        (void)inbox_push_locked(s, (HostEvent){ .kind = UI_EV_PREEDIT, .mods = 0u, .a = 0, .b = 0, .t_ns = ts });
    }
    s->ime_handled_key = true;
    pthread_mutex_unlock(&s->mu);
}

// Anchors both markedRange and selectedRange at cursor.sel_start and converts UTF-8 byte offsets
// inside ime_preedit to UTF-16 code units (UiImeCursor carries no surrounding document bytes).
- (NSRange)selectedRange {
    BORROW_SHELL(s, self.shellHandle);
    if (!s) return NSMakeRange(NSNotFound, 0);
    ImePreeditSnap snap;
    snapshot_ime_preedit(s, &snap);
    if (!snap.cursor.active && snap.len == 0u) return NSMakeRange(NSNotFound, 0);
    NSUInteger anchor = snap.cursor.active ? (NSUInteger)snap.cursor.sel_start : 0u;
    if (snap.len > 0u) {
        NSUInteger s16 = utf8_byte_offset_to_utf16(snap.bytes, snap.len, snap.sel_start);
        NSUInteger e16 = utf8_byte_offset_to_utf16(snap.bytes, snap.len, snap.sel_end);
        return NSMakeRange(anchor + s16, e16 >= s16 ? (e16 - s16) : 0u);
    }
    uint32_t end = snap.cursor.sel_end >= snap.cursor.sel_start ? snap.cursor.sel_end : snap.cursor.sel_start;
    return NSMakeRange(anchor, (NSUInteger)(end - snap.cursor.sel_start));
}

- (NSRange)markedRange {
    BORROW_SHELL(s, self.shellHandle);
    if (!s) return NSMakeRange(NSNotFound, 0);
    ImePreeditSnap snap;
    snapshot_ime_preedit(s, &snap);
    if (snap.len == 0u) return NSMakeRange(NSNotFound, 0);
    NSUInteger anchor = snap.cursor.active ? (NSUInteger)snap.cursor.sel_start : 0u;
    return NSMakeRange(anchor, utf8_byte_offset_to_utf16(snap.bytes, snap.len, snap.len));
}

- (BOOL)hasMarkedText {
    BORROW_SHELL(s, self.shellHandle);
    if (!s) return NO;
    pthread_mutex_lock(&s->mu);
    bool has = s->ime_preedit_len > 0u;
    pthread_mutex_unlock(&s->mu);
    return has ? YES : NO;
}

- (nullable NSAttributedString *)attributedSubstringForProposedRange:(NSRange)range actualRange:(nullable NSRangePointer)actualRange {
    if (actualRange) *actualRange = NSMakeRange(NSNotFound, 0);
    BORROW_SHELL(s, self.shellHandle);
    if (!s || range.location == NSNotFound) return nil;
    ImePreeditSnap snap;
    snapshot_ime_preedit(s, &snap);
    if (snap.len == 0u) return nil;
    NSUInteger anchor = snap.cursor.active ? (NSUInteger)snap.cursor.sel_start : 0u;
    NSRange inter = NSIntersectionRange(range, NSMakeRange(anchor, utf8_byte_offset_to_utf16(snap.bytes, snap.len, snap.len)));
    if (inter.length == 0u) return nil;
    uint32_t b0 = utf16_offset_to_utf8(snap.bytes, snap.len, inter.location - anchor);
    uint32_t b1 = utf16_offset_to_utf8(snap.bytes, snap.len, (inter.location - anchor) + inter.length);
    if (b1 <= b0) return nil;
    NSString *sub = [[NSString alloc] initWithBytes:snap.bytes + b0 length:(NSUInteger)(b1 - b0) encoding:NSUTF8StringEncoding];
    if (!sub) return nil;
    if (actualRange) {
        NSUInteger a0 = utf8_byte_offset_to_utf16(snap.bytes, snap.len, b0);
        NSUInteger a1 = utf8_byte_offset_to_utf16(snap.bytes, snap.len, b1);
        *actualRange = NSMakeRange(anchor + a0, a1 >= a0 ? (a1 - a0) : 0u);
    }
    return [[NSAttributedString alloc] initWithString:sub];
}

- (NSArray<NSAttributedStringKey> *)validAttributesForMarkedText {
    return @[];
}

- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(nullable NSRangePointer)actualRange {
    if (actualRange) *actualRange = range;
    BORROW_SHELL(s, self.shellHandle);
    if (!s) return NSZeroRect;
    pthread_mutex_lock(&s->mu);
    UiImeCursor c = s->ime_cursor;
    float ui_sc = s->ui_scale > 0.0f ? s->ui_scale : 1.0f;
    pthread_mutex_unlock(&s->mu);
    double x = isfinite(c.x) ? (double)c.x : 0.0;
    double y = isfinite(c.y) ? (double)c.y : 0.0;
    double w = (isfinite(c.w) && c.w > 0.0f) ? (double)c.w : 1.0;
    double h = (isfinite(c.h) && c.h > 0.0f) ? (double)c.h : 16.0;
    NSRect vr = NSMakeRect(x * (double)ui_sc, y * (double)ui_sc, w * (double)ui_sc, h * (double)ui_sc);
    if (!self.window) return vr;
    NSRect wr = [self convertRect:vr toView:nil];
    return [self.window convertRectToScreen:wr];
}

- (NSUInteger)characterIndexForPoint:(NSPoint)point {
    (void)point;
    return NSNotFound;
}

- (NSInteger)windowLevel {
    // InputMethodKit defaults candidate panels to NSFloatingWindowLevel unless a client in a
    // higher window (such as the NSStatusWindowLevel launcher panel) reports its own level.
    return self.window ? self.window.level : NSNormalWindowLevel;
}
@end

static void enqueue_quit_event(MacShell *s) {
    pthread_mutex_lock(&s->mu);
    if (s->headless) s->custom_headless = true;
    (void)inbox_push_locked(s, (HostEvent){ .kind = 10u, .t_ns = shell_now_ns(s) });
    pthread_mutex_unlock(&s->mu);
}

static void resume_suspended_quit_events(void) {
    NSAppleEventManagerSuspensionID ids[UI_MAX_QUIT_AE] = { 0 };
    uint32_t n = 0u;
    pthread_mutex_lock(&g_quit_ae_mu);
    n = g_quit_ae_count;
    for (uint32_t i = 0u; i < n; i++) {
        ids[i] = g_quit_ae_susp[i];
        g_quit_ae_susp[i] = NULL;
    }
    g_quit_ae_count = 0u;
    pthread_mutex_unlock(&g_quit_ae_mu);
    if (n == 0u) return;
    @autoreleasepool {
        NSAppleEventManager *mgr = [NSAppleEventManager sharedAppleEventManager];
        for (uint32_t i = 0u; i < n; i++) {
            if (ids[i]) [mgr resumeWithSuspensionID:ids[i]];
        }
    }
}

static void register_quit_ae_atexit(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        (void)atexit(resume_suspended_quit_events);
    });
}

static void suspend_current_quit_event(void) {
    pthread_mutex_lock(&g_quit_ae_mu);
    bool has_room = g_quit_ae_count < UI_MAX_QUIT_AE;
    pthread_mutex_unlock(&g_quit_ae_mu);
    if (!has_room) return;
    NSAppleEventManagerSuspensionID sid =
        [[NSAppleEventManager sharedAppleEventManager] suspendCurrentAppleEvent];
    if (!sid) return;
    register_quit_ae_atexit();
    bool stored = false;
    pthread_mutex_lock(&g_quit_ae_mu);
    if (g_quit_ae_count < UI_MAX_QUIT_AE) {
        g_quit_ae_susp[g_quit_ae_count++] = sid;
        stored = true;
    }
    pthread_mutex_unlock(&g_quit_ae_mu);
    if (!stored) {
        [[NSAppleEventManager sharedAppleEventManager] resumeWithSuspensionID:sid];
    }
}

static uint32_t fan_out_quit(void) {
    uint32_t count = 0u;
    bool woke = false;
    pthread_mutex_lock(&g_shells_mu);
    atomic_store_explicit(&g_quit_requested, true, memory_order_release);
    for (uint32_t i = 0; i < UI_MAX_WINDOWS; i++) {
        MacShell *cand = g_shells[i];
        if (cand && !g_shell_closing[i]) {
            enqueue_quit_event(cand);
            count++;
            if (!cand->headless) woke = true;
        }
    }
    pthread_mutex_unlock(&g_shells_mu);
    if (woke) post_wakeup_event();
    return count;
}

// Shows an activating window front and key and activates the app with it, so visual ordering and
// keyboard ownership never diverge (UI_WINDOW_ACTIVATING).
static void focus_window(MacShell *s) {
    if (!s || s->headless || !s->window) return;
    if (atomic_load_explicit(&g_quit_requested, memory_order_acquire)) return;
    [NSApp unhideWithoutActivation];
    [NSApp activateIgnoringOtherApps:YES];
    if (s->is_panel) {
        [s->window orderFrontRegardless];
    }
    [s->window makeKeyAndOrderFront:nil];
    if (s->metal_view) [s->window makeFirstResponder:s->metal_view];
}

// Shows a non-activating key panel front and key while the app the user came from stays active
// (NSWindowStyleMaskNonactivatingPanel + canBecomeKeyWindow), so keyboard ownership never waits
// on app activation; the input context is woken by hand because no activation does it.
static void focus_nonactivating_panel(MacShell *s) {
    if (!s || s->headless || !s->window) return;
    if (atomic_load_explicit(&g_quit_requested, memory_order_acquire)) return;
    NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
    s->shown_over_pid = (front && front.processIdentifier != getpid()) ? front.processIdentifier : 0;
    [NSApp unhideWithoutActivation];
    [s->window orderFrontRegardless];
    [s->window makeKeyAndOrderFront:nil];
    if (s->metal_view) {
        [s->window makeFirstResponder:s->metal_view];
        if (s->window.isKeyWindow && s->metal_view.inputContext) {
            [s->metal_view.inputContext activate];
        }
        [s->window invalidateCursorRectsForView:s->metal_view];
    }
}

// Focus left a visible key panel for another app: the host decides whether to dismiss.
static void emit_panel_blur(MacShell *s) {
    if (!s || s->headless || s->changing_policy || !s->visible) return;
    if (!s->window || !s->window.isVisible) return;
    inbox_push(s, (HostEvent){ .kind = UI_EV_BLUR, .t_ns = shell_now_ns(s) });
    post_wakeup_event();
}

// A key panel also hears focus move to another app, which windowDidResignKey: alone misses when
// the panel never lost key inside this app. A non-activating panel that still holds key keeps
// quiet when this app resigns or the app it was shown over activates again: its app is never the
// active one, and losing key reports itself. Any other app activating is focus leaving, even when
// that app has no window to take key from the panel.
static void install_focus_watch(MacShell *s) {
    if (!s || s->headless || !s->is_panel || s->no_key) return;
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    s->app_resign_obs = [nc addObserverForName:NSApplicationDidResignActiveNotification
                                        object:NSApp
                                         queue:[NSOperationQueue mainQueue]
                                    usingBlock:^(NSNotification *note) {
        (void)note;
        if (s->window && (s->activating || !s->window.isKeyWindow)) emit_panel_blur(s);
    }];
    s->app_active_obs = [nc addObserverForName:NSApplicationDidBecomeActiveNotification
                                        object:NSApp
                                         queue:[NSOperationQueue mainQueue]
                                    usingBlock:^(NSNotification *note) {
        (void)note;
        if (s->window && s->visible && !s->changing_policy && s->window.isKeyWindow) {
            inbox_push(s, (HostEvent){ .kind = UI_EV_FOCUS, .t_ns = shell_now_ns(s) });
            post_wakeup_event();
        }
    }];
    NSNotificationCenter *wsnc = [[NSWorkspace sharedWorkspace] notificationCenter];
    s->ws_activate_obs = [wsnc addObserverForName:NSWorkspaceDidActivateApplicationNotification
                                           object:nil
                                            queue:[NSOperationQueue mainQueue]
                                       usingBlock:^(NSNotification *note) {
        if (!s->window || !s->visible || s->changing_policy || !s->window.isVisible) return;
        NSRunningApplication *app = note.userInfo[NSWorkspaceApplicationKey];
        pid_t self_pid = getpid();
        if (!app || app.processIdentifier == self_pid) return;
        NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
        if (front && front.processIdentifier == self_pid && NSApp.isActive && s->window.isKeyWindow) return;
        if (!s->activating && s->window.isKeyWindow && app.processIdentifier == s->shown_over_pid) return;
        emit_panel_blur(s);
    }];
}

static void remove_global_mouse_mon(MacShell *s) {
    if (s && s->global_mouse_mon) {
        [NSEvent removeMonitor:s->global_mouse_mon];
        s->global_mouse_mon = nil;
    }
}

static void install_global_mouse_mon(MacShell *s) {
    if (!s || s->headless || !s->is_panel || s->no_key || s->global_mouse_mon) return;
    NSEventMask click_mask = NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown | NSEventMaskOtherMouseDown;
    s->global_mouse_mon = [NSEvent addGlobalMonitorForEventsMatchingMask:click_mask
                                                                 handler:^(NSEvent *ev) {
        if (!s->window || !s->visible || s->changing_policy || !s->window.isVisible) return;
        if (ev && ev.windowNumber != 0) {
            NSWindow *hit = [NSApp windowWithWindowNumber:ev.windowNumber];
            if (hit && !hit.ignoresMouseEvents) return;
        }
        NSPoint pt = [NSEvent mouseLocation];
        if (!s->window.ignoresMouseEvents && NSPointInRect(pt, s->window.frame)) return;
        for (NSWindow *w in [NSApp windows]) {
            if (w != s->window && w.isVisible && !w.ignoresMouseEvents &&
                w.alphaValue > 0.0 && NSPointInRect(pt, w.frame)) return;
        }
        s->drag_hovering = false;
        emit_panel_blur(s);
    }];
}

static void remove_focus_watch(MacShell *s) {
    remove_global_mouse_mon(s);
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    if (s->app_resign_obs) {
        [nc removeObserver:s->app_resign_obs];
        s->app_resign_obs = nil;
    }
    if (s->app_active_obs) {
        [nc removeObserver:s->app_active_obs];
        s->app_active_obs = nil;
    }
    if (s->ws_activate_obs) {
        [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:s->ws_activate_obs];
        s->ws_activate_obs = nil;
    }
}

// Process-wide application delegate initialized once across all open shells.
@interface UiAppDelegate : NSObject <NSApplicationDelegate>
- (void)cmdQuit:(id)sender;
- (void)handleQuitAppleEvent:(NSAppleEventDescriptor *)event
              withReplyEvent:(NSAppleEventDescriptor *)replyEvent;
@end

@implementation UiAppDelegate
// AppKit installs its default kAEQuitApplication handler inside finishLaunching before posting
// applicationWillFinishLaunching:, so registering here keeps ours active for both launch-queued
// and later quit Apple Events (osascript, NSRunningApplication.terminate, Dock, logout).
- (void)applicationWillFinishLaunching:(NSNotification *)note {
    (void)note;
    [[NSAppleEventManager sharedAppleEventManager]
        setEventHandler:self
            andSelector:@selector(handleQuitAppleEvent:withReplyEvent:)
          forEventClass:kCoreEventClass
             andEventID:kAEQuitApplication];
}
- (void)handleQuitAppleEvent:(NSAppleEventDescriptor *)event
              withReplyEvent:(NSAppleEventDescriptor *)replyEvent {
    (void)event;
    (void)replyEvent;
    if (fan_out_quit() == 0u) {
        [NSApp terminate:nil];
        return;
    }
    // Hold the Apple Event reply until process exit (atexit) so callers such as Homebrew's
    // osascript quit loop wait for host shutdown instead of seeing an immediate userCanceledErr
    // (-128) and racing a second quit that relaunches the old app.
    suspend_current_quit_event();
}
// Reopening the running app (Finder, Dock, `open`) summons a hidden window via its primary summon hotkey,
// or focuses it when already shown.
- (BOOL)applicationShouldHandleReopen:(NSApplication *)sender hasVisibleWindows:(BOOL)flag {
    (void)sender;
    (void)flag;
    if (atomic_load_explicit(&g_quit_requested, memory_order_acquire)) return NO;
    uint64_t handle = 0;
    pthread_mutex_lock(&g_shells_mu);
    for (uint32_t i = 0; i < UI_MAX_WINDOWS; i++) {
        MacShell *candidate = g_shells[i];
        if (candidate && !g_shell_closing[i] && !candidate->headless && candidate->is_panel) {
            handle = candidate->handle;
            break;
        }
    }
    pthread_mutex_unlock(&g_shells_mu);
    BORROW_SHELL(s, handle);
    if (!s) return NO;
    if (!s->visible) {
        // Always post the primary summon hotkey id (1); when summon uses a double-tap or is
        // registered after a custom hotkey, the first used slot would run a custom command.
        inbox_push(s, (HostEvent){ .kind = UI_EV_HOTKEY, .a = 1, .t_ns = shell_now_ns(s) });
        post_wakeup_event();
    } else if (s->window) {
        if (s->is_panel && !s->activating && !s->no_key && s->window_level != UI_WINDOW_LEVEL_NORMAL) {
            focus_nonactivating_panel(s);
        } else {
            focus_window(s);
        }
    }
    return YES;
}
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
    (void)sender;
    if (fan_out_quit() == 0u) return NSTerminateNow;
    // Returning NSTerminateLater here would deadlock: -[NSApplication terminate:] spins a nested
    // modal loop waiting for replyToApplicationShouldTerminate:, which never returns control to
    // the caller-driven nextEventMatchingMask: poll loop. External kAEQuitApplication callers are
    // held open by handleQuitAppleEvent:withReplyEvent: instead.
    return NSTerminateCancel;
}
- (void)cmdQuit:(id)sender {
    (void)sender;
    (void)fan_out_quit();
}
@end

// Per-window delegate routing focus, close, file drops, and display-link ticks strictly to its own shell.
@interface UiWinDelegate : NSObject <NSWindowDelegate>
@property (nonatomic, assign) uint64_t shellHandle;
- (void)onDisplayLink:(id)link;
@end
@interface UiWinDelegate () <NSDraggingDestination>
@end

static bool ui_drag_has_file_url(id<NSDraggingInfo> sender) {
    if (!sender || !sender.draggingPasteboard) return false;
    return [sender.draggingPasteboard canReadObjectForClasses:@[[NSURL class]]
                                                      options:@{ NSPasteboardURLReadingFileURLsOnlyKey: @YES }] ? true : false;
}

@implementation UiWinDelegate
- (void)windowDidResignKey:(NSNotification *)n {
    (void)n;
    NSTextInputContext *ic = nil;
    {
        BORROW_SHELL(s, self.shellHandle);
        if (s) {
            s->left_drag_owner = 0u;
            s->resize_edges = 0u;
            if (s->is_panel && !s->activating && !s->no_key && s->metal_view) {
                ic = s->metal_view.inputContext;
            }
            if (!s->drag_hovering) {
                inbox_push(s, (HostEvent){ .kind = UI_EV_BLUR, .t_ns = shell_now_ns(s) });
                post_wakeup_event();
            }
        }
    }
    if (ic) [ic deactivate];
}
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
    bool has_fn = false;
    {
        BORROW_SHELL(s, self.shellHandle);
        if (s && s->drop_fn) has_fn = true;
    }
    if (!has_fn || !ui_drag_has_file_url(sender)) return NSDragOperationNone;
    {
        BORROW_SHELL(s, self.shellHandle);
        if (s) s->drag_hovering = true;
    }
    return NSDragOperationCopy;
}
- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)sender {
    bool has_fn = false;
    {
        BORROW_SHELL(s, self.shellHandle);
        if (s && s->drop_fn) has_fn = true;
    }
    return (has_fn && ui_drag_has_file_url(sender)) ? NSDragOperationCopy : NSDragOperationNone;
}
- (void)draggingExited:(id<NSDraggingInfo>)sender {
    (void)sender;
    BORROW_SHELL(s, self.shellHandle);
    if (s) s->drag_hovering = false;
}
- (void)draggingEnded:(id<NSDraggingInfo>)sender {
    (void)sender;
    BORROW_SHELL(s, self.shellHandle);
    if (s) s->drag_hovering = false;
}
- (BOOL)prepareForDragOperation:(id<NSDraggingInfo>)sender {
    bool has_fn = false;
    {
        BORROW_SHELL(s, self.shellHandle);
        if (s && s->drop_fn) has_fn = true;
    }
    bool ok = has_fn && ui_drag_has_file_url(sender);
    if (!ok) {
        BORROW_SHELL(s, self.shellHandle);
        if (s) s->drag_hovering = false;
    }
    return ok ? YES : NO;
}
- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    UiFileDropFn fn = NULL;
    void *ctx = NULL;
    {
        BORROW_SHELL(s, self.shellHandle);
        if (s) {
            s->drag_hovering = false;
            fn = s->drop_fn;
            ctx = s->drop_ctx;
        }
    }
    if (!fn || !sender || !sender.draggingPasteboard) return NO;
    NSArray<NSURL *> *urls = [sender.draggingPasteboard readObjectsForClasses:@[[NSURL class]]
                                                                      options:@{ NSPasteboardURLReadingFileURLsOnlyKey: @YES }];
    if (!urls || urls.count == 0) return NO;
    NSMutableString *joined = [NSMutableString string];
    for (NSURL *url in urls) {
        if (!url.isFileURL) continue;
        NSString *p = url.path;
        if (!p || p.length == 0) continue;
        if ([p rangeOfString:@"\n"].location != NSNotFound ||
            [p rangeOfString:@"\r"].location != NSNotFound) continue;
        if (joined.length > 0) [joined appendString:@"\n"];
        [joined appendString:p];
    }
    if (joined.length == 0) return NO;
    NSData *utf8 = [joined dataUsingEncoding:NSUTF8StringEncoding];
    if (!utf8 || utf8.length == 0) return NO;
    fn(ctx, (const char *)utf8.bytes, (uint64_t)utf8.length);
    return YES;
}
- (void)concludeDragOperation:(id<NSDraggingInfo>)sender {
    (void)sender;
    BORROW_SHELL(s, self.shellHandle);
    if (s) s->drag_hovering = false;
}
- (void)windowDidBecomeKey:(NSNotification *)n {
    (void)n;
    NSTextInputContext *ic = nil;
    NSWindow *win = nil;
    NSView *mv = nil;
    {
        BORROW_SHELL(s, self.shellHandle);
        if (s) {
            if (s->is_panel && !s->activating && !s->no_key && s->metal_view &&
                s->window && s->window.firstResponder == s->metal_view) {
                ic = s->metal_view.inputContext;
            }
            win = s->window;
            mv = s->metal_view;
            inbox_push(s, (HostEvent){ .kind = UI_EV_FOCUS, .t_ns = shell_now_ns(s) });
            post_wakeup_event();
        }
    }
    if (ic) [ic activate];
    if (win && mv) [win invalidateCursorRectsForView:mv];
}
- (void)windowDidChangeScreen:(NSNotification *)n {
    (void)n;
    BORROW_SHELL(s, self.shellHandle);
    if (s && s->panel_resizable && s->window) {
        panel_apply_resize_limits(s, panel_screen_visible_frame(s->window));
    }
}
- (void)windowWillClose:(NSNotification *)n {
    (void)n;
    BORROW_SHELL(s, self.shellHandle);
    if (s) {
        HostEvent ev = { .kind = 10u, .t_ns = shell_now_ns(s) };
        inbox_push(s, ev);
        post_wakeup_event();
    }
}
- (void)onDisplayLink:(id)link {
    (void)link;
    BORROW_SHELL(s, self.shellHandle);
    if (!s || !s->link_running) return;
    HostEvent ev = { .kind = 1u, .mods = 0, .a = 0, .b = 0, .t_ns = shell_now_ns(s) };
    if (tl_live_poll.active && tl_live_poll.fn && !tl_live_poll.in_callback &&
        (s->in_live_resize || tl_live_poll.in_appkit_send)) {
        dispatch_live_modal_event(&s, ev);
        return;
    }
    inbox_push(s, ev);
    post_wakeup_event();
}
@end

// Unhooks every AppKit callback that names s and drops s's strong fields: ARC releases a field
// only when it is assigned, and free(s) assigns nothing, so each one goes to nil here first.
// Leaves the singleton NSApp delegate intact for any other open or future windows.
static void detach_appkit(MacShell *s) {
    remove_focus_watch(s);
    if (s->display_link) {
        if (@available(macOS 14.0, *)) {
            CADisplayLink *dl = (CADisplayLink *)s->display_link;
            dl.paused = YES;
            [dl invalidate];
        }
    }
    if (s->a11y) ui_mac_a11y_detach(s->a11y);
    if (s->delegate) s->delegate.shellHandle = 0uLL;
    if ([s->metal_view isKindOfClass:[UiMetalView class]]) ((UiMetalView *)s->metal_view).shellHandle = 0uLL;
    if (s->window) {
        s->window.delegate = nil;
        [s->window orderOut:nil];
        [s->window close];
    }
    s->display_link = nil;
    s->delegate = nil;
    s->window = nil;
    if (s->metal) ui_metal_set_overlay_layer(s->metal, NULL);
    s->overlay_metal_view = nil;
    s->metal_view = nil;
    s->vibrancy = nil;
    s->content_bg = nil;
    s->glass_view = nil;
    s->frost_view = nil;
    s->tint_view = nil;
}

// The app menu named for `title` with its Quit, and a View menu whose Enter Full Screen AppKit
// sends to the key window (and retitles Exit Full Screen while it is).
static void build_native_menus(UiAppDelegate *del, NSString *title) {
    NSMenu *menubar = [[NSMenu alloc] init];
    [NSApp setMainMenu:menubar];

    NSMenuItem *appItem = [[NSMenuItem alloc] init];
    [menubar addItem:appItem];
    NSMenu *appMenu = [[NSMenu alloc] initWithTitle:title];
    [appMenu addItemWithTitle:[@"Quit " stringByAppendingString:title] action:@selector(cmdQuit:) keyEquivalent:@"q"].target = del;
    [appItem setSubmenu:appMenu];

    NSMenuItem *viewItem = [[NSMenuItem alloc] init];
    [menubar addItem:viewItem];
    NSMenu *viewMenu = [[NSMenu alloc] initWithTitle:@"View"];
    NSMenuItem *full = [viewMenu addItemWithTitle:@"Enter Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"f"];
    full.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagControl;
    [viewItem setSubmenu:viewMenu];
}

static void ensure_app_initialized(NSString *title) {
    if (g_app_inited) return;
    [NSApplication sharedApplication];
    // An accessory utility until the host asks for a Dock icon (blood_mac_set_dock_icon_visible),
    // so a launcher never flashes one at launch.
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    g_app_delegate = [[UiAppDelegate alloc] init];
    [NSApp setDelegate:g_app_delegate];
    build_native_menus(g_app_delegate, title);
    register_quit_ae_atexit();
    [NSApp finishLaunching];
    NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
    pid_t self_pid = getpid();
    if (front && front.processIdentifier > 0 && front.processIdentifier != self_pid &&
        ![front.bundleIdentifier isEqualToString:@"com.apple.loginwindow"]) {
        g_launch_prev_pid = (int32_t)front.processIdentifier;
    }
    g_app_inited = true;
}

static NSWindowLevel ns_window_level(uint64_t level) {
    switch (level) {
        case UI_WINDOW_LEVEL_FLOATING:     return NSFloatingWindowLevel;
        case UI_WINDOW_LEVEL_STATUS:       return NSStatusWindowLevel;
        case UI_WINDOW_LEVEL_POPUP:        return NSPopUpMenuWindowLevel;
        case UI_WINDOW_LEVEL_SCREEN_SAVER: return NSScreenSaverWindowLevel;
        default:                           return NSNormalWindowLevel;
    }
}

// Non-overlay panels omit Stationary: on macOS 27, a hidden panel with Stationary
// that ends up assigned to one Space stays there on orderFrontRegardless instead
// of rejoining the active Space. Overlay HUDs keep Stationary and ignore cycling.
static NSWindowCollectionBehavior panel_collection_behavior(bool is_overlay) {
    NSWindowCollectionBehavior cb = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                    NSWindowCollectionBehaviorFullScreenAuxiliary;
    if (is_overlay) {
        cb |= NSWindowCollectionBehaviorStationary |
              NSWindowCollectionBehaviorIgnoresCycle;
    }
    return cb;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void print_percentiles(const char *label, uint64_t *arr, uint32_t n) {
    if (n == 0) { printf("%s: 0 samples\n", label); return; }
    qsort(arr, n, sizeof(uint64_t), cmp_u64);
    uint64_t p50 = arr[(n * 50) / 100];
    uint64_t p99 = arr[(n * 99) / 100];
    uint64_t mn  = arr[0];
    uint64_t mx  = arr[n - 1];
    printf("%s: n=%u min=%llu us p50=%llu us p99=%llu us max=%llu us\n", label, n, mn, p50, p99, mx);
}

uint64_t blood_ui_open(uint64_t w, uint64_t h, const uint8_t *title, uint64_t title_len, uint64_t kind) {
    MacShell *s = calloc(1, sizeof(MacShell));
    if (!s) return 0;
    if (mach_timebase_info(&s->tb) != KERN_SUCCESS || s->tb.numer == 0 || s->tb.denom == 0) {
        s->tb.numer = 1;
        s->tb.denom = 1;
    }
    if (pthread_mutex_init(&s->mu, NULL) != 0) { free(s); return 0; }
    if (pthread_cond_init(&s->cv, NULL) != 0) { pthread_mutex_destroy(&s->mu); free(s); return 0; }
    bool start_hidden = (kind & UI_WINDOW_START_HIDDEN) != 0;
    bool headless_daemon = (kind & UI_WINDOW_HEADLESS_DAEMON) != 0;
    bool unified_toolbar = (kind & UI_WINDOW_UNIFIED_TOOLBAR) != 0;
    uint64_t base_kind = kind & UI_WINDOW_KIND_MASK;
    s->w_pt = w > 16384uLL ? 16384u : (uint32_t)w;
    s->h_pt = h > 16384uLL ? 16384u : (uint32_t)h;
    s->scale = (kind & UI_WINDOW_SCALE_1X) != 0 ? 1.0f : 2.0f;
    s->ui_scale = 1.0f;
    s->script_len = 240;
    s->is_overlay = base_kind == UI_WINDOW_OVERLAY_HUD;
    s->is_panel = base_kind == UI_WINDOW_FLOATING_PANEL || s->is_overlay;
    s->no_key = (kind & UI_WINDOW_NO_KEY) != 0 || s->is_overlay;
    s->ignores_mouse = (kind & UI_WINDOW_IGNORES_MOUSE) != 0;
    s->activating = (kind & UI_WINDOW_ACTIVATING) != 0 && !s->no_key;
    s->window_level = s->is_overlay ? UI_WINDOW_LEVEL_STATUS
                    : (s->is_panel ? UI_WINDOW_LEVEL_FLOATING : UI_WINDOW_LEVEL_NORMAL);
    s->dock_icon_visible = false;
    if (headless_daemon) {
        s->headless = true;
        s->custom_headless = true;
        s->headless_daemon = true;
    }

    // Inspect process CLI flags via _NSGetArgc/_NSGetArgv (supports --headless-render on headless macOS without waking displays).
    int argc = *_NSGetArgc();
    char **argv = *_NSGetArgv();
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--headless-render") == 0 && i + 1 < argc) {
            s->headless = true;
            s->png_path = argv[++i];
        } else if (strcmp(argv[i], "--headless-daemon") == 0) {
            s->headless = true;
            s->custom_headless = true;
            s->headless_daemon = true;
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            int n = atoi(argv[++i]);
            s->script_len = n < 16 ? 16 : (n > 100000 ? 100000 : n);
        }
    }

    uint64_t handle = alloc_shell_slot(s);
    if (handle == 0) {
        pthread_cond_destroy(&s->cv);
        pthread_mutex_destroy(&s->mu);
        free(s);
        return 0;
    }

    if (s->headless) {
        @autoreleasepool {
            bool init_vis = !start_hidden && !atomic_load_explicit(&g_quit_requested, memory_order_acquire);
            atomic_store_explicit(&s->visible, init_vis, memory_order_release);
            s->metal = ui_metal_create(NULL, s->w_pt, s->h_pt, s->scale, true);
            if (!s->metal) {
                (void)release_shell_slot(handle);
                pthread_cond_destroy(&s->cv);
                pthread_mutex_destroy(&s->mu);
                free(s);
                return 0;
            }
            s->a11y = ui_mac_a11y_create(NULL, on_a11y_action, s);
            ui_metal_set_shader_ready_cb(s->metal, on_shader_ready, s);
            install_quit_signals(s);
            return handle;
        }
    }

    @autoreleasepool {
        NSString *tstr = title && title_len > 0
            ? [[NSString alloc] initWithBytes:title length:(NSUInteger)title_len encoding:NSUTF8StringEncoding]
            : nil;
        // A title that is not UTF-8 still names the window: the process's own name stands in.
        if (!tstr || tstr.length == 0) tstr = [[NSProcessInfo processInfo] processName];
        ensure_app_initialized(tstr);
        s->launch_prev_pid = g_launch_prev_pid;

        UiWinDelegate *del = [[UiWinDelegate alloc] init];
        del.shellHandle = handle;
        s->delegate = del;

        NSRect rect = NSMakeRect(0, 0, (CGFloat)w, (CGFloat)h);
        NSWindow *win;
        if (s->is_panel) {
            // Floats above other apps on every Space (full-screen ones too), stays put while
            // another app is active, and takes key without activating unless UI_WINDOW_ACTIVATING
            // or UI_WINDOW_NO_KEY / OverlayHud is set.
            NSWindowStyleMask mask = NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel |
                                     NSWindowStyleMaskFullSizeContentView;
            if (s->activating) mask &= ~NSWindowStyleMaskNonactivatingPanel;
            UiPanel *panel = [[UiPanel alloc] initWithContentRect:rect styleMask:mask backing:NSBackingStoreBuffered defer:NO];
            panel.floatingPanel = YES;
            panel.allowsKey = !s->no_key;
            panel.level = NSFloatingWindowLevel;
            panel.hidesOnDeactivate = NO;
            panel.collectionBehavior = panel_collection_behavior(s->is_overlay);
            if (s->is_overlay) {
                panel.level = NSStatusWindowLevel;
                panel.canHide = NO;
                panel.hasShadow = NO;
                panel.animationBehavior = NSWindowAnimationBehaviorNone;
            }
            win = panel;
        } else {
            NSWindowStyleMask mask = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                     NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable |
                                     NSWindowStyleMaskFullSizeContentView;
            win = [[NSWindow alloc] initWithContentRect:rect styleMask:mask backing:NSBackingStoreBuffered defer:NO];
            win.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
            win.titlebarAppearsTransparent = YES;
            win.titleVisibility = NSWindowTitleHidden;
            if (unified_toolbar) {
                NSToolbar *toolbar = [[NSToolbar alloc] initWithIdentifier:@"blood.unified"];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                toolbar.showsBaselineSeparator = NO;
#pragma clang diagnostic pop
                toolbar.displayMode = NSToolbarDisplayModeIconOnly;
                if (@available(macOS 11.0, *)) {
                    win.toolbarStyle = NSWindowToolbarStyleUnified;
                }
                win.toolbar = toolbar;
                [win setContentSize:rect.size];
            }
        }
        // Enable mouse-moved hover events for both standard windows and floating panels.
        win.acceptsMouseMovedEvents = YES;
        // ARC owns the window through s->window; a close that also released it would free it twice.
        win.releasedWhenClosed = NO;
        win.title = tstr;
        if (s->is_panel) {
            // Borderless floating panels and overlay HUDs stay clear so rounded pills clip cleanly.
            win.opaque = NO;
            win.backgroundColor = [NSColor clearColor];
        } else {
            // Standard titled windows keep default opaque window backing so NSThemeFrame preserves
            // its native frame rim and shadow; behind-window vibrancy still punches through.
            win.opaque = YES;
            win.backgroundColor = [NSColor windowBackgroundColor];
        }
        win.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
        win.ignoresMouseEvents = s->ignores_mouse ? YES : NO;
        win.delegate = del;
        [win center];

        NSView *root = [[NSView alloc] initWithFrame:rect];
        root.wantsLayer = YES;
        win.contentView = root;

        // Real NSVisualEffectView behind the leading sidebar_w points the host presents with
        // (hidden until a present asks for one).
        NSVisualEffectView *vev = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, 0.0, (CGFloat)h)];
        vev.hidden = YES;
        vev.material = NSVisualEffectMaterialSidebar;
        vev.blendingMode = NSVisualEffectBlendingModeBehindWindow;
        vev.state = NSVisualEffectStateFollowsWindowActiveState;
        vev.appearance = [NSAppearance appearanceNamed:NSAppearanceNameVibrantDark];
        vev.autoresizingMask = NSViewHeightSizable;
        [root addSubview:vev];

        // Strictly opaque backing behind non-overlay content panes, so the desktop cannot bleed
        // through; OverlayHud windows stay transparent so rounded Metal pills clip cleanly.
        NSView *cbg = nil;
        if (!s->is_overlay) {
            cbg = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, (CGFloat)w, (CGFloat)h)];
            cbg.wantsLayer = YES;
            cbg.layer.opaque = YES;
            set_content_bg_color(cbg, false);
            cbg.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            [root addSubview:cbg];
        }

        // Transparent CAMetalLayer view above the sidebar vibrancy + opaque content backing.
        // Set layerContentsPlacement before wantsLayer so AppKit initializes CAMetalLayer's
        // contentsGravity to top-left instead of kCAGravityResize (preventing frame stretch).
        UiMetalView *mv = [[UiMetalView alloc] initWithFrame:rect];
        mv.shellHandle = handle;
        mv.layerContentsPlacement = NSViewLayerContentsPlacementTopLeft;
        mv.layerContentsRedrawPolicy = NSViewLayerContentsRedrawDuringViewResize;
        mv.wantsLayer = YES;
        mv.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [root addSubview:mv];

        s->window = win;
        s->vibrancy = vev;
        s->content_bg = cbg;
        s->metal_view = mv;
        s->scale = (float)win.backingScaleFactor;
        if (s->scale < 1.0f) s->scale = 2.0f;
        s->metal = ui_metal_create((__bridge void *)mv.layer, s->w_pt, s->h_pt, s->scale, false);
        if (!s->metal) {
            // No GPU pipeline means no frame can ever be drawn: put the window back and answer
            // failure, rather than hand the host a shell whose every present returns 0.
            detach_appkit(s);
            (void)release_shell_slot(handle);
            pthread_cond_destroy(&s->cv);
            pthread_mutex_destroy(&s->mu);
            free(s);
            return 0;
        }

        s->a11y = ui_mac_a11y_create((__bridge void *)mv, on_a11y_action, s);
        ui_metal_set_icon_ready_cb(s->metal, on_icon_ready, s);
        ui_metal_set_shader_ready_cb(s->metal, on_shader_ready, s);

        if (@available(macOS 14.0, *)) {
            if ([win respondsToSelector:@selector(displayLinkWithTarget:selector:)]) {
                CADisplayLink *dl = [win displayLinkWithTarget:del selector:@selector(onDisplayLink:)];
                if (dl) {
                    dl.paused = YES;
                    // 120 Hz on a ProMotion display: 80 as the floor keeps a slow frame from settling the
                    // whole window into 60, and 120 as the ceiling and the preferred rate.
                    if ([dl respondsToSelector:@selector(setPreferredFrameRateRange:)]) {
                        dl.preferredFrameRateRange = CAFrameRateRangeMake(80.0f, 120.0f, 120.0f);
                    }
                    [dl addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
                    s->display_link = dl;
                }
            }
        }
        install_focus_watch(s);
    }
    install_quit_signals(s);
    if (!start_hidden) blood_ui_set_visible(handle, 1);
    return handle;
}

#define UI_HIDE_TRIM_DELAY_NS  (5LL * (int64_t)NSEC_PER_SEC)
#define UI_HIDE_TRIM_LEEWAY_NS (500ULL * NSEC_PER_MSEC)

static void cancel_hide_trim(MacShell *s) {
    if (!s) return;
    s->hide_trim_gen++;
    if (s->hide_trim_timer) {
        dispatch_source_cancel(s->hide_trim_timer);
        s->hide_trim_timer = nil;
    }
}

static void schedule_hide_trim_ns(MacShell *s, int64_t delay_ns, bool allow_retry) {
    if (!s) return;
    cancel_hide_trim(s);
    if (s->headless || !s->metal || !s->window) return;
    if (atomic_load_explicit(&s->visible, memory_order_acquire)) return;
    uint64_t host = s->handle;
    uint64_t gen = s->hide_trim_gen;
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    if (!timer) return;
    uint64_t leeway = delay_ns >= (int64_t)NSEC_PER_SEC ? UI_HIDE_TRIM_LEEWAY_NS : 0uLL;
    dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, delay_ns), DISPATCH_TIME_FOREVER, leeway);
    dispatch_source_set_event_handler(timer, ^{
        @autoreleasepool {
            BORROW_SHELL(cur, host);
            if (!cur || cur->hide_trim_gen != gen) return;
            cancel_hide_trim(cur);
            if (cur->headless || !cur->metal || !cur->window) return;
            if (atomic_load_explicit(&cur->visible, memory_order_acquire) || cur->window.isVisible) return;
            if (!ui_metal_trim(cur->metal) && allow_retry) {
                schedule_hide_trim_ns(cur, delay_ns, false);
            }
        }
    });
    s->hide_trim_timer = timer;
    dispatch_resume(timer);
}

uint64_t blood_ui_set_visible(uint64_t host, uint64_t visible) {
    // Before the first show (if blood_ui_poll has not run yet), peek once without dequeuing so a
    // launch-queued kAEQuitApplication is delivered before the window is ever ordered front.
    if (visible != 0 && g_app_inited && !tl_live_poll.in_appkit_send && [NSThread isMainThread] &&
        !atomic_load_explicit(&g_quit_requested, memory_order_acquire) &&
        !atomic_load_explicit(&g_launch_ae_checked, memory_order_acquire)) {
        bool should_peek = false;
        {
            BORROW_SHELL(peek_s, host);
            if (!peek_s) return 0;
            should_peek = !peek_s->headless && peek_s->window != nil;
        }
        if (should_peek && !atomic_exchange_explicit(&g_launch_ae_checked, true, memory_order_acq_rel)) {
            @autoreleasepool {
                (void)[NSApp nextEventMatchingMask:NSEventMaskAny
                                         untilDate:[NSDate distantPast]
                                            inMode:NSDefaultRunLoopMode
                                           dequeue:NO];
            }
        }
    }
    BORROW_SHELL(s, host);
    if (!s) return 0;
    if (visible != 0 && atomic_load_explicit(&g_quit_requested, memory_order_acquire)) return 1;
    bool was_visible = atomic_exchange_explicit(&s->visible, visible != 0, memory_order_acq_rel);
    if (visible != 0) cancel_hide_trim(s);
    if (s->headless || !s->window) return 1;
    @autoreleasepool {
        if (!visible) {
            s->icon_ready_while_hidden = false;
            s->drag_hovering = false;
            s->shown_over_pid = 0;
            remove_global_mouse_mon(s);
            set_display_link_active(s, false);
            [s->window orderOut:nil];
            if (s->panel_resizable) {
                (void)apply_panel_resizable(s, false, s->panel_base_w_pt, s->panel_base_h_pt, NSZeroRect);
            }
            // Hiding a key panel while this app is active hands focus back to the app the user
            // came from; a non-activating panel that never activated it needs no more than orderOut.
            if (was_visible && s->is_panel && !s->no_key && NSApp.isActive) {
                [NSApp hide:nil];
            }
            schedule_hide_trim_ns(s, UI_HIDE_TRIM_DELAY_NS, true);
        } else if (s->no_key) {
            [s->window orderFrontRegardless];
        } else if (s->is_panel && !s->activating) {
            focus_nonactivating_panel(s);
        } else {
            focus_window(s);
        }
        if (visible) {
            install_global_mouse_mon(s);
            [s->frost_view applyBlurRadius];
        }
        if (visible && !was_visible && s->icon_ready_while_hidden) {
            s->icon_ready_while_hidden = false;
            inbox_push(s, (HostEvent){ .kind = 1u, .mods = 0, .a = 0, .b = 0, .t_ns = shell_now_ns(s) });
            post_wakeup_event();
        }
        if (visible && !s->no_key && s->metal_view) [s->window makeFirstResponder:s->metal_view];
    }
    return 1;
}

static void apply_window_level(MacShell *s, uint64_t level) {
    s->window_level = (uint32_t)level;
    if (s->headless || !s->window) return;
    s->window.level = ns_window_level(level);
    if (s->is_panel && !s->is_overlay) {
        if (level == UI_WINDOW_LEVEL_NORMAL) {
            if (!s->has_saved_panel_behavior) {
                s->saved_panel_behavior = s->window.collectionBehavior;
                s->has_saved_panel_behavior = true;
            }
            // Replace wholesale: AppKit throws NSInternalInconsistencyException if
            // Managed or ParticipatesInCycle is combined with Stationary, Transient or IgnoresCycle.
            s->window.collectionBehavior = NSWindowCollectionBehaviorManaged |
                                           NSWindowCollectionBehaviorParticipatesInCycle;
        } else if (s->has_saved_panel_behavior) {
            s->window.collectionBehavior = s->saved_panel_behavior;
            s->has_saved_panel_behavior = false;
        }
    }
}

uint64_t blood_ui_set_window_level(uint64_t host, uint64_t level) {
    BORROW_SHELL(s, host);
    if (!s || level > UI_WINDOW_LEVEL_SCREEN_SAVER) return 0;
    @autoreleasepool {
        apply_window_level(s, level);
    }
    return 1;
}

#ifdef UI_METAL_TEST
// Exercise normal-level panel collectionBehavior swapping and restoration on deferred,
// never-ordered windows so AppKit validates every flag transition without raising UI.
bool ui_shell_test_panel_level_behavior(void) {
    @autoreleasepool {
        if (!NSApp) {
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        }
        const NSWindowCollectionBehavior managed =
            NSWindowCollectionBehaviorManaged | NSWindowCollectionBehaviorParticipatesInCycle;
        const NSWindowCollectionBehavior forbidden =
            NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorTransient |
            NSWindowCollectionBehaviorStationary | NSWindowCollectionBehaviorIgnoresCycle;
        const NSWindowStyleMask pmask = NSWindowStyleMaskBorderless |
            NSWindowStyleMaskNonactivatingPanel | NSWindowStyleMaskFullSizeContentView;
        NSRect r = NSMakeRect(0, 0, 240, 160);
        @try {
            // Non-overlay panel starts with CanJoinAllSpaces | FullScreenAuxiliary and no Stationary.
            UiPanel *panel = [[UiPanel alloc] initWithContentRect:r styleMask:pmask
                                                          backing:NSBackingStoreBuffered defer:YES];
            panel.releasedWhenClosed = NO;
            panel.floatingPanel = YES;
            panel.hidesOnDeactivate = NO;
            panel.level = NSFloatingWindowLevel;
            const NSWindowCollectionBehavior base_panel =
                NSWindowCollectionBehaviorCanJoinAllSpaces |
                NSWindowCollectionBehaviorFullScreenAuxiliary;
            panel.collectionBehavior = panel_collection_behavior(false);
            if (panel.collectionBehavior != base_panel ||
                (panel.collectionBehavior & NSWindowCollectionBehaviorStationary) != 0) {
                return false;
            }
            // Raising to status level must not alter collectionBehavior.
            panel.level = NSStatusWindowLevel;
            if (panel.collectionBehavior != base_panel) {
                return false;
            }

            // Launcher panel adds IgnoresCycle on attach and still omits Stationary.
            const NSWindowCollectionBehavior launcher =
                base_panel | NSWindowCollectionBehaviorIgnoresCycle;
            panel.collectionBehavior |= NSWindowCollectionBehaviorIgnoresCycle;
            if (panel.collectionBehavior != launcher ||
                (panel.collectionBehavior & NSWindowCollectionBehaviorStationary) != 0) {
                return false;
            }
            MacShell s = {0};
            s.is_panel = true;
            s.window = panel;
            s.window_level = UI_WINDOW_LEVEL_STATUS;

            apply_window_level(&s, UI_WINDOW_LEVEL_NORMAL);
            if (panel.level != NSNormalWindowLevel || panel.collectionBehavior != managed ||
                (panel.collectionBehavior & forbidden) != 0 || !s.has_saved_panel_behavior) {
                return false;
            }
            // Repeated NORMAL calls must keep the original saved launcher flags.
            apply_window_level(&s, UI_WINDOW_LEVEL_NORMAL);
            if (panel.collectionBehavior != managed || s.saved_panel_behavior != launcher) {
                return false;
            }
            apply_window_level(&s, UI_WINDOW_LEVEL_STATUS);
            if (panel.level != NSStatusWindowLevel || panel.collectionBehavior != launcher ||
                (panel.collectionBehavior & (NSWindowCollectionBehaviorStationary | managed)) != 0 ||
                s.has_saved_panel_behavior) {
                return false;
            }

            // Plain non-overlay panel also round-trips NORMAL -> FLOATING without Stationary.
            panel.collectionBehavior = panel_collection_behavior(false);
            apply_window_level(&s, UI_WINDOW_LEVEL_NORMAL);
            apply_window_level(&s, UI_WINDOW_LEVEL_FLOATING);
            if (panel.level != NSFloatingWindowLevel || panel.collectionBehavior != base_panel ||
                (panel.collectionBehavior & (NSWindowCollectionBehaviorStationary | managed)) != 0 ||
                s.has_saved_panel_behavior) {
                return false;
            }

            // Transient panel also swaps cleanly without throwing and restores on FLOATING.
            const NSWindowCollectionBehavior transient =
                NSWindowCollectionBehaviorCanJoinAllSpaces |
                NSWindowCollectionBehaviorTransient |
                NSWindowCollectionBehaviorIgnoresCycle;
            panel.collectionBehavior = transient;
            apply_window_level(&s, UI_WINDOW_LEVEL_NORMAL);
            if (panel.collectionBehavior != managed || (panel.collectionBehavior & forbidden) != 0) {
                return false;
            }
            apply_window_level(&s, UI_WINDOW_LEVEL_FLOATING);
            if (panel.level != NSFloatingWindowLevel || panel.collectionBehavior != transient ||
                s.has_saved_panel_behavior) {
                return false;
            }

            // Overlay HUD panels keep Stationary | IgnoresCycle and stay untouched across level changes.
            const NSWindowCollectionBehavior overlay =
                base_panel | NSWindowCollectionBehaviorStationary |
                NSWindowCollectionBehaviorIgnoresCycle;
            MacShell ov = {0};
            ov.is_panel = true;
            ov.is_overlay = true;
            ov.window = panel;
            panel.collectionBehavior = panel_collection_behavior(true);
            if (panel.collectionBehavior != overlay) {
                return false;
            }
            apply_window_level(&ov, UI_WINDOW_LEVEL_NORMAL);
            if (panel.level != NSNormalWindowLevel || panel.collectionBehavior != overlay ||
                ov.has_saved_panel_behavior) {
                return false;
            }

            // Standard windows keep their collectionBehavior untouched.
            NSWindow *win = [[NSWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskTitled
                                                          backing:NSBackingStoreBuffered defer:YES];
            win.releasedWhenClosed = NO;
            win.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
            NSWindowCollectionBehavior std_cb = win.collectionBehavior;
            MacShell sw = {0};
            sw.window = win;
            apply_window_level(&sw, UI_WINDOW_LEVEL_NORMAL);
            apply_window_level(&sw, UI_WINDOW_LEVEL_FLOATING);
            if (win.level != NSFloatingWindowLevel || win.collectionBehavior != std_cb ||
                sw.has_saved_panel_behavior) {
                return false;
            }
        } @catch (NSException *ex) {
            (void)ex;
            return false;
        }
        return true;
    }
}
#endif

// The HostEvent key code of a named key (libs/ui/mac_shell.blood's mac_key reads the same table):
// Tab 9, Enter 13, Escape 27, Backspace 127, Space 32, and the arrows as AppKit's function-key
// characters 0xF700..0xF703; 0 for any other key, which arrives as the character it types.
static int32_t named_key_code(unsigned short kc) {
    switch (kc) {
        case 48: return 9;
        case 36: case 76: return 13;
        case 53: return 27;
        case 51: return 127;
        case 49: return 32;
        case 126: return 0xF700;
        case 125: return 0xF701;
        case 123: return 0xF702;
        case 124: return 0xF703;
        case 117: return 0xF728;
        case 115: return 0xF729;
        case 119: return 0xF72B;
        case 116: return 0xF72C;
        case 121: return 0xF72D;
        case 122: return 0xF704;
        case 120: return 0xF705;
        case 99: return 0xF706;
        case 118: return 0xF707;
        case 96: return 0xF708;
        case 97: return 0xF709;
        case 98: return 0xF70A;
        case 100: return 0xF70B;
        case 101: return 0xF70C;
        case 109: return 0xF70D;
        case 103: return 0xF70E;
        case 111: return 0xF70F;
        case 105: return 0xF710;
        case 107: return 0xF711;
        case 113: return 0xF712;
        case 106: return 0xF713;
        case 64: return 0xF714;
        case 79: return 0xF715;
        case 80: return 0xF716;
        case 90: return 0xF717;
        default: return 0;
    }
}

// The first Unicode scalar of `str`, joining a UTF-16 surrogate pair; 0 for none.
static uint32_t first_scalar(NSString *str) {
    if (!str || str.length == 0) return 0;
    unichar hi = [str characterAtIndex:0];
    if (hi >= 0xD800 && hi <= 0xDBFF && str.length > 1) {
        unichar lo = [str characterAtIndex:1];
        if (lo >= 0xDC00 && lo <= 0xDFFF) return 0x10000u + (((uint32_t)hi - 0xD800u) << 10) + ((uint32_t)lo - 0xDC00u);
    }
    if (hi >= 0xD800 && hi <= 0xDFFF) return 0;
    return hi;
}

// One generic headless input script, so a window proves itself with no screen: a move to the
// centre, Tab, Space, Right, Down, a typed 'a' and Ctrl+Cmd+F, then 120 Hz ticks until
// script_len events have run, and a quit.
static uint64_t headless_next_event(MacShell *s, HostEvent *ev_buf) {
    HostEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.t_ns = 1000000000uLL + (uint64_t)s->script_step * 8333333uLL;
    int step = s->script_step++;
    switch (step) {
        case 0: ev.kind = 3u; ev.a = (int32_t)(s->w_pt * 8u); ev.b = (int32_t)(s->h_pt * 8u); break;
        case 1: ev.kind = 7u; ev.a = 9; break;
        case 2: ev.kind = 7u; ev.a = 32; break;
        case 3: ev.kind = 7u; ev.a = 0xF703; break;
        case 4: ev.kind = 7u; ev.a = 0xF701; break;
        case 5: ev.kind = 8u; ev.b = 'a'; break;
        case 6: ev.kind = 7u; ev.mods = 1u | 8u; ev.a = 'f'; break;
        case 7: ev.kind = 1u;
            // The first registered hotkey fires once, as Carbon would deliver it.
            for (int i = 0; i < MAX_HOTKEYS; i++) {
                if (s->hotkeys[i].used) { ev.kind = UI_EV_HOTKEY; ev.a = (int32_t)s->hotkeys[i].id; break; }
            }
            break;
        default: ev.kind = step < s->script_len ? 1u : 10u; break;
    }
    ev_buf[0] = ev;
    return 1;
}

uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    BORROW_SHELL(s, host);
    if (!s) return 0;
    HostEvent ev = { .kind = (uint32_t)kind, .mods = (uint32_t)mods, .a = (int32_t)a, .b = (int32_t)b, .t_ns = shell_now_ns(s) };
    pthread_mutex_lock(&s->mu);
    s->custom_headless = true;
    bool ok = inbox_push_locked(s, ev);
    pthread_mutex_unlock(&s->mu);
    if (ok && !s->headless) post_wakeup_event();
    return ok ? 1u : 0u;
}

static uint64_t poll_headless_shell(
    uint64_t host, MacShell *s, uint64_t wait_ms,
    HostEvent *ev_buf, uint64_t ev_cap,
    UiLiveEventFn on_live, uint64_t ctx
) {
    pthread_mutex_lock(&s->mu);
    if (!s->custom_headless) {
        pthread_mutex_unlock(&s->mu);
        uint64_t n = headless_next_event(s, ev_buf);
        end_shell_borrow(s);
        return n;
    }
    if (!s->closing && s->inbox_head == s->inbox_tail && wait_ms > 0) {
        uint64_t cap_ms = wait_ms > 2000u ? 2000u : wait_ms;
        struct timespec rel = { .tv_sec = (time_t)(cap_ms / 1000u), .tv_nsec = (long)((cap_ms % 1000u) * 1000000u) };
        (void)pthread_cond_timedwait_relative_np(&s->cv, &s->mu, &rel);
    }
    if (!on_live) {
        uint64_t written = 0;
        while (s->inbox_head != s->inbox_tail && written < ev_cap) {
            ev_buf[written++] = s->inbox[s->inbox_head];
            s->inbox_head = (s->inbox_head + 1u) % INBOX_CAP;
        }
        pthread_mutex_unlock(&s->mu);
        end_shell_borrow(s);
        return written;
    }
    uint32_t remaining = (s->inbox_tail + INBOX_CAP - s->inbox_head) % INBOX_CAP;
    pthread_mutex_unlock(&s->mu);
    end_shell_borrow(s);

    uint64_t written = 0;
    while (remaining > 0u) {
        HostEvent ev = { 0 };
        bool have_ev = false;
        {
            BORROW_SHELL(cur, host);
            if (!cur) break;
            pthread_mutex_lock(&cur->mu);
            if (cur->inbox_head != cur->inbox_tail) {
                HostEvent peek = cur->inbox[cur->inbox_head];
                if (peek.kind != 2u && written >= ev_cap) {
                    pthread_mutex_unlock(&cur->mu);
                    break;
                }
                ev = peek;
                cur->inbox_head = (cur->inbox_head + 1u) % INBOX_CAP;
                have_ev = true;
            }
            pthread_mutex_unlock(&cur->mu);
            if (have_ev && ev.kind == 2u) {
                float rw = (float)ev.a / 16.0f;
                float rh = (float)ev.b / 16.0f;
                if (rw < 10.0f) rw = 10.0f;
                if (rh < 10.0f) rh = 10.0f;
                if (cur->min_w_pt > rw) rw = cur->min_w_pt;
                if (cur->min_h_pt > rh) rh = cur->min_h_pt;
                if (rw > 16384.0f) rw = 16384.0f;
                if (rh > 16384.0f) rh = 16384.0f;
                cur->w_pt = (uint32_t)lroundf(rw);
                cur->h_pt = (uint32_t)lroundf(rh);
                float ui_sc = cur->ui_scale > 0.0f ? cur->ui_scale : 1.0f;
                if (cur->metal) ui_metal_resize(cur->metal, cur->w_pt, cur->h_pt, cur->scale * ui_sc);
                ev.a = (int32_t)lroundf(rw * 16.0f);
                ev.b = (int32_t)lroundf(rh * 16.0f);
            }
        }
        if (!have_ev) break;
        remaining--;
        if (ev.kind == 2u) {
            LivePollScope prev = tl_live_poll;
            tl_live_poll = (LivePollScope){ .fn = on_live, .ctx = ctx, .active = true, .in_appkit_send = false, .in_callback = true };
            uint64_t handled = on_live(host, &ev, ctx);
            tl_live_poll = prev;
            if (handled != 0u) continue;
            if (written >= ev_cap) {
                BORROW_SHELL(cur, host);
                if (cur) inbox_push(cur, ev);
                break;
            }
        }
        ev_buf[written++] = ev;
    }
    return written;
}

static bool shell_has_sibling_above_metal(const MacShell *s) {
    if (!s || s->headless || !s->window || !s->metal_view) return false;
    NSArray<NSView *> *subs = s->window.contentView.subviews;
    NSUInteger metal_ix = [subs indexOfObjectIdenticalTo:s->metal_view];
    if (metal_ix == NSNotFound) return false;
    for (NSUInteger i = metal_ix + 1; i < subs.count; i++) {
        NSView *sub = subs[i];
        if (sub == s->overlay_metal_view || sub.isHidden) continue;
        return true;
    }
    return false;
}

static bool hosted_sibling_for_view(const MacShell *s, NSView *v) {
    if (!s || !v || s->headless || !s->window || !s->metal_view) return false;
    NSArray<NSView *> *subs = s->window.contentView.subviews;
    NSUInteger metal_ix = [subs indexOfObjectIdenticalTo:s->metal_view];
    if (metal_ix == NSNotFound) return false;
    for (NSUInteger i = metal_ix + 1; i < subs.count; i++) {
        NSView *sub = subs[i];
        if (sub == s->overlay_metal_view || sub.isHidden) continue;
        if (v == sub || [v isDescendantOf:sub]) return true;
    }
    return false;
}

// Hit-tests window-coordinate `win_pt` starting from the theme frame (so window chrome such as
// traffic lights stays outside overlay_metal_view) while passing coordinates in `root`'s superview.
static NSView *shell_hit_view(const MacShell *s, NSPoint win_pt) {
    if (!s || !s->window) return nil;
    NSView *cv = s->window.contentView;
    if (!cv) return nil;
    NSView *root = cv.superview ? cv.superview : cv;
    NSPoint local_pt = root.superview ? [root.superview convertPoint:win_pt fromView:nil] : win_pt;
    return [root hitTest:local_pt];
}

// Fallback target for windowless polled NSEvents (e.window == nil): modifier
// edges and in-bounds mouse-moved events (whose locationInWindow is in screen
// coordinates) route to the key window so non-activating panels do not drop them.
static MacShell *borrow_shell_for_windowless_event(NSEvent *e, NSWindow *key_win, uint64_t *handle_out) {
    if (handle_out) *handle_out = 0uLL;
    if (!e || e.window != nil) return NULL;
    NSEventType t = e.type;
    if (t != NSEventTypeFlagsChanged && t != NSEventTypeMouseMoved) return NULL;
    MacShell *dst = borrow_shell_for_nswindow(key_win, handle_out);
    if (dst && t == NSEventTypeMouseMoved) {
        bool inside = dst->window && !dst->ignores_mouse &&
                      atomic_load_explicit(&dst->visible, memory_order_acquire) &&
                      NSPointInRect(e.locationInWindow, dst->window.frame);
        if (!inside) {
            end_shell_borrow(dst);
            dst = NULL;
            if (handle_out) *handle_out = 0uLL;
        }
    }
    return dst;
}

// Routes a MouseMoved or LeftMouseDragged event for `dst` and returns true when
// the caller must forward `e` to [NSApp sendEvent:e] after dropping its borrow.
static bool shell_handle_pointer_move(MacShell *dst, NSEvent *e, uint64_t ts) {
    NSEventType t = e.type;
    if (t == NSEventTypeMouseMoved) {
        dst->left_drag_owner = 0u;
        dst->resize_edges = 0u;
    } else if (t == NSEventTypeLeftMouseDragged && dst->left_drag_owner == 3u && dst->resize_edges != 0u) {
        panel_step_resize_drag(dst, [NSEvent mouseLocation], NSZeroRect);
        [panel_resize_cursor(dst->resize_edges) set];
        return false;
    }
    bool has_sibling = shell_has_sibling_above_metal(dst);
    bool overlay_active = dst->overlay_metal_view && !dst->overlay_metal_view.isHidden;
    NSPoint win_pt = shell_event_window_point(dst, e);
    bool send_to_sibling = false;
    if (t == NSEventTypeLeftMouseDragged && dst->left_drag_owner != 0u) {
        // Route drags by the owner latched at LeftMouseDown so drags crossing the
        // Blood / hosted-NSView boundary never stall or get hijacked mid-gesture.
        send_to_sibling = (dst->left_drag_owner == 2u) && has_sibling && !overlay_active;
    } else {
        send_to_sibling = !overlay_active && has_sibling && hosted_sibling_for_view(dst, shell_hit_view(dst, win_pt));
    }
    if (send_to_sibling) return true;
    if (dst->metal_view && !(t == NSEventTypeLeftMouseDragged && dst->left_drag_owner == 2u)) {
        shell_push_pointer_move(dst, win_pt, ts);
    }
    // Forward MouseMoved to AppKit (unless an active Blood overlay occludes a
    // hosted sibling) so its tracking-area manager keeps interior tracking
    // areas and cursor rects (such as the text-field I-beam) updated.
    return t == NSEventTypeMouseMoved && !overlay_active;
}

#ifdef UI_METAL_TEST
@interface UiTestMouseEvent : NSEvent
@property (nonatomic, assign) NSEventType testType;
@property (nonatomic, assign) NSPoint testLocation;
@property (nonatomic, weak) NSWindow *testWindow;
@end

@implementation UiTestMouseEvent
- (NSEventType)type { return self.testType; }
- (NSPoint)locationInWindow { return self.testLocation; }
- (NSWindow *)window { return self.testWindow; }
@end

static uint32_t test_drain_inbox(MacShell *s, HostEvent *out, uint32_t cap) {
    uint32_t n = 0;
    pthread_mutex_lock(&s->mu);
    while (s->inbox_head != s->inbox_tail && n < cap) {
        out[n++] = s->inbox[s->inbox_head];
        s->inbox_head = (s->inbox_head + 1u) % INBOX_CAP;
    }
    pthread_mutex_unlock(&s->mu);
    return n;
}

// Exercise tracking-area stability and MouseMoved routing/forwarding on a
// deferred, never-ordered non-activating panel without raising UI.
bool ui_shell_test_mouse_moved_routing(void) {
    @autoreleasepool {
        if (!NSApp) {
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        }
        const NSWindowStyleMask pmask = NSWindowStyleMaskBorderless |
            NSWindowStyleMaskNonactivatingPanel | NSWindowStyleMaskFullSizeContentView;
        NSRect frame = NSMakeRect(100, 200, 400, 300);
        UiPanel *panel = [[UiPanel alloc] initWithContentRect:frame styleMask:pmask
                                                      backing:NSBackingStoreBuffered defer:YES];
        panel.releasedWhenClosed = NO;
        panel.acceptsMouseMovedEvents = YES;
        NSView *root = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
        panel.contentView = root;
        UiMetalView *mv = [[UiMetalView alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
        [root addSubview:mv];
        [panel makeFirstResponder:mv];

        MacShell s = {0};
        pthread_mutex_init(&s.mu, NULL);
        pthread_cond_init(&s.cv, NULL);
        s.is_panel = true;
        s.ui_scale = 1.0f;
        s.window = panel;
        s.metal_view = mv;
        atomic_store_explicit(&s.visible, true, memory_order_release);
        uint64_t handle = alloc_shell_slot(&s);
        if (handle == 0uLL) {
            pthread_cond_destroy(&s.cv);
            pthread_mutex_destroy(&s.mu);
            return false;
        }
        mv.shellHandle = handle;

        bool ok = true;
        HostEvent ev[8] = {0};

        // 1. updateTrackingAreas installs one NSTrackingInVisibleRect area and keeps it across calls.
        [mv updateTrackingAreas];
        NSArray<NSTrackingArea *> *tas1 = [mv.trackingAreas copy];
        NSTrackingArea *first_ta = tas1.count == 1 ? tas1[0] : nil;
        const NSTrackingAreaOptions want_opts = NSTrackingMouseEnteredAndExited |
            NSTrackingMouseMoved | NSTrackingActiveAlways | NSTrackingInVisibleRect;
        ok = ok && first_ta != nil && (first_ta.options & want_opts) == want_opts;
        [mv updateTrackingAreas];
        ok = ok && mv.trackingAreas.count == 1 && mv.trackingAreas[0] == first_ta;

        // 2. Window-targeted MouseMoved pushes flipped Q4 EV_MOVE, clears drag owner, and forwards to AppKit.
        s.left_drag_owner = 1u;
        UiTestMouseEvent *wm = [[UiTestMouseEvent alloc] init];
        wm.testType = NSEventTypeMouseMoved;
        wm.testWindow = panel;
        wm.testLocation = NSMakePoint(50, 220); // flipped y = 300 - 220 = 80
        bool fwd = shell_handle_pointer_move(&s, wm, 11u);
        uint32_t n = test_drain_inbox(&s, ev, 8);
        ok = ok && fwd && s.left_drag_owner == 0u && n == 1 &&
             ev[0].kind == 3u && ev[0].a == 50 * 16 && ev[0].b == 80 * 16;

        // 3. UI scale divides coordinates cleanly.
        s.ui_scale = 2.0f;
        fwd = shell_handle_pointer_move(&s, wm, 12u);
        n = test_drain_inbox(&s, ev, 8);
        ok = ok && fwd && n == 1 && ev[0].a == 25 * 16 && ev[0].b == 40 * 16;
        s.ui_scale = 1.0f;

        // 4. Windowless MouseMoved (screen coords) falls back to key window only when visible,
        //    interactive, and inside window.frame, and converts from screen coordinates.
        NSEvent *wl_in = [NSEvent mouseEventWithType:NSEventTypeMouseMoved
                                            location:NSMakePoint(160, 440) // win (60, 240) -> flipped (60, 60)
                                       modifierFlags:0 timestamp:1.0 windowNumber:0
                                             context:nil eventNumber:1 clickCount:0 pressure:0];
        NSEvent *wl_out = [NSEvent mouseEventWithType:NSEventTypeMouseMoved
                                             location:NSMakePoint(20, 20)
                                        modifierFlags:0 timestamp:1.0 windowNumber:0
                                              context:nil eventNumber:2 clickCount:0 pressure:0];
        uint64_t got_h = 0uLL;
        MacShell *got = borrow_shell_for_windowless_event(wl_in, panel, &got_h);
        ok = ok && got == &s && got_h == handle;
        if (got) {
            fwd = shell_handle_pointer_move(got, wl_in, 13u);
            end_shell_borrow(got);
            ok = ok && fwd;
        }
        // Forwarding into AppKit's responder chain invokes -[UiMetalView mouseMoved:] and coalesces.
        bool prev_send = tl_live_poll.in_appkit_send;
        tl_live_poll.in_appkit_send = true;
        [panel sendEvent:wl_in];
        tl_live_poll.in_appkit_send = prev_send;
        n = test_drain_inbox(&s, ev, 8);
        ok = ok && n == 1 && ev[0].kind == 3u && ev[0].a == 60 * 16 && ev[0].b == 60 * 16;

        ok = ok && borrow_shell_for_windowless_event(wl_out, panel, &got_h) == NULL && got_h == 0uLL;
        s.ignores_mouse = true;
        ok = ok && borrow_shell_for_windowless_event(wl_in, panel, &got_h) == NULL;
        s.ignores_mouse = false;
        atomic_store_explicit(&s.visible, false, memory_order_release);
        ok = ok && borrow_shell_for_windowless_event(wl_in, panel, &got_h) == NULL;
        atomic_store_explicit(&s.visible, true, memory_order_release);

        // 5. Direct mouseEntered: and mouseMoved: (e.g. AppKit-routed / nested loop) push EV_MOVE,
        //    and ignore out-of-bounds or active-drag events.
        tl_live_poll.in_appkit_send = true;
        [mv mouseEntered:wl_in];
        n = test_drain_inbox(&s, ev, 8);
        ok = ok && n == 1 && ev[0].kind == 3u && ev[0].a == 60 * 16 && ev[0].b == 60 * 16;
        [mv mouseMoved:wl_out];
        s.left_drag_owner = 1u;
        [mv mouseMoved:wl_in];
        s.left_drag_owner = 0u;
        ok = ok && test_drain_inbox(&s, ev, 8) == 0;
        tl_live_poll.in_appkit_send = prev_send;

        // 6. Blood-owned LeftMouseDragged still pushes EV_MOVE without forwarding to AppKit.
        s.left_drag_owner = 1u;
        UiTestMouseEvent *drag = [[UiTestMouseEvent alloc] init];
        drag.testType = NSEventTypeLeftMouseDragged;
        drag.testWindow = panel;
        drag.testLocation = NSMakePoint(70, 200); // flipped y = 100
        fwd = shell_handle_pointer_move(&s, drag, 14u);
        n = test_drain_inbox(&s, ev, 8);
        ok = ok && !fwd && n == 1 && ev[0].a == 70 * 16 && ev[0].b == 100 * 16;
        s.left_drag_owner = 0u;

        // 7. Hosted sibling above metal_view receives forwarded MouseMoved without pushing EV_MOVE
        //    (including via -[UiMetalView mouseMoved:]); an active overlay blocks forwarding.
        NSView *sib = [[NSView alloc] initWithFrame:NSMakeRect(200, 0, 200, 300)];
        [root addSubview:sib];
        UiTestMouseEvent *sm = [[UiTestMouseEvent alloc] init];
        sm.testType = NSEventTypeMouseMoved;
        sm.testWindow = panel;
        sm.testLocation = NSMakePoint(250, 150);
        fwd = shell_handle_pointer_move(&s, sm, 15u);
        tl_live_poll.in_appkit_send = true;
        [mv mouseMoved:sm];
        tl_live_poll.in_appkit_send = prev_send;
        ok = ok && fwd && test_drain_inbox(&s, ev, 8) == 0;

        UiOverlayMetalView *ov = [[UiOverlayMetalView alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
        [root addSubview:ov];
        s.overlay_metal_view = ov;
        fwd = shell_handle_pointer_move(&s, sm, 16u);
        n = test_drain_inbox(&s, ev, 8);
        ok = ok && !fwd && n == 1 && ev[0].a == 250 * 16 && ev[0].b == 150 * 16;

        mv.shellHandle = 0uLL;
        (void)release_shell_slot(handle);
        s.overlay_metal_view = nil;
        s.metal_view = nil;
        s.window = nil;
        pthread_cond_destroy(&s.cv);
        pthread_mutex_destroy(&s.mu);
        return ok;
    }
}
#endif

static uint64_t blood_ui_poll_impl(
    uint64_t host, uint64_t wait_ms, HostEvent *ev_buf, uint64_t ev_cap,
    UiLiveEventFn on_live, uint64_t ctx
) {
    if (!ev_buf || ev_cap == 0 || tl_live_poll.in_callback) return 0u;
    MacShell *s = borrow_shell(host);
    if (!s) return 0u;
    if (s->headless) {
        return poll_headless_shell(host, s, wait_ms, ev_buf, ev_cap, on_live, ctx);
    }

    // Check all live shell inboxes before blocking on NSApp; wait_ms == 0 is strictly non-blocking.
    bool has_pending = any_live_inbox_pending();
    // Release the slot borrow before pumping NSApp so modal callbacks can present or close
    // any shell cleanly without self-deadlocking release_shell_slot's in-flight drain.
    end_shell_borrow(s);
    s = NULL;

    LivePollScope prev_scope = tl_live_poll;
    tl_live_poll = (LivePollScope){
        .fn = on_live,
        .ctx = ctx,
        .active = (on_live != NULL),
        .in_appkit_send = false,
        .in_callback = false,
    };

    @autoreleasepool {
        NSDate *until = (has_pending || wait_ms == 0uLL)
            ? [NSDate distantPast]
            : [NSDate dateWithTimeIntervalSinceNow:(double)wait_ms / 1000.0];

        atomic_store_explicit(&g_launch_ae_checked, true, memory_order_release);
        NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:until inMode:NSDefaultRunLoopMode dequeue:YES];
        while (e) {
            NSEventType t = e.type;
            if (t != NSEventTypeApplicationDefined) {
                uint64_t dst_handle = 0uLL;
                MacShell *dst __attribute__((cleanup(shell_borrow_cleanup))) =
                    borrow_shell_for_nswindow(e.window, &dst_handle);
                if (!dst && e.window == nil) {
                    dst = borrow_shell_for_windowless_event(e, [NSApp keyWindow], &dst_handle);
                }
                if (!dst) {
                    tl_live_poll.in_appkit_send = true;
                    [NSApp sendEvent:e];
                    tl_live_poll.in_appkit_send = false;
                } else {
                    uint64_t ts = shell_now_ns(dst);
                    double inv_ui = (dst->ui_scale > 0.0f) ? (1.0 / (double)dst->ui_scale) : 1.0;
                    bool has_sibling = shell_has_sibling_above_metal(dst);
                    bool overlay_active = dst->overlay_metal_view && !dst->overlay_metal_view.isHidden;
                    if (t == NSEventTypeMouseMoved || t == NSEventTypeLeftMouseDragged) {
                        if (shell_handle_pointer_move(dst, e, ts)) {
                            end_shell_borrow(dst);
                            dst = NULL;
                            tl_live_poll.in_appkit_send = true;
                            [NSApp sendEvent:e];
                            tl_live_poll.in_appkit_send = false;
                        }
                    } else if (t == NSEventTypeLeftMouseDown) {
                        uint8_t r_edges = (dst->panel_resizable && dst->window)
                            ? panel_resize_edge_at(dst->window.frame.size, e.locationInWindow) : 0u;
                        NSView *hit_v = (r_edges == 0u && (overlay_active || has_sibling)) ? shell_hit_view(dst, e.locationInWindow) : nil;
                        bool over_overlay = r_edges == 0u && overlay_active && hit_v == dst->overlay_metal_view;
                        if (r_edges != 0u) {
                            // Track panel edge/corner drags non-modally so blood_ui_poll keeps
                            // returning each step and Blood renders live frames on the same vsync.
                            dst->left_drag_owner = 3u;
                            dst->resize_edges = r_edges;
                            dst->resize_start_mouse = [NSEvent mouseLocation];
                            dst->resize_start_frame = dst->window.frame;
                            [panel_resize_cursor(r_edges) set];
                        } else if (over_overlay) {
                            dst->left_drag_owner = 1u;
                            // Route clicks on an active Blood overlay straight to Blood without
                            // forwarding to AppKit so they never leak through to occluded sibling NSViews.
                            if (dst->metal_view) {
                                NSPoint pt = [dst->metal_view convertPoint:e.locationInWindow fromView:nil];
                                inbox_push(dst, (HostEvent){ .kind = 4u, .mods = translate_mods(e.modifierFlags), .a = (int32_t)lround(pt.x * inv_ui * 16.0), .b = (int32_t)lround(pt.y * inv_ui * 16.0), .t_ns = ts });
                            }
                            NSWindow *win = dst->window;
                            NSView *mv = dst->metal_view;
                            bool need_key = !dst->is_panel && win && !win.isKeyWindow;
                            bool need_resign = win && mv && win.firstResponder != mv
                                && [win.firstResponder isKindOfClass:[NSView class]]
                                && hosted_sibling_for_view(dst, (NSView *)win.firstResponder);
                            if (need_key || need_resign) {
                                end_shell_borrow(dst);
                                dst = NULL;
                                tl_live_poll.in_appkit_send = true;
                                if (need_key) [win makeKeyAndOrderFront:nil];
                                if (need_resign) [win makeFirstResponder:mv];
                                tl_live_poll.in_appkit_send = false;
                            }
                        } else {
                            bool hit_sibling = has_sibling && hosted_sibling_for_view(dst, hit_v);
                            dst->left_drag_owner = hit_sibling ? 2u : 1u;
                            // Standard windows push EV_DOWN inside -[UiMetalView mouseDown:] so resize-edge
                            // drags and traffic-light clicks (which AppKit tracks modally without calling
                            // mouseDown:) never leave an unmatched phantom EV_DOWN in the inbox.
                            if (dst->is_panel && !hit_sibling && dst->metal_view) {
                                NSPoint pt = [dst->metal_view convertPoint:e.locationInWindow fromView:nil];
                                inbox_push(dst, (HostEvent){ .kind = 4u, .mods = translate_mods(e.modifierFlags), .a = (int32_t)lround(pt.x * inv_ui * 16.0), .b = (int32_t)lround(pt.y * inv_ui * 16.0), .t_ns = ts });
                            }
                            end_shell_borrow(dst);
                            dst = NULL;
                            tl_live_poll.in_appkit_send = true;
                            [NSApp sendEvent:e];
                            tl_live_poll.in_appkit_send = false;
                        }
                    } else if (t == NSEventTypeLeftMouseUp) {
                        uint8_t drag_owner = dst->left_drag_owner;
                        dst->left_drag_owner = 0u;
                        bool over_overlay = overlay_active && shell_hit_view(dst, e.locationInWindow) == dst->overlay_metal_view;
                        if (drag_owner == 3u) {
                            dst->resize_edges = 0u;
                            NSWindow *win = dst->window;
                            NSView *mv = dst->metal_view;
                            bool flush_shadow = dst->shadow_dirty && win != nil;
                            if (flush_shadow) dst->shadow_dirty = false;
                            uint8_t hover_edges = (dst->panel_resizable && win)
                                ? panel_resize_edge_at(win.frame.size, e.locationInWindow) : 0u;
                            end_shell_borrow(dst);
                            dst = NULL;
                            if (flush_shadow) [win invalidateShadow];
                            if (win && mv) [win invalidateCursorRectsForView:mv];
                            [(hover_edges != 0u ? panel_resize_cursor(hover_edges) : [NSCursor arrowCursor]) set];
                        } else if (drag_owner == 2u) {
                            // Always finish a hosted-sibling drag in AppKit so the sibling never stays stuck pressed.
                            end_shell_borrow(dst);
                            dst = NULL;
                            tl_live_poll.in_appkit_send = true;
                            [NSApp sendEvent:e];
                            tl_live_poll.in_appkit_send = false;
                        } else {
                            // A release carries the point it happened at, so the host can tell a click from a
                            // drag that ended somewhere else.
                            if (dst->metal_view) {
                                NSPoint pt = [dst->metal_view convertPoint:e.locationInWindow fromView:nil];
                                inbox_push(dst, (HostEvent){ .kind = 5u, .a = (int32_t)lround(pt.x * inv_ui * 16.0), .b = (int32_t)lround(pt.y * inv_ui * 16.0), .t_ns = ts });
                                if (!NSPointInRect(pt, dst->metal_view.bounds)) {
                                    inbox_push(dst, (HostEvent){ .kind = 3u, .a = -16, .b = -16, .t_ns = ts });
                                }
                            }
                            if (!over_overlay) {
                                end_shell_borrow(dst);
                                dst = NULL;
                                tl_live_poll.in_appkit_send = true;
                                [NSApp sendEvent:e];
                                tl_live_poll.in_appkit_send = false;
                            }
                        }
                    } else if (t == NSEventTypeScrollWheel) {
                        if (!overlay_active && has_sibling && hosted_sibling_for_view(dst, shell_hit_view(dst, e.locationInWindow))) {
                            end_shell_borrow(dst);
                            dst = NULL;
                            tl_live_poll.in_appkit_send = true;
                            [NSApp sendEvent:e];
                            tl_live_poll.in_appkit_send = false;
                        } else {
                            // A wheel may be the first event over this window, or the first
                            // after a zoom. Route it at the event's actual logical position.
                            if (dst->metal_view) {
                                NSPoint pt = [dst->metal_view convertPoint:e.locationInWindow fromView:nil];
                                inbox_push(dst, (HostEvent){ .kind = 3u, .a = (int32_t)lround(pt.x * inv_ui * 16.0), .b = (int32_t)lround(pt.y * inv_ui * 16.0), .t_ns = ts });
                            }
                            // 640.0 (40 pt * 16) for discrete wheel steps matches blood-rune's upstreamed macos-zoom.patch.
                            double unit = e.hasPreciseScrollingDeltas ? 16.0 : 640.0;
                            inbox_push(dst, (HostEvent){ .kind = 6u, .mods = translate_mods(e.modifierFlags),
                                .a = (int32_t)lround(e.scrollingDeltaX * unit), .b = (int32_t)lround(e.scrollingDeltaY * unit), .t_ns = ts });
                        }
                    } else if (t == NSEventTypeRightMouseDown || t == NSEventTypeRightMouseUp || t == NSEventTypeRightMouseDragged) {
                        NSView *hit_v = (overlay_active || has_sibling) ? shell_hit_view(dst, e.locationInWindow) : nil;
                        bool over_overlay = overlay_active && hit_v == dst->overlay_metal_view;
                        bool hit_sibling = !over_overlay && has_sibling && hosted_sibling_for_view(dst, hit_v);
                        if (t == NSEventTypeRightMouseDown && !hit_sibling && dst->metal_view) {
                            NSPoint pt = [dst->metal_view convertPoint:e.locationInWindow fromView:nil];
                            if (over_overlay || NSPointInRect(pt, dst->metal_view.bounds)) {
                                inbox_push(dst, (HostEvent){ .kind = 4u, .mods = translate_mods(e.modifierFlags) | UI_MOD_RIGHT_BUTTON, .a = (int32_t)lround(pt.x * inv_ui * 16.0), .b = (int32_t)lround(pt.y * inv_ui * 16.0), .t_ns = ts });
                            }
                        }
                        if (!over_overlay) {
                            end_shell_borrow(dst);
                            dst = NULL;
                            tl_live_poll.in_appkit_send = true;
                            [NSApp sendEvent:e];
                            tl_live_poll.in_appkit_send = false;
                        }
                    } else if (t == NSEventTypeKeyDown && !overlay_active && has_sibling && dst->window
                        && [dst->window.firstResponder isKindOfClass:[NSView class]]
                        && hosted_sibling_for_view(dst, (NSView *)dst->window.firstResponder)) {
                        end_shell_borrow(dst);
                        dst = NULL;
                        tl_live_poll.in_appkit_send = true;
                        [NSApp sendEvent:e];
                        tl_live_poll.in_appkit_send = false;
                    } else if (t == NSEventTypeKeyDown &&
                        ui_should_forward_key_to_appkit(e.keyCode, translate_mods(e.modifierFlags), dst->shortcut_capture)) {
                        end_shell_borrow(dst);
                        dst = NULL;
                        tl_live_poll.in_appkit_send = true;
                        [NSApp sendEvent:e];
                        tl_live_poll.in_appkit_send = false;
                    } else if (t == NSEventTypeKeyDown) {
                        uint32_t mods = translate_mods(e.modifierFlags);
                        uint32_t ev_mods = ui_key_event_mods(e);
                        int32_t named = named_key_code(e.keyCode);
                        int32_t hw_kc = (int32_t)e.keyCode;
                        // Route bare Cmd+Q (and Cmd chords while capturing a shortcut) to the host
                        // as a key event so views such as Switch Window and the hotkey recorder can
                        // handle it before quitting; clicking Quit in the menu bar still sends Quit.
                        // Release borrow before menu dispatch and re-borrow afterward in case the window closed.
                        bool is_cmd_q = false;
                        if (mods == UI_MOD_CMD && named == 0) {
                            NSString *base = [e charactersByApplyingModifiers:NSEventModifierFlagCommand];
                            if (!base.length) base = [e charactersByApplyingModifiers:0];
                            uint32_t ch = first_scalar(base.length ? base : e.charactersIgnoringModifiers);
                            uint32_t raw = ui_ascii_lower(first_scalar(e.charactersIgnoringModifiers));
                            is_cmd_q = (ui_resolve_shortcut_scalar_current(ch, mods, e.keyCode) == 'q') || (raw == 'q');
                        }
                        bool by_menu = false;
                        if ((mods & 1u) != 0 && !is_cmd_q && !dst->shortcut_capture) {
                            end_shell_borrow(dst);
                            dst = NULL;
                            tl_live_poll.in_appkit_send = true;
                            by_menu = [[NSApp mainMenu] performKeyEquivalent:e];
                            tl_live_poll.in_appkit_send = false;
                            if (!by_menu) dst = borrow_shell(dst_handle);
                        }
                        bool by_ime = false;
                        if (dst && !by_menu && (mods & 1u) == 0 && dst->metal_view) {
                            pthread_mutex_lock(&dst->mu);
                            // While composing, Control chords (such as Japanese IME candidate
                            // paging with Ctrl+V / Ctrl+R) belong to the input method.
                            bool composing = dst->ime_preedit_len > 0u;
                            bool ime_on = dst->ime_cursor.active != 0u && (composing || ((mods & 8u) == 0 && named == 0));
                            // Default to true so candidate-panel navigation keys consumed silently by
                            // the IME without calling insertText:/setMarkedText:/doCommandBySelector:
                            // never leak through to the app; doCommandBySelector: clears it to false.
                            if (ime_on) {
                                dst->ime_handled_key = true;
                                dst->ime_in_key = true;
                                dst->ime_had_preedit = dst->ime_preedit_len > 0u;
                            }
                            pthread_mutex_unlock(&dst->mu);
                            if (ime_on) {
                                NSView *mv = dst->metal_view;
                                end_shell_borrow(dst);
                                dst = NULL;
                                tl_live_poll.in_appkit_send = true;
                                [mv interpretKeyEvents:@[e]];
                                tl_live_poll.in_appkit_send = false;
                                dst = borrow_shell(dst_handle);
                                if (dst) {
                                    pthread_mutex_lock(&dst->mu);
                                    by_ime = dst->ime_handled_key;
                                    dst->ime_in_key = false;
                                    dst->ime_had_preedit = false;
                                    pthread_mutex_unlock(&dst->mu);
                                }
                            }
                        }
                        bool handled_key = false;
                        if (!dst || by_menu || by_ime) {
                            // closed during dispatch, or handled by its menu item or NSTextInputClient IME
                            handled_key = true;
                        } else if (named != 0) {
                            inbox_push(dst, (HostEvent){ .kind = 7u, .mods = ev_mods, .a = named, .b = hw_kc, .t_ns = ts });
                            handled_key = true;
                        } else if ((mods & (1u | 4u | 8u)) != 0) {
                            // Cmd, Option, or Ctrl chords name the unshifted base key, lowercase, so
                            // Cmd+Shift+] is ']' and Option+E is 'e' (active IME Option input ran above).
                            // Keep Command applied so layouts with a Command table (Dvorak - QWERTY Cmd,
                            // Russian, Greek, Hebrew, Arabic) yield their shortcut key, then fall back
                            // to the ASCII-capable layout for any remaining non-ASCII or empty Cmd/Ctrl key.
                            NSString *base = (mods & UI_MOD_CMD) != 0
                                ? [e charactersByApplyingModifiers:NSEventModifierFlagCommand]
                                : nil;
                            if (!base.length) base = [e charactersByApplyingModifiers:0];
                            uint32_t ch = first_scalar(base.length ? base : e.charactersIgnoringModifiers);
                            ch = ui_resolve_shortcut_scalar_current(ch, mods, e.keyCode);
                            if (ch >= 32u && ch < 0xF700u) {
                                inbox_push(dst, (HostEvent){ .kind = 7u, .mods = ev_mods, .a = (int32_t)ch, .b = hw_kc, .t_ns = ts });
                                handled_key = true;
                            }
                        } else {
                            // Typed text: the character with Shift and Option applied; AppKit's private-use
                            // function keys (F1, Home, ...) are not text. Carry hw_kc in .a for shortcut recorders,
                            // and emit a Key event when an Option dead key (⌥E, ⌥U, ⌥I, ⌥N, ⌥`) produces no text yet.
                            uint32_t ch = first_scalar(e.characters);
                            if (ch >= 32u && ch != 127u && (ch < 0xF700u || ch > 0xF8FFu)) {
                                inbox_push(dst, (HostEvent){ .kind = 8u, .mods = mods, .a = hw_kc, .b = (int32_t)ch, .t_ns = ts });
                                handled_key = true;
                            } else if ((mods & 4u) != 0) {
                                uint32_t raw = first_scalar(e.charactersIgnoringModifiers);
                                if (raw >= 'A' && raw <= 'Z') raw += 32u;
                                if (raw >= 32u && raw != 127u && raw < 0xF700u) {
                                    inbox_push(dst, (HostEvent){ .kind = 7u, .mods = ev_mods, .a = (int32_t)raw, .b = hw_kc, .t_ns = ts });
                                    handled_key = true;
                                }
                            }
                        }
                        if (!handled_key && dst) {
                            end_shell_borrow(dst);
                            dst = NULL;
                            tl_live_poll.in_appkit_send = true;
                            [NSApp sendEvent:e];
                            tl_live_poll.in_appkit_send = false;
                        }
                    } else if (t == NSEventTypeKeyUp) {
                        bool block_sibling = overlay_active && dst->window
                            && [dst->window.firstResponder isKindOfClass:[NSView class]]
                            && hosted_sibling_for_view(dst, (NSView *)dst->window.firstResponder);
                        if (!block_sibling) {
                            end_shell_borrow(dst);
                            dst = NULL;
                            tl_live_poll.in_appkit_send = true;
                            [NSApp sendEvent:e];
                            tl_live_poll.in_appkit_send = false;
                        }
                    } else if (t == NSEventTypeFlagsChanged) {
                        uint32_t mods = translate_mods(e.modifierFlags);
                        inbox_push(dst, (HostEvent){ .kind = UI_EV_MODS, .mods = mods, .a = 0, .b = 0, .t_ns = ts });
                        // Forward modifier edges to AppKit so Caps Lock / Fn / Globe input-source
                        // switching and active input contexts are not swallowed while the panel is key.
                        end_shell_borrow(dst);
                        dst = NULL;
                        tl_live_poll.in_appkit_send = true;
                        [NSApp sendEvent:e];
                        tl_live_poll.in_appkit_send = false;
                    } else {
                        end_shell_borrow(dst);
                        dst = NULL;
                        tl_live_poll.in_appkit_send = true;
                        [NSApp sendEvent:e];
                        tl_live_poll.in_appkit_send = false;
                    }
                }
            }
            e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate distantPast] inMode:NSDefaultRunLoopMode dequeue:YES];
        }
        [NSApp updateWindows];
    }

    tl_live_poll = prev_scope;

    BORROW_SHELL(s_out, host);
    if (!s_out) return 0u;
    uint64_t written = 0;
    pthread_mutex_lock(&s_out->mu);
    while (s_out->inbox_head != s_out->inbox_tail && written < ev_cap) {
        ev_buf[written++] = s_out->inbox[s_out->inbox_head];
        s_out->inbox_head = (s_out->inbox_head + 1u) % INBOX_CAP;
    }
    pthread_mutex_unlock(&s_out->mu);
    return written;
}

uint64_t blood_ui_poll(uint64_t host, uint64_t wait_ms, HostEvent *ev_buf, uint64_t ev_cap) {
    return blood_ui_poll_impl(host, wait_ms, ev_buf, ev_cap, NULL, 0u);
}

uint64_t blood_ui_poll_live(
    uint64_t host, uint64_t wait_ms, HostEvent *ev_buf, uint64_t ev_cap,
    UiLiveEventFn on_live, uint64_t ctx
) {
    return blood_ui_poll_impl(host, wait_ms, ev_buf, ev_cap, on_live, ctx);
}

uint64_t blood_ui_gpu_fence(uint64_t host, uint64_t token) {
    BORROW_SHELL(s, host);
    return s ? ui_metal_gpu_fence(s->metal, token) : 0;
}

static bool frame_has_overlay(
    const QuadInst *quads, uint32_t qn,
    const TriInst *tris, uint32_t tn,
    const IconRun *icons, uint32_t ic_n,
    const TextRun *runs, uint32_t rn,
    const StrokeInst *strokes, uint32_t sn,
    const ImageInst *images, uint32_t img_n
) {
    for (uint32_t i = 0; i < qn; i++) if ((quads[i].flags & 4u) != 0u) return true;
    for (uint32_t i = 0; i < tn; i++) if ((tris[i].meta[1] & 4u) != 0u) return true;
    for (uint32_t i = 0; i < ic_n; i++) if ((icons[i].kind & 128u) != 0u) return true;
    for (uint32_t i = 0; i < rn; i++) if ((runs[i].align & 128u) != 0u) return true;
    for (uint32_t i = 0; i < sn; i++) if ((strokes[i].meta[2] & 4u) != 0u) return true;
    for (uint32_t i = 0; i < img_n; i++) if ((images[i].flags & 4u) != 0u) return true;
    return false;
}

// Ensures overlay_metal_view is visible above all sibling subviews iff want_ov is true.
// Returns true when visibility transitioned so the caller commits synchronously without flicker.
static bool sync_overlay_metal_view(MacShell *s, bool want_ov) {
    if (!s || s->headless || !s->window || !s->metal_view) return false;
    if (!want_ov) {
        if (!s->overlay_metal_view) return false;
        bool was_vis = !s->overlay_metal_view.isHidden;
        if (was_vis) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            s->overlay_metal_view.hidden = YES;
            [CATransaction commit];
        }
        ui_metal_set_overlay_layer(s->metal, NULL);
        return was_vis;
    }
    NSView *root = s->window.contentView;
    if (!root) return false;
    bool toggled = false;
    NSView *ov = s->overlay_metal_view;
    if (!ov) {
        UiOverlayMetalView *fresh = [[UiOverlayMetalView alloc] initWithFrame:s->metal_view.frame];
        fresh.layerContentsPlacement = NSViewLayerContentsPlacementTopLeft;
        fresh.layerContentsRedrawPolicy = NSViewLayerContentsRedrawDuringViewResize;
        fresh.wantsLayer = YES;
        fresh.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [root addSubview:fresh positioned:NSWindowAbove relativeTo:root.subviews.lastObject];
        s->overlay_metal_view = fresh;
        ov = fresh;
        toggled = true;
    } else {
        if (!NSEqualRects(ov.frame, s->metal_view.frame)) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            ov.frame = s->metal_view.frame;
            [CATransaction commit];
        }
        if (root.subviews.lastObject != ov) {
            [root addSubview:ov positioned:NSWindowAbove relativeTo:root.subviews.lastObject];
        }
        if (ov.isHidden) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            ov.hidden = NO;
            [CATransaction commit];
            toggled = true;
        }
    }
    if (ov.layer) {
        ui_metal_set_overlay_layer(s->metal, (__bridge void *)ov.layer);
        sync_metal_view_layer(s, ov);
    }
    return toggled;
}
// Every slice is lent for this call only: ui_metal_render_frame copies them, and keeps no pointer.
uint64_t blood_ui_present_frame(
    uint64_t host,
    const QuadInst *quads, uint64_t quad_count,
    const TriInst *tris, uint64_t tri_count,
    const IconRun *icons, uint64_t icon_count,
    const TextRun *runs, uint64_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint64_t stroke_count,
    const ImageInst *images, uint64_t image_count,
    const ClipRect *clips, uint64_t clip_count,
    uint64_t flags,
    uint64_t sidebar_w_milli
) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal) return 0;

    bool any_active = (flags & 1uLL) != 0;
    uint64_t kind_bits = (flags & 6uLL);
    bool offscreen_only = (flags & UI_PRESENT_OFFSCREEN) != 0;
    bool prewarm = !offscreen_only && (flags & UI_PRESENT_PREWARM) != 0;
    bool on_main = [NSThread isMainThread];
    bool caller_sync_tx = ((flags & UI_PRESENT_SYNC_TX) != 0) && on_main;

    bool presenting = !offscreen_only && !prewarm;
    if (presenting) set_display_link_active(s, any_active);

    uint32_t qn = (uint32_t)(quad_count < UINT32_MAX ? quad_count : UINT32_MAX);
    uint32_t tn = (uint32_t)(tri_count < UINT32_MAX ? tri_count : UINT32_MAX);
    uint32_t ic_n = (uint32_t)(icon_count < UINT32_MAX ? icon_count : UINT32_MAX);
    uint32_t rn = (uint32_t)(run_count < UINT32_MAX ? run_count : UINT32_MAX);
    uint32_t sn = (uint32_t)(stroke_count < UINT32_MAX ? stroke_count : UINT32_MAX);
    uint32_t img_n = (uint32_t)(image_count < UINT32_MAX ? image_count : UINT32_MAX);
    uint32_t clip_n = (uint32_t)(clip_count < UINT32_MAX ? clip_count : UINT32_MAX);
    float side_w = (float)sidebar_w_milli / 256.0f;
    if (side_w != s->side_w && on_main) {
        s->side_w = side_w;
        if (s->metal_view) layout_backdrop(s, s->metal_view.frame.size);
    }

    bool ov_toggled = false;
    if (presenting && !s->headless) {
        if (on_main) {
            @autoreleasepool {
                bool want_ov = shell_has_sibling_above_metal(s)
                    && frame_has_overlay(quads, qn, tris, tn, icons, ic_n, runs, rn, strokes, sn, images, img_n);
                ov_toggled = sync_overlay_metal_view(s, want_ov);
            }
        } else {
            s->sync_next_present = true;
        }
    }

    bool programmatic_sync = false;
    bool sync_tx = false;
    if (presenting && on_main) {
        bool pre_show_sync = !s->headless && !atomic_load_explicit(&s->visible, memory_order_acquire);
        bool appkit_resize_tx = s->in_live_resize || s->in_set_frame_size;
        bool want_sync = s->sync_next_present || pre_show_sync || caller_sync_tx || ov_toggled;
        programmatic_sync = !appkit_resize_tx && want_sync;
        sync_tx = appkit_resize_tx || want_sync;
        s->sync_next_present = false;
    }

    uint64_t mus = ui_metal_render_frame(
        s->metal,
        quads, qn,
        tris, tn,
        icons, ic_n,
        runs, rn,
        text_bytes, text_len,
        strokes, sn,
        images, img_n,
        clips, clip_n,
        sync_tx,
        side_w,
        offscreen_only ? UI_METAL_OFFSCREEN : prewarm ? UI_METAL_PREWARM : UI_METAL_WINDOW
    );

    if (presenting && !s->headless && on_main) {
        @autoreleasepool {
            if (programmatic_sync) {
                // Flush the implicit CATransaction containing both the programmatic window/layer
                // resize (disableActions = YES) and the presentsWithTransaction Metal drawable so
                // WindowServer composites both atomically on the exact same vsync.
                [CATransaction flush];
            }
            if (s->shadow_dirty && !any_active && !s->in_live_resize && s->resize_edges == 0u && s->window) {
                s->shadow_dirty = false;
                [s->window invalidateShadow];
            }
        }
    }

    if (s->headless) {
        s->last_quads = qn;
        s->last_tris = tn;
        s->last_icons = ic_n;
        s->last_runs = rn;
        s->last_strokes = sn;
        s->last_images = img_n;
        if (kind_bits == 2uLL) s->paint_n++;
        if (kind_bits == 4uLL) s->relayout_n++;
        if (kind_bits == 6uLL) s->rebuild_n++;
        if (s->metal_n < BENCH_MAX) s->metal_us[s->metal_n++] = mus;
    }
    return mus;
}

uint64_t blood_ui_toggle_fullscreen(uint64_t host) {
    BORROW_SHELL(s, host);
    if (!s || s->headless || !s->window || s->is_panel) return 0;
    @autoreleasepool {
        [s->window toggleFullScreen:nil];
    }
    return 1;
}

static uint64_t unregister_hotkey_shell(MacShell *s, uint32_t id) {
    int i = hotkey_slot(s, id);
    if (i < 0) return 0;
    if (s->hotkeys[i].ref) UnregisterEventHotKey(s->hotkeys[i].ref);
    s->hotkeys[i] = (HotkeySlot){ 0 };
    return 1;
}

uint64_t blood_mac_set_shortcut_capture(uint64_t host, uint64_t enabled) {
    BORROW_SHELL(s, host);
    if (!s || s->headless) return 0;
    s->shortcut_capture = enabled != 0;
    return 1;
}

uint64_t blood_ui_unregister_hotkey(uint64_t host, uint64_t id) {
    BORROW_SHELL(s, host);
    if (!s || id > UINT32_MAX) return 0;
    return unregister_hotkey_shell(s, (uint32_t)id);
}

uint64_t blood_ui_register_hotkey(uint64_t host, uint64_t id, uint64_t key_code, uint64_t mods) {
    BORROW_SHELL(s, host);
    if (!s || id > UINT32_MAX || key_code > UINT32_MAX) return 0;
    (void)unregister_hotkey_shell(s, (uint32_t)id);
    int free_i = -1;
    for (int i = 0; i < MAX_HOTKEYS && free_i < 0; i++) if (!s->hotkeys[i].used) free_i = i;
    if (free_i < 0) return 0;
    EventHotKeyRef ref = NULL;
    if (!s->headless) {
        if (!s->hotkey_handler) {
            EventTypeSpec spec = { .eventClass = kEventClassKeyboard, .eventKind = kEventHotKeyPressed };
            if (InstallApplicationEventHandler(on_hotkey, 1, &spec, s, &s->hotkey_handler) != noErr) return 0;
        }
        UInt32 carbon = ui_shortcut_carbon((uint32_t)mods);
        EventHotKeyID hk = { .signature = HOTKEY_SIGNATURE, .id = (UInt32)id };
        if (RegisterEventHotKey((UInt32)key_code, carbon, hk, GetApplicationEventTarget(), 0, &ref) != noErr || !ref) return 0;
    }
    s->hotkeys[free_i] = (HotkeySlot){ .used = true, .id = (uint32_t)id, .ref = ref };
    return 1;
}

uint64_t blood_ui_font(uint64_t host, uint64_t face, const uint8_t *spec, uint64_t spec_len, uint64_t weight) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal || face > 255u) return 0;
    bool ok;
    @autoreleasepool {
        ok = ui_metal_register_face(s->metal, (uint32_t)face, spec, spec_len, (uint32_t)(weight > 3u ? 3u : weight));
    }
    return ok ? 1u : 0u;
}

uint64_t blood_ui_image(uint64_t host, uint64_t image, const uint8_t *rgba, uint64_t rgba_len, uint64_t w, uint64_t h) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal || image > UINT32_MAX || w > UINT32_MAX || h > UINT32_MAX) return 0;
    uint32_t got;
    @autoreleasepool {
        got = ui_metal_upload_image(s->metal, (uint32_t)image, rgba, rgba_len, (uint32_t)w, (uint32_t)h);
    }
    return got;
}

uint64_t blood_ui_image_release(uint64_t host, uint64_t image) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal || image == 0 || image > UINT32_MAX) return 0;
    ui_metal_release_image(s->metal, (uint32_t)image);
    return 1;
}

uint64_t blood_ui_set_glass(uint64_t host, const GlassKnobs *knobs, uint64_t count) {
    BORROW_SHELL(s, host);
    if (!s || !knobs || count < 1) return 0;
    s->glass = knobs[0];
    if (s->headless) return 1;
    @autoreleasepool {
        apply_glass(s);
    }
    return 1;
}

uint64_t blood_mac_set_external_texture(uint64_t host, uint64_t slot, uint64_t kind, uint64_t object, uint64_t flags) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal || slot == 0 || slot > UI_MAX_EXTERNAL || kind > UINT32_MAX || flags > UINT32_MAX || object == 0) return 0;
    bool ok;
    @autoreleasepool {
        ok = ui_metal_set_external(s->metal, (uint32_t)slot, (uint32_t)kind, (void *)(uintptr_t)object, (uint32_t)flags);
    }
    return ok ? 1u : 0u;
}

uint64_t blood_ui_upload_external_pixels(uint64_t host, uint64_t slot, const uint8_t *pixels, uint64_t pixels_len, uint64_t w, uint64_t h, uint64_t row_bytes, uint64_t order) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal || slot == 0 || slot > UI_MAX_EXTERNAL || w > UINT32_MAX || h > UINT32_MAX || order > UINT32_MAX) return 0;
    bool ok;
    @autoreleasepool {
        ok = ui_metal_upload_external(s->metal, (uint32_t)slot, pixels, pixels_len, (uint32_t)w, (uint32_t)h, row_bytes, (uint32_t)order);
    }
    return ok ? 1u : 0u;
}

uint64_t blood_ui_clear_external_texture(uint64_t host, uint64_t slot) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal || slot == 0 || slot > UI_MAX_EXTERNAL) return 0;
    return ui_metal_clear_external(s->metal, (uint32_t)slot) ? 1u : 0u;
}

uint64_t blood_ui_field_offsets(uint64_t host, const uint8_t *text, uint64_t len, float size,
                                uint64_t face, const uint64_t *bytes, uint64_t count,
                                float *out, uint64_t cap) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal) return 0;
    @autoreleasepool {
        return ui_metal_field_offsets(s->metal, text, len, size, face, bytes, count, out, cap);
    }
}

uint64_t blood_ui_clipboard_read(uint64_t host, uint8_t *out, uint64_t cap) {
    BORROW_SHELL(s, host);
    if (!s || !s->window) return 0;
    @autoreleasepool {
        NSString *str = [NSPasteboard.generalPasteboard stringForType:NSPasteboardTypeString];
        NSUInteger n = [str lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
        if (!cap || !out) return n;
        if (!n || n > cap) return 0;
        return [str getBytes:out maxLength:cap usedLength:NULL encoding:NSUTF8StringEncoding
                     options:0 range:NSMakeRange(0, str.length) remainingRange:NULL] ? n : 0;
    }
}

uint64_t blood_ui_clipboard_write(uint64_t host, const uint8_t *text, uint64_t len) {
    BORROW_SHELL(s, host);
    if (!s || !s->window || !text || !len) return 0;
    @autoreleasepool {
        NSString *str = [[NSString alloc] initWithBytes:text length:len encoding:NSUTF8StringEncoding];
        if (!str) return 0;
        NSPasteboard *pb = NSPasteboard.generalPasteboard;
        [pb clearContents];
        return [pb setString:str forType:NSPasteboardTypeString] ? 1 : 0;
    }
}

float blood_ui_measure_text(
    uint64_t host,
    const uint8_t *text, uint64_t text_len,
    float size_pt,
    uint64_t weight,
    const uint8_t *family, uint64_t family_len
) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal || weight > UINT32_MAX) return 0.0f;
    float w = 0.0f;
    if (!family_len && ui_metal_measure_text_cached(s->metal, text, text_len, size_pt, (uint32_t)weight, &w)) return w;
    @autoreleasepool {
        w = ui_metal_measure_text(s->metal, text, text_len, size_pt, (uint32_t)weight, family, family_len);
    }
    return w;
}

uint64_t blood_ui_font_metrics(uint64_t host, float size_pt, uint64_t face, float *out, uint64_t out_cap) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal || !out || out_cap < 4u || face > UINT32_MAX) return 0;
    float m[4] = { 0 };
    if (!ui_metal_font_metrics(s->metal, size_pt, (uint32_t)face, m)) return 0;
    memcpy(out, m, sizeof m);
    return 4;
}

uint64_t blood_ui_haptic(uint64_t host, uint64_t kind) {
    BORROW_SHELL(s, host);
    if (!s || kind > UI_HAPTIC_GENERIC) return 0;
    if (s->headless) return 1;
    @autoreleasepool {
        NSHapticFeedbackPattern pat = NSHapticFeedbackPatternAlignment;
        if (kind == UI_HAPTIC_LEVEL_CHANGE) pat = NSHapticFeedbackPatternLevelChange;
        else if (kind == UI_HAPTIC_GENERIC) pat = NSHapticFeedbackPatternGeneric;
        [[NSHapticFeedbackManager defaultPerformer] performFeedbackPattern:pat performanceTime:NSHapticFeedbackPerformanceTimeNow];
    }
    return 1;
}

uint64_t blood_ui_set_screen_share_private(uint64_t host, uint64_t hidden) {
    BORROW_SHELL(s, host);
    if (!s || hidden > 1u) return 0;
    s->screen_share_private = hidden != 0;
    if (s->headless || !s->window) return 1;
    @autoreleasepool {
        [s->window setSharingType:s->screen_share_private ? NSWindowSharingNone : NSWindowSharingReadOnly];
    }
    return 1;
}

uint64_t blood_ui_set_dock_icon_visible(uint64_t host, uint64_t visible) {
    BORROW_SHELL(s, host);
    if (!s || visible > 1u) return 0;
    s->dock_icon_visible = visible != 0;
    if (s->headless) return 1;
    bool ok = false;
    @autoreleasepool {
        NSApplicationActivationPolicy policy = s->dock_icon_visible
            ? NSApplicationActivationPolicyRegular
            : NSApplicationActivationPolicyAccessory;
        s->changing_policy = true;
        ok = [NSApp setActivationPolicy:policy];
        // A policy change drops key from a key window: take it back while it is shown.
        if (ok && s->visible && s->window && !s->no_key) {
            if (s->is_panel && !s->activating) focus_nonactivating_panel(s);
            else if (s->activating) focus_window(s);
        }
        s->changing_policy = false;
    }
    return ok ? 1u : 0u;
}

uint64_t blood_ui_evict_icon(uint64_t host, const uint8_t *key, uint64_t key_len) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal) return 0;
    uint64_t n = 0;
    @autoreleasepool {
        n = ui_metal_evict_icon(s->metal, key, key_len);
    }
    return n;
}

uint64_t blood_ui_screenshot(uint64_t host, const uint8_t *path, uint64_t path_len) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal || !path || path_len == 0 || path_len >= 4096u) return 0;
    if (memchr(path, 0, (size_t)path_len) != NULL) return 0;
    char cpath[4096];
    memcpy(cpath, path, (size_t)path_len);
    cpath[path_len] = '\0';
    bool ok = false;
    @autoreleasepool {
        ok = ui_metal_screenshot(s->metal, cpath);
    }
    return ok ? 1u : 0u;
}

uint64_t blood_ui_read_pixels(uint64_t host, uint8_t *dst, uint64_t dst_cap) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal) return 0uLL;
    return ui_metal_read_pixels(s->metal, dst, dst_cap);
}

static void fill_display_metrics(NSScreen *scr, UiDisplayMetrics *out) {
    memset(out, 0, sizeof(*out));
    if (!scr) return;
    NSRect fr = scr.frame;
    NSRect vf = scr.visibleFrame;
    out->frame = (blood_f32x4){ (float)fr.origin.x, (float)fr.origin.y, (float)fr.size.width, (float)fr.size.height };
    out->visible = (blood_f32x4){ (float)vf.origin.x, (float)vf.origin.y, (float)vf.size.width, (float)vf.size.height };
    float sc = (float)scr.backingScaleFactor;
    out->scale = sc > 0.0f ? sc : 1.0f;
    uint32_t flags = 0u;
    NSArray<NSScreen *> *screens = [NSScreen screens];
    if (screens.count > 0 && screens[0] == scr) flags |= UI_DISPLAY_IS_PRIMARY;
    if (@available(macOS 12.0, *)) {
        NSEdgeInsets si = scr.safeAreaInsets;
        out->safe_insets = (blood_f32x4){ (float)si.left, (float)si.top, (float)si.right, (float)si.bottom };
        out->aux_top_left_w = (float)scr.auxiliaryTopLeftArea.size.width;
        out->aux_top_right_w = (float)scr.auxiliaryTopRightArea.size.width;
        if (si.top > 0.0) flags |= UI_DISPLAY_HAS_NOTCH;
    }
    out->flags = flags;
}

uint64_t blood_ui_display_at_pointer(uint64_t host, UiDisplayMetrics *out, uint64_t out_cap) {
    BORROW_SHELL(s, host);
    if (!s || !out || out_cap < 1u || s->headless) return 0u;
    @autoreleasepool {
        NSPoint mouse = [NSEvent mouseLocation];
        NSScreen *target = nil;
        NSArray<NSScreen *> *screens = [NSScreen screens];
        for (NSScreen *scr in screens) {
            if (NSMouseInRect(mouse, scr.frame, NO)) {
                target = scr;
                break;
            }
        }
        if (!target) target = s->window ? s->window.screen : nil;
        if (!target) target = [NSScreen mainScreen] ?: screens.firstObject;
        if (!target) return 0u;
        fill_display_metrics(target, out);
    }
    return 1u;
}

uint64_t blood_ui_window_display(uint64_t host, UiDisplayMetrics *out, uint64_t out_cap) {
    BORROW_SHELL(s, host);
    if (!s || !out || out_cap < 1u || s->headless || !s->window) return 0u;
    @autoreleasepool {
        NSScreen *target = s->window.screen ?: [NSScreen mainScreen] ?: [NSScreen screens].firstObject;
        if (!target) return 0u;
        fill_display_metrics(target, out);
    }
    return 1u;
}

uint64_t blood_ui_panel_has_key_focus(uint64_t host) {
    BORROW_SHELL(s, host);
    if (!s || s->headless || !s->is_panel || !atomic_load_explicit(&s->visible, memory_order_acquire) || s->changing_policy) return 1u;
    bool focused = true;
    @autoreleasepool {
        if (s->window && s->window.isVisible) {
            focused = s->activating
                ? (NSApp.isActive && (s->window.isKeyWindow || NSApp.keyWindow != nil))
                : (s->window.isKeyWindow || (NSApp.isActive && NSApp.keyWindow != nil));
        } else if (s->window && !s->no_key) {
            // Shown but not on screen: the panel never ordered front, so it cannot hold key.
            focused = false;
        }
    }
    return focused ? 1u : 0u;
}

uint64_t blood_ui_panel_origin(uint64_t host, float *xy_out, uint64_t xy_cap) {
    BORROW_SHELL(s, host);
    if (!s || !xy_out || xy_cap < 2u) return 0u;
    if (!s->headless && s->window) {
        @autoreleasepool {
            NSRect f = s->window.frame;
            xy_out[0] = (float)f.origin.x;
            xy_out[1] = (float)f.origin.y;
        }
        return 1u;
    }
    if (s->has_origin) {
        xy_out[0] = s->win_x;
        xy_out[1] = s->win_y;
        return 1u;
    }
    return 0u;
}

uint64_t blood_ui_set_panel_origin(uint64_t host, float x, float y) {
    BORROW_SHELL(s, host);
    if (!s || !isfinite(x) || !isfinite(y)) return 0u;
    s->has_origin = true;
    s->win_x = x;
    s->win_y = y;
    if (s->headless || !s->window) return 1u;
    @autoreleasepool {
        NSRect cur = s->window.frame;
        NSRect want = NSMakeRect((CGFloat)x, (CGFloat)y, cur.size.width, cur.size.height);
        bool on_any_screen = false;
        for (NSScreen *scr in [NSScreen screens]) {
            NSRect inter = NSIntersectionRect(want, scr.visibleFrame);
            if (inter.size.width >= 32.0 && inter.size.height >= 24.0) {
                on_any_screen = true;
                break;
            }
        }
        if (on_any_screen) {
            [s->window setFrameOrigin:NSMakePoint((CGFloat)x, (CGFloat)y)];
        }
    }
    return 1u;
}

static float clamp_min_dim_pt(float v) {
    if (!(v > 0.0f)) return 0.0f;
    return v > 16384.0f ? 16384.0f : v;
}

static void apply_min_size(MacShell *s) {
    if (!s || s->headless || !s->window) return;
    float ui_sc = s->ui_scale > 0.0f ? s->ui_scale : 1.0f;
    CGFloat mw = s->min_w_pt > 0.0f ? round((CGFloat)s->min_w_pt * (CGFloat)ui_sc) : 0.0;
    CGFloat mh = s->min_h_pt > 0.0f ? round((CGFloat)s->min_h_pt * (CGFloat)ui_sc) : 0.0;
    [s->window setContentMinSize:NSMakeSize(mw, mh)];
    NSRect cur_content = [s->window contentRectForFrameRect:s->window.frame];
    CGFloat target_w = cur_content.size.width < mw ? mw : cur_content.size.width;
    CGFloat target_h = cur_content.size.height < mh ? mh : cur_content.size.height;
    if (target_w > cur_content.size.width + 0.5 || target_h > cur_content.size.height + 0.5) {
        NSRect cur_frame = s->window.frame;
        NSRect next_frame = [s->window frameRectForContentRect:NSMakeRect(cur_frame.origin.x, cur_frame.origin.y, target_w, target_h)];
        next_frame.origin.x = cur_frame.origin.x;
        next_frame.origin.y = (cur_frame.origin.y + cur_frame.size.height) - next_frame.size.height;
        if (s->has_origin) s->win_y = (float)next_frame.origin.y;
        [CATransaction setDisableActions:YES];
        s->resizing_programmatic = true;
        s->sync_next_present = true;
        s->shadow_dirty = true;
        [s->window setFrame:next_frame display:NO];
        s->resizing_programmatic = false;
        s->w_pt = (uint32_t)lround(target_w / (double)ui_sc);
        s->h_pt = (uint32_t)lround(target_h / (double)ui_sc);
        float bs = (float)s->window.backingScaleFactor;
        if (bs >= 1.0f) s->scale = bs;
        if (s->metal_view) layout_backdrop(s, s->metal_view.bounds.size);
        sync_metal_scale(s);
        apply_glass(s);
    }
}

uint64_t blood_ui_set_min_size(uint64_t host, float min_w_pt, float min_h_pt) {
    BORROW_SHELL(s, host);
    if (!s || !isfinite(min_w_pt) || !isfinite(min_h_pt)) return 0u;
    s->min_w_pt = clamp_min_dim_pt(min_w_pt);
    s->min_h_pt = clamp_min_dim_pt(min_h_pt);
    if (s->headless) {
        uint32_t min_w_u = s->min_w_pt > 0.0f ? (uint32_t)ceilf(s->min_w_pt) : 0u;
        uint32_t min_h_u = s->min_h_pt > 0.0f ? (uint32_t)ceilf(s->min_h_pt) : 0u;
        if (min_w_u > s->w_pt || min_h_u > s->h_pt) {
            if (min_w_u > s->w_pt) s->w_pt = min_w_u;
            if (min_h_u > s->h_pt) s->h_pt = min_h_u;
            float ui_sc = s->ui_scale > 0.0f ? s->ui_scale : 1.0f;
            if (s->metal) ui_metal_resize(s->metal, s->w_pt, s->h_pt, s->scale * ui_sc);
        }
        return 1u;
    }
    if (!s->window) return 1u;
    @autoreleasepool {
        apply_min_size(s);
    }
    return 1u;
}

uint64_t blood_ui_set_ui_scale(uint64_t host, uint64_t scale_milli) {
    BORROW_SHELL(s, host);
    if (!s || scale_milli == 0uLL) return 0u;
    if (scale_milli < 750uLL) scale_milli = 750uLL;
    // Panels resize to their logical content. Document windows zoom in place.
    if (s->is_panel) {
        if (scale_milli > 1600uLL) scale_milli = 1600uLL;
    } else if (scale_milli > 2000uLL) scale_milli = 2000uLL;
    float next_ui = (float)scale_milli / 1000.0f;
    if (fabsf(next_ui - s->ui_scale) < 0.0005f) return 1u;
    s->ui_scale = next_ui;
    if (s->a11y) ui_mac_a11y_set_ui_scale(s->a11y, next_ui);
    if (s->headless) {
        if (s->metal) ui_metal_resize(s->metal, s->w_pt, s->h_pt, s->scale * s->ui_scale);
        return 1u;
    }
    if (!s->window) return 1u;
    @autoreleasepool {
        if (!s->is_panel && s->metal_view) {
            // Reuse the live resize path for logical bounds, hit testing and
            // Metal scale. The physical frame and minimum stay in screen points.
            [s->metal_view setFrameSize:s->metal_view.frame.size];
            [s->window invalidateCursorRectsForView:s->metal_view];
            return 1u;
        }
        if (s->panel_resizable) {
            panel_apply_resize_limits(s, panel_screen_visible_frame(s->window));
        } else if (s->min_w_pt > 0.0f || s->min_h_pt > 0.0f) {
            CGFloat mw = s->min_w_pt > 0.0f ? round((CGFloat)s->min_w_pt * (CGFloat)s->ui_scale) : 0.0;
            CGFloat mh = s->min_h_pt > 0.0f ? round((CGFloat)s->min_h_pt * (CGFloat)s->ui_scale) : 0.0;
            [s->window setContentMinSize:NSMakeSize(mw, mh)];
        }
        NSRect old_f = s->window.frame;
        CGFloat phys_w = round((CGFloat)s->w_pt * (CGFloat)s->ui_scale);
        CGFloat phys_h = round((CGFloat)s->h_pt * (CGFloat)s->ui_scale);
        if (phys_w < 16.0) phys_w = 16.0;
        if (phys_h < 16.0) phys_h = 16.0;
        if (s->panel_resizable) {
            NSSize min_sz = NSZeroSize, max_sz = NSZeroSize;
            panel_resize_bounds(panel_screen_visible_frame(s->window), s->panel_base_w_pt, s->panel_base_h_pt, s->ui_scale, &min_sz, &max_sz, NULL);
            CGFloat cw = fmin(fmax(phys_w, min_sz.width), max_sz.width);
            CGFloat ch = fmin(fmax(phys_h, min_sz.height), max_sz.height);
            if (fabs(cw - phys_w) >= 0.5 || fabs(ch - phys_h) >= 0.5) {
                phys_w = cw;
                phys_h = ch;
                uint32_t nw = (uint32_t)lround(phys_w / (double)s->ui_scale);
                uint32_t nh = (uint32_t)lround(phys_h / (double)s->ui_scale);
                s->w_pt = nw < s->panel_base_w_pt ? s->panel_base_w_pt : nw;
                s->h_pt = nh < s->panel_base_h_pt ? s->panel_base_h_pt : nh;
                inbox_push(s, (HostEvent){ .kind = 2u, .mods = 0, .a = (int32_t)(s->w_pt * 16u), .b = (int32_t)(s->h_pt * 16u), .t_ns = shell_now_ns(s) });
            }
        }
        CGFloat top_y = old_f.origin.y + old_f.size.height;
        CGFloat next_x = round(old_f.origin.x + (old_f.size.width - phys_w) * 0.5);
        if (s->is_panel && !s->has_origin) {
            NSPoint mouse = [NSEvent mouseLocation];
            NSScreen *target = s->window.screen ?: [NSScreen mainScreen];
            for (NSScreen *scr in [NSScreen screens]) {
                if (NSMouseInRect(mouse, scr.frame, NO)) {
                    target = scr;
                    break;
                }
            }
            if (target) {
                NSRect vf = target.visibleFrame;
                next_x = vf.origin.x + round((vf.size.width - phys_w) * 0.5);
                if (top_y > vf.origin.y + vf.size.height) {
                    top_y = vf.origin.y + vf.size.height;
                }
            }
        }
        CGFloat next_y = top_y - phys_h;
        if (s->has_origin) {
            s->win_x = (float)next_x;
            s->win_y = (float)next_y;
        }
        // Keep the resize inside the thread's open implicit CATransaction (no premature commit)
        // so the following sync_next_present Metal drawable commits atomically on one vsync.
        [CATransaction setDisableActions:YES];
        s->resizing_programmatic = true;
        s->sync_next_present = true;
        s->shadow_dirty = true;
        [s->window setFrame:NSMakeRect(next_x, next_y, phys_w, phys_h) display:NO];
        s->resizing_programmatic = false;
        float bs = (float)s->window.backingScaleFactor;
        if (bs >= 1.0f) s->scale = bs;
        if (s->metal_view) {
            layout_backdrop(s, s->metal_view.bounds.size);
            [s->window invalidateCursorRectsForView:s->metal_view];
        }
        sync_metal_scale(s);
        apply_glass(s);
    }
    return 1u;
}

float blood_ui_ui_scale(uint64_t host) {
    BORROW_SHELL(s, host);
    if (!s || s->ui_scale <= 0.0f) return 1.0f;
    return s->ui_scale;
}

void blood_ui_set_logical_size(uint64_t host, uint32_t w_pt, uint32_t h_pt) {
    BORROW_SHELL(s, host);
    if (!s || w_pt < 10u || h_pt < 10u) return;
    uint32_t min_w_u = s->min_w_pt > 0.0f ? (uint32_t)ceilf(s->min_w_pt) : 0u;
    uint32_t min_h_u = s->min_h_pt > 0.0f ? (uint32_t)ceilf(s->min_h_pt) : 0u;
    if (w_pt < min_w_u) w_pt = min_w_u;
    if (h_pt < min_h_u) h_pt = min_h_u;
    float ui_sc = s->ui_scale > 0.0f ? s->ui_scale : 1.0f;
    bool logical_changed = (s->w_pt != w_pt || s->h_pt != h_pt);
    if (logical_changed) {
        s->w_pt = w_pt;
        s->h_pt = h_pt;
        s->sync_next_present = true;
        s->shadow_dirty = true;
    }
    if (s->headless) {
        if (s->metal) ui_metal_resize(s->metal, s->w_pt, s->h_pt, s->scale * ui_sc);
        return;
    }
    if (!s->window) return;
    @autoreleasepool {
        NSRect old_f = s->window.frame;
        CGFloat phys_w = round((CGFloat)s->w_pt * (CGFloat)ui_sc);
        CGFloat phys_h = round((CGFloat)s->h_pt * (CGFloat)ui_sc);
        if (phys_w < 16.0) phys_w = 16.0;
        if (phys_h < 16.0) phys_h = 16.0;
        if (fabs(old_f.size.width - phys_w) < 0.5 && fabs(old_f.size.height - phys_h) < 0.5) {
            if (logical_changed) sync_metal_scale(s);
            return;
        }
        CGFloat top_y = old_f.origin.y + old_f.size.height;
        CGFloat next_y = top_y - phys_h;
        if (s->has_origin) s->win_y = (float)next_y;
        // Keep the resize inside the thread's open implicit CATransaction (no premature commit)
        // so the following sync_next_present Metal drawable commits atomically on one vsync.
        [CATransaction setDisableActions:YES];
        s->resizing_programmatic = true;
        s->sync_next_present = true;
        s->shadow_dirty = true;
        [s->window setFrame:NSMakeRect(old_f.origin.x, next_y, phys_w, phys_h) display:NO];
        s->resizing_programmatic = false;
        float bs = (float)s->window.backingScaleFactor;
        if (bs >= 1.0f) s->scale = bs;
        if (s->metal_view) layout_backdrop(s, s->metal_view.bounds.size);
        sync_metal_scale(s);
    }
}

uint64_t blood_ui_reload_shaders(uint64_t host, const uint8_t *msl_src, uint64_t msl_len) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal || !msl_src || msl_len == 0) return 0u;
    bool ok = false;
    @autoreleasepool {
        ok = ui_metal_reload_shaders_async(s->metal, msl_src, msl_len);
    }
    return ok ? 1u : 0u;
}

uint64_t blood_ui_shader_reload_status(uint64_t host, uint8_t *msg_out, uint64_t msg_cap) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal) return 0u;
    return ui_metal_shader_reload_status(s->metal, msg_out, msg_cap);
}

int32_t blood_ui_launch_prev_pid(uint64_t host) {
    BORROW_SHELL(s, host);
    if (!s || s->headless) return 0;
    return s->launch_prev_pid;
}

uint64_t blood_ui_hide_to_app(uint64_t host, int32_t target_pid) {
    BORROW_SHELL(s, host);
    if (!s) return 0u;
    atomic_store_explicit(&s->visible, false, memory_order_release);
    s->icon_ready_while_hidden = false;
    s->drag_hovering = false;
    s->shown_over_pid = 0;
    if (s->headless || !s->window) return 1u;
    @autoreleasepool {
        remove_global_mouse_mon(s);
        set_display_link_active(s, false);
        [s->window orderOut:nil];
        NSRunningApplication *target = target_pid > 0
            ? [NSRunningApplication runningApplicationWithProcessIdentifier:(pid_t)target_pid]
            : nil;
        if (target && !target.terminated && !target.isActive) {
            if (NSApp.isActive) {
                if (@available(macOS 14.0, *)) {
                    if ([NSApp respondsToSelector:@selector(yieldActivationToApplication:)]) {
                        [NSApp yieldActivationToApplication:target];
                    }
                }
            }
            (void)[target activateWithOptions:0];
        } else if (s->is_panel && NSApp.isActive) {
            [NSApp hide:nil];
        }
        schedule_hide_trim_ns(s, UI_HIDE_TRIM_DELAY_NS, true);
    }
    return 1u;
}

uint64_t blood_ui_a11y_update(
    uint64_t host,
    const UiA11yNode *nodes, uint64_t node_count,
    const uint64_t *removed, uint64_t removed_count,
    const uint8_t *text_bytes, uint64_t text_len,
    uint64_t focus_id, uint64_t has_focus
) {
    BORROW_SHELL(s, host);
    if (!s || !s->a11y) return 0u;
    return ui_mac_a11y_update(
        s->a11y, nodes, node_count, removed, removed_count, text_bytes, text_len,
        focus_id, has_focus != 0uLL
    ) ? 1u : 0u;
}

uint64_t blood_ui_a11y_announce(uint64_t host, const uint8_t *text, uint64_t text_len, uint64_t polite) {
    BORROW_SHELL(s, host);
    if (!s || !s->a11y || !text || text_len == 0u) return 0u;
    return ui_mac_a11y_announce(s->a11y, text, text_len, polite != 0uLL) ? 1u : 0u;
}

uint64_t blood_ui_set_ime_cursor(uint64_t host, const UiImeCursor *cursor, uint64_t count) {
    BORROW_SHELL(s, host);
    if (!s || !cursor || count == 0u) return 0u;
    UiImeCursor next = cursor[0];
    bool deactivated = false;
    bool moved_while_marked = false;
    pthread_mutex_lock(&s->mu);
    deactivated = (s->ime_cursor.active != 0u && next.active == 0u);
    moved_while_marked = (next.active != 0u && s->ime_preedit_len > 0u &&
        (s->ime_cursor.x != next.x || s->ime_cursor.y != next.y ||
         s->ime_cursor.w != next.w || s->ime_cursor.h != next.h));
    s->ime_cursor = next;
    if (next.active == 0u) {
        s->ime_preedit_len = 0u;
        s->ime_preedit_sel_start = 0u;
        s->ime_preedit_sel_end = 0u;
        s->ime_preedit[0] = '\0';
        s->ime_had_preedit = false;
    }
    pthread_mutex_unlock(&s->mu);
    if (!s->headless && s->metal_view && (deactivated || moved_while_marked)) {
        @autoreleasepool {
            if (deactivated) [s->metal_view.inputContext discardMarkedText];
            else [s->metal_view.inputContext invalidateCharacterCoordinates];
        }
    }
    return 1u;
}

uint64_t blood_ui_ime_preedit(uint64_t host, uint8_t *out, uint64_t out_cap) {
    BORROW_SHELL(s, host);
    if (!s || !out || out_cap == 0u) return 0u;
    size_t cap = out_cap > (uint64_t)UI_IME_BUF_CAP ? (size_t)UI_IME_BUF_CAP : (size_t)out_cap;
    uint64_t n = 0u;
    pthread_mutex_lock(&s->mu);
    if (s->ime_preedit_len > 0u) {
        n = (uint64_t)ui_utf8_clamp((const uint8_t *)s->ime_preedit, s->ime_preedit_len, cap);
        if (n > 0u) memcpy(out, s->ime_preedit, (size_t)n);
        if (n < cap) out[n] = 0u;
    }
    pthread_mutex_unlock(&s->mu);
    return n;
}

uint64_t blood_ui_ime_commit(uint64_t host, uint8_t *out, uint64_t out_cap) {
    BORROW_SHELL(s, host);
    if (!s || !out || out_cap == 0u) return 0u;
    size_t cap = out_cap > (uint64_t)UI_IME_BUF_CAP ? (size_t)UI_IME_BUF_CAP : (size_t)out_cap;
    uint64_t n = 0u;
    pthread_mutex_lock(&s->mu);
    n = (uint64_t)ui_ime_commit_queue_pop(&s->ime_commits, out, cap);
    pthread_mutex_unlock(&s->mu);
    return n;
}

void *blood_mac_nswindow(uint64_t host) {
    BORROW_SHELL(s, host);
    if (!s || s->headless || !s->window) return NULL;
    // Retain-autorelease while borrowed so the returned pointer stays valid for the
    // caller's enclosing autorelease pool even if host closes concurrently.
    return (void *)CFAutorelease(CFBridgingRetain(s->window));
}

void blood_mac_set_post_pass(uint64_t host, UiMetalPostPassFn fn, void *ctx) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal) return;
    ui_metal_set_post_pass(s->metal, fn, ctx);
}

void blood_mac_set_file_drop_handler(uint64_t host, UiFileDropFn fn, void *ctx) {
    NSWindow *win = nil;
    {
        BORROW_SHELL(s, host);
        if (!s || s->headless) return;
        s->drop_fn = fn;
        s->drop_ctx = fn ? ctx : NULL;
        if (!fn) s->drag_hovering = false;
        win = s->window;
    }
    if (!win) return;
    if (fn) {
        [win registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
    } else {
        [win unregisterDraggedTypes];
    }
}

uint64_t blood_mac_set_panel_resizable(uint64_t host, uint64_t enabled, uint32_t min_w_pt, uint32_t min_h_pt) {
    BORROW_SHELL(s, host);
    if (!s) return 0u;
    @autoreleasepool {
        return apply_panel_resizable(s, enabled != 0uLL, min_w_pt, min_h_pt, NSZeroRect);
    }
}

uint32_t blood_mac_register_material(
    uint64_t host, uint32_t slot,
    const char *msl_src, uint64_t msl_len,
    const char *fn_name, uint64_t fn_len
) {
    BORROW_SHELL(s, host);
    if (!s || !s->metal) return 0u;
    if (msl_len > (8uLL << 20) || fn_len > 1024uLL) return 0u;
    return ui_metal_register_material(
        s->metal, slot, msl_src, (size_t)msl_len, fn_name, (size_t)fn_len, NULL, 0
    ) ? slot : 0u;
}

static void finish_close_shell(MacShell *s) {
    if (!s) return;
    if (s->headless && !s->headless_daemon) {
        if (s->png_path) {
            @autoreleasepool {
                bool ok = ui_metal_save_png(s->metal, s->png_path);
                printf("saved PNG: %s (%s)\n", s->png_path, ok ? "ok" : "FAILED");
            }
        }
        printf("ui headless run (Blood arm64 + owned Metal + CoreText R8 + BGRA8 icon atlas):\n");
        printf("  last frame: %u quads, %u icons, %u text runs, %u strokes, %u images, viewport %ux%u@%.0fx\n",
               s->last_quads, s->last_icons, s->last_runs, s->last_strokes, s->last_images, s->w_pt, s->h_pt, s->scale);
        printf("  frames: %u paint, %u relayout, %u rebuild\n", s->paint_n, s->relayout_n, s->rebuild_n);
        print_percentiles("  Metal submit", s->metal_us, s->metal_n);
    }
    // Stop every callback that still names s before the memory it points at goes away. AppKit
    // owns these: left attached, the next setFrameSize:/windowWillClose:/display link tick would
    // lock the destroyed mutex and write through freed memory.
    cancel_hide_trim(s);
    ui_metal_set_icon_ready_cb(s->metal, NULL, NULL);
    ui_metal_set_shader_ready_cb(s->metal, NULL, NULL);
    ui_metal_set_post_pass(s->metal, NULL, NULL);
    ui_metal_set_overlay_layer(s->metal, NULL);
    for (int i = 0; i < MAX_HOTKEYS; i++) if (s->hotkeys[i].used) (void)unregister_hotkey_shell(s, s->hotkeys[i].id);
    if (s->hotkey_handler) {
        RemoveEventHandler(s->hotkey_handler);
        s->hotkey_handler = NULL;
    }
    if (!s->headless) {
        @autoreleasepool {
            detach_appkit(s);
        }
    }
    teardown_quit_signals(s);
    ui_mac_a11y_destroy(s->a11y);
    s->a11y = NULL;
    ui_metal_destroy(s->metal);
    s->metal = NULL;
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->mu);
    free(s);
}

uint64_t blood_ui_close(uint64_t host) {
    MacShell *s = release_shell_slot(host);
    if (!s) return 0;
    finish_close_shell(s);
    return 0;
}

uint64_t blood_ui_capabilities(void) { return UI_CAP_MAC_ALL; }
