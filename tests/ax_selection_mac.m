// clang -fobjc-arc -Wall -Wextra -Werror -framework Foundation -framework ApplicationServices \
//   tests/ax_selection_mac.m -o .build/test-ax && .build/test-ax
#import "../libs/switchblade_host/mac/ax_selection.h"
#import "../libs/switchblade_host/mac/notify_dismiss_mac.h"
#include <assert.h>
#include <unistd.h>

@implementation SBAXSelection
@end

static id range_at(CFIndex offset, CFIndex length) {
    CFRange r = CFRangeMake(offset, length);
    return CFBridgingRelease(AXValueCreate(kAXValueCFRangeType, &r));
}

static id markers_at(uint8_t start, uint8_t end) {
    return CFBridgingRelease(AXTextMarkerRangeCreateWithBytes(NULL, &start, 1, &end, 1));
}

// Each dictionary is an AX object. Only the outer (node -> attributes) map
// is mutable; the fake clock can replace whole nodes between observations.
static SBAXSelection *probe_capture(NSMutableDictionary *tree, SBAXSelection *prior, AxResult expected,
                                    bool cold, void (^advance)(unsigned elapsed), AxProbe *probe) {
    __block unsigned elapsed = 0, warmups = 0, reads = 0;
    AxRead read = ^AXError(id node, CFStringRef attr, id param, id *value) {
        NSString *key = (__bridge NSString *)attr;
        // A nil node represents the system-wide focus query. The native
        // adapter validates the returned AXUIElement's PID before use.
        if (!node) {
            assert([key isEqual:@"AXFocusedUIElement"]);
            *value = tree[@"system"];
            if ([*value isEqual:@"foreign"]) return kAXErrorInvalidUIElement;
            return *value ? kAXErrorSuccess : kAXErrorNoValue;
        }
        assert(tree[node] && ++reads < 500);
        assert(![key isEqual:@"AXValue"] && ![key isEqual:@"AXChildren"]);
        if ([key isEqual:@"AXStringForRange"] || [key isEqual:@"AXAttributedStringForRange"]) {
            assert(param && ax_equal(param, tree[node][@"AXSelectedTextRange"]));
        } else if ([key isEqual:@"AXStringForTextMarkerRange"]) {
            assert(param && ax_equal(param, tree[node][@"AXSelectedTextMarkerRange"]));
        } else if ([key isEqual:@"AXUIElementForTextMarker"]) {
            assert(param);
            if (AXTextMarkerGetBytePtr((__bridge AXTextMarkerRef)param)[0] == 9) key = @"end";
        } else assert(!param);
        *value = tree[node][key];
        if (*value == NSNull.null) {
            *value = nil;
            return kAXErrorCannotComplete;
        }
        assert(![*value isEqual:@"forbidden"]); // forbidden content read
        return *value ? kAXErrorSuccess : kAXErrorAttributeUnsupported;
    };
    AxIsSettable is_settable = ^AXError(id node, CFStringRef attr, bool *settable) {
        *settable = false;
        assert(tree[node] && ++reads < 500);
        NSString *key = [(__bridge NSString *)attr stringByAppendingString:@"Settable"];
        id explicitVal = tree[node][key];
        if (explicitVal == NSNull.null) return kAXErrorCannotComplete;
        if (explicitVal) {
            *settable = [explicitVal boolValue];
            return kAXErrorSuccess;
        }
        NSString *role = tree[node][@"AXRole"];
        *settable = [role isKindOfClass:NSString.class] && ax_field(role);
        return kAXErrorSuccess;
    };
    SBAXSelection *result = nil;
    AxResult actual = ax_capture_selection(read, is_settable, @"app", prior, 128, ^bool{
        assert(++warmups == 1 && !prior.bytes);
        return cold;
    }, ^bool(unsigned ms) {
        elapsed += ms;
        assert(elapsed <= 2500);
        if (advance) advance(elapsed);
        return true;
    }, probe, &result);
    if (actual != expected) fprintf(stderr, "expected %u; got %u after %ums\n", expected, actual, elapsed);
    assert(actual == expected && (result != nil) == (expected == AxReady));
    if (cold) assert(warmups == 1 && elapsed >= 2000);
    if (expected == AxSecure) assert(!elapsed && !warmups);
    return result;
}

static SBAXSelection *capture(NSMutableDictionary *tree, SBAXSelection *prior, AxResult expected,
                              bool cold, void (^advance)(unsigned elapsed)) {
    AxProbe probe = {0};
    return probe_capture(tree, prior, expected, cold, advance, &probe);
}

static NSDictionary *field(id range, id text) {
    NSMutableDictionary *attrs = [@{@"AXRole": @"AXTextArea"} mutableCopy];
    if (range) attrs[@"AXSelectedTextRange"] = range;
    if (text) attrs[@"AXSelectedText"] = text;
    return attrs;
}

static void handoff(void) {
    // The nonactivating panel initially has key with the source app still
    // frontmost. Then the shell hides. Only the original PID may resume.
    __block unsigned ms = 0;
    __block bool visible = true;
    __block pid_t front = 10;
    __block bool current = true;
    AxResult (^check)(void) = ^AxResult{
        return ax_front_state(10, front, 20, 10, visible, true, current);
    };
    assert(ax_wait_for_front(check, ^(unsigned delay) {
        ms += delay;
        visible = false;
        front = ms == 20 ? 20 : ms == 40 ? 0 : 10;
    }) == AxReady && ms == 60);
    visible = true;
    assert(ax_wait_for_front(check, ^(unsigned delay) {
        (void)delay;
        front = 30;
    }) == AxChanged);
    front = 10;
    assert(ax_wait_for_front(check, ^(unsigned delay) {
        (void)delay;
        current = false;
    }) == AxChanged);
    current = true;
    ms = 0;
    assert(ax_wait_for_front(check, ^(unsigned delay) { ms += delay; }) == AxNoFocus && ms == 200);
    assert(ax_front_state(10, 10, 20, 10, false, true, false) == AxChanged);
    assert(ax_front_state(10, 20, 20, 10, true, false, true) == AxReady);
}

static void focus_recovery(void) {
    handoff();
    id range = range_at(4, 5);
    NSDictionary *editor = @{@"AXRole": @"AXTextArea", @"AXWindow": @"w", @"AXSelectedTextRange": range,
                             @"AXSelectedText": @"hello"};
    NSMutableDictionary *tree = [@{@"app": @{@"AXMainWindow": @"w"}, @"w": @{}, @"editor": editor,
                                    @"leaf": @{@"AXRole": @"AXStaticText", @"AXParent": @"editor"}} mutableCopy];
    // No editor existed before makeKeyAndOrderFront. Keep the window as a
    // constraint. Return hands key back, then the focus link recovers.
    AxProbe summon = {0};
    probe_capture(tree, nil, AxNoFocus, false, nil, &summon);
    assert([summon.anchor.window isEqual:@"w"] && !summon.anchor.editor && !summon.anchor.bytes);
    assert(!strcmp(summon.stage, "system-focus"));
    SBAXSelection *pin = capture(tree, summon.anchor, AxReady, false, ^(unsigned elapsed) {
        if (elapsed >= 90) tree[@"app"] = @{@"AXFocusedWindow": @"w", @"AXFocusedUIElement": @"editor"};
    });
    assert([pin.editor isEqual:@"editor"] && pin.bytes.length == 5);
    // Hotkey: only system-wide focus resolves the leaf. The app/window
    // return themselves as stubs. Paste later has no focused window at all.
    tree[@"app"] = @{@"AXFocusedWindow": @"w", @"AXFocusedUIElement": @"app"};
    tree[@"w"] = @{@"AXFocusedUIElement": @"w"};
    tree[@"system"] = @"leaf";
    SBAXSelection *key = capture(tree, nil, AxReady, false, nil);
    assert(ax_same_selection(pin, key));
    tree[@"app"] = @{};
    assert(ax_same_selection(key, capture(tree, key, AxReady, false, nil)));
    tree[@"app"] = @{@"AXFocusedUIElement": @"editor"};
    [tree removeObjectForKey:@"system"];
    assert(ax_same_selection(key, capture(tree, key, AxReady, false, nil)));

    // A main window alone can still carry a stale first responder.
    tree[@"app"] = @{@"AXMainWindow": @"w"};
    tree[@"w"] = @{@"AXFocusedUIElement": @"editor"};
    capture(tree, key, AxNoFocus, false, nil);
    tree[@"system"] = @"leaf";
    tree[@"leaf"] = @{@"AXRole": @"AXStaticText", @"AXParent": @"editor", @"AXWindow": @"w"};
    tree[@"editor"] = field(range, @"hello");
    assert(ax_same_selection(key, capture(tree, key, AxReady, false, nil)));
    [tree removeObjectForKey:@"system"];
    tree[@"editor"] = @{@"AXRole": @"AXTextArea", @"AXWindow": @"w", @"AXFocused": @YES,
                        @"AXSelectedTextRange": range, @"AXSelectedText": @"hello"};
    assert(ax_same_selection(key, capture(tree, key, AxReady, false, nil)));
    tree[@"w"] = @{};
    // Loss between the first and second reads cannot publish the first.
    // The command must prove that candidate again after hiding.
    tree[@"app"] = @{@"AXFocusedWindow": @"w", @"AXFocusedUIElement": @"editor"};
    AxProbe interrupted = {0};
    probe_capture(tree, nil, AxNoFocus, false, ^(unsigned elapsed) {
        (void)elapsed;
        tree[@"app"] = @{};
    }, &interrupted);
    assert([interrupted.anchor.editor isEqual:@"editor"]);
    tree[@"system"] = @"editor";
    assert(ax_same_selection(key, capture(tree, interrupted.anchor, AxReady, false, nil)));

    // Refuse a changed target before reading any selected bytes.
    tree[@"app"] = @{};
    tree[@"system"] = @"foreign";
    capture(tree, key, AxChanged, false, nil);
    tree[@"system"] = @"other";
    tree[@"other"] = @{@"AXRole": @"AXTextArea", @"AXWindow": @"w", @"AXSelectedText": @"forbidden"};
    capture(tree, key, AxChanged, false, nil);
    tree[@"other"] = @{@"AXRole": @"AXTextArea", @"AXWindow": @"w2", @"AXSelectedText": @"forbidden"};
    capture(tree, summon.anchor, AxChanged, false, nil);
    tree[@"other"] = @{@"AXRole": @"AXTextArea", @"AXSelectedText": @"forbidden"};
    capture(tree, nil, AxNoFocus, false, nil);
    tree[@"other"] = @{@"AXRole": @"AXTextField", @"AXSubrole": @"AXSecureTextField",
                       @"AXWindow": @"w", @"AXSelectedText": @"forbidden"};
    capture(tree, nil, AxSecure, false, nil);
    tree[@"app"] = @{@"AXMainWindow": @"w2"};
    tree[@"system"] = @"editor";
    capture(tree, key, AxChanged, false, nil);
    tree[@"app"] = @{@"AXMainWindow": @"w"};
    tree[@"editor"] = @{@"AXRole": @"AXTextArea", @"AXWindow": @"w", @"AXSelectedTextRange": range,
                        @"AXSelectedText": @"world"};
    capture(tree, key, AxChanged, false, nil);
    capture(tree, interrupted.anchor, AxChanged, false, nil);
    puts("AX focus handoff, delayed first editor, system-only hotkey, paste and cancellation: PASS");
}

static void activation_checks(void) {
    assert(CFEqual(ax_activation_attribute(@"com.tinyspeck.slackmacgap"), CFSTR("AXManualAccessibility")));
    assert(CFEqual(ax_activation_attribute(@"ai.opencode.desktop"), CFSTR("AXManualAccessibility")));
    assert(CFEqual(ax_activation_attribute(@"ai.opencode.desktop.dev"), CFSTR("AXManualAccessibility")));
    assert(CFEqual(ax_activation_attribute(@"ai.opencode.desktop.beta"), CFSTR("AXManualAccessibility")));
    assert(!ax_activation_attribute(@"ai.opencode.desktopfake"));
    for (NSString *bid in @[@"com.google.Chrome", @"com.google.Chrome.canary", @"com.brave.Browser",
                            @"com.microsoft.edgemac", @"company.thebrowser.Browser",
                            @"company.thebrowser.dia", @"org.chromium.Chromium", @"com.vivaldi.Vivaldi"]) {
        assert(CFEqual(ax_activation_attribute(bid), CFSTR("AXEnhancedUserInterface")));
    }
    assert(!ax_activation_attribute(@"com.apple.TextEdit"));
    assert(!ax_activation_attribute(@"com.tdesktop.Telegram"));
    assert(!ax_activation_attribute(nil));
    assert(CFEqual(ax_activation_attribute_for_app(@"com.example.ElectronApp", true), CFSTR("AXManualAccessibility")));
    assert(CFEqual(ax_activation_attribute_for_app(nil, true), CFSTR("AXManualAccessibility")));
    assert(!ax_activation_attribute_for_app(@"com.example.ElectronApp", false));

    NSFileManager *fm = NSFileManager.defaultManager;
    NSURL *tmp = [fm.temporaryDirectory URLByAppendingPathComponent:
                  [NSString stringWithFormat:@"sb-ax-test-%d", getpid()]];
    NSURL *elec = [tmp URLByAppendingPathComponent:@"FakeElectron.app"];
    NSURL *elecFw = [elec URLByAppendingPathComponent:@"Contents/Frameworks/Electron Framework.framework"];
    NSURL *fileApp = [tmp URLByAppendingPathComponent:@"FakeFile.app"];
    NSURL *fileFwDir = [fileApp URLByAppendingPathComponent:@"Contents/Frameworks"];
    NSURL *nativeApp = [tmp URLByAppendingPathComponent:@"FakeNative.app"];
    assert([fm createDirectoryAtURL:elecFw withIntermediateDirectories:YES attributes:nil error:nil]);
    assert([fm createDirectoryAtURL:fileFwDir withIntermediateDirectories:YES attributes:nil error:nil]);
    assert([fm createFileAtPath:[fileFwDir URLByAppendingPathComponent:@"Electron Framework.framework"].path
                       contents:[NSData data] attributes:nil]);
    assert([fm createDirectoryAtURL:[nativeApp URLByAppendingPathComponent:@"Contents/Frameworks"]
        withIntermediateDirectories:YES attributes:nil error:nil]);
    assert(ax_is_electron_app_url(elec));
    assert(!ax_is_electron_app_url(fileApp));
    assert(!ax_is_electron_app_url(nativeApp));
    assert(!ax_is_electron_app_url(nil));
    assert(!ax_is_electron_app_url([NSURL URLWithString:@"https://example.com/App.app"]));
    [fm removeItemAtURL:tmp error:nil];
}

static NSString *add_group_chain(NSMutableDictionary *tree, NSString *prefix, NSString *root, int count) {
    NSString *parent = root;
    for (int i = 0; i < count; i++) {
        NSString *name = [NSString stringWithFormat:@"%@%d", prefix, i];
        tree[name] = @{@"AXRole": @"AXGroup", @"AXParent": parent};
        parent = name;
    }
    return parent;
}

static void readonly_selection_checks(void) {
    NSString *msg = @"Assistant reply snippet";
    NSData *msgBytes = [msg dataUsingEncoding:NSUTF8StringEncoding];
    id collapsed = range_at(0, 0);

    // Deep AXWebArea message tree (18 wrapper groups, well past the old 10-node cap)
    // where AXSelectedText is empty and selection lives in AXSelectedTextMarkerRange.
    NSMutableDictionary *tree = [@{
        @"w": @{@"AXRole": @"AXWindow"},
        @"web": @{@"AXRole": @"AXWebArea", @"AXWindow": @"w",
                  @"AXSelectedTextRange": collapsed, @"AXSelectedText": @"",
                  @"AXSelectedTextMarkerRange": markers_at(1, 9),
                  @"AXUIElementForTextMarker": @"start", @"end": @"end",
                  @"AXStringForTextMarkerRange": msg},
        @"stub": @{@"AXRole": @"AXGroup", @"AXParent": @"w", @"AXWindow": @"w",
                   @"AXSelectedTextRange": collapsed, @"AXSelectedText": @""},
        @"app": @{@"AXFocusedWindow": @"w", @"AXFocusedUIElement": @"stub"},
    } mutableCopy];
    NSString *deep = add_group_chain(tree, @"g", @"web", 18);
    tree[@"start"] = @{@"AXRole": @"AXStaticText", @"AXParent": deep};
    tree[@"end"] = @{@"AXRole": @"AXStaticText", @"AXParent": deep};

    // Cold Electron stub returns empty AXGroup, triggers warmup once, then resolves
    // to the newly materialized deep AXWebArea with field == false.
    SBAXSelection *pin = capture(tree, nil, AxReady, true, ^(unsigned elapsed) {
        if (elapsed >= 2000) tree[@"app"] = @{@"AXFocusedWindow": @"w", @"AXFocusedUIElement": @"web"};
    });
    assert([pin.bytes isEqual:msgBytes] && [pin.editor isEqual:@"web"] && !pin.field);

    // Focused deep leaf inside AXWebArea resolves up to AXWebArea (same-node markers).
    NSMutableDictionary *sameNodeWeb = [tree[@"web"] mutableCopy];
    sameNodeWeb[@"end"] = @"start";
    tree[@"web"] = sameNodeWeb;
    tree[@"app"] = @{@"AXFocusedWindow": @"w", @"AXFocusedUIElement": @"start"};
    pin = capture(tree, nil, AxReady, false, nil);
    assert([pin.bytes isEqual:msgBytes] && [pin.editor isEqual:@"web"] &&
           [pin.documentFocus isEqual:@"start"] && !pin.field);

    // A secure ancestor deep inside the marker path still fails closed before reading text.
    tree[@"app"] = @{@"AXFocusedWindow": @"w", @"AXFocusedUIElement": @"web"};
    NSMutableDictionary *forbiddenWeb = [sameNodeWeb mutableCopy];
    forbiddenWeb[@"AXStringForTextMarkerRange"] = @"forbidden";
    tree[@"web"] = forbiddenWeb;
    tree[@"g12"] = @{@"AXRole": @"AXTextField", @"AXSubrole": @"AXSecureTextField", @"AXParent": @"g11"};
    capture(tree, nil, AxSecure, false, nil);
    // Self-cycle in AXParent terminates cleanly as unsupported/empty (never hangs).
    tree[@"g12"] = @{@"AXRole": @"AXGroup", @"AXParent": @"g12"};
    capture(tree, nil, AxEmpty, false, nil);

    // Focused leaf inside AXWebArea exposing AXSelectedText when AXWebArea has none.
    NSMutableDictionary *leafWeb = [@{
        @"w": @{@"AXRole": @"AXWindow"},
        @"web": @{@"AXRole": @"AXWebArea", @"AXWindow": @"w"},
        @"leaf": @{@"AXRole": @"AXStaticText", @"AXParent": @"web", @"AXSelectedText": msg},
        @"sibling": @{@"AXRole": @"AXStaticText", @"AXParent": @"web", @"AXSelectedText": @"forbidden"},
        @"app": @{@"AXFocusedWindow": @"w", @"AXFocusedUIElement": @"leaf"},
    } mutableCopy];
    pin = capture(leafWeb, nil, AxReady, false, nil);
    assert([pin.bytes isEqual:msgBytes] && [pin.selectionOwner isEqual:@"leaf"] && !pin.field);
    leafWeb[@"app"] = @{@"AXFocusedWindow": @"w", @"AXFocusedUIElement": @"sibling"};
    capture(leafWeb, pin, AxChanged, false, nil);
    // When AXWebArea itself owned the pinned read, emptying it must not read the leaf.
    leafWeb[@"web"] = @{@"AXRole": @"AXWebArea", @"AXWindow": @"w", @"AXSelectedText": msg};
    leafWeb[@"leaf"] = @{@"AXRole": @"AXStaticText", @"AXParent": @"web", @"AXSelectedText": @"forbidden"};
    leafWeb[@"app"] = @{@"AXFocusedWindow": @"w", @"AXFocusedUIElement": @"leaf"};
    pin = capture(leafWeb, nil, AxReady, false, nil);
    assert(!pin.selectionOwner && !pin.field);
    leafWeb[@"web"] = @{@"AXRole": @"AXWebArea", @"AXWindow": @"w", @"AXSelectedText": @""};
    capture(leafWeb, pin, AxChanged, false, nil);

    // Native read-only AXStaticText nested 14 levels below AXWindow with its own selection.
    NSMutableDictionary *native = [@{@"w": @{@"AXRole": @"AXWindow"}} mutableCopy];
    NSString *nparent = add_group_chain(native, @"n", @"w", 14);
    native[@"txt"] = @{@"AXRole": @"AXStaticText", @"AXParent": nparent, @"AXWindow": @"w",
                       @"AXSelectedText": msg};
    native[@"app"] = @{@"AXFocusedWindow": @"w", @"AXFocusedUIElement": @"txt"};
    pin = capture(native, nil, AxReady, false, nil);
    assert([pin.bytes isEqual:msgBytes] && [pin.editor isEqual:@"txt"] && !pin.field);

    // Native read-only leaf whose ancestor AXScrollArea / AXList owns AXSelectedText or markers.
    NSMutableDictionary *cont = [@{
        @"w": @{@"AXRole": @"AXWindow"},
        @"scroll": @{@"AXRole": @"AXScrollArea", @"AXParent": @"w", @"AXSelectedText": msg},
        @"scroll2": @{@"AXRole": @"AXScrollArea", @"AXParent": @"w", @"AXSelectedText": @"forbidden"},
        @"list": @{@"AXRole": @"AXList", @"AXParent": @"scroll"},
        @"row": @{@"AXRole": @"AXGroup", @"AXParent": @"list"},
        @"leaf": @{@"AXRole": @"AXStaticText", @"AXParent": @"row", @"AXWindow": @"w"},
        @"app": @{@"AXFocusedWindow": @"w", @"AXFocusedUIElement": @"leaf"},
    } mutableCopy];
    pin = capture(cont, nil, AxReady, false, nil);
    assert([pin.bytes isEqual:msgBytes] && [pin.editor isEqual:@"leaf"] &&
           [pin.selectionOwner isEqual:@"scroll"] && !pin.field);
    // Reparenting under a different container fails closed without reading its content.
    cont[@"list"] = @{@"AXRole": @"AXList", @"AXParent": @"scroll2"};
    capture(cont, pin, AxChanged, false, nil);
    // Ancestor AXList exposing AXSelectedTextMarkerRange (endpoints verified inside list).
    cont[@"list"] = @{@"AXRole": @"AXList", @"AXParent": @"w",
                      @"AXSelectedTextMarkerRange": markers_at(2, 9),
                      @"AXUIElementForTextMarker": @"leaf", @"end": @"leaf",
                      @"AXStringForTextMarkerRange": msg};
    pin = capture(cont, nil, AxReady, false, nil);
    assert([pin.bytes isEqual:msgBytes] && [pin.selectionOwner isEqual:@"list"] && !pin.field);
    // An empty editable field must never fall back to an ancestor container's selection.
    cont[@"input"] = @{@"AXRole": @"AXTextArea", @"AXParent": @"scroll2", @"AXWindow": @"w",
                       @"AXSelectedTextRange": collapsed, @"AXSelectedText": @""};
    cont[@"app"] = @{@"AXFocusedWindow": @"w", @"AXFocusedUIElement": @"input"};
    capture(cont, nil, AxEmpty, false, nil);
    puts("AX activation and read-only message selection: PASS");
}

static void grid_range_selection_checks(void) {
    // Ghostty-style terminal surface: AXTextArea whose AXValue and AXSelectedText
    // are non-settable, returning flattened grid-cell offsets for AXSelectedTextRange
    // (and an unrelated/mismatched AXStringForRange slice that must not be read).
    NSString *sel = @"echo hi\nworld";
    NSData *selBytes = [sel dataUsingEncoding:NSUTF8StringEncoding];
    id gridRange = range_at(120, 85); // 85 grid cells != 13 UTF-16 units
    NSMutableDictionary *tree = [@{
        @"w": @{@"AXRole": @"AXWindow"},
        @"term": @{@"AXRole": @"AXTextArea", @"AXWindow": @"w",
                   @"AXValueSettable": @NO, @"AXSelectedTextSettable": @NO,
                   @"AXSelectedTextRange": gridRange, @"AXSelectedText": sel,
                   @"AXStringForRange": @"forbidden"},
        @"app": @{@"AXFocusedWindow": @"w", @"AXFocusedUIElement": @"term"},
    } mutableCopy];
    SBAXSelection *pin = capture(tree, nil, AxReady, false, nil);
    assert([pin.bytes isEqual:selBytes] && [pin.editor isEqual:@"term"]);
    assert(!pin.field && pin.rangeMismatch && !ax_can_replace_selection(pin));
    assert(!ax_can_replace_selection(nil));

    // Also works when grid-cell range is shorter than UTF-16 length (e.g. emoji/ZWJ).
    NSString *wide = @"ok 👩🏽‍💻";
    tree[@"term"] = @{@"AXRole": @"AXTextArea", @"AXWindow": @"w",
                      @"AXValueSettable": @NO, @"AXSelectedTextSettable": @NO,
                      @"AXSelectedTextRange": range_at(0, 5), @"AXSelectedText": wide};
    SBAXSelection *widePin = capture(tree, nil, AxReady, false, nil);
    assert([widePin.bytes isEqual:[wide dataUsingEncoding:NSUTF8StringEncoding]]);
    assert(widePin.rangeMismatch && !ax_can_replace_selection(widePin));

    // Changing text between the two fresh reads is still rejected as AxChanged.
    tree[@"term"] = @{@"AXRole": @"AXTextArea", @"AXWindow": @"w",
                      @"AXValueSettable": @NO, @"AXSelectedTextSettable": @NO,
                      @"AXSelectedTextRange": gridRange, @"AXSelectedText": sel};
    capture(tree, nil, AxChanged, false, ^(unsigned ms) {
        (void)ms;
        tree[@"term"] = @{@"AXRole": @"AXTextArea", @"AXWindow": @"w",
                          @"AXValueSettable": @NO, @"AXSelectedTextSettable": @NO,
                          @"AXSelectedTextRange": gridRange, @"AXSelectedText": @"echo hi\nother"};
    });

    // Multi-range selections stay rejected even on a non-settable terminal view.
    tree[@"term"] = @{@"AXRole": @"AXTextArea", @"AXWindow": @"w",
                      @"AXValueSettable": @NO, @"AXSelectedTextSettable": @NO,
                      @"AXSelectedTextRanges": @[gridRange, range_at(240, 4)],
                      @"AXSelectedText": @"forbidden"};
    capture(tree, nil, AxIncomplete, false, nil);

    // Parameterized AXStringForRange fallback mismatch stays rejected (not direct AXSelectedText).
    tree[@"term"] = @{@"AXRole": @"AXTextArea", @"AXWindow": @"w",
                      @"AXValueSettable": @NO, @"AXSelectedTextSettable": @NO,
                      @"AXSelectedTextRange": gridRange, @"AXSelectedText": @"",
                      @"AXStringForRange": sel};
    capture(tree, nil, AxIncomplete, false, nil);

    // Editable if either AXValue or AXSelectedText is settable: mismatch stays AxIncomplete.
    tree[@"term"] = @{@"AXRole": @"AXTextArea", @"AXWindow": @"w",
                      @"AXValueSettable": @YES, @"AXSelectedTextSettable": @NO,
                      @"AXSelectedTextRange": gridRange, @"AXSelectedText": sel};
    capture(tree, nil, AxIncomplete, false, nil);
    tree[@"term"] = @{@"AXRole": @"AXTextArea", @"AXWindow": @"w",
                      @"AXValueSettable": @NO, @"AXSelectedTextSettable": @YES,
                      @"AXSelectedTextRange": gridRange, @"AXSelectedText": sel};
    capture(tree, nil, AxIncomplete, false, nil);

    // Settable query timeout fails closed as AxTimeout instead of assuming read-only.
    tree[@"term"] = @{@"AXRole": @"AXTextArea", @"AXWindow": @"w",
                      @"AXValueSettable": NSNull.null, @"AXSelectedTextSettable": @NO,
                      @"AXSelectedTextRange": gridRange, @"AXSelectedText": sel};
    capture(tree, nil, AxTimeout, false, nil);

    // Secure text fields remain blocked before reading selection or settability.
    tree[@"term"] = @{@"AXRole": @"AXTextArea", @"AXSubrole": @"AXSecureTextField",
                      @"AXWindow": @"w", @"AXValueSettable": @NO, @"AXSelectedTextSettable": @NO,
                      @"AXSelectedTextRange": gridRange, @"AXSelectedText": @"forbidden"};
    capture(tree, nil, AxSecure, false, nil);

    // A matching UTF-16 range on an editable field remains replaceable in place.
    tree[@"term"] = @{@"AXRole": @"AXTextArea", @"AXWindow": @"w",
                      @"AXSelectedTextRange": range_at(2, (CFIndex)sel.length), @"AXSelectedText": sel};
    SBAXSelection *exactPin = capture(tree, nil, AxReady, false, nil);
    assert(exactPin.field && !exactPin.rangeMismatch && ax_can_replace_selection(exactPin));

    // A nil is_settable callback fails closed as AxIncomplete on range mismatch.
    SBAXSelection *nilOut = nil;
    AxProbe probe = {0};
    AxRead roRead = ^AXError(id node, CFStringRef attr, id param, id *value) {
        (void)param;
        NSString *k = (__bridge NSString *)attr;
        if ([node isEqual:@"app"]) {
            if ([k isEqual:@"AXFocusedWindow"]) { *value = @"w"; return kAXErrorSuccess; }
            if ([k isEqual:@"AXFocusedUIElement"]) { *value = @"term"; return kAXErrorSuccess; }
            return kAXErrorAttributeUnsupported;
        }
        if ([node isEqual:@"term"]) {
            if ([k isEqual:@"AXRole"]) { *value = @"AXTextArea"; return kAXErrorSuccess; }
            if ([k isEqual:@"AXWindow"]) { *value = @"w"; return kAXErrorSuccess; }
            if ([k isEqual:@"AXSelectedTextRange"]) { *value = gridRange; return kAXErrorSuccess; }
            if ([k isEqual:@"AXSelectedText"]) { *value = sel; return kAXErrorSuccess; }
        }
        return kAXErrorAttributeUnsupported;
    };
    assert(ax_capture_selection(roRead, nil, @"app", nil, 128, nil, ^bool(unsigned ms) { (void)ms; return true; }, &probe, &nilOut) == AxIncomplete);
    assert(!nilOut);
    puts("AX non-settable grid-cell range selection: PASS");
}

// #1282: Notification Center dismiss actions match localized Clear / Clear All / Close labels.
static void notify_dismiss_checks(void) {
    NSDictionary *fixture = @{
        @"LocProvenance": @1,
        @"en": @{@"Clear": @"Clear", @"Clear All": @"Clear All", @"Close": @"Close", @"Reply": @"Reply"},
        @"de": @{@"Clear": @"Löschen", @"Clear All": @"Alle entfernen", @"Close": @"Schließen"},
        @"fr": @{@"Clear": @"Effacer", @"Clear All": @"Tout effacer", @"Close": @"Fermer"},
        @"es": @{@"Clear": @"Borrar", @"Clear All": @"Borrar todo", @"Close": @"Cerrar"},
        @"ja": @{@"Clear": @"消去", @"Clear All": @"すべて消去", @"Close": @"閉じる"},
    };
    NSMutableSet<NSString *> *clr = [NSMutableSet set];
    NSMutableSet<NSString *> *cls = [NSMutableSet set];
    sb_nc_load_dismiss_labels(fixture, clr, cls);

    for (NSString *lang in @[@"en", @"de", @"fr", @"es", @"ja"]) {
        for (NSString *key in @[@"Clear", @"Clear All", @"Close"]) {
            NSString *label = fixture[lang][key];
            NSString *action = [NSString stringWithFormat:@"Name:%@\nTarget:0x0\nSelector:(null)", label];
            NSArray *actions = @[@"AXPress", @"Name:Reply\nTarget:0x0\nSelector:(null)", action];
            CFStringRef pick = sb_nc_pick_dismiss_action((__bridge CFArrayRef)actions, clr, cls);
            assert(pick != NULL && [(__bridge NSString *)pick isEqualToString:action]);
        }
    }
    // Prefer Clear / Clear All over Close, and ignore unrelated actions.
    NSString *deClose = @"Name:Schließen\nTarget:0x0\nSelector:(null)";
    NSString *deClearAll = @"Name:Alle entfernen\nTarget:0x0\nSelector:(null)";
    NSArray *both = @[@"AXPress", deClose, deClearAll];
    assert([(__bridge NSString *)sb_nc_pick_dismiss_action((__bridge CFArrayRef)both, clr, cls)
            isEqualToString:deClearAll]);
    NSArray *none = @[@"AXPress", @"Name:Reply\nTarget:0x0\nSelector:(null)",
                      @"Name:Close and Reply\nTarget:0x0\nSelector:(null)"];
    assert(sb_nc_pick_dismiss_action((__bridge CFArrayRef)none, clr, cls) == NULL);

    // Default loader also covers the system NotificationCenter.app loctable when present.
    NSSet<NSString *> *sysClr = nil, *sysCls = nil;
    sb_nc_default_dismiss_labels(&sysClr, &sysCls);
    assert([sysClr containsObject:@"Clear"] && [sysClr containsObject:@"Clear All"]);
    assert([sysCls containsObject:@"Close"]);
    NSDictionary *sysLt = [NSDictionary dictionaryWithContentsOfFile:
        @"/System/Library/CoreServices/NotificationCenter.app/Contents/Resources/Localizable.loctable"];
    if (sysLt) {
        for (NSString *lang in @[@"en", @"de", @"fr", @"es", @"ja"]) {
            if (![sysLt[lang] isKindOfClass:[NSDictionary class]]) continue;
            for (NSString *key in @[@"Clear", @"Clear All", @"Close"]) {
                NSString *label = sysLt[lang][key];
                if (!label.length) continue;
                NSString *action = [NSString stringWithFormat:@"Name:%@\nTarget:0x0\nSelector:(null)", label];
                NSArray *actions = @[@"AXPress", action];
                CFStringRef pick = sb_nc_pick_dismiss_action((__bridge CFArrayRef)actions, sysClr, sysCls);
                assert(pick != NULL && [(__bridge NSString *)pick isEqualToString:action]);
            }
        }
    }
}

int main(void) {
    @autoreleasepool {
        focus_recovery();
        activation_checks();
        readonly_selection_checks();
        grid_range_selection_checks();
        NSString *exact = @"  don't 👩🏽‍💻\nI’m\tready!  ";
        NSAttributedString *rich = [[NSAttributedString alloc] initWithString:exact attributes:@{@"link": @"fixture"}];
        NSData *expected = [exact dataUsingEncoding:NSUTF8StringEncoding];
        id caret = range_at(7, 0), range = range_at(2, exact.length);
        NSMutableDictionary *tree = [@{
            @"app": @{@"AXFocusedWindow": @"window"},
            @"window": @{},
            @"wrapper": @{@"AXRole": @"AXGroup", @"AXFocusedUIElement": @"leaf"},
            @"leaf": @{@"AXRole": @"AXStaticText", @"AXParent": @"composer"},
            @"composer": field(range, rich),
        } mutableCopy];
        NSDictionary *focused = @{@"AXFocusedWindow": @"window", @"AXFocusedUIElement": @"composer"};
        // Hidden hotkey: Slack's lazy tree doesn't materialize for two seconds.
        SBAXSelection *pin = capture(tree, nil, AxReady, true, ^(unsigned elapsed) {
            if (elapsed >= 2000) tree[@"window"] = @{@"AXFocusedUIElement": @"wrapper"};
        });
        assert([pin.bytes isEqual:expected] && [pin.editor isEqual:@"composer"]);
        // Paste-back may see the canonical editor instead of the original leaf.
        tree[@"window"] = @{};
        tree[@"app"] = focused;
        assert([capture(tree, pin, AxReady, false, nil).bytes isEqual:expected]);

        // Palette: application focus disappears, but the same focused editor
        // and window still independently confirm a live parameterized selection.
        tree[@"app"] = @{@"AXFocusedWindow": @"window"};
        tree[@"composer"] = @{@"AXRole": @"AXTextArea", @"AXWindow": @"window", @"AXFocused": @YES,
                              @"AXSelectedTextRange": range, @"AXStringForRange": exact};
        assert([capture(tree, pin, AxReady, false, nil).bytes isEqual:expected]);
        // The palette can take key without changing the app's PID. Even
        // AXFocusedWindow disappears, leaving the verified main window.
        tree[@"app"] = @{@"AXMainWindow": @"window"};
        assert([capture(tree, pin, AxReady, false, nil).bytes isEqual:expected]);
        tree[@"app"] = @{@"AXFocusedWindow": @"window"};
        tree[@"composer"] = field(range, exact);
        capture(tree, pin, AxNoFocus, false, nil);
        tree[@"app"] = focused;
        tree[@"composer"] = @{@"AXRole": @"AXTextArea", @"AXSelectedTextRange": range,
                              @"AXAttributedStringForRange": rich};
        assert([capture(tree, nil, AxReady, false, nil).bytes isEqual:expected]);

        // Same bytes, pid and window, different field or X tab. Don't even
        // read the second field's content. Also change focus mid-capture.
        tree[@"other"] = field(range, @"forbidden");
        NSDictionary *other = @{@"AXFocusedWindow": @"window", @"AXFocusedUIElement": @"other"};
        capture(tree, nil, AxChanged, false, ^(unsigned ms) { (void)ms; tree[@"app"] = other; });
        capture(tree, pin, AxChanged, false, nil);
        tree[@"app"] = @{@"AXFocusedWindow": @"otherWindow", @"AXFocusedUIElement": @"composer"};
        capture(tree, pin, AxChanged, false, nil);
        tree[@"app"] = focused;
        tree[@"composer"] = field(range_at(3, exact.length), exact);
        capture(tree, pin, AxChanged, false, nil);
        tree[@"composer"] = field(range, [exact uppercaseString]);
        capture(tree, pin, AxChanged, false, nil);
        tree[@"composer"] = field(caret, @"");
        capture(tree, pin, AxChanged, false, nil);

        // X web selection exposed only through AX text markers. Pin the
        // document and marker positions, including same-text tab switches.
        NSDictionary *web = @{@"AXRole": @"AXWebArea", @"AXSelectedTextMarkerRange": markers_at(2, 9),
                              @"AXUIElementForTextMarker": @"start", @"end": @"end",
                              @"AXStringForTextMarkerRange": exact};
        tree[@"start"] = tree[@"end"] = @{@"AXRole": @"AXStaticText", @"AXParent": @"tab"};
        tree[@"tab"] = tree[@"secondTab"] = web;
        tree[@"app"] = @{@"AXFocusedWindow": @"window", @"AXFocusedUIElement": @"tab"};
        pin = capture(tree, nil, AxReady, false, nil);
        assert([pin.bytes isEqual:expected]);
        NSMutableDictionary *updated = [web mutableCopy];
        updated[@"AXSelectedTextMarkerRange"] = markers_at(2, 9);
        tree[@"tab"] = updated;
        capture(tree, pin, AxReady, false, nil);
        updated[@"AXSelectedTextMarkerRange"] = markers_at(3, 9);
        capture(tree, pin, AxChanged, false, nil);
        tree[@"app"] = @{@"AXFocusedWindow": @"window", @"AXFocusedUIElement": @"secondTab"};
        capture(tree, pin, AxChanged, false, nil);
        tree[@"app"] = @{@"AXFocusedWindow": @"window", @"AXFocusedUIElement": @"tab"};
        tree[@"end"] = @{@"AXRole": @"AXSecureTextField"};
        capture(tree, nil, AxSecure, false, nil);
        tree[@"end"] = @{@"AXRole": @"AXTextArea"};
        capture(tree, nil, AxChanged, false, nil);

        tree[@"tab"] = @{@"AXRole": @"AXWebArea", @"AXSelectedTextRange": range, @"AXSelectedText": exact};
        tree[@"firstControl"] = tree[@"secondControl"] = @{@"AXRole": @"AXGroup", @"AXParent": @"tab"};
        tree[@"app"] = @{@"AXFocusedUIElement": @"firstControl"};
        pin = capture(tree, nil, AxReady, false, nil);
        tree[@"app"] = @{@"AXFocusedUIElement": @"secondControl"};
        capture(tree, pin, AxChanged, false, nil);

        tree[@"app"] = focused;
        tree[@"composer"] = @{@"AXRole": @"AXTextArea", @"AXSelectedTextRange": range,
                              @"AXSelectedTextRanges": @[range_at(2, exact.length)], @"AXSelectedText": rich};
        assert([capture(tree, nil, AxReady, false, nil).bytes isEqual:expected]);
        tree[@"composer"] = field(caret, rich);
        assert([capture(tree, nil, AxReady, false, nil).bytes isEqual:expected]);
        tree[@"composer"] = field(nil, exact);
        assert([capture(tree, nil, AxReady, false, nil).bytes isEqual:expected]);
        for (id initial in @[NSNull.null, @"", @"part"]) {
            tree[@"composer"] = field([initial isEqual:@""] ? caret : range, initial);
            pin = capture(tree, nil, AxReady, false, ^(unsigned ms) {
                if (ms >= 90) tree[@"composer"] = field(range, rich);
            });
            assert([pin.bytes isEqual:expected]);
        }
        tree[@"composer"] = field(caret, @"");
        capture(tree, nil, AxEmpty, false, nil);
        tree[@"composer"] = field(range, @"");
        capture(tree, nil, AxIncomplete, false, nil);
        tree[@"composer"] = field(range, @"part");
        capture(tree, nil, AxIncomplete, false, nil);
        capture(tree, nil, AxChanged, false, ^(unsigned ms) {
            (void)ms;
            tree[@"composer"] = field(range_at(3, exact.length), rich);
        });
        tree[@"composer"] = field(range, @42);
        capture(tree, nil, AxIncomplete, false, nil);
        tree[@"composer"] = field(nil, NSNull.null);
        capture(tree, nil, AxTimeout, false, nil);
        tree[@"composer"] = field(nil, nil);
        capture(tree, nil, AxUnsupported, false, nil);
        tree[@"composer"] = @{@"AXRole": @"AXTextField", @"AXSelectedTextRanges": @[range, caret],
                              @"AXSelectedText": @"forbidden"};
        capture(tree, nil, AxIncomplete, false, nil);
        tree[@"composer"] = @{@"AXRole": @"AXTextField", @"AXSubrole": @"AXSecureTextField",
                              @"AXSelectedText": @"forbidden"};
        capture(tree, nil, AxSecure, false, nil);
        tree[@"app"] = @{@"AXFocusedUIElement": @"leaf"};
        capture(tree, nil, AxSecure, false, nil);
        tree[@"composer"] = field(nil, [@"" stringByPaddingToLength:80 withString:@"é" startingAtIndex:0]);
        capture(tree, nil, AxTooLarge, false, nil);
        notify_dismiss_checks();
        puts("AX selection fixtures: PASS");
    }
}
