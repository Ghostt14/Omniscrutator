// Unit tests for macOS I-beam cursor-rect registration over a non-activating panel.
// Run:
//   xcrun clang -fobjc-arc -Wall -Wextra -Werror -Ilibs/ui/mac -framework Cocoa \
//     libs/ui/mac/a11y_mac.m tests/cursor_rects_mac_test.m -o /tmp/cursor_rects_mac_test && /tmp/cursor_rects_mac_test
#import <Cocoa/Cocoa.h>
#include "ui_abi.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

@interface CursorTestPanel : NSPanel
@property (nonatomic, assign) BOOL fakeVisible;
@property (nonatomic, assign) BOOL fakeKey;
@property (nonatomic, assign) NSUInteger invalidations;
@end

@implementation CursorTestPanel
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return NO; }
- (BOOL)isVisible { return self.fakeVisible; }
- (BOOL)isKeyWindow { return self.fakeKey; }
- (void)invalidateCursorRectsForView:(NSView *)view {
    self.invalidations++;
    [super invalidateCursorRectsForView:view];
}
@end

@interface CursorTestView : NSView
@property (nonatomic, assign) UiMacA11y *a11y;
@property (nonatomic, assign) NSUInteger resets;
@property (nonatomic, strong) NSMutableArray<NSValue *> *rects;
@property (nonatomic, strong) NSMutableArray<NSCursor *> *cursors;
- (void)clearRecorded;
@end

@implementation CursorTestView
- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        _rects = [NSMutableArray array];
        _cursors = [NSMutableArray array];
    }
    return self;
}
- (BOOL)isFlipped { return YES; }
- (void)clearRecorded {
    [self.rects removeAllObjects];
    [self.cursors removeAllObjects];
}
- (void)addCursorRect:(NSRect)rect cursor:(NSCursor *)object {
    [self.rects addObject:[NSValue valueWithRect:rect]];
    [self.cursors addObject:object];
    [super addCursorRect:rect cursor:object];
}
- (void)resetCursorRects {
    [super resetCursorRects];
    self.resets++;
    [self clearRecorded];
    if (self.a11y) ui_mac_a11y_reset_cursor_rects(self.a11y);
}
@end

static bool rect_near(NSRect a, NSRect b) {
    return fabs(a.origin.x - b.origin.x) < 0.001 &&
           fabs(a.origin.y - b.origin.y) < 0.001 &&
           fabs(a.size.width - b.size.width) < 0.001 &&
           fabs(a.size.height - b.size.height) < 0.001;
}

static UiA11yNode make_node(uint64_t id, uint8_t role, uint8_t flags, float x, float y, float w, float h) {
    UiA11yNode n = { 0 };
    n.id = id;
    n.role = role;
    n.flags = flags;
    n.x = x;
    n.y = y;
    n.w = w;
    n.h = h;
    return n;
}

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        assert(!NSApp.isActive);

        NSWindowStyleMask mask = NSWindowStyleMaskBorderless |
                                 NSWindowStyleMaskNonactivatingPanel |
                                 NSWindowStyleMaskFullSizeContentView;
        CursorTestPanel *panel = [[CursorTestPanel alloc] initWithContentRect:NSMakeRect(100, 100, 750, 460)
                                                                    styleMask:mask
                                                                      backing:NSBackingStoreBuffered
                                                                        defer:NO];
        CursorTestView *view = [[CursorTestView alloc] initWithFrame:NSMakeRect(0, 0, 750, 460)];
        panel.contentView = view;

        UiMacA11y *ax = ui_mac_a11y_create((__bridge void *)view, NULL, NULL);
        assert(ax != NULL);
        view.a11y = ax;

        // 1. Adding an enabled text field invalidates cursor rects and installs I-beam at the exact flipped rect.
        //    Disabled text fields, buttons, and offscreen rects are excluded; overhanging rects are clipped.
        panel.invalidations = 0;
        UiA11yNode nodes[] = {
            make_node(1, UI_A11Y_ROLE_TEXT_FIELD, 0, 20.0f, 11.0f, 710.0f, 34.0f),
            make_node(2, UI_A11Y_ROLE_TEXT_FIELD, UI_A11Y_FLAG_DISABLED, 20.0f, 60.0f, 200.0f, 30.0f),
            make_node(3, UI_A11Y_ROLE_BUTTON, 0, 20.0f, 100.0f, 120.0f, 30.0f),
            make_node(4, UI_A11Y_ROLE_TEXT_FIELD, 0, 700.0f, 200.0f, 100.0f, 30.0f),
            make_node(5, UI_A11Y_ROLE_TEXT_FIELD, 0, 20.0f, 500.0f, 100.0f, 30.0f),
        };
        assert(ui_mac_a11y_update(ax, nodes, 5, NULL, 0, NULL, 0, 0, false));
        assert(panel.invalidations == 1);

        [panel resetCursorRects];
        assert(view.rects.count == 2);
        bool saw_search = false;
        bool saw_clipped = false;
        for (NSUInteger i = 0; i < view.rects.count; i++) {
            assert(view.cursors[i] == NSCursor.IBeamCursor);
            NSRect r = view.rects[i].rectValue;
            if (rect_near(r, NSMakeRect(20, 11, 710, 34))) saw_search = true;
            if (rect_near(r, NSMakeRect(700, 200, 50, 30))) saw_clipped = true;
        }
        assert(saw_search && saw_clipped);

        // 2. Scaling via ui_mac_a11y_set_ui_scale scales the registered cursor rect in view points.
        uint64_t drop_extra[] = { 2, 3, 4, 5 };
        UiA11yNode small = make_node(1, UI_A11Y_ROLE_TEXT_FIELD, 0, 20.0f, 12.0f, 400.0f, 32.0f);
        assert(ui_mac_a11y_update(ax, &small, 1, drop_extra, 4, NULL, 0, 0, false));
        ui_mac_a11y_set_ui_scale(ax, 1.25f);
        [panel resetCursorRects];
        assert(view.rects.count == 1);
        assert(rect_near(view.rects[0].rectValue, NSMakeRect(25, 15, 500, 40)));
        assert(view.cursors[0] == NSCursor.IBeamCursor);

        // 3. A visible, key non-activating panel keeps cursor rects enabled while NSApp stays
        // inactive, records invalidation, and rebuilds the updated 1.0x rect on resetCursorRects.
        // Do not assert that a single empty nextEventMatchingMask: poll triggers resetCursorRects
        // automatically on this unordered-in fake-key fixture: macOS 27.3+ does not schedule a
        // deferred rebuild for a panel that has never been ordered in by the window server.
        ui_mac_a11y_set_ui_scale(ax, 1.0f);
        panel.fakeVisible = YES;
        panel.fakeKey = YES;
        panel.invalidations = 0;
        view.resets = 0;
        [view clearRecorded];
        [panel invalidateCursorRectsForView:view];
        assert(panel.invalidations == 1);
        assert(panel.areCursorRectsEnabled);
        assert(!NSApp.isActive);
        [panel resetCursorRects];
        assert(view.resets == 1);
        assert(view.rects.count == 1 && rect_near(view.rects[0].rectValue, NSMakeRect(20, 12, 400, 32)));

        // 4. Removing the last text field invalidates and clears all I-beam cursor rects.
        panel.invalidations = 0;
        uint64_t drop_one = 1;
        assert(ui_mac_a11y_update(ax, NULL, 0, &drop_one, 1, NULL, 0, 0, false));
        assert(panel.invalidations == 1);
        [panel resetCursorRects];
        assert(view.rects.count == 0);

        view.a11y = NULL;
        ui_mac_a11y_destroy(ax);
        printf("cursor_rects_mac_test: ok\n");
    }
    return 0;
}
