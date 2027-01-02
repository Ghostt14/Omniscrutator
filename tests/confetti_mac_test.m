// Standalone test for libs/switchblade_host/mac/confetti_mac.m: verifies that Confetti setup,
// deferred finish, shutdown, and re-triggering release the controller, panel, view, CAMetalLayer,
// and display link without relying on an outer autorelease pool to drain, and that the layer's
// drawable pool is shrunk and detached even while an external reference temporarily holds it.
// Never orders a window onto the screen or requires a live display link.
//
// Compile & run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror -mmacosx-version-min=15.0 \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework Metal -framework QuartzCore \
//     tests/confetti_mac_test.m -o /tmp/sb_confetti_mac_test && /tmp/sb_confetti_mac_test
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "switchblade_internal.h"

static bool g_test_headless = false;
static uint64_t g_test_live_host = 1;
static void *g_test_host_window = NULL;

bool switchblade_desktop_is_headless(void) { return g_test_headless; }
uint64_t switchblade_desktop_attached_host(uint64_t host) { return host == 1 ? 1 : 0; }
uint64_t switchblade_desktop_live_host(uint64_t host) { return host == g_test_live_host ? host : 0; }
void *blood_mac_nswindow(uint64_t host) { (void)host; return g_test_host_window; }
void blood_mac_set_post_pass(uint64_t host, UiMetalPostPassFn fn, void *ctx) {
    (void)host; (void)fn; (void)ctx;
}

#include "confetti_mac.m"

// Mimics CADisplayLink's strong retention of its target until -invalidate.
@interface FakeDisplayLink : NSObject
@property(nonatomic, strong) id target;
@property(nonatomic, assign) SEL selector;
@property(nonatomic, assign) CAFrameRateRange preferredFrameRateRange;
@property(nonatomic, assign) CFTimeInterval targetTimestamp;
@property(nonatomic, assign) BOOL invalidated;
@end

@implementation FakeDisplayLink
- (void)addToRunLoop:(NSRunLoop *)runloop forMode:(NSRunLoopMode)mode {
    (void)runloop; (void)mode;
}
- (void)invalidate {
    self.invalidated = YES;
    self.target = nil;
}
@end

@interface FakeScreen : NSObject
@property(nonatomic, assign) NSRect frame;
@property(nonatomic, assign) CGFloat backingScaleFactor;
@end
@implementation FakeScreen
@end

@interface FakeHostWindow : NSObject
@property(nonatomic, assign, getter=isVisible) BOOL visible;
@property(nonatomic, strong) id screen;
@end
@implementation FakeHostWindow
@end

static int g_order_front_count = 0;
static int g_order_out_count = 0;
static __weak FakeDisplayLink *g_last_link = nil;

@interface SwitchbladeConfettiPanel (TestHooks)
- (void)test_orderFrontRegardless;
- (void)test_orderOut:(id)sender;
- (CADisplayLink *)test_displayLinkWithTarget:(id)target selector:(SEL)selector;
@end

@implementation SwitchbladeConfettiPanel (TestHooks)
- (void)test_orderFrontRegardless {
    // Simulate AppKit placing a temporary autoreleased reference to the panel in the caller's pool.
    CFAutorelease(CFRetain((__bridge CFTypeRef)self));
    g_order_front_count++;
}
- (void)test_orderOut:(id)sender {
    (void)sender;
    CFAutorelease(CFRetain((__bridge CFTypeRef)self));
    g_order_out_count++;
}
- (CADisplayLink *)test_displayLinkWithTarget:(id)target selector:(SEL)selector {
    FakeDisplayLink *link = [[FakeDisplayLink alloc] init];
    link.target = target;
    link.selector = selector;
    g_last_link = link;
    return (CADisplayLink *)link;
}
@end

@interface CAMetalLayer (TestHooks)
- (id<CAMetalDrawable>)test_nextDrawable;
@end

@implementation CAMetalLayer (TestHooks)
- (id<CAMetalDrawable>)test_nextDrawable { return nil; }
@end

@interface SwitchbladeConfettiCtrl (TestInspect)
- (void)finish;
- (void)onDisplayLink:(CADisplayLink *)link;
@end

static void swizzle(Class cls, SEL orig, SEL repl) {
    Method m1 = class_getInstanceMethod(cls, orig);
    Method m2 = class_getInstanceMethod(cls, repl);
    assert(m1 && m2);
    if (class_addMethod(cls, orig, method_getImplementation(m2), method_getTypeEncoding(m2))) {
        class_replaceMethod(cls, repl, method_getImplementation(m1), method_getTypeEncoding(m1));
    } else {
        method_exchangeImplementations(m1, m2);
    }
}

static id get_ivar(id obj, const char *name) {
    Ivar iv = class_getInstanceVariable(object_getClass(obj), name);
    assert(iv != NULL);
    return object_getIvar(obj, iv);
}

static void drain_main_queue(void) {
    for (int i = 0; i < 8; i++) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
    }
}

static ConfettiParticle make_particle(void) {
    ConfettiParticle p;
    memset(&p, 0, sizeof(p));
    p.life_s = 2.0f;
    return p;
}

static ConfettiUniforms make_uniforms(float total_s) {
    ConfettiUniforms u;
    memset(&u, 0, sizeof(u));
    u.viewport_w = 1710.0f;
    u.viewport_h = 1112.0f;
    u.total_s = total_s;
    return u;
}

static void fire_once(float total_s) {
    ConfettiParticle p = make_particle();
    ConfettiUniforms u = make_uniforms(total_s);
    uint64_t ok = switchblade_mac_confetti_fire(1, &p, 1, &u, 1);
    assert(ok == 1);
    assert(g_confetti_live != nil);
}

static void test_finish_releases_without_draining_outer_pool(void) {
    // Deliberately keep this outer pool open across fire, finish, and all weak-ref checks,
    // matching the host loop calling switchblade_mac_confetti_fire outside the event-poll pool.
    @autoreleasepool {
        __weak SwitchbladeConfettiCtrl *weak_ctrl = nil;
        __weak NSPanel *weak_panel = nil;
        __weak NSView *weak_view = nil;
        __weak CAMetalLayer *weak_layer = nil;
        __weak FakeDisplayLink *weak_link = nil;

        fire_once(1.0f);
        @autoreleasepool {
            SwitchbladeConfettiCtrl *ctrl = g_confetti_live;
            NSPanel *panel = get_ivar(ctrl, "_panel");
            NSView *view = panel.contentView;
            CAMetalLayer *layer = get_ivar(ctrl, "_layer");
            assert(panel && view && layer);
            assert(layer.device != nil);
            assert(layer.drawableSize.width == 3420.0 && layer.drawableSize.height == 2224.0);
            weak_ctrl = ctrl;
            weak_panel = panel;
            weak_view = view;
            weak_layer = layer;
            weak_link = g_last_link;
            assert(weak_link != nil && !weak_link.invalidated);
        }

        // Call finish directly in the undrained outer pool so stopTicking must drain its own temporaries.
        [g_confetti_live finish];
        assert(weak_link == nil);

        drain_main_queue();

        assert(g_confetti_live == nil);
        assert(weak_ctrl == nil);
        assert(weak_layer == nil);
        assert(weak_view == nil);
        assert(weak_panel == nil);
    }
}

static void test_teardown_shrinks_and_detaches_retained_layer(void) {
    @autoreleasepool {
        __weak SwitchbladeConfettiCtrl *weak_ctrl = nil;
        __weak NSPanel *weak_panel = nil;
        __weak NSView *weak_view = nil;
        __weak CAMetalLayer *weak_layer = nil;

        fire_once(1.0f);
        @autoreleasepool {
            NSPanel *held_panel = get_ivar(g_confetti_live, "_panel");
            NSView *held_view = held_panel.contentView;
            CAMetalLayer *held_layer = get_ivar(g_confetti_live, "_layer");
            weak_ctrl = g_confetti_live;
            weak_panel = held_panel;
            weak_view = held_view;
            weak_layer = held_layer;

            switchblade_confetti_shutdown(1);

            assert(g_confetti_live == nil);
            assert(held_panel.contentView == nil);
            assert(held_view.wantsLayer == NO);
            assert(held_view.layer == nil);
            assert(held_layer.superlayer == nil);
            assert(held_layer.contents == nil);
            assert(held_layer.device == nil);
            assert(held_layer.drawableSize.width == 1.0 && held_layer.drawableSize.height == 1.0);
        }

        // Let CoreAnimation commit its implicit transaction for this run-loop turn (outer pool stays open).
        drain_main_queue();

        assert(weak_ctrl == nil);
        assert(weak_layer == nil);
        assert(weak_view == nil);
        assert(weak_panel == nil);
    }
}

static void test_retrigger_before_deferred_close_and_after_teardown(void) {
    @autoreleasepool {
        __weak SwitchbladeConfettiCtrl *weak_ctrl = nil;
        __weak NSPanel *weak_panel = nil;
        __weak CAMetalLayer *weak_layer = nil;

        fire_once(1.0f);
        @autoreleasepool {
            weak_ctrl = g_confetti_live;
            weak_panel = get_ivar(g_confetti_live, "_panel");
            weak_layer = get_ivar(g_confetti_live, "_layer");
        }

        // Queue deferred teardown, then re-trigger before the main queue drains.
        [g_confetti_live finish];
        fire_once(2.0f);
        drain_main_queue();

        // The stale finish block must not tear down the new flood.
        assert(g_confetti_live != nil);
        assert(weak_ctrl == g_confetti_live);
        assert(weak_panel != nil);
        assert(weak_layer != nil);
        assert(weak_layer.device != nil);
        assert(weak_layer.drawableSize.width == 3420.0 && weak_layer.drawableSize.height == 2224.0);

        // Now finish for real and verify full release.
        [g_confetti_live finish];
        drain_main_queue();
        assert(g_confetti_live == nil);
        assert(weak_ctrl == nil);
        assert(weak_panel == nil);
        assert(weak_layer == nil);

        // Trigger again after full teardown to verify a fresh overlay initializes and shuts down cleanly.
        fire_once(1.5f);
        @autoreleasepool {
            weak_ctrl = g_confetti_live;
            weak_panel = get_ivar(g_confetti_live, "_panel");
            weak_layer = get_ivar(g_confetti_live, "_layer");
            assert(weak_layer.device != nil);
            assert(weak_layer.drawableSize.width == 3420.0 && weak_layer.drawableSize.height == 2224.0);
        }

        // Re-trigger while active (mid-animation).
        fire_once(1.5f);
        assert(g_confetti_live == weak_ctrl);
        assert(weak_layer.device != nil);

        switchblade_confetti_shutdown(1);
        drain_main_queue();
        assert(g_confetti_live == nil);
        assert(weak_ctrl == nil);
        assert(weak_panel == nil);
        assert(weak_layer == nil);
    }
}

// #1881: layering floods extends the shared clock so each flood gets its full lifetime,
// while each individual flood stays capped at CONFETTI_MAX_TOTAL_S.
static void test_layered_refire_extends_past_single_flood_cap(void) {
    @autoreleasepool {
        // Four 5 s floods fired 3 s apart (t = 0, 3, 6, 9) must stay up until t = 14 s.
        fire_once(5.0f);
        FakeDisplayLink *link = g_last_link;
        assert(link != nil);
        const double t0 = 100.0;
        const double ticks[] = { 0.0, 3.0, 6.0, 8.5, 9.0, 10.9, 13.9 };
        for (size_t i = 0; i < sizeof(ticks) / sizeof(ticks[0]); i++) {
            link.targetTimestamp = t0 + ticks[i];
            [g_confetti_live onDisplayLink:(CADisplayLink *)link];
            assert(!link.invalidated);
            if (ticks[i] == 3.0 || ticks[i] == 6.0 || ticks[i] == 9.0) {
                fire_once(5.0f);
                assert(g_last_link == link);
            }
        }
        link.targetTimestamp = t0 + 14.0;
        [g_confetti_live onDisplayLink:(CADisplayLink *)link];
        assert(link.invalidated);
        drain_main_queue();
        assert(g_confetti_live == nil);

        // An oversized layered flood is still capped to CONFETTI_MAX_TOTAL_S from when it fired.
        fire_once(5.0f);
        link = g_last_link;
        link.targetTimestamp = t0;
        [g_confetti_live onDisplayLink:(CADisplayLink *)link];
        link.targetTimestamp = t0 + 3.0;
        [g_confetti_live onDisplayLink:(CADisplayLink *)link];
        fire_once(30.0f);
        link.targetTimestamp = t0 + 3.0 + (double)CONFETTI_MAX_TOTAL_S - 0.1;
        [g_confetti_live onDisplayLink:(CADisplayLink *)link];
        assert(!link.invalidated);
        link.targetTimestamp = t0 + 3.0 + (double)CONFETTI_MAX_TOTAL_S;
        [g_confetti_live onDisplayLink:(CADisplayLink *)link];
        assert(link.invalidated);
        drain_main_queue();
        assert(g_confetti_live == nil);
    }
}

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "confetti_mac_test: skipped (no Metal device)\n");
            return 0;
        }
        swizzle([SwitchbladeConfettiPanel class], @selector(orderFrontRegardless), @selector(test_orderFrontRegardless));
        swizzle([SwitchbladeConfettiPanel class], @selector(orderOut:), @selector(test_orderOut:));
        swizzle([SwitchbladeConfettiPanel class], @selector(displayLinkWithTarget:selector:),
                @selector(test_displayLinkWithTarget:selector:));
        swizzle([CAMetalLayer class], @selector(nextDrawable), @selector(test_nextDrawable));

        FakeScreen *screen = [[FakeScreen alloc] init];
        screen.frame = NSMakeRect(0, 0, 1710, 1112);
        screen.backingScaleFactor = 2.0;
        FakeHostWindow *host_win = [[FakeHostWindow alloc] init];
        host_win.visible = YES;
        host_win.screen = screen;
        g_test_host_window = (__bridge void *)host_win;

        test_finish_releases_without_draining_outer_pool();
        test_teardown_shrinks_and_detaches_retained_layer();
        test_retrigger_before_deferred_close_and_after_teardown();
        test_layered_refire_extends_past_single_flood_cap();

        g_test_host_window = NULL;
        assert(g_order_front_count >= 4);
        assert(g_order_out_count >= 4);
        printf("confetti_mac_test: ok\n");
    }
    return 0;
}
