// clang -fobjc-arc -Wall -Wextra -Werror -framework Foundation -framework ApplicationServices \
//   tests/open_dialog.m -o .build/test-open-dialog && .build/test-open-dialog
#import "../libs/switchblade_host/mac/open_dialog.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

@implementation SBAXSelection
@end

@implementation SBOpenDialogSnap
@end

static AxRead make_read(NSDictionary *tree, unsigned *reads) {
    return ^AXError(id node, CFStringRef attr, id param, id *value) {
        assert(!param && node && tree[node]);
        if (reads) assert(++(*reads) < 200u);
        id v = tree[node][(__bridge NSString *)attr];
        if (v == NSNull.null) {
            *value = nil;
            return kAXErrorCannotComplete;
        }
        *value = v;
        return v ? kAXErrorSuccess : kAXErrorAttributeUnsupported;
    };
}

static OdWindowId make_wid(NSDictionary<id, NSNumber *> *wids) {
    return ^uint32_t(id node) {
        NSNumber *n = wids[node];
        return n ? n.unsignedIntValue : 0u;
    };
}

static NSDictionary *open_panel_node(NSArray *sheets, id defBtn) {
    NSMutableDictionary *d = [@{
        @"AXRole": @"AXWindow",
        @"AXSubrole": @"AXDialog",
        @"AXIdentifier": @"open-panel",
    } mutableCopy];
    if (sheets) d[@"AXSheets"] = sheets;
    if (defBtn) d[@"AXDefaultButton"] = defBtn;
    return d;
}

static void test_path_validation(void) {
    const char *ok1 = "/Users/demo/notes.txt";
    const char *ok2 = "/Users/demo/a..b/file";
    const char *ok3 = "/";
    assert(od_utf8_path_valid((const uint8_t *)ok1, strlen(ok1)));
    assert(od_utf8_path_valid((const uint8_t *)ok2, strlen(ok2)));
    assert(od_utf8_path_valid((const uint8_t *)ok3, strlen(ok3)));
    assert(!od_utf8_path_valid(NULL, 0));
    assert(!od_utf8_path_valid((const uint8_t *)"", 0));
    assert(!od_utf8_path_valid((const uint8_t *)"rel/path", 8));
    assert(!od_utf8_path_valid((const uint8_t *)"/tmp/../etc", 11));
    assert(!od_utf8_path_valid((const uint8_t *)"/tmp/..", 7));
    assert(!od_utf8_path_valid((const uint8_t *)"/tmp/a\nb", 8));
    assert(!od_utf8_path_valid((const uint8_t *)"/tmp/a\tb", 8));
    assert(!od_utf8_path_valid((const uint8_t *)"/tmp/a\x7f" "b", 8));
    uint8_t nul[] = {'/', 'a', 0, 'b'};
    assert(!od_utf8_path_valid(nul, sizeof(nul)));
    assert(od_pack_target(0, SBOpenDialogGoToSheet) == 0);
    assert(od_pack_target(7, SBOpenDialogNone) == 0);
    assert(od_pack_target(7, SBOpenDialogPanel) == ((7uLL << 2) | 1uLL));
    assert(od_pack_target(7, SBOpenDialogGoToSheet) == ((7uLL << 2) | 2uLL));
}

static void test_panel_and_rejections(void) {
    OdIsSettable yes_val = ^bool(id node, CFStringRef attr) {
        (void)node;
        return CFEqual(attr, kAXValueAttribute) || CFEqual(attr, kAXFocusedAttribute);
    };
    OdWindowId wid = make_wid(@{@"op": @42});

    // Standalone NSOpenPanel without Go to Folder sheet -> Panel.
    NSDictionary *t1 = @{
        @"app": @{@"AXFocusedWindow": @"op"},
        @"op": open_panel_node(@[], @"ok"),
        @"ok": @{@"AXRole": @"AXButton", @"AXIdentifier": @"OKButton"},
    };
    SBOpenDialogSnap *s1 = od_probe(make_read(t1, NULL), yes_val, wid, @"app", 10, false, NULL);
    assert(s1 && s1.kind == SBOpenDialogPanel && [s1.dialog isEqual:@"op"] && s1.dialogWid == 42);

    // NSSavePanel is rejected even if default button is generic.
    NSDictionary *t_save = @{
        @"app": @{@"AXFocusedWindow": @"sp"},
        @"sp": @{@"AXRole": @"AXWindow", @"AXSubrole": @"AXDialog", @"AXIdentifier": @"save-panel"},
    };
    assert(od_probe(make_read(t_save, NULL), yes_val, wid, @"app", 10, false, NULL) == nil);

    // Ordinary standard window with no open-panel sheet is rejected.
    NSDictionary *t_doc = @{
        @"app": @{@"AXFocusedWindow": @"doc"},
        @"doc": @{@"AXRole": @"AXWindow", @"AXSubrole": @"AXStandardWindow", @"AXIdentifier": @"FinderWindow"},
    };
    assert(od_probe(make_read(t_doc, NULL), yes_val, wid, @"app", 10, false, NULL) == nil);

    // Background main window is NOT used when a different focused window is active.
    NSDictionary *t_bg = @{
        @"app": @{@"AXFocusedWindow": @"doc", @"AXMainWindow": @"op"},
        @"doc": @{@"AXRole": @"AXWindow", @"AXSubrole": @"AXStandardWindow"},
        @"op": open_panel_node(@[], nil),
    };
    assert(od_probe(make_read(t_bg, NULL), yes_val, wid, @"app", 10, true, NULL) == nil);

    // Main-window fallback works only when focused window is missing and allowed.
    NSDictionary *t_main = @{
        @"app": @{@"AXMainWindow": @"op"},
        @"op": open_panel_node(@[], nil),
    };
    bool no_win = false;
    assert(od_probe(make_read(t_main, NULL), yes_val, wid, @"app", 10, false, &no_win) == nil && no_win);
    SBOpenDialogSnap *sm = od_probe(make_read(t_main, NULL), yes_val, wid, @"app", 10, true, &no_win);
    assert(sm && sm.kind == SBOpenDialogPanel && !no_win);

    // Save-prefixed default button inside open-panel fails closed.
    NSDictionary *t_sbtn = @{
        @"app": @{@"AXFocusedWindow": @"op"},
        @"op": open_panel_node(@[], @"sb"),
        @"sb": @{@"AXRole": @"AXButton", @"AXIdentifier": @"SaveButton"},
    };
    assert(od_probe(make_read(t_sbtn, NULL), yes_val, wid, @"app", 10, false, NULL) == nil);

    // New Folder modal sheet on open-panel is rejected (has default button, no GoTo id/completion/combo).
    NSDictionary *t_nf = @{
        @"app": @{@"AXFocusedWindow": @"op"},
        @"op": open_panel_node(@[@"nf"], nil),
        @"nf": @{@"AXRole": @"AXSheet", @"AXParent": @"op", @"AXDefaultButton": @"create", @"AXChildren": @[@"f"]},
        @"create": @{@"AXRole": @"AXButton"},
        @"f": @{@"AXRole": @"AXTextField", @"AXWindow": @"op"},
    };
    assert(od_probe(make_read(t_nf, NULL), yes_val, wid, @"app", 10, false, NULL) == nil);

    // Password sheet inside open-panel is rejected even with GoToWindow identifier.
    NSDictionary *t_pw = @{
        @"app": @{@"AXFocusedWindow": @"op"},
        @"op": open_panel_node(@[@"gs"], nil),
        @"gs": @{@"AXRole": @"AXSheet", @"AXIdentifier": @"GoToWindow", @"AXParent": @"op", @"AXChildren": @[@"sec"]},
        @"sec": @{@"AXRole": @"AXSecureTextField"},
    };
    assert(od_probe(make_read(t_pw, NULL), yes_val, wid, @"app", 10, false, NULL) == nil);

    // Multiple stacked sheets on open-panel are rejected.
    NSDictionary *t_multi = @{
        @"app": @{@"AXFocusedWindow": @"op"},
        @"op": open_panel_node(@[@"gs", @"alert"], nil),
        @"gs": @{@"AXRole": @"AXSheet", @"AXIdentifier": @"GoToWindow", @"AXParent": @"op", @"AXChildren": @[@"f"]},
        @"alert": @{@"AXRole": @"AXSheet"},
        @"f": @{@"AXRole": @"AXTextField"},
    };
    assert(od_probe(make_read(t_multi, NULL), yes_val, wid, @"app", 10, false, NULL) == nil);
}

static void test_goto_sheet_and_apply(void) {
    OdIsSettable yes_all = ^bool(id node, CFStringRef attr) {
        (void)node;
        return CFEqual(attr, kAXValueAttribute) || CFEqual(attr, kAXFocusedAttribute);
    };
    OdIsSettable no_val = ^bool(id node, CFStringRef attr) {
        (void)node; (void)attr;
        return false;
    };
    OdWindowId wid = make_wid(@{@"op": @77, @"op2": @78});

    // Attached open-panel sheet on a document window with modern Go to Folder sheet (completion outline, no default button).
    NSDictionary *t_mod = @{
        @"app": @{@"AXFocusedWindow": @"doc"},
        @"doc": @{@"AXRole": @"AXWindow", @"AXSubrole": @"AXStandardWindow", @"AXSheets": @[@"op"]},
        @"op": @{@"AXRole": @"AXSheet", @"AXIdentifier": @"open-panel", @"AXSheets": @[@"gs"]},
        @"gs": @{@"AXRole": @"AXSheet", @"AXParent": @"op", @"AXChildren": @[@"f", @"sc"]},
        @"f": @{@"AXRole": @"AXTextField", @"AXWindow": @"gs", @"AXEnabled": @YES},
        @"sc": @{@"AXRole": @"AXScrollArea", @"AXChildren": @[@"ol"]},
        @"ol": @{@"AXRole": @"AXOutline", @"AXChildren": @[@"never-visited"]},
    };
    unsigned reads = 0;
    SBOpenDialogSnap *pin = od_probe(make_read(t_mod, &reads), yes_all, wid, @"app", 15, false, NULL);
    assert(pin && pin.kind == SBOpenDialogGoToSheet && [pin.dialog isEqual:@"op"] &&
           [pin.sheet isEqual:@"gs"] && [pin.field isEqual:@"f"] && pin.dialogWid == 77);

    // Unsettable field degrades cleanly to Panel (Copy for Open Dialog).
    SBOpenDialogSnap *ro = od_probe(make_read(t_mod, NULL), no_val, wid, @"app", 15, false, NULL);
    assert(ro && ro.kind == SBOpenDialogPanel);

    // Classic AXComboBox Go to Folder sheet (must not double-count inner AXTextField).
    NSDictionary *t_combo = @{
        @"app": @{@"AXFocusedWindow": @"gs"},
        @"op": open_panel_node(@[@"gs"], nil),
        @"gs": @{@"AXRole": @"AXSheet", @"AXParent": @"op", @"AXDefaultButton": @"go", @"AXChildren": @[@"cb"]},
        @"go": @{@"AXRole": @"AXButton"},
        @"cb": @{@"AXRole": @"AXComboBox", @"AXChildren": @[@"never-visited"]},
    };
    SBOpenDialogSnap *scb = od_probe(make_read(t_combo, NULL), yes_all, wid, @"app", 15, false, NULL);
    assert(scb && scb.kind == SBOpenDialogGoToSheet && [scb.field isEqual:@"cb"]);

    // Verify exact identity match and AX value write (no other attributes written).
    __block NSString *writtenVal = nil;
    __block unsigned writes = 0;
    OdWrite write = ^AXError(id node, CFStringRef attr, id val) {
        writes++;
        assert([node isEqual:@"f"]);
        if (CFEqual(attr, kAXValueAttribute)) {
            writtenVal = val;
            return kAXErrorSuccess;
        }
        assert(CFEqual(attr, kAXFocusedAttribute) && [val isEqual:@YES]);
        return kAXErrorSuccess;
    };
    SBOpenDialogSnap *cur = od_probe(make_read(t_mod, NULL), yes_all, wid, @"app", 15, false, NULL);
    assert(od_apply_path(pin, cur, yes_all, write, @"/Users/demo/report.pdf"));
    assert([writtenVal isEqual:@"/Users/demo/report.pdf"] && writes == 2u);

    // Mismatched dialog, window id, field, or PID fails closed with zero writes.
    writes = 0;
    SBOpenDialogSnap *diffWid = [SBOpenDialogSnap new];
    diffWid.kind = SBOpenDialogGoToSheet; diffWid.pid = 15; diffWid.dialogWid = 78;
    diffWid.dialog = @"op"; diffWid.sheet = @"gs"; diffWid.field = @"f";
    assert(!od_apply_path(pin, diffWid, yes_all, write, @"/Users/demo/report.pdf") && writes == 0u);

    SBOpenDialogSnap *diffPid = [SBOpenDialogSnap new];
    diffPid.kind = SBOpenDialogGoToSheet; diffPid.pid = 16; diffPid.dialogWid = 77;
    diffPid.dialog = @"op"; diffPid.sheet = @"gs"; diffPid.field = @"f";
    assert(!od_apply_path(pin, diffPid, yes_all, write, @"/Users/demo/report.pdf") && writes == 0u);

    SBOpenDialogSnap *diffField = [SBOpenDialogSnap new];
    diffField.kind = SBOpenDialogGoToSheet; diffField.pid = 15; diffField.dialogWid = 77;
    diffField.dialog = @"op"; diffField.sheet = @"gs"; diffField.field = @"other";
    assert(!od_apply_path(pin, diffField, yes_all, write, @"/Users/demo/report.pdf") && writes == 0u);

    // Invalid path or write error fails closed.
    assert(!od_apply_path(pin, cur, yes_all, write, @"/tmp/../escape") && writes == 0u);
    OdWrite fail_write = ^AXError(id node, CFStringRef attr, id val) {
        (void)node; (void)attr; (void)val;
        return kAXErrorFailure;
    };
    assert(!od_apply_path(pin, cur, yes_all, fail_write, @"/Users/demo/report.pdf"));
}

int main(void) {
    @autoreleasepool {
        test_path_validation();
        test_panel_and_rejections();
        test_goto_sheet_and_apply();
        printf("open_dialog tests: PASS\n");
    }
    return 0;
}
