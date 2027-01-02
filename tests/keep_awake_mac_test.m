// Standalone headless test for the macOS Keep Awake menu bar indicator and context menu:
// verifies 2x Retina template icon rendering, immediate on/off updates, tooltip/a11y label,
// non-clobbering of menu_bar_title, Turn Off Keep Awake visibility and action, state sync,
// hidden status item behavior, and headless mode guards.
#import <Cocoa/Cocoa.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#include <assert.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

@interface FakeStatusButton : NSObject
@property(nonatomic, strong) NSImage *image;
@property(nonatomic, copy) NSString *title;
@property(nonatomic, copy) NSAttributedString *attributedTitle;
@property(nonatomic, copy) NSString *toolTip;
@property(nonatomic, copy) NSString *accessibilityLabel;
@property(nonatomic) NSCellImagePosition imagePosition;
@property(nonatomic) NSImageScaling imageScaling;
@property(nonatomic, weak) id target;
@property(nonatomic) SEL action;
@property(nonatomic) NSEventMask sentMask;
@property(nonatomic, strong) NSMenu *lastShownMenu;
@property(nonatomic, weak) id ownerItem;
- (NSEventMask)sendActionOn:(NSEventMask)mask;
- (void)performClick:(id)sender;
@end

@interface FakeStatusItem : NSObject
@property(nonatomic) CGFloat length;
@property(nonatomic, strong) FakeStatusButton *button;
@property(nonatomic, strong) NSMenu *menu;
@end

@implementation FakeStatusItem
@end

@implementation FakeStatusButton
- (NSEventMask)sendActionOn:(NSEventMask)mask {
    NSEventMask prev = self.sentMask;
    self.sentMask = mask;
    return prev;
}
- (void)performClick:(id)sender {
    (void)sender;
    FakeStatusItem *item = self.ownerItem;
    self.lastShownMenu = item.menu;
}
@end

static int g_status_items_created = 0;
static int g_status_items_removed = 0;

@interface FakeStatusBar : NSObject
+ (instancetype)systemStatusBar;
- (FakeStatusItem *)statusItemWithLength:(CGFloat)length;
- (void)removeStatusItem:(FakeStatusItem *)item;
@end

@implementation FakeStatusBar
+ (instancetype)systemStatusBar {
    static FakeStatusBar *bar = nil;
    if (!bar) bar = [FakeStatusBar new];
    return bar;
}
- (FakeStatusItem *)statusItemWithLength:(CGFloat)length {
    g_status_items_created++;
    FakeStatusItem *item = [FakeStatusItem new];
    item.length = length;
    FakeStatusButton *btn = [FakeStatusButton new];
    btn.title = @"";
    btn.ownerItem = item;
    item.button = btn;
    return item;
}
- (void)removeStatusItem:(FakeStatusItem *)item {
    (void)item;
    g_status_items_removed++;
}
@end

static int g_iopm_creates = 0;
static int g_iopm_releases = 0;
static IOPMAssertionID g_next_iopm_id = 42;
static IOPMAssertionID g_last_released_id = 0;

static IOReturn fake_iopm_create(CFStringRef type, IOPMAssertionLevel level, CFStringRef name, IOPMAssertionID *out_id) {
    (void)type; (void)level; (void)name;
    g_iopm_creates++;
    *out_id = g_next_iopm_id++;
    return kIOReturnSuccess;
}

static IOReturn fake_iopm_release(IOPMAssertionID id) {
    g_iopm_releases++;
    g_last_released_id = id;
    return kIOReturnSuccess;
}

static int g_fake_dlopen_calls = 0;
static int g_fake_dlsym_calls = 0;
static int g_fake_lock_calls = 0;
static int g_fake_lock_rc = 0;
static bool g_fake_dlopen_ok = true;
static bool g_fake_dlsym_ok = true;
static bool g_fake_on_console = true;
static int g_fake_handle_token = 1;

static int fake_sac_lock_screen(void) {
    g_fake_lock_calls++;
    return g_fake_lock_rc;
}

static void *fake_dlopen(const char *path, int mode) {
    g_fake_dlopen_calls++;
    assert(strcmp(path, "/System/Library/PrivateFrameworks/login.framework/login") == 0);
    assert(mode == (RTLD_LAZY | RTLD_LOCAL));
    return g_fake_dlopen_ok ? &g_fake_handle_token : NULL;
}

static void *fake_dlsym(void *handle, const char *symbol) {
    g_fake_dlsym_calls++;
    assert(handle == &g_fake_handle_token);
    assert(strcmp(symbol, "SACLockScreenImmediate") == 0);
    return g_fake_dlsym_ok ? (void *)fake_sac_lock_screen : NULL;
}

#define NSStatusBar FakeStatusBar
#define NSStatusItem FakeStatusItem
#define NSStatusBarButton FakeStatusButton
#define IOPMAssertionCreateWithName fake_iopm_create
#define IOPMAssertionRelease fake_iopm_release
#define dlopen fake_dlopen
#define dlsym fake_dlsym

#include "desktop_internal.h"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "system_mac.m"
#undef dlsym
#undef dlopen
#include "desktop_chrome_mac.m"
#pragma clang diagnostic pop

#undef IOPMAssertionRelease
#undef IOPMAssertionCreateWithName
#undef NSStatusBarButton
#undef NSStatusItem
#undef NSStatusBar

_Atomic(SwitchbladeDesktop *) g_desktop = NULL;

static int g_post_count = 0;
static uint64_t g_last_ev_kind = 0;
static int64_t g_last_ev_a = 0;
static int64_t g_last_ev_b = 0;

bool switchblade_desktop_is_headless(void) {
    SwitchbladeDesktop *d = atomic_load(&g_desktop);
    return !d || d->headless;
}
bool switchblade_session_on_console(void) { return g_fake_on_console; }
uint64_t switchblade_desktop_live_host(uint64_t host) { return host ? host : 99uLL; }
void ax_init_global_timeout(void) {}
void *blood_mac_nswindow(uint64_t host) { (void)host; return NULL; }
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    (void)host; (void)mods;
    g_post_count++;
    g_last_ev_kind = kind;
    g_last_ev_a = a;
    g_last_ev_b = b;
    return 1uLL;
}

static void render_2x_rgba(NSImage *img, uint8_t out[40 * 40 * 4]) {
    memset(out, 0, 40 * 40 * 4);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    assert(cs != NULL);
    CGContextRef ctx = CGBitmapContextCreate(out, 40, 40, 8, 40 * 4, cs,
        (uint32_t)kCGImageAlphaPremultipliedLast | (uint32_t)kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cs);
    assert(ctx != NULL);
    CGContextScaleCTM(ctx, 2.0, 2.0);
    NSGraphicsContext *gc = [NSGraphicsContext graphicsContextWithCGContext:ctx flipped:NO];
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext.currentContext = gc;
    [img drawInRect:NSMakeRect(0, 0, 20, 20)];
    [NSGraphicsContext restoreGraphicsState];
    CGContextRelease(ctx);
}

static uint8_t alpha_at_bottom_up(const uint8_t buf[40 * 40 * 4], int x, int y_from_bottom) {
    int row = 39 - y_from_bottom;
    return buf[(row * 40 + x) * 4 + 3];
}

static NSMenuItem *find_item(NSMenu *menu, NSString *title) {
    for (NSMenuItem *it in menu.itemArray) {
        if (!it.isSeparatorItem && [it.title isEqualToString:title]) return it;
    }
    return nil;
}

static void test_template_image_2x(void) {
    NSImage *off_img = switchblade_status_bar_image(false);
    NSImage *on_img = switchblade_status_bar_image(true);
    assert(off_img.isTemplate == YES);
    assert(on_img.isTemplate == YES);
    assert([off_img.accessibilityDescription isEqualToString:@"Switchblade"]);
    assert([on_img.accessibilityDescription isEqualToString:@"Switchblade · Keep Awake On"]);

    uint8_t off_px[40 * 40 * 4];
    uint8_t on_px[40 * 40 * 4];
    render_2x_rgba(off_img, off_px);
    render_2x_rgba(on_img, on_px);

    // Dot sits at (14..18, 2..6) pt -> (28..36, 4..12) px from bottom-left; center (32, 8).
    assert(alpha_at_bottom_up(off_px, 32, 8) == 0);
    assert(alpha_at_bottom_up(on_px, 32, 8) == 255);

    // Every pixel outside the dot's padded box must be identical to the original mark.
    for (int yb = 0; yb < 40; yb++) {
        for (int x = 0; x < 40; x++) {
            bool in_dot_box = (x >= 26 && x <= 38 && yb >= 2 && yb <= 14);
            if (in_dot_box) {
                assert(alpha_at_bottom_up(off_px, x, yb) == 0);
                continue;
            }
            int row = 39 - yb;
            size_t idx = (size_t)(row * 40 + x) * 4;
            assert(memcmp(off_px + idx, on_px + idx, 4) == 0);
        }
    }
}

static void test_indicator_menu_and_sync(void) {
    SwitchbladeDesktop d = { .host = 99uLL };
    atomic_store(&g_desktop, &d);

    // Hidden status item: toggling Keep Awake must not create a status item.
    assert(switchblade_mac_system_command(SWITCHBLADE_SYS_OP_KEEP_AWAKE_TOGGLE) == 2uLL);
    assert(g_status_items_created == 0);
    assert(d.status_item == nil);
    assert(g_iopm_creates == 1);

    // Showing the status item while Keep Awake is already active renders the indicator immediately.
    assert(switchblade_mac_set_menu_bar_visible(d.host, 1uLL) == 1uLL);
    assert(g_status_items_created == 1);
    FakeStatusButton *btn = d.status_item.button;
    assert([btn.toolTip isEqualToString:@"Switchblade · Keep Awake On"]);
    assert([btn.accessibilityLabel isEqualToString:@"Switchblade · Keep Awake On"]);

    uint8_t base_px[40 * 40 * 4];
    uint8_t cur_px[40 * 40 * 4];
    render_2x_rgba(switchblade_status_bar_image(false), base_px);
    render_2x_rgba(btn.image, cur_px);
    assert(alpha_at_bottom_up(cur_px, 32, 8) == 255);

    // Live menu_bar_title is preserved across Keep Awake transitions (and vice versa).
    const char *timer = "01:30";
    assert(switchblade_mac_set_menu_bar_title(d.host, (const uint8_t *)timer, strlen(timer)) == 1uLL);
    assert([btn.title isEqualToString:@" 01:30"]);
    assert(btn.imagePosition == NSImageLeading);
    assert(d.status_item.length == NSVariableStatusItemLength);
    assert([btn.toolTip isEqualToString:@"Switchblade · Keep Awake On"]);

    // Context menu shows Turn Off Keep Awake while active (and shares one top separator with meeting).
    SwitchbladeStatusItemTarget *target = (SwitchbladeStatusItemTarget *)d.status_target;
    SwitchbladeStatusMenuActions actions = {
        .join_meeting = @selector(onJoinNextMeeting:),
        .turn_off_keep_awake = @selector(onTurnOffKeepAwake:),
        .open_app = @selector(onOpenSwitchblade:),
        .open_settings = @selector(onOpenSettings:),
        .hide_icon = @selector(onHideMenuBarIcon:),
        .quit_app = @selector(onQuitSwitchblade:),
    };
    NSMenu *active_menu = switchblade_build_status_bar_menu(target, "Join Standup", desktop_keep_awake_status(), actions);
    assert(find_item(active_menu, @"Join Standup") != nil);
    NSMenuItem *off_item = find_item(active_menu, @"Turn Off Keep Awake");
    assert(off_item != nil);
    assert(off_item.target == target);
    assert(off_item.action == @selector(onTurnOffKeepAwake:));
    assert(active_menu.itemArray[2].isSeparatorItem);
    assert(!active_menu.itemArray[1].isSeparatorItem);

    // Clicking Turn Off Keep Awake releases the assertion, restores the exact icon, and notifies Blood.
    g_post_count = 0;
    [target onTurnOffKeepAwake:nil];
    assert(!desktop_keep_awake_status());
    assert(g_iopm_releases == 1 && g_last_released_id == 42);
    assert(g_post_count == 1);
    assert(g_last_ev_kind == SWITCHBLADE_EV_MENU);
    assert(g_last_ev_a == SWITCHBLADE_MENU_STATUS_KEEP_AWAKE_OFF);
    assert([btn.toolTip isEqualToString:@"Switchblade"]);
    assert([btn.accessibilityLabel isEqualToString:@"Switchblade"]);
    render_2x_rgba(btn.image, cur_px);
    assert(memcmp(base_px, cur_px, sizeof(base_px)) == 0);
    // Timer title remains untouched.
    assert([btn.title isEqualToString:@" 01:30"]);
    assert(btn.imagePosition == NSImageLeading);
    assert(d.status_item.length == NSVariableStatusItemLength);

    // Inactive menu omits Turn Off Keep Awake.
    NSMenu *idle_menu = switchblade_build_status_bar_menu(target, "", desktop_keep_awake_status(), actions);
    assert(find_item(idle_menu, @"Turn Off Keep Awake") == nil);
    assert([idle_menu.itemArray[0].title isEqualToString:@"Open Switchblade"]);

    // Subsequent toggle from Root search turns Keep Awake ON (not a stale no-op) and keeps title.
    assert(switchblade_mac_system_command(SWITCHBLADE_SYS_OP_KEEP_AWAKE_TOGGLE) == 2uLL);
    assert(desktop_keep_awake_status());
    assert(g_iopm_creates == 2);
    assert([btn.toolTip isEqualToString:@"Switchblade · Keep Awake On"]);
    assert([btn.title isEqualToString:@" 01:30"]);
    render_2x_rgba(btn.image, cur_px);
    assert(alpha_at_bottom_up(cur_px, 32, 8) == 255);

    // Toggling off via system command restores the exact icon and releases the second assertion.
    assert(switchblade_mac_system_command(SWITCHBLADE_SYS_OP_KEEP_AWAKE_TOGGLE) == 1uLL);
    assert(!desktop_keep_awake_status());
    assert(g_iopm_releases == 2 && g_last_released_id == 43);
    render_2x_rgba(btn.image, cur_px);
    assert(memcmp(base_px, cur_px, sizeof(base_px)) == 0);

    // Clean up status item and verify headless mode never touches status bar or assertions.
    assert(switchblade_mac_set_menu_bar_visible(d.host, 0uLL) == 1uLL);
    assert(g_status_items_removed == 1 && d.status_item == nil);

    d.headless = true;
    int creates_before = g_iopm_creates;
    int items_before = g_status_items_created;
    assert(switchblade_mac_set_menu_bar_visible(d.host, 1uLL) == 1uLL);
    assert(switchblade_mac_system_command(SWITCHBLADE_SYS_OP_KEEP_AWAKE_TOGGLE) == 0uLL);
    assert(!desktop_keep_awake_disable());
    desktop_sync_keep_awake_status(true);
    assert(g_iopm_creates == creates_before);
    assert(g_status_items_created == items_before);
    assert(d.status_item == nil);

    atomic_store(&g_desktop, NULL);
}

static void test_menu_bar_meeting_and_coexistence(void) {
    SwitchbladeDesktop d = { .host = 101uLL };
    atomic_store(&g_desktop, &d);
    int created_start = g_status_items_created;

    // Hidden status item: setting meeting title/payload must not force-create an NSStatusItem.
    const char *meeting_title = "Team Meeting · in 2m";
    const char *meeting_payload = "Team Meeting · 10:00 AM\tD";
    assert(switchblade_mac_set_menu_bar_title(d.host, (const uint8_t *)meeting_title, strlen(meeting_title)) == 1uLL);
    assert(switchblade_mac_set_menu_bar_meeting(d.host, (const uint8_t *)meeting_payload, strlen(meeting_payload)) == 1uLL);
    assert(g_status_items_created == created_start);
    assert(d.status_item == nil);

    // Showing the status item applies the stored meeting title on the single NSStatusItem.
    assert(switchblade_mac_set_menu_bar_visible(d.host, 1uLL) == 1uLL);
    assert(g_status_items_created == created_start + 1);
    FakeStatusButton *btn = d.status_item.button;
    assert([btn.title isEqualToString:@" Team Meeting · in 2m"]);
    assert(btn.imagePosition == NSImageLeading);
    assert(d.status_item.length == NSVariableStatusItemLength);
    // Tooltip and accessibility label never expose event titles.
    assert([btn.toolTip isEqualToString:@"Switchblade"]);
    assert([btn.accessibilityLabel isEqualToString:@"Switchblade"]);

    // Multi-byte UTF-8 meeting titles (beyond the old 64-byte buffer) fit cleanly.
    const char *cjk = "一二三四五六七八九十一二三四五六七八九十一二… · in 15m";
    assert(strlen(cjk) > 64 && strlen(cjk) < sizeof(d.status_title));
    assert(switchblade_mac_set_menu_bar_title(d.host, (const uint8_t *)cjk, strlen(cjk)) == 1uLL);
    NSString *expected_cjk = [NSString stringWithFormat:@" %@", [NSString stringWithUTF8String:cjk]];
    assert([btn.title isEqualToString:expected_cjk]);

    // Timer replacement and restoration reuse the same NSStatusItem and preserve Keep Awake badge.
    assert(switchblade_mac_system_command(SWITCHBLADE_SYS_OP_KEEP_AWAKE_TOGGLE) == 2uLL);
    const char *timer = "04:59";
    assert(switchblade_mac_set_menu_bar_title(d.host, (const uint8_t *)timer, strlen(timer)) == 1uLL);
    assert([btn.title isEqualToString:@" 04:59"]);
    assert([btn.toolTip isEqualToString:@"Switchblade · Keep Awake On"]);
    assert(switchblade_mac_set_menu_bar_title(d.host, (const uint8_t *)meeting_title, strlen(meeting_title)) == 1uLL);
    assert([btn.title isEqualToString:@" Team Meeting · in 2m"]);
    assert(g_status_items_created == created_start + 1);
    uint8_t cur_px[40 * 40 * 4];
    render_2x_rgba(btn.image, cur_px);
    assert(alpha_at_bottom_up(cur_px, 32, 8) == 255);

    SwitchbladeStatusItemTarget *target = (SwitchbladeStatusItemTarget *)d.status_target;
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

    // Displayed joinable meeting + Keep Awake: Join, Dismiss This Event, Turn Off Keep Awake, separator, Open Switchblade, Open Schedule.
    NSMenu *menu = switchblade_build_status_bar_menu(target, d.status_meeting, desktop_keep_awake_status(), actions);
    assert(find_item(menu, @"Team Meeting · 10:00 AM") != nil);
    NSMenuItem *dismiss = find_item(menu, @"Dismiss This Event");
    assert(dismiss != nil && dismiss.target == target && dismiss.action == @selector(onDismissMeeting:));
    assert(find_item(menu, @"Turn Off Keep Awake") != nil);
    assert(menu.itemArray[3].isSeparatorItem);
    NSMenuItem *sched = find_item(menu, @"Open Schedule");
    assert(sched != nil && sched.target == target && sched.action == @selector(onOpenSchedule:));

    // Linkless displayed meeting ("\tD"): no Join row, still shows Dismiss This Event.
    NSMenu *linkless = switchblade_build_status_bar_menu(target, "\tD", false, actions);
    assert([linkless.itemArray[0].title isEqualToString:@"Dismiss This Event"]);
    assert(linkless.itemArray[1].isSeparatorItem);
    assert([linkless.itemArray[2].title isEqualToString:@"Open Switchblade"]);
    assert([linkless.itemArray[3].title isEqualToString:@"Open Schedule"]);

    // Hide Event Titles payload: neutral title/menu item, tooltip/a11y stay neutral.
    const char *redacted_title = "Meeting · in 2m";
    assert(switchblade_mac_set_menu_bar_title(d.host, (const uint8_t *)redacted_title, strlen(redacted_title)) == 1uLL);
    NSMenu *redacted = switchblade_build_status_bar_menu(target, "Join Meeting\tD", false, actions);
    assert(find_item(redacted, @"Join Meeting") != nil);
    assert(find_item(redacted, @"Dismiss This Event") != nil);
    assert([btn.title isEqualToString:@" Meeting · in 2m"]);
    assert([btn.toolTip rangeOfString:@"Team"].location == NSNotFound);
    assert([btn.accessibilityLabel rangeOfString:@"Team"].location == NSNotFound);

    // Legacy payload without "\tD" omits Dismiss This Event while keeping Open Schedule.
    NSMenu *legacy = switchblade_build_status_bar_menu(target, "Team Meeting · 10:00 AM", false, actions);
    assert(find_item(legacy, @"Team Meeting · 10:00 AM") != nil);
    assert(find_item(legacy, @"Dismiss This Event") == nil);
    assert(find_item(legacy, @"Open Schedule") != nil);

    // Menu actions post the expected ABI status codes.
    g_post_count = 0;
    [target onOpenSchedule:nil];
    assert(g_post_count == 1 && g_last_ev_kind == SWITCHBLADE_EV_MENU && g_last_ev_a == SWITCHBLADE_MENU_STATUS_OPEN_SCHEDULE);
    [target onDismissMeeting:nil];
    assert(g_post_count == 2 && g_last_ev_kind == SWITCHBLADE_EV_MENU && g_last_ev_a == SWITCHBLADE_MENU_STATUS_DISMISS_MEETING);

    // Clearing the title restores square icon-only layout.
    assert(switchblade_mac_set_menu_bar_title(d.host, (const uint8_t *)"", 0) == 1uLL);
    assert([btn.title isEqualToString:@""]);
    assert(btn.imagePosition == NSImageOnly);
    assert(d.status_item.length == NSSquareStatusItemLength);

    // Turn off Keep Awake and clean up.
    assert(switchblade_mac_system_command(SWITCHBLADE_SYS_OP_KEEP_AWAKE_TOGGLE) == 1uLL);
    assert(switchblade_mac_set_menu_bar_visible(d.host, 0uLL) == 1uLL);

    // Headless mode ignores Open Schedule / Dismiss callbacks and never creates a status item.
    d.headless = true;
    int posts_before = g_post_count;
    int items_before = g_status_items_created;
    assert(switchblade_mac_set_menu_bar_title(d.host, (const uint8_t *)meeting_title, strlen(meeting_title)) == 1uLL);
    assert(g_status_items_created == items_before);
    [target onOpenSchedule:nil];
    [target onDismissMeeting:nil];
    assert(g_post_count == posts_before);

    atomic_store(&g_desktop, NULL);
}

static void test_lock_screen_command(void) {
    // Missing framework and missing symbol return NULL without invoking dlsym on a NULL handle.
    g_fake_dlopen_calls = 0;
    g_fake_dlsym_calls = 0;
    g_fake_dlopen_ok = false;
    g_fake_dlsym_ok = true;
    assert(system_resolve_lock_screen(fake_dlopen, fake_dlsym) == NULL);
    assert(g_fake_dlopen_calls == 1 && g_fake_dlsym_calls == 0);

    g_fake_dlopen_ok = true;
    g_fake_dlsym_ok = false;
    assert(system_resolve_lock_screen(fake_dlopen, fake_dlsym) == NULL);
    assert(g_fake_dlopen_calls == 2 && g_fake_dlsym_calls == 1);

    g_fake_dlsym_ok = true;
    assert(system_resolve_lock_screen(fake_dlopen, fake_dlsym) == fake_sac_lock_screen);
    assert(g_fake_dlopen_calls == 3 && g_fake_dlsym_calls == 2);

    // Pure guard and return-code checks with an injected fake lock function.
    g_fake_lock_calls = 0;
    g_fake_lock_rc = 0;
    assert(system_lock_screen_run(true, true, fake_sac_lock_screen) == 0uLL);
    assert(system_lock_screen_run(false, false, fake_sac_lock_screen) == 0uLL);
    assert(system_lock_screen_run(false, true, NULL) == 0uLL);
    assert(g_fake_lock_calls == 0);

    g_fake_lock_rc = -1;
    assert(system_lock_screen_run(false, true, fake_sac_lock_screen) == 0uLL);
    g_fake_lock_rc = 1;
    assert(system_lock_screen_run(false, true, fake_sac_lock_screen) == 0uLL);
    g_fake_lock_rc = 0;
    assert(system_lock_screen_run(false, true, fake_sac_lock_screen) == 1uLL);
    assert(g_fake_lock_calls == 3);

    // Dispatch via switchblade_mac_system_command (wired to fake_dlopen/fake_dlsym above).
    g_fake_dlopen_calls = 0;
    g_fake_dlsym_calls = 0;
    g_fake_lock_calls = 0;
    g_fake_on_console = true;
    atomic_store(&g_desktop, NULL);
    assert(switchblade_mac_system_command(SWITCHBLADE_SYS_OP_LOCK_SCREEN) == 0uLL);
    assert(g_fake_dlopen_calls == 0 && g_fake_lock_calls == 0);

    SwitchbladeDesktop d = {0};
    d.host = 55uLL;
    d.headless = true;
    atomic_store(&g_desktop, &d);
    assert(switchblade_mac_system_command(SWITCHBLADE_SYS_OP_LOCK_SCREEN) == 0uLL);
    assert(g_fake_dlopen_calls == 0 && g_fake_lock_calls == 0);

    d.headless = false;
    g_fake_on_console = false;
    assert(switchblade_mac_system_command(SWITCHBLADE_SYS_OP_LOCK_SCREEN) == 0uLL);
    assert(g_fake_dlopen_calls == 0 && g_fake_lock_calls == 0);

    g_fake_on_console = true;
    g_fake_lock_rc = 5;
    assert(switchblade_mac_system_command(SWITCHBLADE_SYS_OP_LOCK_SCREEN) == 0uLL);
    assert(g_fake_dlopen_calls == 1 && g_fake_dlsym_calls == 1 && g_fake_lock_calls == 1);

    g_fake_lock_rc = 0;
    assert(switchblade_mac_system_command(SWITCHBLADE_SYS_OP_LOCK_SCREEN) == 1uLL);
    assert(g_fake_dlopen_calls == 1 && g_fake_dlsym_calls == 1 && g_fake_lock_calls == 2);

    atomic_store(&g_desktop, NULL);

    // Read-only resolution check against the real framework; never invoke the returned pointer.
    SysLockScreenFn real_fn = system_resolve_lock_screen(dlopen, dlsym);
    assert(real_fn != NULL);
}

int main(void) {
    @autoreleasepool {
        test_template_image_2x();
        test_indicator_menu_and_sync();
        test_menu_bar_meeting_and_coexistence();
        test_lock_screen_command();
        printf("keep_awake_mac_test: ok\n");
    }
    return 0;
}
