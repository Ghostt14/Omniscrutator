// Switchblade macOS panel lifecycle, screen placement, headless stepper & transient pasteboard transaction
// (libs/switchblade_host/mac/desktop_mac.m).
#include "desktop_internal.h"
#include "panel_placement.h"
#include "launcher_import.h"
#include "import_review.h"
#include <crt_externs.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

_Atomic bool g_ax_perm_prompt_active = false;
_Atomic uint64_t g_ax_perm_prompt_gen = 0;
_Atomic(SwitchbladeDesktop *) g_desktop = NULL;
_Atomic uint64_t g_active_host = 0uLL;

bool switchblade_desktop_is_headless(void) {
    SwitchbladeDesktop *d = atomic_load(&g_desktop);
    return !d || d->headless;
}

uint64_t switchblade_desktop_attached_host(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    return d ? d->host : 0uLL;
}

uint64_t switchblade_desktop_live_host(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    return (d && !d->headless) ? d->host : 0uLL;
}

void switchblade_desktop_notify_host(uint64_t host, int32_t menu_a) {
    if (host == 0uLL) return;
    SwitchbladeDesktop *d = desktop_for(host);
    if (d) on_async_data_ready(d, menu_a);
}

void switchblade_desktop_notify_b(uint64_t host, int32_t menu_a, int32_t b) {
    if (host == 0uLL) return;
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || desktop_current() != d || d->headless) return;
    desktop_post_menu(d, menu_a, b);
}

void desktop_yield_window_for_system_ui(void) {
    if (desktop_is_headless()) return;
    void (^yield_ui)(void) = ^{
        SwitchbladeDesktop *d = desktop_current();
        if (!d || d->headless) return;
        NSWindow *win = desktop_window(d);
        if (win) {
            win.level = NSNormalWindowLevel;
            [win orderBack:nil];
        }
        [NSApp deactivate];
    };
    if ([NSThread isMainThread]) {
        yield_ui();
    } else {
        dispatch_async(dispatch_get_main_queue(), yield_ui);
    }
}

// The panel is a non-activating key panel (#74): it goes front and key while the app the user came
// from stays active, so none of these paths activate NSApp.
void desktop_reassert_key(SwitchbladeDesktop *d, bool restore_status_level) {
    if (atomic_load(&g_ax_perm_prompt_active)) return;
    if (d) atomic_store(&d->last_show_ns, desktop_now_ns(d));
    dispatch_async(dispatch_get_main_queue(), ^{
        if (desktop_current() != d || d->headless) return;
        if (atomic_load(&g_ax_perm_prompt_active)) return;
        NSWindow *win = desktop_window(d);
        if (!win) return;
        if (restore_status_level && !launcher_import_panel_active() && !gui2_knobs_prompt_active()) win.level = NSStatusWindowLevel;
        if (!atomic_load(&d->visible)) return;
        atomic_store(&d->last_show_ns, desktop_now_ns(d));
        (void)blood_ui_set_visible(d->host, 1uLL);
    });
}

// Asks the Blood loop, one main-runloop turn after a show, to confirm the panel took key.
static void desktop_schedule_focus_check(SwitchbladeDesktop *d) {
    if (!d || d->headless || d->host == 0) return;
    uint64_t host_id = d->host;
    uint64_t gen = ++d->focus_check_gen;
    dispatch_async(dispatch_get_main_queue(), ^{
        SwitchbladeDesktop *cur = desktop_for(host_id);
        if (!cur || cur->headless || !atomic_load(&cur->visible) || cur->focus_check_gen != gen) return;
        desktop_post_menu(cur, SWITCHBLADE_MENU_FOCUS_CHECK, 0);
    });
}

void desktop_position_panel_on_active_screen(SwitchbladeDesktop *d) {
    NSWindow *win = desktop_window(d);
    if (!win) return;
    NSPoint mouse = [NSEvent mouseLocation];
    NSScreen *target = [NSScreen mainScreen];
    for (NSScreen *scr in [NSScreen screens]) {
        if (panel_screen_contains_mouse(mouse, scr.frame)) {
            target = scr;
            break;
        }
    }
    if (!target) return;
    NSRect frame = desktop_resolve_panel_frame(d, target.frame, target.visibleFrame,
                                               blood_ui_ui_scale(d->host), win.frame);
    blood_ui_set_logical_size(d->host, d->w_pt, d->h_pt);
    [win setFrame:frame display:NO];
    CGFloat sc = win.backingScaleFactor;
    if (sc >= 1.0) d->scale = (float)sc;
}

// ============================================================================
// Panel Lifecycle, Blur Guards, Drag, Headless Step & Frame Sync
// ============================================================================

uint64_t switchblade_mac_attach_panel(uint64_t host, uint64_t corner_radius_q4, uint64_t start_hidden) {
    if (host == 0) return 0;
    (void)g2_dataless_enter(); // Never block the main thread materializing offloaded cloud files.
    SwitchbladeDesktop *prev = desktop_current();
    if (prev) (void)switchblade_mac_detach_panel(prev->host);

    SwitchbladeDesktop *d = calloc(1, sizeof(SwitchbladeDesktop));
    if (!d) return 0;
    if (mach_timebase_info(&d->tb) != KERN_SUCCESS || d->tb.numer == 0 || d->tb.denom == 0) {
        d->tb.numer = 1;
        d->tb.denom = 1;
    }
    pthread_mutex_init(&d->ax_mu, NULL);
    atomic_init(&d->last_show_ns, 0uLL);
    d->host = host;
    d->corner_radius = (float)corner_radius_q4 / 16.0f;
    d->w_pt = 750u;
    d->h_pt = 460u;
    d->scale = 2.0f;
    atomic_store(&d->visible, (start_hidden & 1uLL) == 0uLL);
    if ((start_hidden & 2uLL) != 0uLL) {
        d->headless = true;
        d->headless_daemon = true;
    }

    parse_headless_argv(d);
    NSWindow *win = (__bridge NSWindow *)blood_mac_nswindow(host);
    if (!win) d->headless = true;

    atomic_store(&g_desktop, d);
    atomic_store(&g_active_host, host);

    d->thumbs = switchblade_thumbs_create(host, d->headless);

    if (d->headless) return 1uLL;

    gui2_notify_install_delegate();
    switchblade_url_attach(host);
    switchblade_drop_attach(host);
    desktop_drag_attach(host);

    @autoreleasepool {
        dispatch_async(ax_serial_queue(), ^{ ax_init_global_timeout(); });
        ax_access_watch(d);
        d->pb_last_change_count = [NSPasteboard generalPasteboard].changeCount;

        NSRect wf = win.frame;
        float init_ui_sc = blood_ui_ui_scale(host);
        if (wf.size.width >= 10.0 && wf.size.height >= 10.0) {
            d->w_pt = (uint32_t)lround(wf.size.width / (double)init_ui_sc);
            d->h_pt = (uint32_t)lround(wf.size.height / (double)init_ui_sc);
        }
        win.level = NSStatusWindowLevel;
        win.collectionBehavior |= NSWindowCollectionBehaviorIgnoresCycle;
        win.canHide = NO;
        win.animationBehavior = NSWindowAnimationBehaviorNone;
        win.movableByWindowBackground = NO;
        (void)panel_placement_store_resolve_path(d->placement_path, sizeof(d->placement_path), d->headless);
        desktop_position_panel_on_active_screen(d);

        NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
        d->screen_obs = [nc addObserverForName:NSApplicationDidChangeScreenParametersNotification
                                        object:nil
                                         queue:[NSOperationQueue mainQueue]
                                    usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            if (desktop_current() != d || d->headless || !atomic_load(&d->visible)) return;
            desktop_position_panel_on_active_screen(d);
            if (d->knobs_want_open && d->knobs_ctrl) {
                gui2_knobs_set_visible(d->knobs_ctrl, true, launcher_card_screen_rect(d));
            }
        }];
        d->key_obs = [nc addObserverForName:NSWindowDidBecomeKeyNotification
                                     object:win
                                      queue:[NSOperationQueue mainQueue]
                                 usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            ax_access_on_key();
            atomic_store(&g_ax_perm_prompt_active, false);
            if (desktop_current() == d && !d->headless && atomic_load(&d->visible)) {
                switchblade_contacts_on_focus(d->host);
                NSWindow *w = desktop_window(d);
                if (w && !gui2_sys_quicklook_visible() && !launcher_import_panel_active() && !gui2_knobs_prompt_active()) w.level = NSStatusWindowLevel;
            }
        }];
        NSNotificationCenter *wsnc = NSWorkspace.sharedWorkspace.notificationCenter;
        d->ws_wake_obs = [wsnc addObserverForName:NSWorkspaceDidWakeNotification
                                           object:nil
                                            queue:[NSOperationQueue mainQueue]
                                       usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            if (desktop_current() == d) switchblade_desktop_notify_host(d->host, SWITCHBLADE_MENU_SYSTEM_WAKE);
        }];
        d->ws_app_obs = [wsnc addObserverForName:NSWorkspaceDidActivateApplicationNotification
                                          object:nil
                                           queue:[NSOperationQueue mainQueue]
                                      usingBlock:^(NSNotification * _Nonnull note) {
            if (desktop_current() != d) return;
            NSRunningApplication *app = note.userInfo[NSWorkspaceApplicationKey];
            if (!app) return;
            pid_t apid = app.processIdentifier;
            if (apid > 0 && apid != getpid()) {
                pthread_mutex_lock(&d->ax_mu);
                if (d->ax.pid && d->ax.pid != apid) d->ax.displaced = true;
                pthread_mutex_unlock(&d->ax_mu);
                if (![app.bundleIdentifier isEqualToString:@"com.apple.loginwindow"])
                    atomic_store(&d->last_external_pid, (int32_t)apid);
            }
        }];

        // Dark or Light Mode changed, by hand, on the sunset schedule or from another app: tell the
        // launcher which it is now.
        d->appearance_obs = [[NSDistributedNotificationCenter defaultCenter] addObserverForName:@"AppleInterfaceThemeChangedNotification"
                                                                                         object:nil
                                                                                          queue:[NSOperationQueue mainQueue]
                                                                                     usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            if (desktop_current() != d || d->headless) return;
            desktop_post_menu(d, SWITCHBLADE_MENU_APPEARANCE_CHANGED, switchblade_mac_system_is_dark() != 0uLL ? 1 : 0);
        }];

        int32_t launch_prev = blood_ui_launch_prev_pid(host);
        if (launch_prev > 0 && launch_prev != (int32_t)getpid()) {
            atomic_store(&d->last_external_pid, launch_prev);
        }

        if (atomic_load(&d->visible)) {
            atomic_store(&d->last_show_ns, desktop_now_ns(d));
            uint64_t ax_seq = ax_capture_metadata(d);
            ax_capture_after_show(d, ax_seq);
            [NSApp unhideWithoutActivation];
            [win orderFrontRegardless];
            [win makeKeyAndOrderFront:nil];
            switchblade_snippets_on_panel_visible(true);
            desktop_schedule_focus_check(d);
        } else {
            switchblade_hide_trim_set_hidden(true);
        }
    }
    return 1uLL;
}

uint64_t switchblade_mac_on_set_visible(uint64_t host, uint64_t visible) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d) return 0;
    bool vis = (visible != 0uLL);
    bool was_vis = atomic_exchange(&d->visible, vis);
    if (d->headless) return 1uLL;

    @autoreleasepool {
        NSWindow *win = desktop_window(d);
        if (vis) {
            switchblade_hide_trim_set_hidden(false);
            atomic_store(&g_ax_perm_prompt_active, false);
            if (!was_vis) desktop_perm_prompt_reset_on_show(&d->perm_guard, desktop_perm_prompt_mask());
            atomic_store(&d->last_show_ns, desktop_now_ns(d));
            if (win) {
                if (!launcher_import_panel_active() && !gui2_knobs_prompt_active()) win.level = NSStatusWindowLevel;
                if (!was_vis || !win.isVisible) {
                    desktop_position_panel_on_active_screen(d);
                    desktop_begin_summon_lift(d, win);
                } else {
                    desktop_cancel_summon_motion(win, true);
                }
            }
            uint64_t ax_seq = ax_capture_metadata(d);
            ax_capture_after_show(d, ax_seq);
            switchblade_snippets_on_panel_visible(true);
            if (d->knobs_want_open && d->knobs_ctrl) {
                gui2_knobs_set_visible(d->knobs_ctrl, true, launcher_card_screen_rect(d));
            }
            switchblade_summon_keys_on_visible(true);
            desktop_schedule_focus_check(d);
        } else {
            d->focus_check_gen++;
            switchblade_summon_keys_on_visible(false);
            uint64_t gen = ++d->summon_gen;
            if (win) {
                if (!win.isVisible) {
                    desktop_cancel_summon_motion(win, true);
                } else {
                    desktop_cancel_summon_motion(win, false);
                    uint64_t host_id = d->host;
                    dispatch_async(dispatch_get_main_queue(), ^{
                        @autoreleasepool {
                            SwitchbladeDesktop *cur = desktop_for(host_id);
                            if (!cur || cur->headless || atomic_load(&cur->visible) || cur->summon_gen != gen) return;
                            desktop_cancel_summon_motion(desktop_window(cur), true);
                        }
                    });
                }
            }
            switchblade_snippets_on_panel_visible(false);
            if (d->camera_ctrl && atomic_exchange(&d->camera_active, false)) {
                gui2_camera_stop(d->camera_ctrl);
                (void)blood_ui_clear_external_texture(d->host, SWITCHBLADE_CAMERA_EXTERNAL_SLOT);
            }
            gui2_sys_quicklook_close();
            switchblade_thumbs_release_previews(d->thumbs);
            if ([NSColorPanel sharedColorPanelExists] && [[NSColorPanel sharedColorPanel] isVisible]) {
                [[NSColorPanel sharedColorPanel] orderOut:nil];
            }
            if (d->knobs_ctrl) gui2_knobs_set_visible(d->knobs_ctrl, false, NSZeroRect);
            // Trim persisted clipboard blobs and empty libmalloc regions after staying hidden for 5 s.
            switchblade_hide_trim_set_hidden(true);
        }
    }
    return 1uLL;
}

uint64_t switchblade_mac_set_panel_height(uint64_t host, uint64_t h_pt, uint64_t sync_tx) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d) return 0;
    if (h_pt < 56uLL) h_pt = 56uLL;
    if (h_pt > 460uLL) h_pt = 460uLL;
    uint32_t next_h = (uint32_t)h_pt;
    float ui_sc = blood_ui_ui_scale(host);
    CGFloat phys_w = round((CGFloat)d->w_pt * (CGFloat)ui_sc);
    CGFloat phys_h = round((CGFloat)next_h * (CGFloat)ui_sc);
    if (d->headless) {
        d->h_pt = next_h;
        blood_ui_set_logical_size(host, d->w_pt, next_h);
        return 1uLL;
    }

    @autoreleasepool {
        NSWindow *win = desktop_window(d);
        if (!win) {
            d->h_pt = next_h;
            return 1uLL;
        }
        NSRect f = win.frame;
        if (next_h == d->h_pt && fabs(f.size.height - phys_h) < 0.5 && fabs(f.size.width - phys_w) < 0.5) {
            return 1uLL;
        }
        d->h_pt = next_h;
        blood_ui_set_logical_size(host, d->w_pt, next_h);
        CGFloat top_y = f.origin.y + f.size.height;
        NSRect nf = NSMakeRect(f.origin.x, top_y - phys_h, phys_w, phys_h);
        if (sync_tx != 0uLL) {
            // Keep the resize inside the thread's open implicit CATransaction (no premature
            // commit!) so the immediately following presentsWithTransaction Metal drawable
            // attaches to the same transaction and commits atomically on one vsync.
            [CATransaction setDisableActions:YES];
            [win setFrame:nf display:NO];
        } else {
            [win setFrame:nf display:NO];
            [win invalidateShadow];
        }
    }
    return 1uLL;
}

DESKTOP_INTERNAL void ax_open_dialog_shutdown(SwitchbladeDesktop *d);
uint64_t switchblade_mac_detach_panel(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d) return 0;
    atomic_store(&d->visible, false);
    switchblade_hide_trim_cancel();
    atomic_store(&d->camera_active, false);
    if (atomic_load(&g_active_host) == d->host) atomic_store(&g_active_host, 0uLL);

    if (!d->headless) {
        switchblade_clip_watch_shutdown(d);
        ax_access_unwatch(d);
        switchblade_url_detach(host);
        switchblade_drop_detach(host);
        desktop_drag_detach(host);
        @autoreleasepool {
            (void)switchblade_mac_set_menu_bar_visible(host, 0uLL);
            NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
            if (d->screen_obs) { [nc removeObserver:d->screen_obs]; d->screen_obs = nil; }
            if (d->key_obs) { [nc removeObserver:d->key_obs]; d->key_obs = nil; }
            if (d->ws_wake_obs) { [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:d->ws_wake_obs]; d->ws_wake_obs = nil; }
            if (d->ws_app_obs) { [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:d->ws_app_obs]; d->ws_app_obs = nil; }
            if (d->appearance_obs) { [[NSDistributedNotificationCenter defaultCenter] removeObserver:d->appearance_obs]; d->appearance_obs = nil; }
        }
    }

    if (d->camera_ctrl) {
        (void)blood_ui_clear_external_texture(d->host, SWITCHBLADE_CAMERA_EXTERNAL_SLOT);
        gui2_camera_destroy(d->camera_ctrl);
        d->camera_ctrl = NULL;
    }
    (void)switchblade_mac_ctl_stop(host);
    switchblade_snippets_on_panel_visible(false);
    switchblade_snippets_shutdown();
    if (!d->headless) switchblade_summon_keys_shutdown();
    switchblade_contacts_shutdown();
    switchblade_confetti_shutdown(d->host);
    switchblade_http_shutdown(d->host);
    if (d->thumbs) {
        switchblade_thumbs_destroy(d->thumbs);
        d->thumbs = NULL;
    }
    (void)switchblade_mac_watch_stop(host);
    dispatch_sync(ax_serial_queue(), ^{});
    ax_open_dialog_shutdown(d);
    pthread_mutex_lock(&d->ax_mu);
    if (d->ax.selection) {
        CFRelease(d->ax.selection);
        d->ax.selection = NULL;
    }
    pthread_mutex_unlock(&d->ax_mu);
    if (d->knobs_ctrl) { @autoreleasepool { gui2_knobs_destroy(d->knobs_ctrl); } d->knobs_ctrl = NULL; }
    free(d->knobs_presets_tsv); d->knobs_presets_tsv = NULL; d->knobs_presets_len = 0;
    pthread_mutex_destroy(&d->ax_mu);
    SwitchbladeDesktop *expected = d;
    (void)atomic_compare_exchange_strong(&g_desktop, &expected, NULL);
    free(d);
    return 1uLL;
}

uint64_t switchblade_mac_should_suppress_blur(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || d->headless || !atomic_load(&d->visible)) return 0;
    uint64_t now = desktop_now_ns(d);
    if (desktop_perm_prompt_suppresses(&d->perm_guard, desktop_perm_prompt_mask(), now)) return 1uLL;
    if (d->camera_ctrl && atomic_load(&d->camera_active)) {
        if (gui2_camera_status_code(d->camera_ctrl) == 2u) return 1uLL;
    }
    if (atomic_load(&d->file_drag_active) || gui2_sys_quicklook_visible() || launcher_import_panel_active() || gui2_knobs_prompt_active()) return 1uLL;
    @autoreleasepool {
        if ([NSColorPanel sharedColorPanelExists] && [[NSColorPanel sharedColorPanel] isVisible]) return 1uLL;
    }
    if (atomic_load(&g_ax_perm_prompt_active)) {
        if (!switchblade_mac_ax_is_trusted()) return 1uLL;
        atomic_store(&g_ax_perm_prompt_active, false);
    }
    uint64_t last_show = atomic_load(&d->last_show_ns);
    if (now >= last_show && (now - last_show) < 180000000uLL) return 1uLL;
    return 0uLL;
}

uint64_t switchblade_mac_reassert_panel_key(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || d->headless || !atomic_load(&d->visible)) return 0uLL;
    if (atomic_load(&g_ax_perm_prompt_active) || launcher_import_panel_active() || gui2_knobs_prompt_active()) return 0uLL;
    @autoreleasepool {
        NSWindow *win = desktop_window(d);
        if (!win) return 0uLL;
        pid_t active = NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
        pthread_mutex_lock(&d->ax_mu);
        bool moved = d->ax.pid && active > 0 && active != getpid() && active != d->ax.pid;
        pthread_mutex_unlock(&d->ax_mu);
        if (moved) return 0uLL;
        atomic_store(&d->last_show_ns, desktop_now_ns(d));
        win.level = NSStatusWindowLevel;
        (void)blood_ui_set_visible(host, 1uLL);
        return win.isKeyWindow ? 1uLL : 0uLL;
    }
}

uint64_t switchblade_mac_import_review(uint64_t host, const uint8_t *text, uint64_t len, uint64_t ready, uint64_t skipped, uint64_t expanding) { return launcher_import_review(host, text, len, ready, skipped, expanding); }
int64_t switchblade_mac_import_password(uint64_t host, uint64_t retry, uint8_t *buf, uint64_t cap) { return launcher_import_password(host, retry, buf, cap); }
int64_t switchblade_mac_pick_import(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (host == 0) return 0;
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || d->headless || ![NSThread isMainThread]) return 0;
    if (!buf || cap == 0) return -1;
    if (!launcher_import_begin()) return 0;
    @autoreleasepool {
        NSWindow *win = desktop_window(d);
        if (win && atomic_load(&d->visible)) win.level = NSNormalWindowLevel;
        int64_t rc = launcher_import_pick_modal(buf, cap);
        launcher_import_end();
        if (desktop_current() == d) (void)switchblade_mac_reassert_panel_key(host);
        return rc;
    }
}

void on_async_data_ready(void *ctx, int32_t menu_a) {
    SwitchbladeDesktop *d = (SwitchbladeDesktop *)ctx;
    if (!d || desktop_current() != d) return;
    desktop_post_menu(d, menu_a, 0);
    if ((menu_a == SWITCHBLADE_MENU_SCHEDULE_READY && gui2_sys_schedule_perm_take_refocus()) ||
        (menu_a == SWITCHBLADE_MENU_CONTACTS_READY && gui2_contacts_perm_take_refocus()) ||
        (menu_a == SWITCHBLADE_MENU_MEDIA_READY && gui2_media_perm_take_refocus())) {
        desktop_reassert_key(d, false);
    }
}

void switchblade_post_oc_ready(void *host_ctx, int32_t menu_a) {
    SwitchbladeDesktop *d = desktop_from_oc_ctx(host_ctx);
    if (!d || d->headless) return;
    desktop_post_menu(d, menu_a, 0);
}

#define SWITCHBLADE_PASTE_SNAPSHOT_MAX_BYTES (32u * 1024u * 1024u)
#define SWITCHBLADE_PASTE_RESTORE_DELAY_MS   140

static pthread_mutex_t g_paste_tx_mu = PTHREAD_MUTEX_INITIALIZER;
static NSArray<NSArray<NSArray *> *> *g_paste_saved_items = nil;
static bool      g_paste_saved_valid = false;
static bool      g_paste_saved_skip_restore = false;
static NSInteger g_paste_written_cc  = -1;

// Snapshots NSPasteboard items under g_paste_tx_mu only when every item and UTI can be restored
// losslessly within SWITCHBLADE_PASTE_SNAPSHOT_MAX_BYTES (32 MiB):
// - Short single-line text paste-back / snippet expansion checks pasteboard_has_lazy_promises(pb)
//   up front and injects Unicode directly via CGEventKeyboardSetUnicodeString so promised Finder
//   or design-tool clipboards remain completely untouched.
// - When NSPasteboard must be used (images or multi-line blocks) and the existing pasteboard cannot be
//   read (nil pasteboardItems/types/data) or holds any promised or > 32 MiB UTI, g_paste_saved_skip_restore
//   is latched and pasteboard_restore_if_unchanged skips destructive clearContents + partial writeObjects:
//   so it never wipes the clipboard blank or writes back a corrupted item stripped of its representations.
static NSArray<NSArray<NSArray *> *> *pasteboard_snapshot_items(NSPasteboard *pb) {
    g_paste_saved_skip_restore = false;
    NSArray<NSPasteboardItem *> *items = pb.pasteboardItems;
    // AppKit returns nil on a retrieval error and @[] for a genuinely empty pasteboard.
    if (!items || pasteboard_items_have_lazy_promises(items)) {
        g_paste_saved_skip_restore = true;
        return @[];
    }
    if (items.count == 0) return @[];
    NSMutableArray<NSArray<NSArray *> *> *saved = [NSMutableArray arrayWithCapacity:items.count];
    size_t total_bytes = 0;
    for (NSPasteboardItem *item in items) {
        NSArray<NSPasteboardType> *types = item.types;
        if (!types) { g_paste_saved_skip_restore = true; return @[]; }
        if (types.count == 0) continue;
        NSMutableArray<NSArray *> *pairs = [NSMutableArray arrayWithCapacity:types.count];
        for (NSPasteboardType type in types) {
            NSData *data = [item dataForType:type];
            if (!data) {
                g_paste_saved_skip_restore = true;
                return @[];
            }
            size_t len = (size_t)data.length;
            if (len > SWITCHBLADE_PASTE_SNAPSHOT_MAX_BYTES ||
                total_bytes + len > SWITCHBLADE_PASTE_SNAPSHOT_MAX_BYTES) {
                g_paste_saved_skip_restore = true;
                return @[];
            }
            total_bytes += len;
            [pairs addObject:@[[type copy], [data copy]]];
        }
        if (pairs.count > 0) [saved addObject:pairs];
    }
    return saved;
}

void pasteboard_restore_if_unchanged(SwitchbladeDesktop *d, NSInteger written_cc) {
    @autoreleasepool {
        pthread_mutex_lock(&g_paste_tx_mu);
        if (!g_paste_saved_valid || g_paste_written_cc != written_cc) {
            pthread_mutex_unlock(&g_paste_tx_mu);
            return;
        }
        NSArray<NSArray<NSArray *> *> *saved = g_paste_saved_items;
        bool skip_restore = g_paste_saved_skip_restore;
        g_paste_saved_items = nil;
        g_paste_saved_valid = false;
        g_paste_saved_skip_restore = false;
        g_paste_written_cc  = -1;

        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        if (skip_restore || pb.changeCount != written_cc) {
            pthread_mutex_unlock(&g_paste_tx_mu);
            return;
        }
        [pb clearContents];
        if (saved.count > 0) {
            NSMutableArray<NSPasteboardItem *> *restored = [NSMutableArray arrayWithCapacity:saved.count];
            for (NSArray<NSArray *> *pairs in saved) {
                NSPasteboardItem *pi = [[NSPasteboardItem alloc] init];
                bool any_set = false;
                for (NSArray *pair in pairs) {
                    if (pair.count == 2) {
                        NSPasteboardType t = pair[0];
                        NSData *bytes = pair[1];
                        if ([pi setData:bytes forType:t]) any_set = true;
                    }
                }
                if (any_set) [restored addObject:pi];
            }
            if (restored.count > 0) {
                [pb writeObjects:restored];
            }
        }
        NSInteger restored_cc = pb.changeCount;
        if (d && desktop_current() == d) {
            d->pb_last_change_count = restored_cc;
        }
        pthread_mutex_unlock(&g_paste_tx_mu);
    }
}

bool desktop_prepare_paste_target(
    SwitchbladeDesktop *d,
    pid_t *out_prev_pid,
    uint64_t *out_expected_seq,
    bool *out_panel_visible
) {
    if (IsSecureEventInputEnabled()) {
        fprintf(stderr, "switchblade: paste_back skipped (secure_event_input=1)\n");
        return false;
    }
    if (!ax_can_post_events()) {
        fprintf(stderr, "switchblade: paste_back skipped (posting unavailable)\n");
        return false;
    }

    bool panel_visible = atomic_load(&d->visible);
    pid_t self_pid = getpid();
    pid_t prev_pid = 0;
    pthread_mutex_lock(&d->ax_mu);
    prev_pid = d->ax.pid;
    uint64_t expected_seq = d->ax.seq;
    pthread_mutex_unlock(&d->ax_mu);

    if (!panel_visible) {
        NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
        if (front && front.processIdentifier != self_pid) prev_pid = front.processIdentifier;
    }
    if (prev_pid <= 0 || prev_pid == self_pid) {
        pid_t fallback = (pid_t)atomic_load(&d->last_external_pid);
        if (fallback > 0 && fallback != self_pid) prev_pid = fallback;
    }
    if (prev_pid <= 0 || prev_pid == self_pid) {
        fprintf(stderr, "switchblade: paste_back skipped (no external prev_pid)\n");
        return false;
    }

    NSRunningApplication *prev = [NSRunningApplication runningApplicationWithProcessIdentifier:prev_pid];
    if (!prev || prev.terminated) {
        fprintf(stderr, "switchblade: paste_back skipped (prev_pid %d gone)\n", (int)prev_pid);
        return false;
    }

    *out_prev_pid = prev_pid;
    *out_expected_seq = expected_seq;
    *out_panel_visible = panel_visible;
    return true;
}

// A hidden AI rewrite has already waited for focus and re-read the exact selection.
// Post in this main-queue turn: the normal 70 ms activation delay would reopen the race.
bool desktop_paste_verified_text(SwitchbladeDesktop *d, pid_t pid, uint64_t seq, NSString *answer) {
    CGKeyCode key = layout_cmd_keycode_for_char('v', (CGKeyCode)0x09);
    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    if (!src) return false;
    NSInteger written = -1;
    bool ok = desktop_paste_tx_write(d, true, &written, ^bool(NSPasteboard *pb) {
        [pb clearContents];
        return [pb setString:answer forType:NSPasteboardTypeString];
    });
    pthread_mutex_lock(&d->ax_mu);
    ok = ok && d->ax.seq == seq;
    pthread_mutex_unlock(&d->ax_mu);
    ok = ok && desktop_target_still_focused(pid) && NSPasteboard.generalPasteboard.changeCount == written;
    if (ok) ok = desktop_post_synth_key(src, key, kCGEventFlagMaskCommand, NULL, 0);
    CFRelease(src);
    if (ok) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, SWITCHBLADE_PASTE_RESTORE_DELAY_MS * NSEC_PER_MSEC),
                       dispatch_get_main_queue(), ^{ pasteboard_restore_if_unchanged(d, written); });
    } else {
        pasteboard_restore_if_unchanged(d, written);
    }
    return ok;
}

// Both paste paths run on the AppKit main thread. Keep 0 for rejection and 1 for synchronous hosts.
int32_t desktop_paste_ticket(void) {
    static int32_t last = 1;
    last = (last == INT32_MAX) ? 2 : last + 1;
    return last;
}

static void desktop_schedule_paste_cmd_v(
    int32_t ticket,
    uint64_t host,
    SwitchbladeDesktop *d,
    pid_t prev_pid,
    uint64_t expected_seq,
    bool panel_visible,
    NSInteger written_cc,
    uint64_t cursor_back
) {
    if (panel_visible) {
        (void)switchblade_mac_on_set_visible(host, 0uLL);
        (void)blood_ui_hide_to_app(host, (int32_t)prev_pid);
    }

    CGKeyCode v_kc = layout_cmd_keycode_for_char((unichar)'v', (CGKeyCode)0x09);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(70 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        if (desktop_current() != d) return;
        pthread_mutex_lock(&d->ax_mu);
        bool same_ctx = (d->ax.seq == expected_seq);
        pthread_mutex_unlock(&d->ax_mu);
        bool sent = false;
        if (same_ctx && desktop_target_still_focused(prev_pid) &&
            NSPasteboard.generalPasteboard.changeCount == written_cc) {
            CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
            if (src) {
                sent = desktop_post_synth_key(src, v_kc, kCGEventFlagMaskCommand, NULL, 0);
                CFRelease(src);
            }
        }
        desktop_post_menu(d, SWITCHBLADE_MENU_PASTE_DISPATCHED, sent ? ticket : -ticket);
        if (!sent) {
            pasteboard_restore_if_unchanged(d, written_cc);
            return;
        }
        if (cursor_back > 0uLL && cursor_back <= DESKTOP_CURSOR_BACK_MAX) {
            // Step the caret back after the paste lands and before the pasteboard is restored.
            dispatch_after(
                dispatch_time(DISPATCH_TIME_NOW, (int64_t)(DESKTOP_CURSOR_ARROW_DELAY_MS * NSEC_PER_MSEC)),
                dispatch_get_main_queue(),
                ^{
                    if (desktop_current() != d || !desktop_target_still_focused(prev_pid)) return;
                    pthread_mutex_lock(&d->ax_mu);
                    bool same_ctx_now = (d->ax.seq == expected_seq);
                    pthread_mutex_unlock(&d->ax_mu);
                    if (!same_ctx_now) return;
                    CGEventSourceRef arrow_src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
                    if (!arrow_src) return;
                    (void)desktop_post_left_arrows(arrow_src, prev_pid, cursor_back);
                    CFRelease(arrow_src);
                }
            );
        }
        dispatch_after(
            dispatch_time(DISPATCH_TIME_NOW, (int64_t)(SWITCHBLADE_PASTE_RESTORE_DELAY_MS * NSEC_PER_MSEC)),
            dispatch_get_main_queue(),
            ^{
                pasteboard_restore_if_unchanged(d, written_cc);
            }
        );
    });
}

bool desktop_paste_tx_write(SwitchbladeDesktop *d, bool restore_on_fail, NSInteger *out_written_cc, bool (^write_pb)(NSPasteboard *pb)) {
    pthread_mutex_lock(&g_paste_tx_mu);
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    bool reuse_saved = (g_paste_saved_valid && pb.changeCount == g_paste_written_cc);
    NSArray<NSArray<NSArray *> *> *saved = reuse_saved
        ? g_paste_saved_items
        : pasteboard_snapshot_items(pb);
    bool skip_restore = g_paste_saved_skip_restore;
    bool ok = write_pb(pb);
    if (!ok && !restore_on_fail) {
        if (!reuse_saved) g_paste_saved_skip_restore = false;
        pthread_mutex_unlock(&g_paste_tx_mu);
        if (out_written_cc) *out_written_cc = -1;
        return false;
    }
    if (ok && !skip_restore) [pb setString:@"" forType:@"org.nspasteboard.TransientType"];
    NSInteger written_cc = pb.changeCount;
    d->pb_last_change_count = written_cc;
    g_paste_saved_items = saved;
    g_paste_saved_valid = true;
    g_paste_saved_skip_restore = skip_restore;
    g_paste_written_cc  = written_cc;
    pthread_mutex_unlock(&g_paste_tx_mu);
    if (out_written_cc) *out_written_cc = written_cc;
    return ok;
}

uint64_t desktop_run_paste_back_tx(uint64_t host, SwitchbladeDesktop *d, bool restore_on_fail, uint64_t cursor_back, bool (^write_pb)(NSPasteboard *pb)) {
    pid_t prev_pid = 0;
    uint64_t expected_seq = 0;
    bool panel_visible = false;
    if (!desktop_prepare_paste_target(d, &prev_pid, &expected_seq, &panel_visible)) return 0;

    NSInteger written_cc = -1;
    bool ok = desktop_paste_tx_write(d, restore_on_fail, &written_cc, write_pb);
    if (!ok) {
        if (restore_on_fail) pasteboard_restore_if_unchanged(d, written_cc);
        return 0;
    }
    int32_t ticket = desktop_paste_ticket();
    desktop_schedule_paste_cmd_v(ticket, host, d, prev_pid, expected_seq, panel_visible, written_cc, cursor_back);
    return (uint64_t)ticket;
}
