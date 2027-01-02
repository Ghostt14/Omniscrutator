// Optional always-on-top floating timer pill (libs/switchblade_host/mac/floating_timer_mac.m).
// Non-activating, draggable HUD capsule pinned across Spaces; defaults to top-center below the menu
// bar (away from the bottom-center AI toast HUD) and remembers its dragged position for the session.
// Button clicks post HostMenuEvents back to Blood so Blood remains the single source of truth.
#include "desktop_internal.h"
#include "floating_timer_pill_mac.h"

static NSPanel *g_ft_panel;
static SBFloatingTimerPillView *g_ft_pill;
static id g_ft_target;
static id g_ft_move_observer;
static uint64_t g_ft_host;
static BOOL g_ft_has_custom_pos;
static NSPoint g_ft_anchor_center;
static BOOL g_ft_setting_frame;

static uint32_t g_ft_last_timer_id;
static uint64_t g_ft_last_state;
static NSString *g_ft_last_clock;

@interface SBFloatingTimerActionTarget : NSObject
- (void)onToggle:(id)sender;
- (void)onDismiss:(id)sender;
@end

@implementation SBFloatingTimerActionTarget

- (void)onToggle:(id)sender {
    (void)sender;
    SwitchbladeDesktop *d = desktop_for(g_ft_host);
    if (!d || d != desktop_current() || d->headless || g_ft_last_timer_id == 0) return;
    desktop_post_menu(d, SWITCHBLADE_MENU_FLOATING_TIMER_TOGGLE, (int32_t)g_ft_last_timer_id);
}

- (void)onDismiss:(id)sender {
    (void)sender;
    SwitchbladeDesktop *d = desktop_for(g_ft_host);
    if (!d || d != desktop_current() || d->headless || g_ft_last_timer_id == 0) return;
    desktop_post_menu(d, SWITCHBLADE_MENU_FLOATING_TIMER_DISMISS, (int32_t)g_ft_last_timer_id);
}

@end

static NSScreen *ft_screen_for_point(NSPoint pt) {
    for (NSScreen *s in NSScreen.screens) {
        if (NSPointInRect(pt, s.frame)) return s;
    }
    return NSScreen.mainScreen ?: NSScreen.screens.firstObject;
}

static void ft_ensure_panel(void) {
    if (g_ft_panel) return;
    NSWindowStyleMask mask = NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel;
    NSPanel *p = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 160.0, kSBFloatTimerHeight)
                                            styleMask:mask
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
    g2_hud_panel_configure(p, NSStatusWindowLevel, YES);
    p.ignoresMouseEvents = NO;
    p.hasShadow = YES;
    p.movableByWindowBackground = YES;
    p.acceptsMouseMovedEvents = YES;

    SBFloatingTimerPillView *pill = [[SBFloatingTimerPillView alloc] initWithFrame:NSMakeRect(0, 0, 160.0, kSBFloatTimerHeight)];
    SBFloatingTimerActionTarget *target = [[SBFloatingTimerActionTarget alloc] init];
    pill.toggleButton.target = target;
    pill.toggleButton.action = @selector(onToggle:);
    pill.dismissButton.target = target;
    pill.dismissButton.action = @selector(onDismiss:);

    p.contentView = pill;
    g_ft_panel = p;
    g_ft_pill = pill;
    g_ft_target = target;

    g_ft_move_observer = [[NSNotificationCenter defaultCenter]
        addObserverForName:NSWindowDidMoveNotification
                    object:p
                     queue:nil
                usingBlock:^(NSNotification *note) {
                    (void)note;
                    if (g_ft_setting_frame || !g_ft_panel || !g_ft_panel.visible) return;
                    NSRect f = g_ft_panel.frame;
                    g_ft_anchor_center = NSMakePoint(NSMidX(f), NSMidY(f));
                    g_ft_has_custom_pos = YES;
                }];
}

static void ft_apply_on_main(uint64_t host, uint32_t timer_id, uint64_t state, NSString *clock) {
    g_ft_host = host;
    if (timer_id == 0 || state == SWITCHBLADE_FLOAT_TIMER_HIDDEN ||
        (state != SWITCHBLADE_FLOAT_TIMER_RUNNING &&
         state != SWITCHBLADE_FLOAT_TIMER_PAUSED &&
         state != SWITCHBLADE_FLOAT_TIMER_DONE)) {
        g_ft_last_timer_id = 0;
        g_ft_last_state = SWITCHBLADE_FLOAT_TIMER_HIDDEN;
        g_ft_last_clock = nil;
        if (g_ft_panel) [g_ft_panel orderOut:nil];
        return;
    }

    // Always refresh the tagged timer ID even when a replacement pill renders identical text.
    g_ft_last_timer_id = timer_id;
    BOOL same = (g_ft_panel != nil && g_ft_panel.visible &&
                 g_ft_last_state == state &&
                 [g_ft_last_clock isEqualToString:clock]);
    if (same) return;

    ft_ensure_panel();
    g_ft_last_state = state;
    g_ft_last_clock = [clock copy];

    CGFloat w = [g_ft_pill applyState:state clock:clock];
    NSScreen *screen = g_ft_has_custom_pos
        ? ft_screen_for_point(g_ft_anchor_center)
        : (NSScreen.mainScreen ?: NSScreen.screens.firstObject);
    NSRect vis = screen ? screen.visibleFrame : NSMakeRect(0, 0, 1280.0, 800.0);
    NSRect frame = g_ft_has_custom_pos
        ? sb_floating_timer_anchored_frame(vis, g_ft_anchor_center, w)
        : sb_floating_timer_default_frame(vis, w);

    g_ft_setting_frame = YES;
    [g_ft_panel setFrame:frame display:YES];
    g_ft_setting_frame = NO;

    if (!g_ft_panel.visible) {
        [g_ft_panel orderFrontRegardless];
    }
}

uint64_t switchblade_mac_set_floating_timer(
    uint64_t host, uint64_t timer_id, uint64_t state,
    const uint8_t *clock, uint64_t clock_len
) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || d->headless) return 0;
    uint32_t tid = (uint32_t)timer_id;
    NSString *clk = (clock && clock_len > 0) ? g2_ns_from_utf8(clock, clock_len) : @"";
    if (!clk) clk = @"";
    if ([NSThread isMainThread]) {
        ft_apply_on_main(host, tid, state, clk);
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{
            ft_apply_on_main(host, tid, state, clk);
        });
    }
    return 1uLL;
}
