// Standard macOS file-open dialog detection, identity matching, and AX path fill.
// Injectable OS boundary (no live AX calls, no keystroke synthesis, no pasteboard writes).
#pragma once
#import <Foundation/Foundation.h>
#import <ApplicationServices/ApplicationServices.h>
#include "ax_selection.h"

typedef NS_ENUM(uint8_t, SBOpenDialogKind) {
    SBOpenDialogNone = 0,
    SBOpenDialogPanel = 1,
    SBOpenDialogGoToSheet = 2,
};

@interface SBOpenDialogSnap : NSObject
@property(nonatomic) SBOpenDialogKind kind;
@property(nonatomic) pid_t pid;
@property(nonatomic) uint32_t dialogWid;
@property(nonatomic, strong) id dialog;
@property(nonatomic, strong) id sheet;
@property(nonatomic, strong) id field;
@end

typedef bool (^OdIsSettable)(id node, CFStringRef attribute);
typedef AXError (^OdWrite)(id node, CFStringRef attribute, id value);
typedef uint32_t (^OdWindowId)(id node);

static inline bool od_utf8_path_valid(const uint8_t *bytes, uint64_t len) {
    if (!bytes || len == 0 || len > 4096uLL || bytes[0] != '/') return false;
    uint64_t seg_start = 1uLL;
    for (uint64_t i = 0; i < len; i++) {
        uint8_t b = bytes[i];
        if (b < 0x20u || b == 0x7Fu) return false;
        if (i > 0 && b == '/') {
            if (i - seg_start == 2uLL && bytes[seg_start] == '.' && bytes[seg_start + 1uLL] == '.') return false;
            seg_start = i + 1uLL;
        }
    }
    if (len - seg_start == 2uLL && bytes[seg_start] == '.' && bytes[seg_start + 1uLL] == '.') return false;
    return true;
}

static inline uint64_t od_pack_target(uint64_t seq, SBOpenDialogKind kind) {
    if (seq == 0 || kind == SBOpenDialogNone) return 0uLL;
    return (seq << 2) | (uint64_t)((uint8_t)kind & 3u);
}

static inline bool od_ci_eq(NSString *s, NSString *lit) {
    return s && lit && [s caseInsensitiveCompare:lit] == NSOrderedSame;
}

static inline bool od_ci_has(NSString *s, NSString *sub) {
    return s && sub && [s rangeOfString:sub options:NSCaseInsensitiveSearch].location != NSNotFound;
}

static inline bool od_read_opt_str(AxRead read, id node, CFStringRef attr, NSString **out) {
    *out = nil;
    id val = nil;
    AXError err = read(node, attr, nil, &val);
    if (err) return ax_missing(err);
    if ([val isKindOfClass:NSString.class]) *out = (NSString *)val;
    return true;
}

static inline bool od_read_sheets(AxRead read, id node, NSArray **out) {
    *out = nil;
    id val = nil;
    AXError err = read(node, CFSTR("AXSheets"), nil, &val);
    if (err) return ax_missing(err);
    if ([val isKindOfClass:NSArray.class]) *out = (NSArray *)val;
    return true;
}

static inline bool od_visited_has(NSArray *visited, id node) {
    for (id v in visited) {
        if (ax_equal(v, node)) return true;
    }
    return false;
}

static inline bool od_id_blocked(NSString *ident) {
    return od_ci_has(ident, @"save") || od_ci_has(ident, @"newfolder") ||
           od_ci_has(ident, @"new-folder") || od_ci_has(ident, @"alert") ||
           od_ci_has(ident, @"password") || od_ci_has(ident, @"passcode") ||
           od_ci_has(ident, @"auth") || od_ci_has(ident, @"login") ||
           od_ci_has(ident, @"credential");
}

static inline bool od_is_goto_id(NSString *ident) {
    return od_ci_eq(ident, @"GoToWindow") || od_ci_eq(ident, @"GoToFolder") ||
           od_ci_eq(ident, @"go-to-folder") || od_ci_eq(ident, @"GoToSheet") ||
           od_ci_eq(ident, @"go-to-sheet") || od_ci_eq(ident, @"GoToField") ||
           od_ci_eq(ident, @"go-to-field");
}

// Accept only a standard AppKit/Powerbox NSOpenPanel window or attached sheet; fail closed on
// save panels, arbitrary dialogs, and ordinary Finder/document windows.
static inline bool od_is_open_panel(AxRead read, id node) {
    if (!node) return false;
    NSString *role = nil, *sub = nil, *ident = nil;
    if (ax_role(read, node, &role) != AxReady) return false;
    if (!od_read_opt_str(read, node, kAXSubroleAttribute, &sub)) return false;
    bool sheet_ok = [role isEqual:@"AXSheet"] &&
                    (!sub.length || [sub isEqual:@"AXSheet"] || [sub isEqual:@"AXDialog"]);
    bool win_ok = [role isEqual:@"AXWindow"] &&
                  ([sub isEqual:@"AXDialog"] || [sub isEqual:@"AXSheet"]);
    if (!sheet_ok && !win_ok) return false;
    if (!od_read_opt_str(read, node, CFSTR("AXIdentifier"), &ident)) return false;
    if (!od_ci_eq(ident, @"open-panel") && !od_ci_eq(ident, @"nsopenpanel")) return false;
    id defBtn = nil;
    AXError err = read(node, CFSTR("AXDefaultButton"), nil, &defBtn);
    if (err && !ax_missing(err)) return false;
    if (defBtn) {
        NSString *defId = nil;
        if (!od_read_opt_str(read, defBtn, CFSTR("AXIdentifier"), &defId)) return false;
        if (od_ci_has(defId, @"save")) return false;
    }
    return true;
}

// Match an already-open Go to Folder sheet attached directly to `dialog`. Bounded walk avoids
// scanning completion rows or large directory outlines and rejects secure, search, or multi-field UI.
static inline bool od_inspect_go_to_sheet(AxRead read, id sheet, id dialog, id *out_field) {
    *out_field = nil;
    if (!sheet || !dialog || ax_equal(sheet, dialog)) return false;
    NSString *role = nil, *sub = nil, *sheetId = nil;
    if (ax_role(read, sheet, &role) != AxReady) return false;
    if (!od_read_opt_str(read, sheet, kAXSubroleAttribute, &sub)) return false;
    bool ok_role = [role isEqual:@"AXSheet"] ||
                   ([role isEqual:@"AXWindow"] && ([sub isEqual:@"AXSheet"] || [sub isEqual:@"AXDialog"]));
    if (!ok_role) return false;
    NSArray *nested = nil;
    if (!od_read_sheets(read, sheet, &nested) || nested.count > 0) return false;
    id parent = nil;
    AXError err = read(sheet, kAXParentAttribute, nil, &parent);
    if (err && !ax_missing(err)) return false;
    if (parent && !ax_equal(parent, dialog)) return false;
    if (!od_read_opt_str(read, sheet, CFSTR("AXIdentifier"), &sheetId)) return false;
    if (od_id_blocked(sheetId)) return false;
    id defBtn = nil;
    err = read(sheet, CFSTR("AXDefaultButton"), nil, &defBtn);
    if (err && !ax_missing(err)) return false;
    bool has_def_btn = (defBtn != nil);
    bool has_goto_id = od_is_goto_id(sheetId);
    bool has_completion = false;
    bool field_is_combo = false;
    unsigned field_count = 0;
    id field = nil;

    NSMutableArray *queue = [NSMutableArray arrayWithObject:sheet];
    NSMutableArray<NSNumber *> *depths = [NSMutableArray arrayWithObject:@0];
    NSMutableArray *visited = [NSMutableArray arrayWithObject:sheet];
    NSUInteger head = 0;
    while (head < queue.count) {
        id cur = queue[head];
        unsigned depth = depths[head].unsignedIntValue;
        head++;
        NSString *crole = nil;
        if (ax_role(read, cur, &crole) != AxReady) return false;
        if ([crole isEqual:@"AXWebArea"] || [crole isEqual:@"AXSearchField"] ||
            [crole isEqual:@"AXTextArea"]) return false;
        if (!ax_equal(cur, sheet) && [crole isEqual:@"AXSheet"]) return false;
        if ([crole isEqual:@"AXToolbar"] || [crole isEqual:@"AXMenuBar"]) continue;
        if ([crole isEqual:@"AXTable"] || [crole isEqual:@"AXOutline"] || [crole isEqual:@"AXList"]) {
            has_completion = true;
            continue;
        }
        if ([crole isEqual:@"AXTextField"] || [crole isEqual:@"AXComboBox"]) {
            NSString *csub = nil, *cid = nil;
            if (!od_read_opt_str(read, cur, kAXSubroleAttribute, &csub)) return false;
            if ([csub isEqual:@"AXSearchField"] || [csub isEqual:@"AXSecureTextField"]) return false;
            id enabled = nil;
            err = read(cur, kAXEnabledAttribute, nil, &enabled);
            if (err && !ax_missing(err)) return false;
            if ([enabled isEqual:@NO]) return false;
            if (!od_read_opt_str(read, cur, CFSTR("AXIdentifier"), &cid)) return false;
            if (od_id_blocked(cid) || od_ci_has(cid, @"search") || od_ci_has(cid, @"filter")) return false;
            if (od_is_goto_id(cid)) has_goto_id = true;
            if (++field_count > 1u) return false;
            field = cur;
            field_is_combo = [crole isEqual:@"AXComboBox"];
            continue;
        }
        if (depth >= 6u) continue;
        id kidsVal = nil;
        err = read(cur, kAXChildrenAttribute, nil, &kidsVal);
        if (err && !ax_missing(err)) return false;
        if (![kidsVal isKindOfClass:NSArray.class]) continue;
        NSArray *kids = (NSArray *)kidsVal;
        NSUInteger cap = [crole isEqual:@"AXScrollArea"] ? 8u : 24u;
        NSUInteger limit = kids.count < cap ? kids.count : cap;
        for (NSUInteger i = 0; i < limit && visited.count < 64u; i++) {
            id child = kids[i];
            if (!child || od_visited_has(visited, child)) continue;
            [visited addObject:child];
            [queue addObject:child];
            [depths addObject:@(depth + 1u)];
        }
    }
    if (field_count != 1u || !field) return false;
    if (!(field_is_combo || has_goto_id || (has_completion && !has_def_btn))) return false;
    id owner = nil;
    err = read(field, kAXWindowAttribute, nil, &owner);
    if (err && !ax_missing(err)) return false;
    if (owner && !ax_equal(owner, dialog) && !ax_equal(owner, sheet)) return false;
    *out_field = field;
    return true;
}

static inline SBOpenDialogSnap *od_make_snap(OdWindowId wid_fn, pid_t pid, id dialog,
                                             id sheet, id field, OdIsSettable settable) {
    SBOpenDialogSnap *snap = [SBOpenDialogSnap new];
    snap.pid = pid;
    snap.dialog = dialog;
    snap.dialogWid = wid_fn ? wid_fn(dialog) : 0u;
    if (sheet && field && settable && settable(field, kAXValueAttribute)) {
        snap.kind = SBOpenDialogGoToSheet;
        snap.sheet = sheet;
        snap.field = field;
    } else {
        snap.kind = SBOpenDialogPanel;
    }
    return snap;
}

static inline SBOpenDialogSnap *od_inspect_open_panel(AxRead read, OdIsSettable settable,
                                                      OdWindowId wid_fn, id dialog, pid_t pid) {
    NSArray *sheets = nil;
    if (!od_read_sheets(read, dialog, &sheets)) return nil;
    if (sheets.count == 0) return od_make_snap(wid_fn, pid, dialog, nil, nil, nil);
    if (sheets.count > 1) return nil;
    id sheet = sheets[0], field = nil;
    if (!od_inspect_go_to_sheet(read, sheet, dialog, &field)) return nil;
    return od_make_snap(wid_fn, pid, dialog, sheet, field, settable);
}

static inline SBOpenDialogSnap *od_probe(AxRead read, OdIsSettable settable, OdWindowId wid_fn,
                                         id app, pid_t pid, bool allow_main_fallback, bool *out_no_window) {
    if (out_no_window) *out_no_window = false;
    if (!read || !app || pid <= 0) return nil;
    id win = nil;
    AXError err = read(app, kAXFocusedWindowAttribute, nil, &win);
    if (err && !ax_missing(err)) return nil;
    if (!win && allow_main_fallback) {
        err = read(app, kAXMainWindowAttribute, nil, &win);
        if (err && !ax_missing(err)) return nil;
    }
    if (!win) {
        if (out_no_window) *out_no_window = true;
        return nil;
    }
    if (od_is_open_panel(read, win)) return od_inspect_open_panel(read, settable, wid_fn, win, pid);
    id parent = nil;
    err = read(win, kAXParentAttribute, nil, &parent);
    if (!err && parent && !ax_equal(parent, win) && od_is_open_panel(read, parent)) {
        NSArray *psheets = nil;
        if (!od_read_sheets(read, parent, &psheets) || psheets.count > 1 ||
            (psheets.count == 1 && !ax_equal(psheets[0], win))) return nil;
        id field = nil;
        if (!od_inspect_go_to_sheet(read, win, parent, &field)) return nil;
        return od_make_snap(wid_fn, pid, parent, win, field, settable);
    }
    NSArray *sheets = nil;
    if (!od_read_sheets(read, win, &sheets) || sheets.count != 1) return nil;
    if (od_is_open_panel(read, sheets[0])) return od_inspect_open_panel(read, settable, wid_fn, sheets[0], pid);
    return nil;
}

static inline bool od_same_target(SBOpenDialogSnap *pin, SBOpenDialogSnap *cur) {
    if (!pin || !cur) return false;
    if (pin.kind != SBOpenDialogGoToSheet || cur.kind != SBOpenDialogGoToSheet) return false;
    if (pin.pid <= 0 || pin.pid != cur.pid || pin.dialogWid != cur.dialogWid) return false;
    return pin.dialog && pin.sheet && pin.field &&
           ax_equal(pin.dialog, cur.dialog) &&
           ax_equal(pin.sheet, cur.sheet) &&
           ax_equal(pin.field, cur.field);
}

static inline bool od_apply_path(SBOpenDialogSnap *pin, SBOpenDialogSnap *cur,
                                 OdIsSettable settable, OdWrite write, NSString *path) {
    if (!path || path.length == 0 || !settable || !write || !od_same_target(pin, cur)) return false;
    NSData *utf8 = [path dataUsingEncoding:NSUTF8StringEncoding allowLossyConversion:NO];
    if (!utf8 || !od_utf8_path_valid((const uint8_t *)utf8.bytes, (uint64_t)utf8.length)) return false;
    if (!settable(cur.field, kAXValueAttribute)) return false;
    if (write(cur.field, kAXValueAttribute, path) != kAXErrorSuccess) return false;
    if (settable(cur.field, kAXFocusedAttribute)) (void)write(cur.field, kAXFocusedAttribute, @YES);
    return true;
}

extern AXError _AXUIElementGetWindow(AXUIElementRef element, CGWindowID *out) __attribute__((weak_import));

static inline AXUIElementRef od_live_el(id node, pid_t pid, double deadline, float timeout_s) {
    if (!node || NSProcessInfo.processInfo.systemUptime >= deadline) return NULL;
    AXUIElementRef el = (__bridge AXUIElementRef)node;
    pid_t owner = 0;
    if (CFGetTypeID(el) != AXUIElementGetTypeID() || AXUIElementGetPid(el, &owner) || owner != pid) return NULL;
    AXUIElementSetMessagingTimeout(el, timeout_s);
    return el;
}

static inline AxRead od_live_reader(pid_t pid, double deadline, float timeout_s) {
    return ^AXError(id node, CFStringRef attr, id parameter, id *value) {
        *value = nil;
        if (parameter) return kAXErrorParameterizedAttributeUnsupported;
        AXUIElementRef el = od_live_el(node, pid, deadline, timeout_s);
        if (!el) return NSProcessInfo.processInfo.systemUptime >= deadline ? kAXErrorCannotComplete : kAXErrorInvalidUIElement;
        CFTypeRef ref = NULL;
        AXError err = AXUIElementCopyAttributeValue(el, attr, &ref);
        *value = CFBridgingRelease(ref);
        return err;
    };
}

static inline OdIsSettable od_live_settable(pid_t pid, double deadline, float timeout_s) {
    return ^bool(id node, CFStringRef attr) {
        AXUIElementRef el = od_live_el(node, pid, deadline, timeout_s);
        Boolean ok = false;
        return el && AXUIElementIsAttributeSettable(el, attr, &ok) == kAXErrorSuccess && ok;
    };
}

static inline OdWrite od_live_writer(pid_t pid, double deadline, float timeout_s) {
    return ^AXError(id node, CFStringRef attr, id value) {
        if (!attr || !value || (!CFEqual(attr, kAXValueAttribute) && !CFEqual(attr, kAXFocusedAttribute)))
            return kAXErrorAttributeUnsupported;
        AXUIElementRef el = od_live_el(node, pid, deadline, timeout_s);
        return el ? AXUIElementSetAttributeValue(el, attr, (__bridge CFTypeRef)value) : kAXErrorInvalidUIElement;
    };
}

static inline OdWindowId od_live_wids(pid_t pid, double deadline) {
    return ^uint32_t(id node) {
        AXUIElementRef el = _AXUIElementGetWindow ? od_live_el(node, pid, deadline, 0.05f) : NULL;
        CGWindowID wid = 0;
        return (el && _AXUIElementGetWindow(el, &wid) == kAXErrorSuccess) ? (uint32_t)wid : 0u;
    };
}
