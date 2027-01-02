// AX queue only. Inject the OS boundary, not pre-read text: native fixtures exercise
// the same focus resolution, rich-text reads and target checks as the launcher.
#pragma once
#import <Foundation/Foundation.h>
#import <ApplicationServices/ApplicationServices.h>

typedef NS_ENUM(uint8_t, AxResult) {
    AxPending = 1, AxReady, AxEmpty, AxSecure, AxNoGrant, AxTimeout,
    AxNoFocus, AxUnsupported, AxChanged, AxIncomplete, AxTooLarge
};

// nil is reserved for system-wide AXFocusedUIElement. The adapter must
// verify the PID of its result before returning it to the resolver.
typedef AXError (^AxRead)(id node, CFStringRef attribute, id parameter, id *value);
typedef AXError (^AxIsSettable)(id node, CFStringRef attribute, bool *settable);

@interface SBAXSelection : NSObject
@property(nonatomic, strong) id window;
@property(nonatomic, strong) id editor;
@property(nonatomic, strong) id selectionOwner;
@property(nonatomic, strong) id markers;
@property(nonatomic) bool field;
@property(nonatomic) bool rangeMismatch;
@property(nonatomic, strong) id documentFocus;
@property(nonatomic) CFRange range;
@property(nonatomic, copy) NSData *bytes;
@end

static inline AxIsSettable ax_live_settable(pid_t pid, double deadline, float timeout_s) {
    return ^AXError(id node, CFStringRef attr, bool *settable) {
        *settable = false;
        if (!node || NSProcessInfo.processInfo.systemUptime >= deadline) return kAXErrorCannotComplete;
        AXUIElementRef el = (__bridge AXUIElementRef)node;
        pid_t owner = 0;
        if (CFGetTypeID(el) != AXUIElementGetTypeID() ||
            AXUIElementGetPid(el, &owner) || owner != pid) return kAXErrorInvalidUIElement;
        AXUIElementSetMessagingTimeout(el, timeout_s);
        Boolean ok = false;
        AXError err = AXUIElementIsAttributeSettable(el, attr, &ok);
        if (!err) *settable = ok != 0;
        return err;
    };
}

// A selection whose AXSelectedTextRange is not in UTF-16 units (for example,
// terminal grid-cell offsets) is safe to read, never safe to replace in place.
static inline bool ax_can_replace_selection(SBAXSelection *selection) {
    return selection != nil && !selection.rangeMismatch;
}

// Modern web and Electron message trees regularly nest text well past 10 nodes.
static const int AX_MAX_ANCESTOR_DEPTH = 64;
static const int AX_MAX_READONLY_FALLBACK_DEPTH = 16;

// A failed summon can still establish constraints. These are never returned
// as selected bytes; only a matching pair of fresh reads may supply those.
typedef struct {
    SBAXSelection *anchor;
    const char *stage;
} AxProbe;

static inline AxResult ax_front_state(pid_t target, pid_t front, pid_t self, pid_t last,
                                      bool visible, bool command, bool current) {
    if (!current || (front && front != self && front != target)) return AxChanged;
    if (!front || (front == self && last != target)) return AxNoFocus;
    if (command) return !visible && front == target ? AxReady : AxNoFocus;
    return front == target || visible ? AxReady : AxNoFocus;
}

// Wait only through the palette -> original app handoff, never switch apps.
// A superseding summon or another frontmost app cancels immediately.
static inline AxResult ax_wait_for_front(AxResult (^check)(void), void (^pause)(unsigned ms)) {
    AxResult status = check();
    for (unsigned i = 0; i < 10 && status == AxNoFocus; i++) {
        pause(20);
        status = check();
    }
    return status;
}

// Electron's official opt-in enables its AX tree without spoofing VoiceOver.
static inline bool ax_is_electron_app_url(NSURL *app_url) {
    if (!app_url.isFileURL) return false;
    NSString *fw = [app_url URLByAppendingPathComponent:
                    @"Contents/Frameworks/Electron Framework.framework"].path;
    BOOL is_dir = NO;
    return fw.length && [NSFileManager.defaultManager fileExistsAtPath:fw isDirectory:&is_dir] && is_dir;
}

static inline CFStringRef ax_activation_attribute_for_app(NSString *bundle_id, bool is_electron) {
    if (is_electron || [bundle_id isEqual:@"com.tinyspeck.slackmacgap"] ||
        [bundle_id isEqual:@"ai.opencode.desktop"] || [bundle_id hasPrefix:@"ai.opencode.desktop."])
        return CFSTR("AXManualAccessibility");
    if ([bundle_id hasPrefix:@"com.google.Chrome"] || [bundle_id hasPrefix:@"com.brave.Browser"] ||
        [bundle_id hasPrefix:@"com.microsoft.edgemac"] || [bundle_id isEqual:@"company.thebrowser.Browser"] ||
        [bundle_id isEqual:@"company.thebrowser.dia"] ||
        [bundle_id isEqual:@"org.chromium.Chromium"] || [bundle_id isEqual:@"com.vivaldi.Vivaldi"])
        return CFSTR("AXEnhancedUserInterface");
    return NULL;
}

static inline CFStringRef ax_activation_attribute(NSString *bundle_id) {
    return ax_activation_attribute_for_app(bundle_id, false);
}

static inline bool ax_equal(id a, id b) {
    return a == b || (a && b && CFEqual((__bridge CFTypeRef)a, (__bridge CFTypeRef)b));
}

static inline bool ax_missing(AXError err) {
    return err == kAXErrorAttributeUnsupported || err == kAXErrorNoValue ||
           err == kAXErrorParameterizedAttributeUnsupported;
}

static inline AxResult ax_failure(AXError err) {
    if (err == kAXErrorAPIDisabled) return AxNoGrant;
    if (err == kAXErrorCannotComplete) return AxTimeout;
    return AxUnsupported;
}

// Check every node on the path before asking for content. A failed subrole
// query is not the same as a control which doesn't implement subroles.
static inline AxResult ax_role(AxRead read, id node, NSString **role) {
    id value = nil, sub = nil;
    AXError err = read(node, kAXRoleAttribute, nil, &value);
    if (err || ![value isKindOfClass:NSString.class]) return ax_failure(err);
    if ([value isEqual:@"AXSecureTextField"]) return AxSecure;
    err = read(node, kAXSubroleAttribute, nil, &sub);
    if ([sub isEqual:@"AXSecureTextField"]) return AxSecure;
    if (!ax_missing(err) && (err || ![sub isKindOfClass:NSString.class])) return ax_failure(err);
    *role = value;
    return AxReady;
}

static inline bool ax_field(NSString *role) {
    return [role isEqual:@"AXTextArea"] || [role isEqual:@"AXTextField"] ||
           [role isEqual:@"AXComboBox"] || [role isEqual:@"AXSearchField"];
}

static inline bool ax_readonly_container(NSString *role) {
    return [role isEqual:@"AXStaticText"] || [role isEqual:@"AXGroup"] ||
           [role isEqual:@"AXScrollArea"] || [role isEqual:@"AXList"] ||
           [role isEqual:@"AXRow"] || [role isEqual:@"AXCell"] ||
           [role isEqual:@"AXOutline"];
}

// Follow explicit focus links only. A window/application stub can be
// returned instead of a child while Chromium is reconnecting its AX tree.
static inline AxResult ax_focus_leaf(AxRead read, id app, id window, id *node, NSString **role) {
    for (int depth = 0; depth < 5; depth++) {
        if (!*node || ax_equal(*node, app) || ax_equal(*node, window)) return AxNoFocus;
        AxResult status = ax_role(read, *node, role);
        if (status != AxReady) return status;
        if ([*role isEqual:@"AXApplication"]) return AxNoFocus;
        if ([*role isEqual:@"AXWindow"] && window) return AxChanged;
        id next = nil;
        AXError err = read(*node, kAXFocusedUIElementAttribute, nil, &next);
        if (err && !ax_missing(err)) return ax_failure(err);
        if (!next || ax_equal(*node, next)) return [*role isEqual:@"AXWindow"] ? AxNoFocus : AxReady;
        *node = next;
    }
    return AxUnsupported;
}

static inline AxResult ax_resolve(AxRead read, id app, SBAXSelection *prior,
                                  SBAXSelection *sample, AxProbe *probe) {
    probe->stage = "window";
    id window = nil, node = nil;
    AXError err = read(app, kAXFocusedWindowAttribute, nil, &window);
    if (err && !ax_missing(err)) return ax_failure(err);
    bool usingMain = !window;
    if (usingMain) {
        err = read(app, kAXMainWindowAttribute, nil, &window);
        if (err && !ax_missing(err)) return ax_failure(err);
    }
    sample.window = window;
    if (prior.window && window && !ax_equal(window, prior.window)) return AxChanged;

    NSString *role = nil;
    AxResult status = AxNoFocus;
    bool system = false;
    // AXMainWindow is a constraint, not permission to read a background
    // window. A system focus link must also yield the editor's own AXWindow.
    for (int source = 0; source < 3; source++) {
        if (source == 1 && !window) continue;
        probe->stage = source == 0 ? "app-focus" : source == 1 ? "window-focus" : "system-focus";
        system = source == 2;
        bool windowLink = source == 1;
        id root = system ? nil : windowLink ? window : app;
        node = nil;
        err = read(root, kAXFocusedUIElementAttribute, nil, &node);
        if (err == kAXErrorInvalidUIElement) return AxChanged;
        if (err && !ax_missing(err) && err != kAXErrorCannotComplete) return ax_failure(err);
        if (err) continue;
        status = ax_focus_leaf(read, app, window, &node, &role);
        if (status == AxReady && windowLink && usingMain) {
            // A main window can keep an old first responder behind a sheet.
            // Prefer system focus over an unconfirmed window-local child.
            id focused = nil;
            if (read(node, kAXFocusedAttribute, nil, &focused) || ![focused isEqual:@YES]) status = AxNoFocus;
        }
        if (status != AxNoFocus) break;
    }
    if (status == AxNoFocus) {
        // The app-level focus link may be gone while the same editor
        // still independently confirms both focus and window ownership.
        id focused = nil, owner = nil;
        if (err == kAXErrorCannotComplete) return AxTimeout;
        if (!prior.editor || !window || !ax_equal(window, prior.window)) return AxNoFocus;
        probe->stage = "pinned-focus";
        if (read(prior.editor, kAXWindowAttribute, nil, &owner) || !ax_equal(window, owner) ||
            read(prior.editor, kAXFocusedAttribute, nil, &focused) || ![focused isEqual:@YES]) return AxNoFocus;
        node = prior.editor;
        status = ax_focus_leaf(read, app, window, &node, &role);
    }
    if (status != AxReady) return status;
    probe->stage = "editor";
    // Chromium may report a text leaf on one read and its contenteditable
    // owner on the next. Canonicalize to the nearest editor, never a sibling.
    id leaf = node, cursor = node;
    for (int depth = 0; depth < AX_MAX_ANCESTOR_DEPTH; depth++) {
        if (ax_field(role) || [role isEqual:@"AXWebArea"]) {
            sample.field = ax_field(role);
            // Two different controls may both lead up to one web area.
            // Only a real field can canonicalize different focus leaves.
            if (!sample.field) sample.documentFocus = node;
            node = cursor;
            break;
        }
        if ([role isEqual:@"AXWindow"] || [role isEqual:@"AXApplication"]) break;
        id parent = nil;
        err = read(cursor, kAXParentAttribute, nil, &parent);
        if (err && !ax_missing(err)) return ax_failure(err);
        if (!parent) break;
        if (depth == AX_MAX_ANCESTOR_DEPTH - 1 || ax_equal(parent, cursor)) return AxUnsupported;
        cursor = parent;
        AxResult status = ax_role(read, cursor, &role);
        if (status != AxReady) return status;
    }
    probe->stage = "editor-window";
    id owner = nil;
    err = read(node, kAXWindowAttribute, nil, &owner);
    if (err && !ax_missing(err)) return ax_failure(err);
    if (!owner && !ax_equal(leaf, node)) {
        err = read(leaf, kAXWindowAttribute, nil, &owner);
        if (err && !ax_missing(err)) return ax_failure(err);
    }
    if (owner && window && !ax_equal(owner, window)) return AxChanged;
    if ((system || (usingMain && window) || (prior.window && !window)) && !owner) return AxNoFocus;
    if (owner && prior.window && !ax_equal(owner, prior.window)) return AxChanged;
    sample.window = owner ?: window;
    sample.editor = node;
    return AxReady;
}

// Chromium's selected marker range can be document-wide even when queried
// on an unrelated control. Both endpoints must belong to this exact editor.
static inline AxResult ax_marker_text(AxRead read, SBAXSelection *sample, id *text) {
    id markers = nil;
    AXError err = read(sample.editor, CFSTR("AXSelectedTextMarkerRange"), nil, &markers);
    if (err || !markers || CFGetTypeID((__bridge CFTypeRef)markers) != AXTextMarkerRangeGetTypeID())
        return ax_failure(err);
    AXTextMarkerRangeRef range = (__bridge AXTextMarkerRangeRef)markers;
    id start = CFBridgingRelease(AXTextMarkerRangeCopyStartMarker(range));
    id end = CFBridgingRelease(AXTextMarkerRangeCopyEndMarker(range));
    if (!start || !end) return AxIncomplete;
    if (ax_equal(start, end)) return AxEmpty;
    id verified = nil;
    for (id marker in @[start, end]) {
        id node = nil;
        err = read(sample.editor, CFSTR("AXUIElementForTextMarker"), marker, &node);
        if (err || !node) return ax_failure(err);
        if (verified && ax_equal(node, verified)) continue;
        id origin = node;
        for (int depth = 0; !ax_equal(node, sample.editor); depth++) {
            if (depth == AX_MAX_ANCESTOR_DEPTH) return AxUnsupported;
            NSString *role = nil;
            AxResult status = ax_role(read, node, &role);
            if (status != AxReady) return status;
            if (ax_field(role) || [role isEqual:@"AXWebArea"]) return AxChanged;
            if ([role isEqual:@"AXWindow"] || [role isEqual:@"AXApplication"]) return AxUnsupported;
            id parent = nil;
            err = read(node, kAXParentAttribute, nil, &parent);
            if (err || !parent || ax_equal(parent, node)) return ax_failure(err);
            node = parent;
        }
        verified = origin;
    }
    err = read(sample.editor, CFSTR("AXStringForTextMarkerRange"), markers, text);
    if (err) return ax_failure(err);
    sample.markers = markers;
    return AxReady;
}

// Confirm an element rejects writes to both AXValue and AXSelectedText.
// Missing/unsupported attributes count as non-settable; errors fail closed.
static inline AxResult ax_is_readonly_node(AxIsSettable is_settable, id node, bool *readonly) {
    *readonly = false;
    if (!is_settable) return AxReady;
    CFStringRef attrs[] = {kAXValueAttribute, kAXSelectedTextAttribute};
    for (size_t i = 0; i < 2; i++) {
        bool writable = false;
        AXError err = is_settable(node, attrs[i], &writable);
        if (err && !ax_missing(err)) return ax_failure(err);
        if (!err && writable) return AxReady;
    }
    *readonly = true;
    return AxReady;
}

static inline AxResult ax_read_node_selection(AxRead read, AxIsSettable is_settable,
                                              SBAXSelection *sample, size_t cap) {
    id editor = sample.editor, range = nil, ranges = nil, selected = nil;
    AXError err = read(editor, kAXSelectedTextRangesAttribute, nil, &ranges);
    if (err && !ax_missing(err)) return ax_failure(err);
    if (ranges && (![ranges isKindOfClass:NSArray.class] || [ranges count] > 1)) return AxIncomplete;
    err = read(editor, kAXSelectedTextRangeAttribute, nil, &range);
    if (err && !ax_missing(err)) return ax_failure(err);
    if (!range) range = [ranges firstObject];
    CFRange pos = CFRangeMake(kCFNotFound, 0);
    if (range) {
        if (CFGetTypeID((__bridge CFTypeRef)range) != AXValueGetTypeID() ||
            !AXValueGetValue((__bridge AXValueRef)range, kAXValueCFRangeType, &pos) ||
            pos.location < 0 || pos.length < 0 || pos.location > LONG_MAX - pos.length) return AxIncomplete;
        if ((size_t)pos.length > cap) return AxTooLarge;
        if ([ranges count] && !ax_equal(range, [ranges firstObject])) return AxIncomplete;
    }
    sample.range = pos;
    err = read(editor, kAXSelectedTextAttribute, nil, &selected);
    if (err && !ax_missing(err) && err != kAXErrorCannotComplete) return ax_failure(err);
    if ([selected isKindOfClass:NSAttributedString.class]) selected = [selected string];
    if (selected && ![selected isKindOfClass:NSString.class]) return AxIncomplete;
    bool direct = [selected length] > 0;
    if (!direct) {
        if (pos.length) {
            // Only ask for the exact, non-empty AX selection, never AXValue.
            err = read(editor, kAXStringForRangeParameterizedAttribute, range, &selected);
            if (ax_missing(err) || (!err && !selected))
                err = read(editor, kAXAttributedStringForRangeParameterizedAttribute, range, &selected);
            if (ax_missing(err)) {
                AxResult marker = ax_marker_text(read, sample, &selected);
                if (marker == AxUnsupported || marker == AxEmpty) return AxIncomplete;
                if (marker != AxReady) return marker;
            } else if (err) return ax_failure(err);
        } else {
            AxResult marker = ax_marker_text(read, sample, &selected);
            if (marker == AxUnsupported) {
                if (err == kAXErrorCannotComplete) return AxTimeout;
                return range || !err ? AxEmpty : AxUnsupported;
            }
            if (marker != AxReady) return marker;
        }
    }
    if ([selected isKindOfClass:NSAttributedString.class]) selected = [selected string];
    if (![selected isKindOfClass:NSString.class] || ![selected length]) return AxIncomplete;
    // CFRange counts UTF-16 units. A collapsed range with real selected text
    // is common on the web, but a partial positive range isn't safe to send.
    if ([selected length] > cap) return AxTooLarge;
    if (pos.length && (NSUInteger)pos.length != [selected length]) {
        // Terminals such as Ghostty expose a non-settable AXTextArea whose
        // AXSelectedTextRange uses grid-cell offsets rather than UTF-16 units.
        // Accept a direct AXSelectedText only when the node is confirmed
        // read-only, and mark it so paste-back never replaces it in place.
        if (!direct) return AxIncomplete;
        bool readonly = false;
        AxResult rs = ax_is_readonly_node(is_settable, editor, &readonly);
        if (rs != AxReady) return rs;
        if (!readonly) return AxIncomplete;
        sample.field = false;
        sample.rangeMismatch = true;
    }
    NSData *data = [selected dataUsingEncoding:NSUTF8StringEncoding allowLossyConversion:NO];
    if (!data.length) return AxIncomplete;
    if (data.length > cap) return AxTooLarge;
    sample.bytes = data;
    return AxReady;
}

static inline void ax_adopt_readonly_selection(SBAXSelection *dst, SBAXSelection *src, id owner) {
    dst.selectionOwner = owner;
    dst.range = src.range;
    dst.rangeMismatch = src.rangeMismatch;
    dst.markers = src.markers;
    dst.bytes = src.bytes;
}

// Read-only views may expose selection on a focused leaf inside AXWebArea or on
// a container ancestor above a focused leaf. Never walk out of an editable field,
// and once a read is locked, only query the exact owner it previously matched.
static inline AxResult ax_read_selection(AxRead read, AxIsSettable is_settable,
                                         SBAXSelection *sample, size_t cap,
                                         bool locked, id expected_owner) {
    AxResult status = ax_read_node_selection(read, is_settable, sample, cap);
    if (sample.field || (locked && !expected_owner)) return status;
    if (status != AxUnsupported && !(status == AxEmpty && !sample.range.length)) return status;

    if (sample.documentFocus) {
        id leaf = sample.documentFocus;
        if (ax_equal(leaf, sample.editor)) return locked ? AxChanged : status;
        if (locked && !ax_equal(leaf, expected_owner)) return AxChanged;
        SBAXSelection *cand = [SBAXSelection new];
        cand.editor = leaf;
        AxResult cs = ax_read_node_selection(read, is_settable, cand, cap);
        if (cs == AxReady) {
            ax_adopt_readonly_selection(sample, cand, leaf);
            return AxReady;
        }
        return (cs == AxUnsupported || cs == AxEmpty) ? (cs == AxEmpty ? AxEmpty : status) : cs;
    }

    id cursor = sample.editor;
    for (int depth = 0; depth < AX_MAX_READONLY_FALLBACK_DEPTH; depth++) {
        id parent = nil;
        AXError err = read(cursor, kAXParentAttribute, nil, &parent);
        if (err && !ax_missing(err)) return ax_failure(err);
        if (!parent || ax_equal(parent, cursor)) break;
        NSString *role = nil;
        AxResult rs = ax_role(read, parent, &role);
        if (rs != AxReady) return rs;
        if ([role isEqual:@"AXWindow"] || [role isEqual:@"AXApplication"] ||
            ax_field(role) || [role isEqual:@"AXWebArea"]) break;
        if (ax_readonly_container(role) && (!locked || ax_equal(parent, expected_owner))) {
            SBAXSelection *cand = [SBAXSelection new];
            cand.editor = parent;
            AxResult cs = ax_read_node_selection(read, is_settable, cand, cap);
            if (cs == AxReady) {
                ax_adopt_readonly_selection(sample, cand, parent);
                return AxReady;
            }
            if (cs != AxUnsupported && cs != AxEmpty) return cs;
            if (cs == AxEmpty) status = AxEmpty;
            if (locked) return cs;
        }
        cursor = parent;
    }
    return locked ? AxChanged : status;
}

static inline bool ax_same_selection(SBAXSelection *a, SBAXSelection *b) {
    return ax_equal(a.window, b.window) && ax_equal(a.editor, b.editor) &&
           ax_equal(a.selectionOwner, b.selectionOwner) &&
           ax_equal(a.documentFocus, b.documentFocus) &&
           a.range.location == b.range.location && a.range.length == b.range.length &&
           a.rangeMismatch == b.rangeMismatch &&
           ax_equal(a.markers, b.markers) &&
           a.bytes.length && [a.bytes isEqual:b.bytes];
}

// Every retry starts from application focus. Two complete, independent reads
// must agree; for palette refresh and paste-back both must match the pin.
static inline AxResult ax_capture_selection(AxRead read, AxIsSettable is_settable, id app,
        SBAXSelection *prior, size_t cap, bool (^warm)(void), bool (^pause)(unsigned ms),
        AxProbe *probe, SBAXSelection **out) {
    *out = nil;
    SBAXSelection *anchor = prior ?: [SBAXSelection new], *first = nil;
    probe->anchor = anchor;
    bool pinned = prior.bytes.length != 0;
    AxResult status = AxNoFocus;
    bool warming = false;
    const unsigned delays[] = {25, 65, 140, 280, 400, 400, 400, 400, 160};
    for (unsigned attempt = 0; ; attempt++) {
        SBAXSelection *sample = [SBAXSelection new];
        status = ax_resolve(read, app, anchor, sample, probe);
        if (!pinned && !anchor.window) anchor.window = sample.window;
        if (status == AxReady) {
            probe->stage = "editor-match";
            if (anchor.editor && (!ax_equal(anchor.editor, sample.editor) ||
                                  !ax_equal(anchor.documentFocus, sample.documentFocus))) return AxChanged;
            probe->stage = "selection";
            SBAXSelection *ref = first ?: (pinned ? prior : nil);
            status = ax_read_selection(read, is_settable, sample, cap, ref != nil, ref.selectionOwner);
            // Bind even a temporarily empty field. A cold window/group stub
            // without a selection may legitimately resolve to a new editor.
            if (!anchor.editor && (sample.field || sample.documentFocus || status == AxReady || status == AxIncomplete))
                probe->anchor = anchor = sample;
            if (anchor.range.length && sample.range.length &&
                (anchor.range.location != sample.range.location || anchor.range.length != sample.range.length))
                return AxChanged;
            if (status == AxReady) {
                probe->stage = "selection-match";
                if ((pinned && !ax_same_selection(prior, sample)) ||
                    (first && !ax_same_selection(first, sample))) return AxChanged;
                if (first) {
                    *out = sample;
                    return AxReady;
                }
                probe->anchor = first = sample;
            }
        }
        if (status == AxChanged || status == AxSecure || status == AxNoGrant || status == AxTooLarge)
            return status;
        if (!attempt && !pinned && !first && warm &&
            (status == AxNoFocus || status == AxUnsupported || status == AxTimeout || (status == AxEmpty && !sample.field)))
            warming = warm();
        if (status != AxReady && attempt >= (warming ? sizeof(delays) / sizeof(*delays) : 3u)) break;
        if (!pause(status == AxReady ? 12 : delays[attempt])) return AxTimeout;
    }
    return (pinned || first) && status == AxEmpty ? AxChanged : status;
}
