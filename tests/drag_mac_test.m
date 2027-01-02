// Standalone headless unit test for outgoing file/folder/app drag sessions
// in libs/switchblade_host/mac/desktop_drag_mac.m (#1175).
//
// Compile & run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework UniformTypeIdentifiers \
//     tests/drag_mac_test.m -o /tmp/sb_drag_mac_test && /tmp/sb_drag_mac_test
#import <Cocoa/Cocoa.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/runtime.h>
#include <assert.h>
#include <fcntl.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "desktop_drag_mac.m"

_Atomic(SwitchbladeDesktop *) g_desktop = NULL;
_Atomic uint64_t g_active_host = 0;
_Atomic bool g_ax_perm_prompt_active = false;
_Atomic uint64_t g_ax_perm_prompt_gen = 0;

void desktop_drag_snap_cancel(void) {}
static void *g_fake_win_ptr = NULL;
void *blood_mac_nswindow(uint64_t host) { (void)host; return g_fake_win_ptr; }
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    (void)host; (void)kind; (void)mods; (void)a; (void)b; return 0;
}

static int g_icon_for_file_calls = 0;
static int g_icon_for_type_calls = 0;

@interface NSWorkspace (DragMacTest)
- (NSImage *)sb_test_iconForFile:(NSString *)fullPath;
- (NSImage *)sb_test_iconForContentType:(UTType *)contentType;
@end

@implementation NSWorkspace (DragMacTest)
- (NSImage *)sb_test_iconForFile:(NSString *)fullPath {
    (void)fullPath;
    g_icon_for_file_calls++;
    return [[NSImage alloc] initWithSize:NSMakeSize(64.0, 64.0)];
}
- (NSImage *)sb_test_iconForContentType:(UTType *)contentType {
    (void)contentType;
    g_icon_for_type_calls++;
    return [[NSImage alloc] initWithSize:NSMakeSize(64.0, 64.0)];
}
@end

@interface FakeDragWindow : NSObject
@property (nonatomic, strong) NSView *contentView;
@end
@implementation FakeDragWindow
@end

@interface FakeDragEvent : NSObject
@property (nonatomic, assign) NSEventType type;
@property (nonatomic, assign) NSPoint locationInWindow;
@property (nonatomic, weak) id window;
@end
@implementation FakeDragEvent
@end

@interface FakeDragSession : NSObject
@property (nonatomic, assign) BOOL animatesToStartingPositionsOnCancelOrFail;
@end
@implementation FakeDragSession
@end

@interface FakeDragView : NSView
@property (nonatomic, assign) bool returnSession;
@property (nonatomic, assign) bool sawActiveDuringBegin;
@property (nonatomic, assign) SwitchbladeDesktop *desktop;
@property (nonatomic, strong) NSArray<NSDraggingItem *> *lastItems;
@property (nonatomic, strong) id<NSDraggingSource> lastSource;
@property (nonatomic, strong) FakeDragSession *lastSession;
@end

@implementation FakeDragView
- (NSPoint)convertPoint:(NSPoint)point fromView:(NSView *)view {
    (void)view;
    return point;
}
- (NSDraggingSession *)beginDraggingSessionWithItems:(NSArray<NSDraggingItem *> *)items
                                               event:(NSEvent *)event
                                              source:(id<NSDraggingSource>)source {
    (void)event;
    self.sawActiveDuringBegin = self.desktop && atomic_load(&self.desktop->file_drag_active);
    self.lastItems = items;
    self.lastSource = source;
    if (!self.returnSession) return nil;
    self.lastSession = [[FakeDragSession alloc] init];
    return (NSDraggingSession *)self.lastSession;
}
@end

static void swizzle(Class cls, SEL orig, SEL repl) {
    Method m1 = class_getInstanceMethod(cls, orig);
    Method m2 = class_getInstanceMethod(cls, repl);
    assert(m1 && m2);
    method_exchangeImplementations(m1, m2);
}

static void test_validate_path(void) {
    char tmpl[] = "/tmp/sb_drag_test_XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);

    char file_p[PATH_MAX], sub_p[PATH_MAX], app_p[PATH_MAX], fifo_p[PATH_MAX];
    char link_file[PATH_MAX], link_dir[PATH_MAX], link_bad[PATH_MAX], missing_p[PATH_MAX];
    snprintf(file_p, sizeof(file_p), "%s/note.txt", dir);
    snprintf(sub_p, sizeof(sub_p), "%s/folder", dir);
    snprintf(app_p, sizeof(app_p), "%s/Demo.app", dir);
    snprintf(fifo_p, sizeof(fifo_p), "%s/pipe", dir);
    snprintf(link_file, sizeof(link_file), "%s/link_file", dir);
    snprintf(link_dir, sizeof(link_dir), "%s/link_dir", dir);
    snprintf(link_bad, sizeof(link_bad), "%s/link_bad", dir);
    snprintf(missing_p, sizeof(missing_p), "%s/nope.txt", dir);

    int fd = open(file_p, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    assert(fd >= 0);
    close(fd);
    assert(mkdir(sub_p, 0700) == 0);
    assert(mkdir(app_p, 0700) == 0);
    assert(mkfifo(fifo_p, 0600) == 0);
    assert(symlink(file_p, link_file) == 0);
    assert(symlink(sub_p, link_dir) == 0);
    assert(symlink(missing_p, link_bad) == 0);

    char out[PATH_MAX];
    bool is_dir = false, dataless = false;

    assert(!desktop_drag_validate_path(NULL, 0, out, &is_dir, &dataless));
    assert(!desktop_drag_validate_path((const uint8_t *)"", 0, out, &is_dir, &dataless));
    assert(!desktop_drag_validate_path((const uint8_t *)"relative/note.txt", 17, out, &is_dir, &dataless));
    const uint8_t with_nul[] = {'/', 't', 'm', 'p', '\0', 'x'};
    assert(!desktop_drag_validate_path(with_nul, sizeof(with_nul), out, &is_dir, &dataless));
    uint8_t huge[PATH_MAX + 4];
    memset(huge, 'a', sizeof(huge));
    huge[0] = '/';
    assert(!desktop_drag_validate_path(huge, sizeof(huge), out, &is_dir, &dataless));
    assert(!desktop_drag_validate_path((const uint8_t *)missing_p, strlen(missing_p), out, &is_dir, &dataless));
    assert(!desktop_drag_validate_path((const uint8_t *)fifo_p, strlen(fifo_p), out, &is_dir, &dataless));
    assert(!desktop_drag_validate_path((const uint8_t *)link_bad, strlen(link_bad), out, &is_dir, &dataless));

    assert(desktop_drag_validate_path((const uint8_t *)file_p, strlen(file_p), out, &is_dir, &dataless));
    assert(!is_dir && !dataless && strcmp(out, file_p) == 0);

    assert(desktop_drag_validate_path((const uint8_t *)sub_p, strlen(sub_p), out, &is_dir, &dataless));
    assert(is_dir && !dataless);

    assert(desktop_drag_validate_path((const uint8_t *)app_p, strlen(app_p), out, &is_dir, &dataless));
    assert(is_dir && !dataless);

    assert(desktop_drag_validate_path((const uint8_t *)link_file, strlen(link_file), out, &is_dir, &dataless));
    assert(!is_dir && !dataless);

    assert(desktop_drag_validate_path((const uint8_t *)link_dir, strlen(link_dir), out, &is_dir, &dataless));
    assert(is_dir && !dataless);

    unlink(link_bad);
    unlink(link_dir);
    unlink(link_file);
    unlink(fifo_p);
    rmdir(app_p);
    rmdir(sub_p);
    unlink(file_p);
    rmdir(dir);
}

static void test_dataless_icon_and_fallback_types(void) {
    assert([desktop_drag_fallback_type(@"/Applications/Demo.app", true) isEqual:UTTypeApplication]);
    assert([desktop_drag_fallback_type(@"/tmp/folder", true) isEqual:UTTypeFolder]);
    assert([desktop_drag_fallback_type(@"/tmp/note.txt", false) conformsToType:UTTypePlainText]);
    assert([desktop_drag_fallback_type(@"/tmp/README", false) isEqual:UTTypeData]);

    g_icon_for_file_calls = 0;
    g_icon_for_type_calls = 0;
    NSImage *dl_img = desktop_drag_icon_for_path(@"/tmp/offloaded.pdf", false, true);
    assert(dl_img != nil);
    assert(g_icon_for_file_calls == 0);
    assert(g_icon_for_type_calls == 1);
    assert(fabs(dl_img.size.width - kDesktopDragIconPt) < 0.01);
    assert(fabs(dl_img.size.height - kDesktopDragIconPt) < 0.01);

    NSImage *local_img = desktop_drag_icon_for_path(@"/tmp/local.pdf", false, false);
    assert(local_img != nil);
    assert(g_icon_for_file_calls == 1);
    assert(g_icon_for_type_calls == 1);
    assert(fabs(local_img.size.width - kDesktopDragIconPt) < 0.01);
}

static void test_pick_event(void) {
    FakeDragWindow *w1 = [[FakeDragWindow alloc] init];
    FakeDragWindow *w2 = [[FakeDragWindow alloc] init];
    FakeDragEvent *down1 = [[FakeDragEvent alloc] init];
    down1.type = NSEventTypeLeftMouseDown;
    down1.window = w1;
    FakeDragEvent *drag1 = [[FakeDragEvent alloc] init];
    drag1.type = NSEventTypeLeftMouseDragged;
    drag1.window = w1;
    FakeDragEvent *move1 = [[FakeDragEvent alloc] init];
    move1.type = NSEventTypeMouseMoved;
    move1.window = w1;
    FakeDragEvent *down2 = [[FakeDragEvent alloc] init];
    down2.type = NSEventTypeLeftMouseDown;
    down2.window = w2;

    NSWindow *nw1 = (NSWindow *)w1;
    assert(desktop_drag_pick_event(nil, (NSEvent *)down1, (NSEvent *)drag1) == nil);
    assert(desktop_drag_pick_event(nw1, nil, nil) == nil);
    assert(desktop_drag_pick_event(nw1, (NSEvent *)down2, (NSEvent *)move1) == nil);
    assert(desktop_drag_pick_event(nw1, (NSEvent *)down1, (NSEvent *)drag1) == (NSEvent *)down1);
    assert(desktop_drag_pick_event(nw1, nil, (NSEvent *)drag1) == (NSEvent *)drag1);
    assert(desktop_drag_pick_event(nw1, nil, (NSEvent *)down1) == (NSEvent *)down1);
}

static void test_session_lifecycle_and_guards(void) {
    SwitchbladeDesktop d = {0};
    d.host = 42uLL;
    d.headless = false;
    atomic_store(&d.visible, true);
    atomic_store(&d.file_drag_active, false);

    // No desktop attached.
    atomic_store(&g_desktop, NULL);
    assert(switchblade_mac_start_file_drag(42uLL, (const uint8_t *)"/tmp", 4) == 0uLL);

    atomic_store(&g_desktop, &d);
    // Headless, hidden, nil window, and nil last_mouse_down all return 0 without crashing.
    d.headless = true;
    assert(switchblade_mac_start_file_drag(42uLL, (const uint8_t *)"/tmp", 4) == 0uLL);
    d.headless = false;
    atomic_store(&d.visible, false);
    assert(switchblade_mac_start_file_drag(42uLL, (const uint8_t *)"/tmp", 4) == 0uLL);
    atomic_store(&d.visible, true);
    g_fake_win_ptr = NULL;
    assert(switchblade_mac_start_file_drag(42uLL, (const uint8_t *)"/tmp", 4) == 0uLL);

    FakeDragView *view = [[FakeDragView alloc] initWithFrame:NSMakeRect(0, 0, 400, 300)];
    view.desktop = &d;
    FakeDragWindow *win = [[FakeDragWindow alloc] init];
    win.contentView = view;
    g_fake_win_ptr = (__bridge void *)win;
    g_last_mouse_down = nil;
    assert(switchblade_mac_start_file_drag(42uLL, (const uint8_t *)"/tmp", 4) == 0uLL);
    assert(!atomic_load(&d.file_drag_active));

    FakeDragEvent *ev = [[FakeDragEvent alloc] init];
    ev.type = NSEventTypeLeftMouseDown;
    ev.locationInWindow = NSMakePoint(100.0, 80.0);
    ev.window = win;

    // Failed beginDraggingSession resets file_drag_active and source.
    view.returnSession = false;
    assert(desktop_drag_begin_on_view(&d, view, (NSEvent *)ev, "/tmp", true, true) == 0uLL);
    assert(view.sawActiveDuringBegin);
    assert(!atomic_load(&d.file_drag_active));
    assert(g_active_drag_source == nil);

    // Successful beginDraggingSession sets up NSURL writer, centered frame, and clears on end.
    view.returnSession = true;
    g_last_mouse_down = (NSEvent *)ev;
    assert(desktop_drag_begin_on_view(&d, view, (NSEvent *)ev, "/tmp", true, true) == 1uLL);
    assert(view.sawActiveDuringBegin);
    assert(atomic_load(&d.file_drag_active));
    assert(g_last_mouse_down == nil);
    assert(g_active_drag_source != nil);
    assert(view.lastSession.animatesToStartingPositionsOnCancelOrFail == YES);
    assert(view.lastItems.count == 1);

    NSDraggingItem *item = view.lastItems[0];
    assert([item.item isKindOfClass:[NSURL class]]);
    NSURL *url = (NSURL *)item.item;
    assert(url.isFileURL && [url.path isEqualToString:@"/tmp"]);
    assert(fabs(item.draggingFrame.origin.x - (100.0 - kDesktopDragIconPt * 0.5)) < 0.01);
    assert(fabs(item.draggingFrame.origin.y - (80.0 - kDesktopDragIconPt * 0.5)) < 0.01);
    assert(fabs(item.draggingFrame.size.width - kDesktopDragIconPt) < 0.01);

    id<NSDraggingSource> src = view.lastSource;
    NSDraggingSession *sess = (NSDraggingSession *)view.lastSession;
    assert([src draggingSession:sess sourceOperationMaskForDraggingContext:NSDraggingContextOutsideApplication]
        == (NSDragOperationCopy | NSDragOperationGeneric));
    assert([src draggingSession:sess sourceOperationMaskForDraggingContext:NSDraggingContextWithinApplication]
        == NSDragOperationNone);
    assert([src ignoreModifierKeysForDraggingSession:sess] == NO);

    [src draggingSession:sess endedAtPoint:NSMakePoint(500.0, 500.0) operation:NSDragOperationCopy];
    assert(!atomic_load(&d.file_drag_active));
    assert(g_active_drag_source == nil);

    // Detach clears active state even if endedAtPoint never ran.
    atomic_store(&d.file_drag_active, true);
    desktop_drag_detach(42uLL);
    assert(!atomic_load(&d.file_drag_active));

    g_fake_win_ptr = NULL;
    atomic_store(&g_desktop, NULL);
}

int main(void) {
    @autoreleasepool {
        swizzle([NSWorkspace class], @selector(iconForFile:), @selector(sb_test_iconForFile:));
        swizzle([NSWorkspace class], @selector(iconForContentType:), @selector(sb_test_iconForContentType:));
        test_validate_path();
        test_dataless_icon_and_fallback_types();
        test_pick_event();
        test_session_lifecycle_and_guards();
        printf("drag_mac_test: ok\n");
    }
    return 0;
}
