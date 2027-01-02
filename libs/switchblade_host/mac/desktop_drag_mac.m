// Outgoing file, folder, and app drag-and-drop sessions via NSDraggingSession
// (libs/switchblade_host/mac/desktop_drag_mac.m).
#include "desktop_internal.h"
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>

static const CGFloat kDesktopDragIconPt = 32.0;

@class SBFileDragSource;

static id g_drag_event_monitor = nil;
static NSEvent *g_last_mouse_down = nil;
static SBFileDragSource *g_active_drag_source = nil;

@interface SBFileDragSource : NSObject <NSDraggingSource>
@property (nonatomic, assign) uint64_t host;
@end

@implementation SBFileDragSource

- (NSDragOperation)draggingSession:(NSDraggingSession *)session
    sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
    (void)session;
    if (context == NSDraggingContextOutsideApplication) {
        return NSDragOperationCopy | NSDragOperationGeneric;
    }
    return NSDragOperationNone;
}

- (BOOL)ignoreModifierKeysForDraggingSession:(NSDraggingSession *)session {
    (void)session;
    return NO;
}

- (void)draggingSession:(NSDraggingSession *)session
           endedAtPoint:(NSPoint)screenPoint
              operation:(NSDragOperation)operation {
    (void)session;
    (void)screenPoint;
    (void)operation;
    SwitchbladeDesktop *d = desktop_for(self.host);
    if (d) atomic_store(&d->file_drag_active, false);
    g_last_mouse_down = nil;
    if (g_active_drag_source == self) g_active_drag_source = nil;
}

@end

static bool desktop_drag_validate_path(
    const uint8_t *path, uint64_t path_len,
    char out[PATH_MAX], bool *out_is_dir, bool *out_dataless
) {
    if (!out || !out_is_dir || !out_dataless) return false;
    *out_is_dir = false;
    *out_dataless = false;
    if (!g2_copy_nul_bytes(out, PATH_MAX, path, path_len)) return false;
    if (out[0] != '/') return false;

    struct stat st;
    if (lstat(out, &st) != 0) return false;
    bool dataless = g2_flags_dataless(st.st_flags);
    if (S_ISREG(st.st_mode)) {
        *out_is_dir = false;
        *out_dataless = dataless;
        return true;
    }
    if (S_ISDIR(st.st_mode)) {
        *out_is_dir = true;
        *out_dataless = dataless;
        return true;
    }
    if (S_ISLNK(st.st_mode)) {
        if (dataless) {
            *out_is_dir = false;
            *out_dataless = true;
            return true;
        }
        G2DatalessGuard dl = g2_dataless_enter();
        struct stat tst;
        int rc = stat(out, &tst);
        int err = errno;
        g2_dataless_leave(dl);
        if (rc == 0) {
            if (!S_ISREG(tst.st_mode) && !S_ISDIR(tst.st_mode)) return false;
            *out_is_dir = S_ISDIR(tst.st_mode);
            *out_dataless = g2_flags_dataless(tst.st_flags);
            return true;
        }
        if (err == EDEADLK) {
            *out_is_dir = false;
            *out_dataless = true;
            return true;
        }
        return false;
    }
    return false;
}

static UTType *desktop_drag_fallback_type(NSString *ns_path, bool is_dir) {
    NSString *ext = ns_path ? ns_path.pathExtension : @"";
    if (is_dir) {
        if (ext.length > 0 && [ext caseInsensitiveCompare:@"app"] == NSOrderedSame) {
            return UTTypeApplication;
        }
        return UTTypeFolder;
    }
    if (ext.length > 0) {
        UTType *by_ext = [UTType typeWithFilenameExtension:ext];
        if (by_ext) return by_ext;
    }
    return UTTypeData;
}

// Never call iconForFile: on an SF_DATALESS item: reading a custom icon or package
// directory could materialize an offloaded iCloud or File Provider file.
static NSImage *desktop_drag_icon_for_path(NSString *ns_path, bool is_dir, bool dataless) {
    NSWorkspace *ws = [NSWorkspace sharedWorkspace];
    NSImage *icon = nil;
    if (!dataless && ns_path.length > 0) {
        G2DatalessGuard dl = g2_dataless_enter();
        icon = [ws iconForFile:ns_path];
        g2_dataless_leave(dl);
    }
    if (!icon) {
        icon = [ws iconForContentType:desktop_drag_fallback_type(ns_path, is_dir)];
    }
    if (!icon) return nil;
    NSImage *sized = [icon copy];
    sized.size = NSMakeSize(kDesktopDragIconPt, kDesktopDragIconPt);
    return sized;
}

static NSEvent *desktop_drag_pick_event(NSWindow *win, NSEvent *last_down, NSEvent *current) {
    if (!win) return nil;
    if (last_down && last_down.type == NSEventTypeLeftMouseDown && last_down.window == win) {
        return last_down;
    }
    if (current &&
        (current.type == NSEventTypeLeftMouseDown || current.type == NSEventTypeLeftMouseDragged) &&
        current.window == win) {
        return current;
    }
    return nil;
}

static uint64_t desktop_drag_begin_on_view(
    SwitchbladeDesktop *d, NSView *view, NSEvent *ev,
    const char *cpath, bool is_dir, bool dataless
) {
    if (!d || !view || !ev || !cpath || cpath[0] != '/') return 0uLL;
    NSString *ns_path = [[NSFileManager defaultManager]
        stringWithFileSystemRepresentation:cpath length:strlen(cpath)];
    if (!ns_path || ns_path.length == 0) return 0uLL;

    NSURL *url = [NSURL fileURLWithPath:ns_path isDirectory:is_dir];
    if (!url) return 0uLL;

    NSImage *icon = desktop_drag_icon_for_path(ns_path, is_dir, dataless);
    if (!icon) return 0uLL;

    NSDraggingItem *item = [[NSDraggingItem alloc] initWithPasteboardWriter:url];
    if (!item) return 0uLL;
    NSPoint pt = [view convertPoint:ev.locationInWindow fromView:nil];
    NSRect frame = NSMakeRect(
        pt.x - kDesktopDragIconPt * 0.5,
        pt.y - kDesktopDragIconPt * 0.5,
        kDesktopDragIconPt,
        kDesktopDragIconPt
    );
    [item setDraggingFrame:frame contents:icon];

    SBFileDragSource *src = [[SBFileDragSource alloc] init];
    src.host = d->host;
    g_active_drag_source = src;
    atomic_store(&d->file_drag_active, true);

    NSDraggingSession *session = [view beginDraggingSessionWithItems:@[item] event:ev source:src];
    if (!session) {
        atomic_store(&d->file_drag_active, false);
        if (g_active_drag_source == src) g_active_drag_source = nil;
        return 0uLL;
    }
    session.animatesToStartingPositionsOnCancelOrFail = YES;
    g_last_mouse_down = nil;
    return 1uLL;
}

void desktop_drag_attach(uint64_t host) {
    if (host == 0uLL || g_drag_event_monitor != nil) return;
    NSEventMask mask = NSEventMaskLeftMouseDown | NSEventMaskLeftMouseUp;
    g_drag_event_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:mask handler:^NSEvent *(NSEvent *ev) {
        if (ev.type == NSEventTypeLeftMouseDown) {
            SwitchbladeDesktop *d = desktop_current();
            if (d && !d->headless && ev.window == desktop_window(d)) {
                g_last_mouse_down = ev;
                atomic_store(&d->file_drag_active, false);
            }
        } else if (ev.type == NSEventTypeLeftMouseUp) {
            g_last_mouse_down = nil;
        }
        return ev;
    }];
}

void desktop_drag_detach(uint64_t host) {
    desktop_drag_snap_cancel();
    if (g_drag_event_monitor != nil) {
        [NSEvent removeMonitor:g_drag_event_monitor];
        g_drag_event_monitor = nil;
    }
    g_last_mouse_down = nil;
    g_active_drag_source = nil;
    SwitchbladeDesktop *d = desktop_for(host);
    if (d) atomic_store(&d->file_drag_active, false);
}

uint64_t switchblade_mac_start_file_drag(uint64_t host, const uint8_t *path, uint64_t path_len) {
    if (![NSThread isMainThread]) return 0uLL;
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || d->headless || !atomic_load(&d->visible)) return 0uLL;

    char cpath[PATH_MAX];
    bool is_dir = false;
    bool dataless = false;
    if (!desktop_drag_validate_path(path, path_len, cpath, &is_dir, &dataless)) return 0uLL;

    @autoreleasepool {
        NSWindow *win = desktop_window(d);
        NSView *view = win ? win.contentView : nil;
        if (!win || !view) return 0uLL;
        NSEvent *ev = desktop_drag_pick_event(win, g_last_mouse_down, [NSApp currentEvent]);
        if (!ev) return 0uLL;
        if (([NSEvent pressedMouseButtons] & 1u) == 0u) return 0uLL;
        return desktop_drag_begin_on_view(d, view, ev, cpath, is_dir, dataless);
    }
}
