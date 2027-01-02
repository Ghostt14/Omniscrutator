// Panel chrome: window drag, Liquid Glass knobs bridge, NSStatusItem menu bar, live Dock icon & TCC/Spotlight prefs
// (libs/switchblade_host/mac/desktop_chrome_mac.m).
#include "desktop_internal.h"
#include "panel_placement.h"
#include "drag_snap_mac.h"
#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <math.h>
#include "status_item_mac.h"
#include <spawn.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static inline bool a11y_high_contrast_active(void) {
    NSWorkspace *ws = [NSWorkspace sharedWorkspace];
    return ws.accessibilityDisplayShouldIncreaseContrast || ws.accessibilityDisplayShouldReduceTransparency;
}

// Light glass, as src/glass.blood's glass_theme decides it: a fill brighter than linear luminance
// 0.5, which is sRGB 188. The native appearance and the app's ink flip at the same fill.
static bool glass_fill_is_light(uint32_t frgb) {
    if (!frgb) return false;
    uint32_t luma = 54u * ((frgb >> 16) & 0xFFu) + 183u * ((frgb >> 8) & 0xFFu) + 19u * (frgb & 0xFFu);
    return luma > 188u * 256u;
}

static void apply_native_glass_knobs(SwitchbladeDesktop *d) {
    if (!d || d->headless || d->host == 0) return;
    const SwitchbladeGlassKnobs *k = &d->knobs;
    bool hc = a11y_high_contrast_active();
    bool is_light = glass_fill_is_light(k->fill_rgb);

    float frost = k->backdrop_frost;
    if (hc && frost < 0.78f) frost = 0.78f;
    float tint = k->native_tint;
    if (hc && tint < 0.66f) tint = 0.66f;
    if (tint > 0.92f) tint = 0.92f;

    uint32_t frgb = k->fill_rgb ? (k->fill_rgb & 0xFFFFFFu) : 0x0E0E0Eu;
    uint8_t r8 = (uint8_t)((frgb >> 16) & 0xFFu);
    uint8_t g8 = (uint8_t)((frgb >> 8) & 0xFFu);
    uint8_t b8 = (uint8_t)(frgb & 0xFFu);
    float pr = 0.0f, pg = 0.0f, pb = 0.0f;
    switchblade_srgb_u8_to_p3_lin(r8, g8, b8, &pr, &pg, &pb);
    uint8_t tr = (uint8_t)roundf(switchblade_lin_to_srgb(pr) * 255.0f);
    uint8_t tg = (uint8_t)roundf(switchblade_lin_to_srgb(pg) * 255.0f);
    uint8_t tb = (uint8_t)roundf(switchblade_lin_to_srgb(pb) * 255.0f);

    GlassKnobs uk = {
        .glass_opacity = g2_clampf01(k->glass_opacity),
        .frost_opacity = g2_clampf01(frost),
        .tint_alpha = tint > 0.002f ? g2_clampf01(tint) : 0.0f,
        .corner_radius = d->corner_radius,
        .tint_rgb = ((uint32_t)tr << 16) | ((uint32_t)tg << 8) | (uint32_t)tb,
        .style = (!hc && k->native_style >= 0.5f) ? GlassStyle_Clear : GlassStyle_Regular,
        .appearance = is_light ? GlassAppearance_Light : GlassAppearance_Dark,
    };
    (void)blood_ui_set_glass(d->host, &uk, 1u);

    NSWindow *win = desktop_window(d);
    if (win) {
        win.hasShadow = (k->shadow_opacity > 0.02f);
        [win invalidateShadow];
    }
}

static void on_knobs_event(void *ctx, int32_t menu_a, int32_t menu_b, const SwitchbladeGlassKnobs *knobs) {
    SwitchbladeDesktop *d = (SwitchbladeDesktop *)ctx;
    if (!d) return;
    if (knobs && menu_a == SWITCHBLADE_MENU_GLASS_CHANGED) {
        d->knobs = *knobs;
        apply_native_glass_knobs(d);
    } else if (menu_a == SWITCHBLADE_MENU_KNOBS_CLOSED) {
        d->knobs_want_open = false;
        if (!d->headless && atomic_load(&d->visible)) desktop_reassert_key(d, false);
    }
    desktop_post_menu(d, menu_a, menu_b);
}

uint64_t switchblade_mac_start_drag(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || d->headless) return 0;
    @autoreleasepool {
        NSWindow *win = desktop_window(d);
        NSEvent *cur = [NSApp currentEvent];
        if (!win || !cur) return 0;
        if (cur.type == NSEventTypeLeftMouseDown || cur.type == NSEventTypeLeftMouseDragged) {
            return sb_drag_snap_run(d, win, cur) ? 1uLL : 0uLL;
        }
    }
    return 0uLL;
}

void desktop_drag_snap_cancel(void) {
    sb_drag_snap_cancel();
}

uint64_t switchblade_mac_reset_panel_position(uint64_t host) {
    if (host == 0) return 0uLL;
    if (!desktop_for(host)) return 0uLL;
    void (^apply)(void) = ^{
        SwitchbladeDesktop *cur = desktop_for(host);
        if (!cur) return;
        desktop_reset_panel_placement(cur);
        if (cur->headless) return;
        sb_drag_snap_cancel();
        @autoreleasepool {
            NSWindow *win = desktop_window(cur);
            if (!win) return;
            desktop_cancel_summon_motion(win, true);
            desktop_position_panel_on_active_screen(cur);
            [win invalidateShadow];
            if (cur->knobs_want_open && cur->knobs_ctrl && atomic_load(&cur->visible)) {
                gui2_knobs_set_visible(cur->knobs_ctrl, true, launcher_card_screen_rect(cur));
            }
        }
    };
    if ([NSThread isMainThread]) {
        apply();
    } else {
        dispatch_async(dispatch_get_main_queue(), apply);
    }
    return 1uLL;
}

uint64_t switchblade_mac_set_glass_knobs(uint64_t host, const SwitchbladeGlassKnobs *knobs, uint64_t count) {
    if (!knobs || count < 1) return 0;
    SwitchbladeGlassKnobs k = knobs[0];
    void (^apply)(void) = ^{
        SwitchbladeDesktop *d = desktop_for(host);
        if (!d) return;
        d->knobs = k;
        if (d->headless) {
            return;
        }
        @autoreleasepool {
            apply_native_glass_knobs(d);
            if (d->knobs_ctrl) gui2_knobs_sync(d->knobs_ctrl, &d->knobs);
        }
    };
    if ([NSThread isMainThread]) {
        if (!desktop_for(host)) return 0;
        apply();
    } else {
        dispatch_async(dispatch_get_main_queue(), apply);
    }
    return 1uLL;
}

uint64_t switchblade_mac_read_glass_knobs(uint64_t host, SwitchbladeGlassKnobs *knobs, uint64_t cap) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !knobs || cap < 1) return 0;
    knobs[0] = d->knobs;
    return 1uLL;
}

uint64_t switchblade_mac_set_glass_presets(uint64_t host, const uint8_t *tsv, uint64_t tsv_len) {
    if (tsv_len > 0 && !tsv) return 0;
    if (tsv_len > 65536uLL) return 0;
    NSData *copy = tsv_len > 0 ? [NSData dataWithBytes:tsv length:(NSUInteger)tsv_len] : [NSData data];
    void (^apply)(void) = ^{
        SwitchbladeDesktop *d = desktop_for(host);
        if (!d) return;
        uint8_t *buf = copy.length > 0 ? (uint8_t *)malloc(copy.length) : NULL;
        if (copy.length > 0 && !buf) return;
        if (buf) memcpy(buf, copy.bytes, copy.length);
        free(d->knobs_presets_tsv);
        d->knobs_presets_tsv = buf;
        d->knobs_presets_len = copy.length;
        if (!d->headless && d->knobs_ctrl) {
            @autoreleasepool { gui2_knobs_sync_presets(d->knobs_ctrl, buf, copy.length); }
        }
    };
    if ([NSThread isMainThread]) { if (!desktop_for(host)) return 0; apply(); }
    else { dispatch_async(dispatch_get_main_queue(), apply); }
    return 1uLL;
}

uint64_t switchblade_mac_read_glass_preset_name(uint64_t host, uint8_t *buf, uint64_t cap) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !d->knobs_ctrl || !buf || cap == 0) return 0;
    return gui2_knobs_take_pending_name(d->knobs_ctrl, buf, cap);
}

uint64_t switchblade_mac_toggle_knobs(uint64_t host, uint64_t mode) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d) return 0;
    bool next = (mode == 2uLL) ? !d->knobs_want_open : (mode != 0uLL);
    d->knobs_want_open = next;
    if (d->headless) return next ? 1uLL : 0uLL;
    @autoreleasepool {
        if (next && !d->knobs_ctrl) {
            d->knobs_ctrl = gui2_knobs_create(on_knobs_event, d);
            gui2_knobs_sync_presets(d->knobs_ctrl, d->knobs_presets_tsv, d->knobs_presets_len);
            gui2_knobs_sync(d->knobs_ctrl, &d->knobs);
        }
        if (d->knobs_ctrl) {
            gui2_knobs_set_visible(d->knobs_ctrl, next && atomic_load(&d->visible), launcher_card_screen_rect(d));
        }
    }
    return next ? 1uLL : 0uLL;
}

@interface SwitchbladeStatusItemTarget : NSObject
@property (nonatomic, assign) SwitchbladeDesktop *desktop;
- (void)onStatusItemClick:(id)sender;
- (void)onJoinNextMeeting:(id)sender;
- (void)onDismissMeeting:(id)sender;
- (void)onTurnOffKeepAwake:(id)sender;
- (void)onOpenSwitchblade:(id)sender;
- (void)onOpenSchedule:(id)sender;
- (void)onOpenSettings:(id)sender;
- (void)onHideMenuBarIcon:(id)sender;
- (void)onQuitSwitchblade:(id)sender;
@end

@implementation SwitchbladeStatusItemTarget
- (void)onStatusItemClick:(id)sender {
    (void)sender;
    SwitchbladeDesktop *d = self.desktop;
    if (!d || desktop_current() != d || d->headless || d->host == 0) return;
    NSEvent *ev = [NSApp currentEvent];
    bool show_menu = ev && (
        ev.type == NSEventTypeRightMouseUp ||
        ev.type == NSEventTypeRightMouseDown ||
        (ev.modifierFlags & (NSEventModifierFlagOption | NSEventModifierFlagControl)) != 0
    );
    if (!show_menu) {
        (void)blood_ui_post_event(d->host, SWITCHBLADE_EV_HOTKEY, 0u, 1, 0);
        return;
    }
    if (!d->status_item || !d->status_item.button) return;
    SwitchbladeStatusMenuActions actions = {
        .join_meeting = @selector(onJoinNextMeeting:),
        .dismiss_meeting = @selector(onDismissMeeting:),
        .turn_off_keep_awake = @selector(onTurnOffKeepAwake:),
        .open_app = @selector(onOpenSwitchblade:),
        .open_schedule = @selector(onOpenSchedule:),
        .open_settings = @selector(onOpenSettings:),
        .hide_icon = @selector(onHideMenuBarIcon:),
        .quit_app = @selector(onQuitSwitchblade:),
    };
    NSMenu *menu = switchblade_build_status_bar_menu(self, d->status_meeting, desktop_keep_awake_status(), actions);

    d->status_item.menu = menu;
    [d->status_item.button performClick:nil];
    if (d->status_item) d->status_item.menu = nil;
}

- (void)onJoinNextMeeting:(id)sender {
    (void)sender;
    SwitchbladeDesktop *d = self.desktop;
    if (d && desktop_current() == d) desktop_post_menu(d, SWITCHBLADE_MENU_STATUS_JOIN_MEETING, 0);
}

- (void)onDismissMeeting:(id)sender {
    (void)sender;
    SwitchbladeDesktop *d = self.desktop;
    if (d && desktop_current() == d && !d->headless) desktop_post_menu(d, SWITCHBLADE_MENU_STATUS_DISMISS_MEETING, 0);
}

- (void)onOpenSchedule:(id)sender {
    (void)sender;
    SwitchbladeDesktop *d = self.desktop;
    if (d && desktop_current() == d && !d->headless) desktop_post_menu(d, SWITCHBLADE_MENU_STATUS_OPEN_SCHEDULE, 0);
}

- (void)onTurnOffKeepAwake:(id)sender {
    (void)sender;
    SwitchbladeDesktop *d = self.desktop;
    if (!d || desktop_current() != d || d->headless) return;
    (void)desktop_keep_awake_disable();
    desktop_post_menu(d, SWITCHBLADE_MENU_STATUS_KEEP_AWAKE_OFF, 0);
}

- (void)onOpenSwitchblade:(id)sender {
    (void)sender;
    SwitchbladeDesktop *d = self.desktop;
    if (d && desktop_current() == d) desktop_post_menu(d, SWITCHBLADE_MENU_STATUS_OPEN, 0);
}

- (void)onOpenSettings:(id)sender {
    (void)sender;
    SwitchbladeDesktop *d = self.desktop;
    if (d && desktop_current() == d) desktop_post_menu(d, SWITCHBLADE_MENU_STATUS_SETTINGS, 0);
}

- (void)onHideMenuBarIcon:(id)sender {
    (void)sender;
    SwitchbladeDesktop *d = self.desktop;
    if (d && desktop_current() == d) desktop_post_menu(d, SWITCHBLADE_MENU_TOGGLE_MENUBAR, 0);
}

- (void)onQuitSwitchblade:(id)sender {
    (void)sender;
    SwitchbladeDesktop *d = self.desktop;
    if (d && desktop_current() == d && d->host != 0) {
        (void)blood_ui_post_event(d->host, SWITCHBLADE_EV_QUIT, 0u, 0, 0);
    }
}
@end

DESKTOP_INTERNAL void desktop_sync_keep_awake_status(bool active) {
    if ([NSThread isMainThread]) {
        SwitchbladeDesktop *d = desktop_current();
        if (!d || d->headless || !d->status_item || !d->status_item.button) return;
        @autoreleasepool {
            switchblade_apply_status_bar_icon(d->status_item.button, active);
        }
        return;
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        desktop_sync_keep_awake_status(desktop_keep_awake_status());
    });
}

static void apply_status_item_title(SwitchbladeDesktop *d) {
    if (!d || !d->status_item || !d->status_item.button) return;
    NSStatusBarButton *btn = d->status_item.button;
    NSString *raw = (d->status_title[0] != '\0') ? [NSString stringWithUTF8String:d->status_title] : nil;
    if (!raw || raw.length == 0) {
        btn.title = @"";
        btn.attributedTitle = [[NSAttributedString alloc] initWithString:@""];
        btn.imagePosition = NSImageOnly;
        d->status_item.length = NSSquareStatusItemLength;
        return;
    }
    NSString *display = [NSString stringWithFormat:@" %@", raw];
    NSFont *font = [NSFont monospacedDigitSystemFontOfSize:13.0 weight:NSFontWeightMedium];
    NSDictionary *attrs = font ? @{ NSFontAttributeName: font } : @{};
    d->status_item.length = NSVariableStatusItemLength;
    btn.imagePosition = NSImageLeading;
    btn.title = display;
    btn.attributedTitle = [[NSAttributedString alloc] initWithString:display attributes:attrs];
}

uint64_t switchblade_mac_set_menu_bar_visible(uint64_t host, uint64_t visible) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || visible > 1uLL) return 0;
    if (d->headless) return 1uLL;
    @autoreleasepool {
        if (visible == 0uLL) {
            if ([d->status_target isKindOfClass:[SwitchbladeStatusItemTarget class]]) {
                ((SwitchbladeStatusItemTarget *)d->status_target).desktop = NULL;
            }
            if (d->status_item) {
                if (d->status_item.button) {
                    d->status_item.button.target = nil;
                    d->status_item.button.action = NULL;
                }
                d->status_item.menu = nil;
                [[NSStatusBar systemStatusBar] removeStatusItem:d->status_item];
                d->status_item = nil;
            }
            d->status_target = nil;
        } else if (!d->status_item) {
            SwitchbladeStatusItemTarget *target = [[SwitchbladeStatusItemTarget alloc] init];
            target.desktop = d;
            NSStatusItem *item = [[NSStatusBar systemStatusBar] statusItemWithLength:NSSquareStatusItemLength];
            if (!item) {
                target.desktop = NULL;
                return 0;
            }
            NSStatusBarButton *btn = item.button;
            if (btn) {
                switchblade_apply_status_bar_icon(btn, desktop_keep_awake_status());
                btn.imagePosition = NSImageOnly;
                btn.imageScaling = NSImageScaleProportionallyDown;
                btn.target = target;
                btn.action = @selector(onStatusItemClick:);
                [btn sendActionOn:(NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp)];
            }
            d->status_target = target;
            d->status_item = item;
            if (d->status_title[0] != '\0') apply_status_item_title(d);
        }
    }
    return 1uLL;
}

uint64_t switchblade_mac_set_menu_bar_title(uint64_t host, const uint8_t *title, uint64_t title_len) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d) return 0;
    char next[sizeof(d->status_title)];
    size_t n = (title && title_len > 0) ? (size_t)title_len : 0;
    if (n > 0) {
        n = g2_utf8_floor(title, n, sizeof(next) - 1);
        if (n > 0) memcpy(next, title, n);
    }
    next[n] = '\0';
    if (strcmp(d->status_title, next) == 0) return 1uLL;
    memcpy(d->status_title, next, n + 1);
    if (!d->headless && d->status_item) {
        @autoreleasepool { apply_status_item_title(d); }
    }
    return 1uLL;
}

uint64_t switchblade_mac_set_menu_bar_meeting(uint64_t host, const uint8_t *line, uint64_t line_len) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d) return 0;
    char next[sizeof(d->status_meeting)];
    size_t n = (line && line_len > 0) ? (size_t)line_len : 0;
    if (n > 0) {
        n = g2_utf8_floor(line, n, sizeof(next) - 1);
        if (n > 0) memcpy(next, line, n);
    }
    next[n] = '\0';
    if (strcmp(d->status_meeting, next) == 0) return 1uLL;
    memcpy(d->status_meeting, next, n + 1);
    return 1uLL;
}

static bool is_known_app_icon_base(NSString *s) {
    return [s isEqualToString:@"vamp"] || [s isEqualToString:@"velvet"] ||
           [s isEqualToString:@"comb"] || [s isEqualToString:@"spork"] ||
           [s isEqualToString:@"bubble-wand"] || [s isEqualToString:@"tulip"];
}

static NSString *find_bundled_icon_stem(NSString *stem) {
    NSString *file = [stem stringByAppendingPathExtension:@"png"];
    NSString *relRes = [@"icons" stringByAppendingPathComponent:file];
    NSString *relAssets = [@"assets" stringByAppendingPathComponent:relRes];
    NSFileManager *fm = [NSFileManager defaultManager];

    NSString *resDir = [[NSBundle mainBundle] resourcePath];
    if (resDir.length > 0) {
        NSString *p = [resDir stringByAppendingPathComponent:relRes];
        if ([fm fileExistsAtPath:p]) return p;
    }

    uint32_t exeCap = 4096;
    char exeBuf[4096];
    if (_NSGetExecutablePath(exeBuf, &exeCap) == 0) {
        NSString *exePath = [[NSString stringWithUTF8String:exeBuf] stringByResolvingSymlinksInPath];
        NSString *dir = [exePath stringByDeletingLastPathComponent];
        if (dir.length > 0) {
            NSString *bundleRes = [[dir stringByDeletingLastPathComponent] stringByAppendingPathComponent:[@"Resources/" stringByAppendingString:relRes]];
            if ([fm fileExistsAtPath:bundleRes]) return bundleRes;
            NSString *walk = dir;
            for (int up = 0; up < 5 && walk.length > 1; up++) {
                walk = [walk stringByDeletingLastPathComponent];
                NSString *cand = [walk stringByAppendingPathComponent:relAssets];
                if ([fm fileExistsAtPath:cand]) return cand;
            }
        }
    }

    NSString *cwd = [fm currentDirectoryPath];
    if (cwd.length > 0) {
        NSString *p = [cwd stringByAppendingPathComponent:relAssets];
        if ([fm fileExistsAtPath:p]) return p;
    }
    return nil;
}

static NSString *resolve_app_icon_ns_path(const uint8_t *slug, uint64_t slug_len) {
    if (!slug || slug_len == 0 || slug_len > 32) return nil;
    NSString *raw = [[NSString alloc] initWithBytes:slug length:(NSUInteger)slug_len encoding:NSUTF8StringEncoding];
    if (!raw) return nil;
    NSString *clean = [[raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] lowercaseString];
    NSString *base = clean;
    bool blood = false;
    if ([clean isEqualToString:@"blood"]) {
        base = @"vamp";
        blood = true;
    } else if ([clean hasSuffix:@"-blood"] && clean.length > 6) {
        base = [clean substringToIndex:(clean.length - 6)];
        blood = true;
    }
    if (!is_known_app_icon_base(base)) return nil;
    if (blood) {
        NSString *bloodPath = find_bundled_icon_stem([base stringByAppendingString:@"-blood"]);
        if (bloodPath) return bloodPath;
    }
    return find_bundled_icon_stem(base);
}

uint64_t switchblade_mac_app_icon_path(const uint8_t *slug, uint64_t slug_len, uint8_t *out, uint64_t out_cap) {
    if (!out || out_cap == 0) return 0;
    @autoreleasepool {
        NSString *path = resolve_app_icon_ns_path(slug, slug_len);
        if (!path) return 0;
        NSData *utf8 = [path dataUsingEncoding:NSUTF8StringEncoding];
        if (!utf8 || utf8.length == 0 || (uint64_t)utf8.length > out_cap) return 0;
        memcpy(out, utf8.bytes, utf8.length);
        return (uint64_t)utf8.length;
    }
}

static _Atomic uint64_t g_app_icon_gen = 0;

uint64_t switchblade_mac_set_app_icon(const uint8_t *slug, uint64_t len) {
    @autoreleasepool {
        NSString *path = resolve_app_icon_ns_path(slug, len);
        if (!path) return 0;
        // A nil override restores the system-managed bundle icon and its appearance variants.
        NSImage *img = nil;
        if (![path.lastPathComponent isEqualToString:@"vamp.png"]) {
            img = [[NSImage alloc] initWithContentsOfFile:path];
            if (!img) return 0;
            img.size = NSMakeSize(256.0, 256.0);
        }
        if (desktop_is_headless()) return 1uLL;
        uint64_t gen = atomic_fetch_add(&g_app_icon_gen, 1uLL) + 1uLL;
        void (^apply)(void) = ^{
            if (NSApp && atomic_load(&g_app_icon_gen) == gen) {
                [NSApp setApplicationIconImage:img];
            }
        };
        if ([NSThread isMainThread]) {
            apply();
        } else {
            dispatch_async(dispatch_get_main_queue(), apply);
        }
        return 1uLL;
    }
}

float switchblade_mac_measure_text_active(const uint8_t *text, uint64_t text_len, float size_pt, uint64_t weight) {
    uint64_t host = atomic_load(&g_active_host);
    if (host == 0 || !text || text_len == 0) return 0.0f;
    return blood_ui_measure_text(host, text, text_len, size_pt, weight, NULL, 0);
}

uint64_t switchblade_mac_open_calendar_settings(void) {
    @autoreleasepool {
        return desktop_open_pref_pane(@"x-apple.systempreferences:com.apple.preference.security?Privacy_Calendars");
    }
}

uint64_t desktop_open_pref_pane(NSString *spec) {
    if (desktop_is_headless()) return 0uLL;
    NSURL *u = [NSURL URLWithString:spec];
    if (!u) return 0uLL;
    desktop_yield_window_for_system_ui();
    NSWorkspaceOpenConfiguration *cfg = [NSWorkspaceOpenConfiguration configuration];
    cfg.activates = YES;
    [[NSWorkspace sharedWorkspace] openURL:u
                             configuration:cfg
                         completionHandler:^(NSRunningApplication * _Nullable app, NSError * _Nullable err) {
        (void)app;
        (void)err;
    }];
    return 1uLL;
}

uint64_t switchblade_mac_open_accessibility_settings(void) {
    if (desktop_is_headless()) return 0uLL;
    @autoreleasepool {
        atomic_store(&g_ax_perm_prompt_active, true);
        uint64_t gen = atomic_fetch_add(&g_ax_perm_prompt_gen, 1uLL) + 1uLL;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(60 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            if (atomic_load(&g_ax_perm_prompt_gen) == gen) atomic_store(&g_ax_perm_prompt_active, false);
        });
        ax_request_access();
        (void)desktop_open_pref_pane(@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility");
        return 1uLL;
    }
}

// The system's appearance as the global defaults record it: "Dark" in Dark Mode, absent in Light
// Mode. Read from the defaults rather than NSApp.effectiveAppearance, which this app could pin and
// which only the main thread may ask.
uint64_t switchblade_mac_system_is_dark(void) {
    @autoreleasepool {
        id style = CFBridgingRelease(CFPreferencesCopyValue(CFSTR("AppleInterfaceStyle"), kCFPreferencesAnyApplication,
                                                            kCFPreferencesCurrentUser, kCFPreferencesAnyHost));
        return ([style isKindOfClass:[NSString class]] && [(NSString *)style caseInsensitiveCompare:@"Dark"] == NSOrderedSame) ? 1uLL : 0uLL;
    }
}

uint64_t switchblade_mac_spotlight_cmd_space_active(void) {
    @autoreleasepool {
        (void)CFPreferencesAppSynchronize(CFSTR("com.apple.symbolichotkeys"));
        id rootObj = CFBridgingRelease(
            CFPreferencesCopyAppValue(CFSTR("AppleSymbolicHotKeys"), CFSTR("com.apple.symbolichotkeys"))
        );
        if (![rootObj isKindOfClass:[NSDictionary class]]) return 1uLL;
        NSDictionary *root = (NSDictionary *)rootObj;
        id entryObj = root[@"64"] ?: root[@(64)];
        if (![entryObj isKindOfClass:[NSDictionary class]]) return 1uLL;
        NSDictionary *entry = (NSDictionary *)entryObj;
        id enabledObj = entry[@"enabled"];
        bool enabled = enabledObj
            ? ([enabledObj respondsToSelector:@selector(boolValue)] && [enabledObj boolValue])
            : true;
        if (!enabled) return 0uLL;
        id valObj = entry[@"value"];
        if (![valObj isKindOfClass:[NSDictionary class]]) return 1uLL;
        id paramsObj = ((NSDictionary *)valObj)[@"parameters"];
        if (!paramsObj) return 1uLL;
        if (![paramsObj isKindOfClass:[NSArray class]]) return 0uLL;
        NSArray *params = (NSArray *)paramsObj;
        if (params.count < 3) return 0uLL;
        if (![params[1] respondsToSelector:@selector(longLongValue)] ||
            ![params[2] respondsToSelector:@selector(unsignedLongLongValue)]) {
            return 0uLL;
        }
        long long keyCode = [params[1] longLongValue];
        unsigned long long mods = [params[2] unsignedLongLongValue];
        const unsigned long long kCmdBit = (1uLL << 20);
        const unsigned long long kOtherMods = (1uLL << 19) | (1uLL << 18) | (1uLL << 17);
        bool isCmdSpace = (keyCode == 49LL) && ((mods & kCmdBit) != 0uLL) && ((mods & kOtherMods) == 0uLL);
        return isCmdSpace ? 1uLL : 0uLL;
    }
}

// Explicit user-initiated toggle of macOS Symbolic HotKey 64 ("Show Spotlight search").
// NEVER called automatically at startup.
uint64_t switchblade_mac_set_spotlight_cmd_space(uint64_t enabled) {
    if (desktop_is_headless()) return 0uLL;
    @autoreleasepool {
        if (!CFPreferencesAppSynchronize(CFSTR("com.apple.symbolichotkeys"))) return 0uLL;
        CFPropertyListRef rawRoot = CFPreferencesCopyAppValue(
            CFSTR("AppleSymbolicHotKeys"), CFSTR("com.apple.symbolichotkeys")
        );
        NSMutableDictionary *root = nil;
        if (rawRoot) {
            if (CFGetTypeID(rawRoot) != CFDictionaryGetTypeID()) {
                CFRelease(rawRoot);
                return 0uLL;
            }
            id deep = CFBridgingRelease(CFPropertyListCreateDeepCopy(
                kCFAllocatorDefault, rawRoot, kCFPropertyListMutableContainers
            ));
            CFRelease(rawRoot);
            if (![deep isKindOfClass:[NSMutableDictionary class]]) return 0uLL;
            root = (NSMutableDictionary *)deep;
        } else {
            // Only seed a fresh dictionary when the key is genuinely absent, not when an existing
            // plist on disk is unreadable, malformed, or still contains AppleSymbolicHotKeys.
            NSString *plistPath = [NSHomeDirectory()
                stringByAppendingPathComponent:@"Library/Preferences/com.apple.symbolichotkeys.plist"];
            if ([[NSFileManager defaultManager] fileExistsAtPath:plistPath]) {
                NSData *data = [NSData dataWithContentsOfFile:plistPath];
                if (!data) return 0uLL;
                id parsed = [NSPropertyListSerialization propertyListWithData:data
                                                                      options:NSPropertyListImmutable
                                                                       format:NULL
                                                                        error:nil];
                if (![parsed isKindOfClass:[NSDictionary class]] ||
                    ((NSDictionary *)parsed)[@"AppleSymbolicHotKeys"] != nil) {
                    return 0uLL;
                }
            }
            root = [NSMutableDictionary dictionary];
        }

        NSMutableDictionary *entry = nil;
        id existingEntry = root[@"64"] ?: root[@(64)];
        if (existingEntry) {
            if (![existingEntry isKindOfClass:[NSDictionary class]]) return 0uLL;
            entry = [(NSDictionary *)existingEntry mutableCopy];
        } else {
            entry = [NSMutableDictionary dictionary];
        }
        [root removeObjectForKey:@(64)];

        BOOL wantEnabled = (enabled != 0uLL) ? YES : NO;
        entry[@"enabled"] = @(wantEnabled);
        id valObj = entry[@"value"];
        bool hasValidParams = [valObj isKindOfClass:[NSDictionary class]] &&
                              [((NSDictionary *)valObj)[@"parameters"] isKindOfClass:[NSArray class]] &&
                              ((NSArray *)((NSDictionary *)valObj)[@"parameters"]).count >= 3;
        if (!hasValidParams) {
            entry[@"value"] = @{
                @"type": @"standard",
                @"parameters": @[ @32, @49, @1048576 ],
            };
        }
        root[@"64"] = entry;

        CFPreferencesSetAppValue(
            CFSTR("AppleSymbolicHotKeys"),
            (__bridge CFPropertyListRef)root,
            CFSTR("com.apple.symbolichotkeys")
        );
        if (!CFPreferencesAppSynchronize(CFSTR("com.apple.symbolichotkeys"))) return 0uLL;

        static const char *const kActivateSettingsPath =
            "/System/Library/PrivateFrameworks/SystemAdministration.framework/Resources/activateSettings";
        if (access(kActivateSettingsPath, X_OK) == 0) {
            posix_spawn_file_actions_t actions;
            if (posix_spawn_file_actions_init(&actions) == 0) {
                (void)posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
                (void)posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
                (void)posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
                char *const argv[] = { (char *)kActivateSettingsPath, (char *)"-u", NULL };
                pid_t pid = 0;
                int sr = posix_spawn(&pid, kActivateSettingsPath, &actions, NULL, argv, *_NSGetEnviron());
                (void)posix_spawn_file_actions_destroy(&actions);
                if (sr == 0 && pid > 0) {
                    int status = 0;
                    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
                }
            }
        }

        bool activeNow = (switchblade_mac_spotlight_cmd_space_active() != 0uLL);
        return (activeNow == (enabled != 0uLL)) ? 1uLL : 0uLL;
    }
}

uint64_t switchblade_mac_open_keyboard_shortcuts(void) {
    if (desktop_is_headless()) return 0uLL;
    @autoreleasepool {
        return desktop_open_pref_pane(@"x-apple.systempreferences:com.apple.Keyboard-Settings.extension");
    }
}

uint64_t switchblade_mac_request_permission(uint64_t host, uint64_t kind) {
    uint64_t h = switchblade_desktop_live_host(host);
    if (!h) return 0;
    if (kind == 0uLL) return switchblade_mac_open_accessibility_settings();
    if (kind == 1uLL) {
        if (gui2_sys_prompt_camera_access(h)) return 1uLL;
        (void)switchblade_mac_open_camera_settings();
        return 2uLL;
    }
    if (kind == 2uLL) {
        uint64_t cal = (switchblade_mac_permissions_status() >> 4) & 3uLL;
        return cal == 0uLL ? switchblade_mac_schedule_request(h, 90uLL, 1uLL) : switchblade_mac_open_calendar_settings();
    }
    if (kind == 3uLL) return gui2_contacts_manage_access(h);
    if (kind == 4uLL) return gui2_media_manage_access(h);
    return 0;
}


static NSString * const kSwitchbladeSummonLiftKey = @"switchblade.summon.lift";

void desktop_cancel_summon_motion(NSWindow *win, bool reset_alpha) {
    SwitchbladeDesktop *d = desktop_current();
    if (d && !atomic_load(&d->visible)) sb_drag_snap_cancel();
    if (!win) return;
    CALayer *layer = win.contentView ? win.contentView.layer : nil;
    if (layer) {
        [layer removeAnimationForKey:kSwitchbladeSummonLiftKey];
        layer.transform = CATransform3DIdentity;
    }
    if (reset_alpha) {
        [NSAnimationContext runAnimationGroup:^(NSAnimationContext * _Nonnull ctx) {
            ctx.duration = 0.0;
            ctx.allowsImplicitAnimation = YES;
            win.animator.alphaValue = 1.0;
        } completionHandler:nil];
        win.alphaValue = 1.0;
    }
}

void desktop_begin_summon_lift(SwitchbladeDesktop *d, NSWindow *win) {
    if (!d || d->headless || !win) return;
    uint64_t gen = ++d->summon_gen;
    if ([[NSWorkspace sharedWorkspace] accessibilityDisplayShouldReduceMotion]) {
        desktop_cancel_summon_motion(win, true);
        return;
    }
    desktop_cancel_summon_motion(win, true);
    win.alphaValue = 0.85;
    if (win.contentView) {
        win.contentView.wantsLayer = YES;
        CALayer *layer = win.contentView.layer;
        if (layer) {
            layer.transform = CATransform3DIdentity;
            CABasicAnimation *lift = [CABasicAnimation animationWithKeyPath:@"transform.translation.y"];
            lift.fromValue = @(-2.5);
            lift.toValue = @(0.0);
            lift.duration = 0.055;
            lift.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseOut];
            lift.removedOnCompletion = YES;
            [layer addAnimation:lift forKey:kSwitchbladeSummonLiftKey];
        }
    }
    uint64_t host_id = d->host;
    dispatch_async(dispatch_get_main_queue(), ^{
        SwitchbladeDesktop *cur = desktop_for(host_id);
        if (!cur || cur->headless || !atomic_load(&cur->visible) || cur->summon_gen != gen) return;
        NSWindow *w = desktop_window(cur);
        if (!w) return;
        if ([[NSWorkspace sharedWorkspace] accessibilityDisplayShouldReduceMotion]) {
            desktop_cancel_summon_motion(w, true);
            return;
        }
        [NSAnimationContext runAnimationGroup:^(NSAnimationContext * _Nonnull ctx) {
            ctx.duration = 0.055;
            ctx.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseOut];
            ctx.allowsImplicitAnimation = YES;
            w.animator.alphaValue = 1.0;
        } completionHandler:^{
            SwitchbladeDesktop *done = desktop_for(host_id);
            if (!done || done->headless || !atomic_load(&done->visible) || done->summon_gen != gen) return;
            NSWindow *dw = desktop_window(done);
            if (dw) dw.alphaValue = 1.0;
        }];
    });
}
