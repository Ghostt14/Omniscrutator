// Standalone headless unit test for macOS launcher drag snapping and alignment guides
// in libs/switchblade_host/mac/drag_snap_mac.h (#1662, #1707, #1710).
// Never orders a window onto the screen.
//
// Compile & run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror -mmacosx-version-min=15.0 \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework Carbon \
//     tests/drag_snap_mac_test.m -o /tmp/sb_drag_snap_mac_test && /tmp/sb_drag_snap_mac_test
#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>
#include <assert.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>

#include "drag_snap_mac.h"

_Atomic(SwitchbladeDesktop *) g_desktop = NULL;
_Atomic uint64_t g_active_host = 0;
_Atomic bool g_ax_perm_prompt_active = false;
_Atomic uint64_t g_ax_perm_prompt_gen = 0;

static int g_knobs_sync_calls = 0;
static NSRect g_knobs_last_rect;
static int g_cancel_summon_calls = 0;

void *blood_mac_nswindow(uint64_t host) { (void)host; return NULL; }
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    (void)host; (void)kind; (void)mods; (void)a; (void)b; return 0;
}
void gui2_knobs_set_visible(void *handle, bool visible, NSRect rect) {
    (void)handle; (void)visible;
    g_knobs_sync_calls++;
    g_knobs_last_rect = rect;
}
void desktop_cancel_summon_motion(NSWindow *win, bool reset_alpha) {
    (void)win; (void)reset_alpha;
    g_cancel_summon_calls++;
    SwitchbladeDesktop *d = desktop_current();
    if (d && !atomic_load(&d->visible)) sb_drag_snap_cancel();
}

@interface FakeLauncherWindow : NSObject
@property (nonatomic, assign) NSRect frame;
@property (nonatomic, assign) NSWindowLevel level;
@property (nonatomic, assign) NSInteger windowNumber;
@property (nonatomic, assign, getter=isVisible) BOOL visible;
@property (nonatomic, strong) id screen;
@property (nonatomic, assign) int setOriginCalls;
@property (nonatomic, assign) int invalidateShadowCalls;
@end

@implementation FakeLauncherWindow
- (void)setFrameOrigin:(NSPoint)pt {
    NSRect f = self.frame;
    f.origin = pt;
    self.frame = f;
    self.setOriginCalls++;
}
- (void)invalidateShadow {
    self.invalidateShadowCalls++;
}
@end

@interface FakeSnapEvent : NSObject
@property (nonatomic, assign) NSEventType type;
@property (nonatomic, assign) unsigned short keyCode;
@end
@implementation FakeSnapEvent
@end

static int g_order_front_calls = 0;
static int g_order_below_calls = 0;
static NSInteger g_order_below_rel = 0;
static int g_order_out_calls = 0;

@interface SBDragSnapGuidePanel (TestHooks)
- (void)sb_test_orderFrontRegardless;
- (void)sb_test_orderWindow:(NSWindowOrderingMode)place relativeTo:(NSInteger)otherWin;
- (void)sb_test_orderOut:(id)sender;
@end

@implementation SBDragSnapGuidePanel (TestHooks)
- (void)sb_test_orderFrontRegardless {
    g_order_front_calls++;
}
- (void)sb_test_orderWindow:(NSWindowOrderingMode)place relativeTo:(NSInteger)otherWin {
    assert(place == NSWindowBelow);
    g_order_below_calls++;
    g_order_below_rel = otherWin;
}
- (void)sb_test_orderOut:(id)sender {
    (void)sender;
    g_order_out_calls++;
}
@end

@interface FakeSnapScreen : NSObject
@property (nonatomic, assign) NSRect frame;
@property (nonatomic, assign) NSRect visibleFrame;
@end
@implementation FakeSnapScreen
@end

static NSUInteger g_fake_buttons = 0;
static NSPoint g_fake_mouse = { 0, 0 };
static NSMutableArray *g_fake_events = nil;
static NSMutableArray<NSValue *> *g_fake_event_mice = nil;
static id g_reposted_event = nil;
static bool g_saw_guide_before_end = false, g_had_store_before_drag = false;
static CGFloat g_saw_local_x = 0.0;
static CGFloat g_saw_local_y = 0.0;

@interface NSEvent (SBDragSnapTestHooks)
+ (NSUInteger)sb_test_pressedMouseButtons;
+ (NSPoint)sb_test_mouseLocation;
@end
@implementation NSEvent (SBDragSnapTestHooks)
+ (NSUInteger)sb_test_pressedMouseButtons { return g_fake_buttons; }
+ (NSPoint)sb_test_mouseLocation { return g_fake_mouse; }
@end

@interface NSApplication (SBDragSnapTestHooks)
- (NSEvent *)sb_test_nextEventMatchingMask:(NSEventMask)mask
                                 untilDate:(NSDate *)expiration
                                    inMode:(NSRunLoopMode)mode
                                   dequeue:(BOOL)deqFlag;
- (void)sb_test_postEvent:(NSEvent *)event atStart:(BOOL)flag;
@end
@implementation NSApplication (SBDragSnapTestHooks)
- (NSEvent *)sb_test_nextEventMatchingMask:(NSEventMask)mask
                                 untilDate:(NSDate *)expiration
                                    inMode:(NSRunLoopMode)mode
                                   dequeue:(BOOL)deqFlag {
    (void)mask; (void)expiration; (void)mode; (void)deqFlag;
    assert(g_fake_events.count > 0);
    FakeSnapEvent *ev = g_fake_events[0];
    [g_fake_events removeObjectAtIndex:0];
    g_fake_mouse = [g_fake_event_mice[0] pointValue];
    [g_fake_event_mice removeObjectAtIndex:0];
    if (ev.type == NSEventTypeLeftMouseUp || ev.type == NSEventTypeKeyDown) {
        SwitchbladeDesktop *cur = desktop_current();
        if (cur && cur->placement_path[0] != '\0' && !g_had_store_before_drag) assert(access(cur->placement_path, F_OK) != 0);
        g_saw_guide_before_end = (g_snap_guide_panel != nil && g_snap_guide_ordered_in &&
                                  g_snap_guide_view.showX && g_snap_guide_view.showY);
        if (g_snap_guide_view) {
            g_saw_local_x = g_snap_guide_view.localX;
            g_saw_local_y = g_snap_guide_view.localY;
        }
    }
    return (NSEvent *)ev;
}
- (void)sb_test_postEvent:(NSEvent *)event atStart:(BOOL)flag {
    (void)flag;
    g_reposted_event = event;
}
@end

static void swizzle(Class cls, SEL orig, SEL repl) {
    Method m1 = class_getInstanceMethod(cls, orig);
    Method m2 = class_getInstanceMethod(cls, repl);
    assert(m1 && m2);
    method_exchangeImplementations(m1, m2);
}

static void swizzle_class(Class cls, SEL orig, SEL repl) {
    Method m1 = class_getClassMethod(cls, orig);
    Method m2 = class_getClassMethod(cls, repl);
    assert(m1 && m2);
    method_exchangeImplementations(m1, m2);
}

static void reset_order_counters(void) {
    g_order_front_calls = 0;
    g_order_below_calls = 0;
    g_order_below_rel = 0;
    g_order_out_calls = 0;
}

static void test_click_deadzone(void) {
    NSRect vf = NSMakeRect(0, 0, 1440, 900);
    // Start already centered horizontally so a plain click must not flash the guide.
    NSRect start = NSMakeRect(345, 668, 750, 56);
    SBDragSnapState st = sb_drag_snap_begin(start, NSMakePoint(500, 690));

    SBDragSnapResult r = sb_drag_snap_step(&st, NSMakePoint(500, 690), start.size, vf, vf);
    assert(!r.moved && !r.show_x && !r.show_y);
    assert(NSEqualPoints(r.origin, start.origin));

    r = sb_drag_snap_step(&st, NSMakePoint(501.0, 691.0), start.size, vf, vf); // hypot = 1.41 < 2
    assert(!r.moved && !r.show_x && !r.show_y);

    r = sb_drag_snap_step(&st, NSMakePoint(500.0, 688.0), start.size, vf, vf); // dy = -2.0
    assert(r.moved && r.show_x && !r.show_y);
    assert(r.origin.x == 345.0 && r.origin.y == 666.0);
    assert(r.guide_x == 720.0);
}

static void test_horizontal_center_and_rounding(void) {
    NSRect vf = NSMakeRect(0, 0, 1440, 900); // midX = 720, centered 750 -> x = 345
    NSRect start = NSMakeRect(200, 700, 750, 56);
    SBDragSnapState st = sb_drag_snap_begin(start, NSMakePoint(300, 720));

    // Approach from left: unsnapped x = 336 (mid 711, dist 9 > 8) -> no snap.
    SBDragSnapResult r = sb_drag_snap_step(&st, NSMakePoint(436, 720), start.size, vf, vf);
    assert(r.moved && !r.show_x && r.origin.x == 336.0);

    // Move 1 pt right: unsnapped x = 337 (mid 712, dist 8 <= 8) -> snaps to 345.
    r = sb_drag_snap_step(&st, NSMakePoint(437, 720), start.size, vf, vf);
    assert(r.show_x && r.origin.x == 345.0 && r.guide_x == 720.0);

    // Approach from right on a fresh drag with odd usable width (1441 -> midX = 720.5).
    NSRect odd_vf = NSMakeRect(0, 0, 1441, 900);
    SBDragSnapState st2 = sb_drag_snap_begin(NSMakeRect(500, 700, 750, 56), NSMakePoint(600, 720));
    r = sb_drag_snap_step(&st2, NSMakePoint(450, 720), start.size, odd_vf, odd_vf); // x = 350, mid = 725, dist 4.5
    assert(r.show_x);
    assert(r.origin.x == round(720.5 - 375.0)); // 346, integer point
    assert(r.origin.x == floor(r.origin.x));
    assert(fabs(r.guide_x - 720.5) < 1e-6);

    // Fractional unsnapped mouse deltas still round to integer points.
    r = sb_drag_snap_step(&st2, NSMakePoint(550.6, 710.3), start.size, odd_vf, odd_vf);
    assert(!r.show_x && r.origin.x == 451.0 && r.origin.y == 690.0);
}

static void test_vertical_third_and_half(void) {
    // 1440x900: 1/3 from top = 900 - 300 = 600; 1/2 = 450.
    NSRect vf = NSMakeRect(0, 0, 1440, 900);
    NSSize compact = NSMakeSize(750, 56); // half-height = 28
    SBDragSnapState st = sb_drag_snap_begin(NSMakeRect(100, 700, 750, 56), NSMakePoint(200, 728));

    // Move compact bar center to 606 (dist 6 from 600) -> snaps to 1/3 (origin.y = 572).
    SBDragSnapResult r = sb_drag_snap_step(&st, NSMakePoint(200, 606), compact, vf, vf);
    assert(r.show_y && r.y_kind == SBDragSnapYThird);
    assert(r.origin.y == 572.0 && r.guide_y == 600.0);
    assert(r.origin.y + compact.height * 0.5 == 600.0);

    // Move compact bar center to 520 (between 1/3 and 1/2) -> unsnapped.
    r = sb_drag_snap_step(&st, NSMakePoint(200, 520), compact, vf, vf);
    assert(!r.show_y && r.y_kind == SBDragSnapYNone && r.origin.y == 492.0);

    // Move compact bar center to 444 (dist 6 from 450) -> snaps to 1/2 (origin.y = 422).
    r = sb_drag_snap_step(&st, NSMakePoint(200, 444), compact, vf, vf);
    assert(r.show_y && r.y_kind == SBDragSnapYHalf);
    assert(r.origin.y == 422.0 && r.guide_y == 450.0);

    // Fractional 1/3 on 1280x800: 800 - 800/3 = 533.333... -> guide_y = 533, origin.y = 505.
    NSRect vf2 = NSMakeRect(0, 0, 1280, 800);
    SBDragSnapState st2 = sb_drag_snap_begin(NSMakeRect(100, 650, 750, 56), NSMakePoint(200, 678));
    r = sb_drag_snap_step(&st2, NSMakePoint(200, 535), compact, vf2, vf2);
    assert(r.show_y && r.y_kind == SBDragSnapYThird);
    assert(r.guide_y == 533.0 && r.origin.y == 505.0);

    // Short display (height 600): 1/3 from top is 400. An expanded 460 pt panel centered at 400
    // would have top = 630 > 600 (under the menu bar), so 1/3 is skipped while 1/2 (300) works.
    NSRect short_vf = NSMakeRect(0, 0, 1280, 600);
    NSSize full = NSMakeSize(750, 460);
    SBDragSnapState st3 = sb_drag_snap_begin(NSMakeRect(100, 100, 750, 460), NSMakePoint(200, 330));
    r = sb_drag_snap_step(&st3, NSMakePoint(200, 400), full, short_vf, short_vf);
    assert(!r.show_y && r.origin.y == 170.0);
    r = sb_drag_snap_step(&st3, NSMakePoint(200, 302), full, short_vf, short_vf);
    assert(r.show_y && r.y_kind == SBDragSnapYHalf && r.origin.y == 70.0);

    // Compact bar on the same short display still snaps to 1/3 (top = 428 <= 600).
    SBDragSnapState st4 = sb_drag_snap_begin(NSMakeRect(100, 500, 750, 56), NSMakePoint(200, 528));
    r = sb_drag_snap_step(&st4, NSMakePoint(200, 400), compact, short_vf, short_vf);
    assert(r.show_y && r.y_kind == SBDragSnapYThird && r.origin.y == 372.0);
}

static void test_independent_axes(void) {
    NSRect vf = NSMakeRect(0, 0, 1440, 900);
    NSSize compact = NSMakeSize(750, 56);
    SBDragSnapState st = sb_drag_snap_begin(NSMakeRect(100, 700, 750, 56), NSMakePoint(475, 728));

    // Snap X only while keeping a custom Y (center 710, away from 600 and 450).
    SBDragSnapResult r = sb_drag_snap_step(&st, NSMakePoint(716, 710), compact, vf, vf);
    assert(r.show_x && !r.show_y);
    assert(r.origin.x == 345.0 && r.origin.y == 682.0);

    // Slide straight down to 1/3 while staying snapped on X -> both guides active.
    r = sb_drag_snap_step(&st, NSMakePoint(716, 597), compact, vf, vf);
    assert(r.show_x && r.show_y && r.y_kind == SBDragSnapYThird);
    assert(r.origin.x == 345.0 && r.origin.y == 572.0);

    // Pull X past release threshold while holding Y -> X releases, Y stays snapped.
    r = sb_drag_snap_step(&st, NSMakePoint(760, 597), compact, vf, vf);
    assert(!r.show_x && r.show_y && r.y_kind == SBDragSnapYThird);
    assert(r.origin.x == 385.0 && r.origin.y == 572.0);
}

static void test_hysteresis_no_trapping(void) {
    NSRect vf = NSMakeRect(0, 0, 1440, 900); // midX = 720, centered x = 345
    NSSize compact = NSMakeSize(750, 56);
    // Start at center 690 (30 pt left of 720) and step 1 pt at a time to 750.
    SBDragSnapState st = sb_drag_snap_begin(NSMakeRect(315, 700, 750, 56), NSMakePoint(690, 728));

    for (int cx = 692; cx <= 750; cx++) {
        SBDragSnapResult r = sb_drag_snap_step(&st, NSMakePoint(cx, 728), compact, vf, vf);
        if (cx < 712) {
            assert(!r.show_x && r.origin.x == (CGFloat)(cx - 375));
        } else if (cx <= 732) {
            // Entered at 712 (dist 8), stays latched through 732 (dist 12).
            assert(r.show_x && r.origin.x == 345.0);
        } else {
            // Released cleanly at 733 (dist 13 > 12), never trapped at 345.
            assert(!r.show_x && r.origin.x == (CGFloat)(cx - 375));
        }
    }

    // Reverse back from 750: must NOT re-enter at 730 (dist 10), only at 728 (dist 8).
    SBDragSnapResult r = sb_drag_snap_step(&st, NSMakePoint(730, 728), compact, vf, vf);
    assert(!r.show_x && r.origin.x == 355.0);
    r = sb_drag_snap_step(&st, NSMakePoint(728, 728), compact, vf, vf);
    assert(r.show_x && r.origin.x == 345.0);
    // Now stays latched moving left through 708 (dist 12), releases at 707 (dist 13).
    r = sb_drag_snap_step(&st, NSMakePoint(708, 728), compact, vf, vf);
    assert(r.show_x && r.origin.x == 345.0);
    r = sb_drag_snap_step(&st, NSMakePoint(707, 728), compact, vf, vf);
    assert(!r.show_x && r.origin.x == 332.0);
}

static void test_compact_expand_and_reset(void) {
    NSRect vf = NSMakeRect(0, 0, 1440, 900);
    NSSize compact = NSMakeSize(750, 56);
    NSSize full = NSMakeSize(750, 460);
    NSRect automatic = NSZeroRect;

    // Initial default compact placement: top = 724, x = 345.
    NSRect initial = panel_placement(vf, compact, 1.0, NSZeroRect, &automatic);
    assert(NSEqualRects(initial, NSMakeRect(345, 668, 750, 56)));

    // Drag compact bar to horizontal center + 1/3 down (center 600 -> y = 572, top = 628).
    SBDragSnapState st = sb_drag_snap_begin(initial, NSMakePoint(720, 696));
    SBDragSnapResult r = sb_drag_snap_step(&st, NSMakePoint(723, 602), compact, vf, vf);
    assert(r.show_x && r.show_y && r.y_kind == SBDragSnapYThird);
    NSRect placed = NSMakeRect(r.origin.x, r.origin.y, compact.width, compact.height);
    assert(NSEqualRects(placed, NSMakeRect(345, 572, 750, 56)));
    CGFloat placed_top = NSMaxY(placed); // 628

    // Expanding in place (as switchblade_mac_set_panel_height does) preserves the top edge.
    NSRect expanded_live = NSMakeRect(placed.origin.x, placed_top - full.height, full.width, full.height);
    assert(NSMaxY(expanded_live) == placed_top && expanded_live.origin.x == 345.0);

    // Re-summoning via panel_placement preserves the snapped center X and custom top edge.
    NSRect expanded_summon = panel_placement(vf, full, 1.0, placed, &automatic);
    assert(NSEqualRects(expanded_summon, NSMakeRect(345, 168, 750, 460)));
    assert(NSMaxY(expanded_summon) == placed_top);

    // Same for halfway down (center 450 -> y = 422, top = 478 >= 460).
    r = sb_drag_snap_step(&st, NSMakePoint(720, 450), compact, vf, vf);
    NSRect half_placed = NSMakeRect(r.origin.x, r.origin.y, compact.width, compact.height);
    assert(NSEqualRects(half_placed, NSMakeRect(345, 422, 750, 56)));
    NSRect half_expanded = panel_placement(vf, full, 1.0, half_placed, &automatic);
    assert(NSMaxY(half_expanded) == NSMaxY(half_placed));

    // Reset Switchblade Window Position (#496) returns to the default anchor.
    panel_placement_reset(&automatic);
    NSRect reset = panel_placement(vf, compact, 1.0, half_placed, &automatic);
    assert(NSEqualRects(reset, initial));

    // Mid-drag height change keeps the unsnapped top edge pinned to the pointer.
    SBDragSnapState st2 = sb_drag_snap_begin(NSMakeRect(100, 600, 750, 56), NSMakePoint(200, 628));
    NSRect u = sb_drag_snap_unsnapped_rect(&st2, NSMakePoint(210, 618), full);
    assert(u.origin.x == 110.0 && NSMaxY(u) == 646.0 && u.origin.y == 186.0);
}

static void test_full_display_center_with_insets(void) {
    // 1440x900 screen with 60 pt left Dock and 40 pt top inset -> visible (60, 0, 1380, 860).
    // Full-display center is (720, 450); old visibleFrame center was (750, 430).
    NSRect sf = NSMakeRect(0, 0, 1440, 900);
    NSRect vf = NSMakeRect(60, 0, 1380, 860);
    NSSize compact = NSMakeSize(750, 56);
    SBDragSnapState st = sb_drag_snap_begin(NSMakeRect(200, 700, 750, 56), NSMakePoint(575, 728));

    // Old visibleFrame midpoint (750, 430) must not snap on either axis.
    SBDragSnapResult r = sb_drag_snap_step(&st, NSMakePoint(750, 430), compact, sf, vf);
    assert(r.moved && !r.show_x && !r.show_y);
    assert(r.origin.x == 375.0 && r.origin.y == 402.0);

    // Near full-display center (720, 450) snaps both axes to (720, 450).
    r = sb_drag_snap_step(&st, NSMakePoint(717, 453), compact, sf, vf);
    assert(r.show_x && r.show_y && r.y_kind == SBDragSnapYHalf);
    assert(r.guide_x == 720.0 && r.guide_y == 450.0);
    assert(r.origin.x == 345.0 && r.origin.y == 422.0);
    assert(r.origin.x + compact.width * 0.5 == 720.0);
    assert(r.origin.y + compact.height * 0.5 == 450.0);

    // Upper-third stays relative to visibleFrame: 860 - 860/3 = 573.333 -> 573 (not 600).
    r = sb_drag_snap_step(&st, NSMakePoint(500, 600), compact, sf, vf);
    assert(!r.show_x && !r.show_y);
    r = sb_drag_snap_step(&st, NSMakePoint(500, 575), compact, sf, vf);
    assert(!r.show_x && r.show_y && r.y_kind == SBDragSnapYThird);
    assert(r.guide_y == 573.0 && r.origin.y == 545.0);

    // Fit check still rejects halfway if a tall panel's top would slide behind the menu bar.
    NSRect short_sf = NSMakeRect(0, 0, 1280, 600); // midY = 300 -> 460 pt panel top = 530
    NSRect short_vf = NSMakeRect(0, 0, 1280, 500); // maxY = 500 < 530
    NSSize full = NSMakeSize(750, 460);
    SBDragSnapState st2 = sb_drag_snap_begin(NSMakeRect(100, 20, 750, 460), NSMakePoint(200, 250));
    r = sb_drag_snap_step(&st2, NSMakePoint(200, 300), full, short_sf, short_vf);
    assert(!r.show_y && r.origin.y == 70.0);

    // Default opening position and Reset stay anchored to visibleFrame (midX = 750 -> x = 375).
    NSRect automatic = NSZeroRect;
    NSRect def = panel_placement(vf, compact, 1.0, NSZeroRect, &automatic);
    assert(def.origin.x == 375.0);
    panel_placement_reset(&automatic);
    NSRect reset = panel_placement(vf, compact, 1.0, NSMakeRect(345, 422, 750, 56), &automatic);
    assert(NSEqualRects(reset, def));
}

static void test_multi_display_and_offsets(void) {
    // Primary: 1440x900 with 60 pt bottom Dock and 25 pt menu bar -> visible (0, 60, 1440, 815).
    // Secondary (left): 1920x1080 at (-1920, -180) with 70 pt left Dock and 24 pt menu bar
    //   -> visible (-1850, -180, 1850, 1056).
    NSRect frames[2] = {
        NSMakeRect(0, 0, 1440, 900),
        NSMakeRect(-1920, -180, 1920, 1080),
    };
    NSRect vf_main = NSMakeRect(0, 60, 1440, 815);
    NSRect vf_left = NSMakeRect(-1850, -180, 1850, 1056);

    // Screen selection prefers unsnapped panel center.
    assert(sb_drag_snap_pick_screen(frames, 2, NSMakeRect(100, 400, 750, 56), NSMakePoint(-10, 420)) == 0);
    assert(sb_drag_snap_pick_screen(frames, 2, NSMakeRect(-1000, 400, 750, 56), NSMakePoint(10, 420)) == 1);
    // Center in the gap below primary (y = -100, x = 200) falls back to mouse, including top row.
    assert(sb_drag_snap_pick_screen(frames, 2, NSMakeRect(-100, -120, 750, 56), NSMakePoint(200, 900)) == 0);
    assert(sb_drag_snap_pick_screen(frames, 2, NSMakeRect(-100, -120, 750, 56), NSMakePoint(-50, -100)) == 1);
    assert(sb_drag_snap_pick_screen(frames, 2, NSMakeRect(3000, 3000, 750, 56), NSMakePoint(3000, 3000)) == NSNotFound);

    // Secondary display (negative origin): full-frame center is (-960, 360), not (-925, 348).
    // Upper-third remains relative to visibleFrame: 876 - 352 = 524.
    NSSize compact = NSMakeSize(750, 56);
    SBDragSnapState st = sb_drag_snap_begin(NSMakeRect(-1400, 600, 750, 56), NSMakePoint(-1025, 628));
    SBDragSnapResult r = sb_drag_snap_step(&st, NSMakePoint(-925, 348), compact, frames[1], vf_left);
    assert(!r.show_x && !r.show_y);

    r = sb_drag_snap_step(&st, NSMakePoint(-957, 363), compact, frames[1], vf_left);
    assert(r.show_x && r.guide_x == -960.0 && r.origin.x == -1335.0);
    assert(r.show_y && r.y_kind == SBDragSnapYHalf && r.guide_y == 360.0 && r.origin.y == 332.0);

    r = sb_drag_snap_step(&st, NSMakePoint(-957, 520), compact, frames[1], vf_left);
    assert(r.show_x && r.guide_x == -960.0 && r.origin.x == -1335.0);
    assert(r.show_y && r.y_kind == SBDragSnapYThird && r.guide_y == 524.0 && r.origin.y == 496.0);

    // Crossing from left (where X was latched) to main at dist 10 (between 8 and 12)
    // must reset the hysteresis latch and NOT snap using the old display's release band.
    r = sb_drag_snap_step(&st, NSMakePoint(730, 700), compact, frames[0], vf_main);
    assert(!r.show_x && r.origin.x == 355.0);
}

static void test_overlay_lifecycle_and_headless(void) {
    reset_order_counters();
    g_knobs_sync_calls = 0;

    SwitchbladeDesktop d = { 0 };
    d.host = 7;
    d.headless = false;
    atomic_init(&d.visible, true);
    int dummy_knobs = 1;
    d.knobs_ctrl = &dummy_knobs;
    d.knobs_want_open = true;
    atomic_store(&g_desktop, &d);

    FakeLauncherWindow *win = [[FakeLauncherWindow alloc] init];
    win.frame = NSMakeRect(200, 700, 750, 56);
    win.level = NSStatusWindowLevel;
    win.windowNumber = 42;
    win.visible = YES;

    NSRect sf1 = NSMakeRect(0, 0, 1440, 900);
    NSRect vf1 = NSMakeRect(0, 60, 1440, 815);
    NSRect sf2 = NSMakeRect(1440, 0, 1920, 1080);
    NSRect vf2 = NSMakeRect(1440, 0, 1920, 1056);

    __weak SBDragSnapGuidePanel *weak_panel = nil;
    __weak SBDragSnapGuideView *weak_view = nil;

    @autoreleasepool {
        SBDragSnapState st = sb_drag_snap_begin(win.frame, NSMakePoint(575, 728));

        // Unsnapped move: window moves, knobs sync, NO guide panel allocated.
        SBDragSnapResult r = sb_drag_snap_apply_step(&d, (NSWindow *)win, &st, NSMakePoint(600, 728), sf1, vf1);
        assert(r.moved && !r.show_x && !r.show_y);
        assert(win.frame.origin.x == 225.0);
        assert(g_knobs_sync_calls == 1 && g_knobs_last_rect.origin.x == 225.0);
        assert(g_snap_guide_panel == nil && g_order_front_calls == 0);

        // Snap X: guide panel lazily created with exact window properties, strictly below panel.
        r = sb_drag_snap_apply_step(&d, (NSWindow *)win, &st, NSMakePoint(718, 728), sf1, vf1);
        assert(r.show_x && win.frame.origin.x == 345.0);
        assert(g_snap_guide_panel != nil && g_snap_guide_view != nil);
        weak_panel = g_snap_guide_panel;
        weak_view = g_snap_guide_view;

        assert(NSEqualRects(g_snap_guide_panel.frame, vf1));
        assert(g_snap_guide_panel.level == NSStatusWindowLevel - 1);
        assert(g_snap_guide_panel.ignoresMouseEvents == YES);
        assert(g_snap_guide_panel.hasShadow == NO);
        assert(g_snap_guide_panel.isOpaque == NO);
        assert(g_snap_guide_panel.sharingType == NSWindowSharingNone);
        assert(g_snap_guide_panel.canBecomeKeyWindow == NO);
        assert(g_snap_guide_panel.canBecomeMainWindow == NO);
        assert((g_snap_guide_panel.styleMask & NSWindowStyleMaskNonactivatingPanel) != 0);
        assert((g_snap_guide_panel.collectionBehavior & NSWindowCollectionBehaviorTransient) != 0);
        assert((g_snap_guide_panel.collectionBehavior & NSWindowCollectionBehaviorIgnoresCycle) != 0);
        assert((g_snap_guide_panel.collectionBehavior & NSWindowCollectionBehaviorStationary) == 0);
        assert(g_snap_guide_view.showX == YES && g_snap_guide_view.showY == NO);
        assert(fabs(g_snap_guide_view.localX - 720.0) < 0.01);
        assert(NSEqualRects(g_snap_guide_view.localPanelRect, NSMakeRect(345, 640, 750, 56)));
        assert(g_order_front_calls == 1);

        // Sliding vertically while snapped on X updates localPanelRect so the fade tracks the bar.
        r = sb_drag_snap_apply_step(&d, (NSWindow *)win, &st, NSMakePoint(718, 690), sf1, vf1);
        assert(r.show_x && NSEqualRects(g_snap_guide_view.localPanelRect, NSMakeRect(345, 602, 750, 56)));

        // Move away from guide: ordered out immediately.
        r = sb_drag_snap_apply_step(&d, (NSWindow *)win, &st, NSMakePoint(800, 728), sf1, vf1);
        assert(!r.show_x && g_order_out_calls == 1 && !g_snap_guide_ordered_in);

        // Cross to second display and snap to its full-frame center (2400, 540): frame updates.
        r = sb_drag_snap_apply_step(&d, (NSWindow *)win, &st, NSMakePoint(2400, 540), sf2, vf2);
        assert(r.show_x && r.show_y && r.y_kind == SBDragSnapYHalf);
        assert(NSEqualRects(g_snap_guide_panel.frame, vf2));
        assert(fabs(g_snap_guide_view.localX - 960.0) < 0.01);
        assert(fabs(g_snap_guide_view.localY - 540.0) < 0.01);
        assert(g_order_front_calls == 2);

        // Normal-level panel orders directly below via windowNumber.
        win.level = NSNormalWindowLevel;
        sb_drag_snap_guide_update((NSWindow *)win, vf2, &r, false);
        assert(g_snap_guide_panel.level == NSNormalWindowLevel);
        assert(g_order_below_calls == 1 && g_order_below_rel == 42);

        // Panel hide path (visible -> false, then desktop_cancel_summon_motion) releases overlay.
        atomic_store(&d.visible, false);
        desktop_cancel_summon_motion((NSWindow *)win, false);
        assert(g_snap_guide_panel == nil && g_snap_guide_view == nil);
        assert(!g_snap_guide_ordered_in && g_order_out_calls == 2);
    }
    assert(weak_panel == nil && weak_view == nil);

    // Headless mode is a strict no-op: no window move, no guide panel.
    reset_order_counters();
    d.headless = true;
    atomic_store(&d.visible, true);
    win.frame = NSMakeRect(200, 700, 750, 56);
    win.setOriginCalls = 0;
    SBDragSnapState st_h = sb_drag_snap_begin(win.frame, NSMakePoint(575, 728));
    SBDragSnapResult rh = sb_drag_snap_apply_step(&d, (NSWindow *)win, &st_h, NSMakePoint(720, 728), sf1, vf1);
    assert(!rh.moved && win.setOriginCalls == 0 && g_snap_guide_panel == nil);
    SBDragSnapResult fake_snap = { .moved = true, .show_x = true, .guide_x = 720.0 };
    sb_drag_snap_guide_update((NSWindow *)win, vf1, &fake_snap, true);
    assert(g_snap_guide_panel == nil && g_order_front_calls == 0);

    // sb_drag_snap_run rejects headless, hidden, nil, and non-drag events cleanly.
    FakeSnapEvent *ev = [[FakeSnapEvent alloc] init];
    ev.type = NSEventTypeLeftMouseDown;
    assert(!sb_drag_snap_run(&d, (NSWindow *)win, (NSEvent *)ev));
    d.headless = false;
    atomic_store(&d.visible, false);
    assert(!sb_drag_snap_run(&d, (NSWindow *)win, (NSEvent *)ev));
    atomic_store(&d.visible, true);
    win.visible = NO;
    assert(!sb_drag_snap_run(&d, (NSWindow *)win, (NSEvent *)ev));
    win.visible = YES;
    ev.type = NSEventTypeLeftMouseUp;
    assert(!sb_drag_snap_run(&d, (NSWindow *)win, (NSEvent *)ev));
    assert(!sb_drag_snap_run(&d, (NSWindow *)win, nil));
    assert(g_snap_guide_panel == nil);

    atomic_store(&g_desktop, NULL);
}

static NSBitmapImageRep *render_guide_2x(SBDragSnapGuideView *v, NSColor *bg) {
    NSInteger pw = (NSInteger)(v.bounds.size.width * 2.0);
    NSInteger ph = (NSInteger)(v.bounds.size.height * 2.0);
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc]
        initWithBitmapDataPlanes:NULL pixelsWide:pw pixelsHigh:ph
                   bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO
                  colorSpaceName:NSCalibratedRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
    assert(rep != nil);
    rep.size = v.bounds.size;
    NSGraphicsContext *ctx = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
    [NSGraphicsContext saveGraphicsState];
    [NSGraphicsContext setCurrentContext:ctx];
    if (bg) {
        [bg setFill];
        NSRectFill(v.bounds);
    }
    [v drawRect:v.bounds];
    [NSGraphicsContext restoreGraphicsState];
    return rep;
}

// Convert unflipped view point (x, y) to 2x NSBitmapImageRep top-left pixel coordinates.
static NSColor *sample_2x(NSBitmapImageRep *rep, CGFloat x, CGFloat y, NSInteger dx, NSInteger dy) {
    NSInteger px = (NSInteger)floor(x * 2.0) + dx;
    NSInteger py = rep.pixelsHigh - 1 - (NSInteger)floor(y * 2.0) + dy;
    return [rep colorAtX:px y:py];
}

static void test_guide_view_dashed_fade_and_legibility(void) {
    @autoreleasepool {
        // Fade curve: 1.0 along the bar, strictly decreasing to 0.0 at both edges.
        assert(sb_drag_snap_guide_fade(100, 200, 60, 140) == 1.0);
        assert(sb_drag_snap_guide_fade(140, 200, 60, 140) == 1.0);
        assert(fabs(sb_drag_snap_guide_fade(170, 200, 60, 140) - 0.5) < 1e-6);
        assert(sb_drag_snap_guide_fade(0, 200, 60, 140) == 0.0);
        assert(sb_drag_snap_guide_fade(200, 200, 60, 140) == 0.0);
        assert(sb_drag_snap_guide_fade(10, 0, 0, 0) == 0.0);

        SBDragSnapGuideView *v = [[SBDragSnapGuideView alloc] initWithFrame:NSMakeRect(0, 0, 200, 160)];
        v.localX = 100.0;
        v.localY = 80.0;
        v.localPanelRect = NSMakeRect(60, 60, 80, 40); // centered at (100, 80)

        // Single-axis X only: vertical dashes drawn, horizontal axis untouched.
        v.showX = YES; v.showY = NO;
        NSBitmapImageRep *rx = render_guide_2x(v, nil);
        assert(sample_2x(rx, 100, 110, 0, 0).alphaComponent > 0.4);
        assert(sample_2x(rx, 100, 105, 0, 0).alphaComponent == 0.0); // gap between 100 and 110
        assert(sample_2x(rx, 150, 80, 0, 0).alphaComponent == 0.0);

        // Single-axis Y only: horizontal dashes drawn, vertical axis untouched.
        v.showX = NO; v.showY = YES;
        NSBitmapImageRep *ry = render_guide_2x(v, nil);
        assert(sample_2x(ry, 150, 80, 0, 0).alphaComponent > 0.4);
        assert(sample_2x(ry, 145, 80, 0, 0).alphaComponent == 0.0); // gap between 140 and 150
        assert(sample_2x(ry, 100, 110, 0, 0).alphaComponent == 0.0);

        // Both axes: dashed spacing (4 pt dash, 10 pt pitch), bright crossing, smooth edge fade.
        v.showX = YES; v.showY = YES;
        NSBitmapImageRep *rb = render_guide_2x(v, nil);
        assert(sample_2x(rb, 10, 10, 0, 0).alphaComponent == 0.0);
        NSColor *cross = sample_2x(rb, 100, 80, 0, 0);
        assert(cross.alphaComponent > 0.5 && cross.redComponent > 0.7);
        // Dash body (~4 pt around 150) vs gap at 155 vs next dash at 160.
        assert(sample_2x(rb, 151.0, 80, 0, 0).alphaComponent > 0.4);
        assert(sample_2x(rb, 155.0, 80, 0, 0).alphaComponent == 0.0);
        assert(sample_2x(rb, 160.0, 80, 0, 0).alphaComponent > 0.25);

        // Horizontal fade from bar edge (140) toward right edge (200), and symmetric left side.
        CGFloat hx140 = sample_2x(rb, 140, 80, 0, 0).alphaComponent;
        CGFloat hx150 = sample_2x(rb, 150, 80, 0, 0).alphaComponent;
        CGFloat hx170 = sample_2x(rb, 170, 80, 0, 0).alphaComponent;
        CGFloat hx190 = sample_2x(rb, 190, 80, 0, 0).alphaComponent;
        assert(hx140 > hx150 && hx150 > hx170 && hx170 > hx190 && hx190 > 0.0);
        assert(sample_2x(rb, 199, 80, 0, 0).alphaComponent == 0.0);
        assert(sample_2x(rb, 50, 80, 0, 0).alphaComponent > sample_2x(rb, 30, 80, 0, 0).alphaComponent);
        assert(sample_2x(rb, 30, 80, 0, 0).alphaComponent > sample_2x(rb, 10, 80, 0, 0).alphaComponent);

        // Vertical fade from bar edge (100) toward top edge (160).
        CGFloat vy100 = sample_2x(rb, 100, 100, 0, 0).alphaComponent;
        CGFloat vy110 = sample_2x(rb, 100, 110, 0, 0).alphaComponent;
        CGFloat vy130 = sample_2x(rb, 100, 130, 0, 0).alphaComponent;
        CGFloat vy150 = sample_2x(rb, 100, 150, 0, 0).alphaComponent;
        assert(vy100 > vy110 && vy110 > vy130 && vy130 > vy150 && vy150 > 0.0);
        assert(sample_2x(rb, 100, 159, 0, 0).alphaComponent == 0.0);

        // Dark background legibility: near-bar core sits around ~0.5 opacity white over black.
        NSBitmapImageRep *dark = render_guide_2x(v, [NSColor colorWithCalibratedRed:0 green:0 blue:0 alpha:1]);
        CGFloat dark_core = sample_2x(dark, 140, 80, 0, 0).redComponent;
        assert(dark_core >= 0.40 && dark_core <= 0.60);
        assert(sample_2x(dark, 145, 80, 0, 0).redComponent == 0.0);

        // Light background legibility: faint dark halo flank (1 px outside core) darkens white.
        NSBitmapImageRep *light = render_guide_2x(v, [NSColor colorWithCalibratedRed:1 green:1 blue:1 alpha:1]);
        CGFloat light_halo = sample_2x(light, 140, 80, 0, -1).redComponent;
        CGFloat light_core = sample_2x(light, 140, 80, 0, 0).redComponent;
        assert(light_halo < 0.85 && light_core < 0.95);
        assert(sample_2x(light, 145, 80, 0, 0).redComponent > 0.99);
    }
}

static void run_drag_until(NSEventType end_type, unsigned short end_key, const char *store_path, NSWindowLevel level) {
    reset_order_counters();
    SwitchbladeDesktop d = { .host = 9, .w_pt = 750, .h_pt = 56 };
    if (store_path) snprintf(d.placement_path, sizeof(d.placement_path), "%s", store_path);
    atomic_init(&d.visible, true);
    atomic_store(&g_desktop, &d);

    // Offset far from any real monitor so sb_drag_snap_screen_for falls back to win.screen
    // while AppKit's NSPanel initializer still sees real NSScreen instances.
    const CGFloat ox = 100000.0, oy = 100000.0;
    FakeSnapScreen *scr = [[FakeSnapScreen alloc] init];
    scr.frame = NSMakeRect(ox, oy, 1440, 900);
    scr.visibleFrame = NSMakeRect(ox + 60, oy, 1380, 860);

    FakeLauncherWindow *win = [[FakeLauncherWindow alloc] init];
    win.frame = NSMakeRect(ox + 200, oy + 700, 750, 56);
    d.automatic_frame = win.frame;
    win.level = level;
    win.windowNumber = 77;
    win.visible = YES;
    win.screen = scr;

    FakeSnapEvent *start_ev = [[FakeSnapEvent alloc] init];
    start_ev.type = NSEventTypeLeftMouseDown;
    FakeSnapEvent *drag_ev = [[FakeSnapEvent alloc] init];
    drag_ev.type = NSEventTypeLeftMouseDragged;
    FakeSnapEvent *end_ev = [[FakeSnapEvent alloc] init];
    end_ev.type = end_type;
    end_ev.keyCode = end_key;

    g_fake_buttons = 1;
    g_fake_mouse = NSMakePoint(ox + 575, oy + 728);
    g_fake_events = [@[drag_ev, end_ev] mutableCopy];
    g_fake_event_mice = [@[[NSValue valueWithPoint:NSMakePoint(ox + 718, oy + 452)],
                           [NSValue valueWithPoint:NSMakePoint(ox + 718, oy + 452)]] mutableCopy];
    g_reposted_event = nil;
    g_saw_guide_before_end = false; g_had_store_before_drag = (store_path && access(store_path, F_OK) == 0);

    assert(sb_drag_snap_run(&d, (NSWindow *)win, (NSEvent *)start_ev));
    assert(g_saw_guide_before_end);
    // Guide sits at full-display (720, 450) -> local (660, 450) inside visibleFrame (60, 0, ...).
    assert(fabs(g_saw_local_x - 660.0) < 0.01 && fabs(g_saw_local_y - 450.0) < 0.01);
    assert(NSEqualPoints(win.frame.origin, NSMakePoint(ox + 345, oy + 422)));
    assert(g_snap_guide_panel == nil && g_snap_guide_view == nil);
    assert(!g_snap_guide_ordered_in && !g_snap_drag_active && g_order_out_calls >= 1);
    assert(g_reposted_event == end_ev);
    if (level == NSNormalWindowLevel) assert(NSIsEmptyRect(d.automatic_frame));
    if (level == NSNormalWindowLevel && (!store_path || access(store_path, F_OK) != 0)) {
        NSRect next = desktop_resolve_panel_frame(&d, scr.frame, scr.visibleFrame, 1.0, win.frame);
        assert(NSEqualRects(next, panel_placement_default(scr.visibleFrame, 750, 56, 1.0, NULL, NULL)));
    }

    g_fake_events = nil; g_fake_event_mice = nil; g_reposted_event = nil;
    atomic_store(&g_desktop, NULL);
}

static void test_run_clears_guide_on_drop_and_escape(void) {
    swizzle_class([NSEvent class], @selector(pressedMouseButtons), @selector(sb_test_pressedMouseButtons));
    swizzle_class([NSEvent class], @selector(mouseLocation), @selector(sb_test_mouseLocation));
    swizzle([NSApplication class], @selector(nextEventMatchingMask:untilDate:inMode:dequeue:),
            @selector(sb_test_nextEventMatchingMask:untilDate:inMode:dequeue:));
    swizzle([NSApplication class], @selector(postEvent:atStart:), @selector(sb_test_postEvent:atStart:));

    @autoreleasepool {
        char tmpl[] = "/tmp/sb_drag_snap_store_XXXXXX";
        char *dir = mkdtemp(tmpl);
        assert(dir != NULL);
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/panel-placement.tsv", dir);
        assert(sb_drag_snap_should_persist(NSStatusWindowLevel) && !sb_drag_snap_should_persist(NSNormalWindowLevel));
        run_drag_until(NSEventTypeLeftMouseUp, 0, path, NSNormalWindowLevel);
        assert(access(path, F_OK) != 0);
        run_drag_until(NSEventTypeLeftMouseUp, 0, path, NSStatusWindowLevel);
        SwitchbladeDesktop relaunch = { .w_pt = 750, .h_pt = 56 };
        snprintf(relaunch.placement_path, sizeof(relaunch.placement_path), "%s", path);
        NSRect disp = NSMakeRect(0, 0, 1440, 900);
        NSRect restored = desktop_resolve_panel_frame(&relaunch, disp, disp, 1.0, NSZeroRect);
        assert(NSEqualRects(restored, NSMakeRect(345, 422, 750, 56)));
        SBPanelSavedPlacement prev = panel_placement_capture(NSMakeRect(100, 500, 750, 56), disp, false, 0, 56), kept = { 0 };
        assert(panel_placement_store_save(path, &prev));
        run_drag_until(NSEventTypeLeftMouseUp, 0, path, NSNormalWindowLevel);
        assert(panel_placement_store_load(path, &kept) && !kept.snap_x && kept.offset_x == 100.0);
        desktop_reset_panel_placement(&relaunch);
        assert(access(path, F_OK) != 0);
        run_drag_until(NSEventTypeKeyDown, kVK_Escape, path, NSStatusWindowLevel);
        assert(access(path, F_OK) != 0);
        run_drag_until(NSEventTypeLeftMouseUp, 0, NULL, NSStatusWindowLevel);
        assert(rmdir(dir) == 0);
    }

    swizzle([NSApplication class], @selector(postEvent:atStart:), @selector(sb_test_postEvent:atStart:));
    swizzle([NSApplication class], @selector(nextEventMatchingMask:untilDate:inMode:dequeue:),
            @selector(sb_test_nextEventMatchingMask:untilDate:inMode:dequeue:));
    swizzle_class([NSEvent class], @selector(mouseLocation), @selector(sb_test_mouseLocation));
    swizzle_class([NSEvent class], @selector(pressedMouseButtons), @selector(sb_test_pressedMouseButtons));
}

int main(void) {
    @autoreleasepool {
        (void)[NSApplication sharedApplication];
        swizzle([SBDragSnapGuidePanel class], @selector(orderFrontRegardless),
                @selector(sb_test_orderFrontRegardless));
        swizzle([SBDragSnapGuidePanel class], @selector(orderWindow:relativeTo:),
                @selector(sb_test_orderWindow:relativeTo:));
        swizzle([SBDragSnapGuidePanel class], @selector(orderOut:),
                @selector(sb_test_orderOut:));

        test_click_deadzone();
        test_horizontal_center_and_rounding();
        test_vertical_third_and_half();
        test_independent_axes();
        test_hysteresis_no_trapping();
        test_compact_expand_and_reset();
        test_full_display_center_with_insets();
        test_multi_display_and_offsets();
        test_overlay_lifecycle_and_headless();
        test_guide_view_dashed_fade_and_legibility();
        test_run_clears_guide_on_drop_and_escape();
        printf("drag_snap_mac_test: all checks passed\n");
    }
    return 0;
}
