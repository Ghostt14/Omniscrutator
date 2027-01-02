// Native test harness for launcher_import.{h,m}: panel guard and O_NOFOLLOW bounded reader.
// JSON and Alfred ZIP parsing are covered in src/migration/launcher_import_tests.blood.
#if !__has_feature(objc_arc)
#error "tests/launcher_import.m requires -fobjc-arc"
#endif
#import <Cocoa/Cocoa.h>
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "launcher_import.h"

// Minimal stubs to exercise import_review.h without creating real windows or calling runModal.
@interface FakeImportWindow : NSObject
@property (nonatomic) NSWindowLevel level;
@property (nonatomic, getter=isVisible) BOOL visible;
@property (nonatomic) NSWindowCollectionBehavior collectionBehavior;
@property (nonatomic) BOOL hidesOnDeactivate;
@property (nonatomic) BOOL orderedFront;
@property (nonatomic, weak) NSResponder *initialFirstResponder;
@end
@implementation FakeImportWindow
- (void)orderFrontRegardless { self.orderedFront = YES; }
@end

typedef struct {
    bool headless;
    _Atomic bool visible;
} SwitchbladeDesktop;

static SwitchbladeDesktop g_fake_desktop;
static FakeImportWindow *g_fake_panel = nil;
static NSModalResponse g_fake_choice = NSAlertFirstButtonReturn;
static NSWindowLevel g_seen_panel_level = -1;
static NSWindowLevel g_seen_alert_level_before_reset = -1;
static NSWindowLevel g_seen_alert_level_during_modal = -1;
static NSWindowCollectionBehavior g_seen_alert_behavior = 0;
static BOOL g_seen_alert_hides = YES;
static BOOL g_seen_alert_ordered_front = NO;
static BOOL g_seen_layout_before_modal = NO;
static bool g_seen_guard_active = false;
static int g_reassert_calls = 0;
static bool g_guard_active_on_reassert = true;
static NSString *g_fake_password = nil;
static NSString *g_seen_informative = nil;
static BOOL g_seen_secure_field = NO;
static BOOL g_seen_first_responder_is_field = NO;
static NSSecureTextField *g_last_secure_field = nil;

static SwitchbladeDesktop *desktop_for(uint64_t host) { return host == 1u ? &g_fake_desktop : NULL; }
static SwitchbladeDesktop *desktop_current(void) { return &g_fake_desktop; }
static NSWindow *desktop_window(SwitchbladeDesktop *d) {
    (void)d;
    return (NSWindow *)g_fake_panel;
}
static uint64_t switchblade_mac_reassert_panel_key(uint64_t host) {
    (void)host;
    g_reassert_calls++;
    g_guard_active_on_reassert = launcher_import_panel_active();
    if (g_fake_panel && !g_guard_active_on_reassert) g_fake_panel.level = NSStatusWindowLevel;
    return 1u;
}

@interface FakeImportAlert : NSObject
@property (nonatomic, copy) NSString *messageText;
@property (nonatomic, copy) NSString *informativeText;
@property (nonatomic, strong) NSView *accessoryView;
@property (nonatomic, strong) FakeImportWindow *fakeWindow;
@property (nonatomic) BOOL laidOut;
@end
@implementation FakeImportAlert
- (instancetype)init {
    self = [super init];
    if (self) _fakeWindow = [[FakeImportWindow alloc] init];
    return self;
}
- (NSWindow *)window { return (NSWindow *)self.fakeWindow; }
- (NSButton *)addButtonWithTitle:(NSString *)title {
    NSButton *b = [[NSButton alloc] initWithFrame:NSZeroRect];
    b.title = title;
    return b;
}
- (void)layout {
    self.laidOut = YES;
    self.fakeWindow.level = NSModalPanelWindowLevel;
}
- (NSModalResponse)runModal {
    g_seen_layout_before_modal = self.laidOut;
    g_seen_guard_active = launcher_import_panel_active();
    g_seen_panel_level = g_fake_panel ? g_fake_panel.level : -1;
    g_seen_alert_level_before_reset = self.fakeWindow.level;
    g_seen_alert_behavior = self.fakeWindow.collectionBehavior;
    g_seen_alert_hides = self.fakeWindow.hidesOnDeactivate;
    g_seen_alert_ordered_front = self.fakeWindow.orderedFront;
    g_seen_informative = [self.informativeText copy];
    g_seen_secure_field = [self.accessoryView isKindOfClass:[NSSecureTextField class]];
    g_seen_first_responder_is_field = (self.fakeWindow.initialFirstResponder == self.accessoryView);
    if (g_seen_secure_field) {
        g_last_secure_field = (NSSecureTextField *)self.accessoryView;
        if (g_fake_password) g_last_secure_field.stringValue = g_fake_password;
    }
    // Simulate AppKit resetting the alert window to NSModalPanelWindowLevel inside runModal.
    self.fakeWindow.level = NSModalPanelWindowLevel;
    g_seen_alert_level_during_modal = self.fakeWindow.level;
    return g_fake_choice;
}
@end

#define NSAlert FakeImportAlert
#include "import_review.h"
#undef NSAlert

static void test_import_review_window_level(void) {
    @autoreleasepool {
        g_fake_desktop.headless = false;
        atomic_store(&g_fake_desktop.visible, true);
        g_fake_panel = [[FakeImportWindow alloc] init];
        g_fake_panel.level = NSStatusWindowLevel;
        g_fake_panel.visible = YES;
        g_fake_choice = NSAlertSecondButtonReturn;
        g_reassert_calls = 0;

        const uint8_t plan[] = "+ ;hi -> Hello";
        uint64_t accepted = launcher_import_review(1u, plan, sizeof(plan) - 1u, 1u, 0u, 0u);
        assert(accepted == 1u);
        assert(g_seen_layout_before_modal);
        assert(g_seen_guard_active);
        assert(g_seen_alert_ordered_front);
        assert(g_seen_panel_level == NSNormalWindowLevel);
        assert(g_seen_alert_level_before_reset > NSStatusWindowLevel);
        assert(g_seen_alert_level_during_modal > g_seen_panel_level);
        NSWindowCollectionBehavior want_beh = NSWindowCollectionBehaviorMoveToActiveSpace |
                                              NSWindowCollectionBehaviorFullScreenAuxiliary;
        assert((g_seen_alert_behavior & want_beh) == want_beh);
        assert(!g_seen_alert_hides);
        assert(!launcher_import_panel_active());
        assert(g_reassert_calls == 1 && !g_guard_active_on_reassert);
        assert(g_fake_panel.level == NSStatusWindowLevel);

        // Cancel returns 0 and still restores the panel level.
        g_fake_choice = NSAlertFirstButtonReturn;
        assert(launcher_import_review(1u, plan, sizeof(plan) - 1u, 1u, 0u, 0u) == 0u);
        assert(g_fake_panel.level == NSStatusWindowLevel);

        // Re-entrant call while another import modal is active fails without lowering the panel.
        assert(launcher_import_begin());
        assert(launcher_import_review(1u, plan, sizeof(plan) - 1u, 1u, 0u, 0u) == 0u);
        assert(g_fake_panel.level == NSStatusWindowLevel);
        launcher_import_end();
        g_fake_panel = nil;
    }
}

static void test_import_password_modal(void) {
    @autoreleasepool {
        g_fake_desktop.headless = false;
        atomic_store(&g_fake_desktop.visible, true);
        g_fake_panel = [[FakeImportWindow alloc] init];
        g_fake_panel.level = NSStatusWindowLevel;
        g_fake_panel.visible = YES;
        g_reassert_calls = 0;

        uint8_t buf[32];
        memset(buf, 0xaa, sizeof(buf));
        g_fake_password = @"correct-horse-99";
        g_fake_choice = NSAlertFirstButtonReturn;
        int64_t n = launcher_import_password(1u, 0u, buf, sizeof(buf));
        assert(n == 16);
        assert(memcmp(buf, "correct-horse-99", 16u) == 0);
        assert(g_seen_secure_field);
        assert(g_seen_first_responder_is_field);
        assert(g_seen_panel_level == NSNormalWindowLevel);
        assert(g_seen_alert_level_before_reset > NSStatusWindowLevel);
        assert(g_seen_alert_level_during_modal > g_seen_panel_level);
        assert(!launcher_import_panel_active());
        assert(g_fake_panel.level == NSStatusWindowLevel);
        assert(g_last_secure_field && g_last_secure_field.stringValue.length == 0u);
        assert(![g_seen_informative containsString:@"Incorrect passphrase"]);

        // Retry prompt displays incorrect-passphrase hint.
        g_fake_password = @"";
        g_fake_choice = NSAlertFirstButtonReturn;
        assert(launcher_import_password(1u, 1u, buf, sizeof(buf)) == -2);
        assert([g_seen_informative containsString:@"Incorrect passphrase"]);

        // Cancel returns 0 and zeroes caller buffer.
        memset(buf, 0x55, sizeof(buf));
        g_fake_password = @"secret";
        g_fake_choice = NSAlertSecondButtonReturn;
        assert(launcher_import_password(1u, 0u, buf, sizeof(buf)) == 0);
        for (size_t i = 0; i < sizeof(buf); i++) assert(buf[i] == 0u);
        assert(g_last_secure_field && g_last_secure_field.stringValue.length == 0u);

        // Overflow returns -1 and zeroes caller buffer completely.
        uint8_t tiny[4];
        memset(tiny, 0x77, sizeof(tiny));
        g_fake_password = @"too-long-passphrase";
        g_fake_choice = NSAlertFirstButtonReturn;
        assert(launcher_import_password(1u, 0u, tiny, sizeof(tiny)) == -1);
        for (size_t i = 0; i < sizeof(tiny); i++) assert(tiny[i] == 0u);

        // Re-entrant call while another import modal is active returns 0 without lowering panel.
        assert(launcher_import_begin());
        assert(launcher_import_password(1u, 0u, buf, sizeof(buf)) == 0);
        assert(g_fake_panel.level == NSStatusWindowLevel);
        launcher_import_end();

        g_fake_password = nil;
        g_last_secure_field = nil;
        g_seen_informative = nil;
        g_fake_panel = nil;
    }
}
static void test_guard_state(void) {
    assert(!launcher_import_panel_active());
    assert(launcher_import_begin());
    assert(launcher_import_panel_active());
    assert(!launcher_import_begin());
    launcher_import_end();
    assert(!launcher_import_panel_active());
    assert(launcher_import_begin());
    launcher_import_end();
}

static void assert_prefixed(const char *path, char tag, const void *want, size_t want_len,
                            uint8_t *buf, size_t cap) {
    int64_t n = launcher_import_read_path(path, buf, cap);
    assert(n == (int64_t)(want_len + LAUNCHER_IMPORT_PREFIX_BYTES));
    assert(buf[0] == (uint8_t)tag && buf[1] == (uint8_t)'\n');
    assert(memcmp(buf + LAUNCHER_IMPORT_PREFIX_BYTES, want, want_len) == 0);
}

static void test_file_paths(uint8_t *buf, size_t cap) {
    char tmpl[] = "/tmp/sb-import-test.XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);
    NSString *base = [NSString stringWithUTF8String:dir];
    NSString *jsonPath = [base stringByAppendingPathComponent:@"Raycast.JSON"];
    NSString *rayPath = [base stringByAppendingPathComponent:@"Export.rayconfig"];
    NSString *alfPath = [base stringByAppendingPathComponent:@"Pack.alfredsnippets"];
    NSString *zipPath = [base stringByAppendingPathComponent:@"Pack.ZIP"];
    NSString *emptyPath = [base stringByAppendingPathComponent:@"empty.json"];
    NSString *txtPath = [base stringByAppendingPathComponent:@"notes.txt"];
    NSString *linkPath = [base stringByAppendingPathComponent:@"link.json"];
    NSString *dirPath = [base stringByAppendingPathComponent:@"folder.json"];
    NSString *fifoPath = [base stringByAppendingPathComponent:@"pipe.json"];

    const char *payload = "[{\"name\":\"Hi\",\"text\":\"Hello\"}]";
    size_t plen = strlen(payload);
    const uint8_t bin[] = { 0x50u, 0x4bu, 0x03u, 0x04u, 0x00u, 0xffu, 0x14u, 0x00u };
    assert([[NSData dataWithBytes:payload length:plen] writeToFile:jsonPath atomically:YES]);
    assert([[NSData dataWithBytes:payload length:plen] writeToFile:rayPath atomically:YES]);
    assert([[NSData dataWithBytes:bin length:sizeof(bin)] writeToFile:alfPath atomically:YES]);
    assert([[NSData dataWithBytes:bin length:sizeof(bin)] writeToFile:zipPath atomically:YES]);
    assert([[NSData data] writeToFile:emptyPath atomically:YES]);
    assert([[NSData dataWithBytes:payload length:plen] writeToFile:txtPath atomically:YES]);
    assert(symlink(jsonPath.fileSystemRepresentation, linkPath.fileSystemRepresentation) == 0);
    assert(mkdir(dirPath.fileSystemRepresentation, 0700) == 0);
    assert(mkfifo(fifoPath.fileSystemRepresentation, 0600) == 0);

    assert_prefixed(jsonPath.fileSystemRepresentation, 'J', payload, plen, buf, cap);
    assert_prefixed(rayPath.fileSystemRepresentation, 'R', payload, plen, buf, cap);

    // Binary .rayconfig bytes (including NUL and 0xff) are preserved verbatim under "R\n".
    NSString *rayBinPath = [base stringByAppendingPathComponent:@"Backup.RAYCONFIG"];
    const uint8_t rayBin[] = { 'R', 'A', 'Y', 'C', 'F', 'G', '3', '\n', 0x02u, 0x00u, 0x00u, 0x00u, 0xffu, 0x00u };
    assert([[NSData dataWithBytes:rayBin length:sizeof(rayBin)] writeToFile:rayBinPath atomically:YES]);
    assert_prefixed(rayBinPath.fileSystemRepresentation, 'R', rayBin, sizeof(rayBin), buf, cap);
    unlink(rayBinPath.fileSystemRepresentation);

    // .rayconfig allows up to LAUNCHER_IMPORT_MAX_INPUT_BYTES (8 MiB) and returns a distinct error above it.
    size_t rayCap = (size_t)LAUNCHER_IMPORT_MAX_INPUT_BYTES + LAUNCHER_IMPORT_PREFIX_BYTES + 16u;
    uint8_t *rayBuf = (uint8_t *)malloc(rayCap);
    uint8_t *rayData = (uint8_t *)malloc((size_t)LAUNCHER_IMPORT_MAX_INPUT_BYTES + 1u);
    assert(rayBuf != NULL && rayData != NULL);
    memset(rayData, 0x42, (size_t)LAUNCHER_IMPORT_MAX_INPUT_BYTES + 1u);
    NSString *midRay = [base stringByAppendingPathComponent:@"mid.rayconfig"];
    NSString *exactRay = [base stringByAppendingPathComponent:@"exact.rayconfig"];
    NSString *overRay = [base stringByAppendingPathComponent:@"over.rayconfig"];
    size_t midLen = (size_t)LAUNCHER_IMPORT_MAX_OUT_BYTES + 16u;
    assert([[NSData dataWithBytesNoCopy:rayData length:midLen freeWhenDone:NO] writeToFile:midRay atomically:YES]);
    assert([[NSData dataWithBytesNoCopy:rayData length:LAUNCHER_IMPORT_MAX_INPUT_BYTES freeWhenDone:NO] writeToFile:exactRay atomically:YES]);
    assert([[NSData dataWithBytesNoCopy:rayData length:(size_t)LAUNCHER_IMPORT_MAX_INPUT_BYTES + 1u freeWhenDone:NO] writeToFile:overRay atomically:YES]);
    assert_prefixed(midRay.fileSystemRepresentation, 'R', rayData, midLen, rayBuf, rayCap);
    assert_prefixed(exactRay.fileSystemRepresentation, 'R', rayData, LAUNCHER_IMPORT_MAX_INPUT_BYTES, rayBuf, rayCap);
    assert(launcher_import_read_path(overRay.fileSystemRepresentation, rayBuf, rayCap) == LAUNCHER_IMPORT_ERR_RAYCONFIG_TOO_LARGE);
    // Caller buffer smaller than the format cap still reports -1.
    assert(launcher_import_read_path(midRay.fileSystemRepresentation, buf, cap) == -1);
    unlink(midRay.fileSystemRepresentation);
    unlink(exactRay.fileSystemRepresentation);
    unlink(overRay.fileSystemRepresentation);
    free(rayData);
    free(rayBuf);
    assert_prefixed(alfPath.fileSystemRepresentation, 'A', bin, sizeof(bin), buf, cap);
    assert_prefixed(zipPath.fileSystemRepresentation, 'A', bin, sizeof(bin), buf, cap);

    // CSV/TSV emit "C\n"/"V\n" so headerless files keep their extension hint; other text exports emit "T\n".
    const char *textPayload = "keyword,text\n;hi,Hello\n";
    size_t tlen = strlen(textPayload);
    NSArray<NSString *> *textNames = @[
        @"base.yml", @"matches.YAML", @"replacements.plist", @"group.textexpander"
    ];
    for (NSString *name in textNames) {
        NSString *tp = [base stringByAppendingPathComponent:name];
        assert([[NSData dataWithBytes:textPayload length:tlen] writeToFile:tp atomically:YES]);
        assert_prefixed(tp.fileSystemRepresentation, 'T', textPayload, tlen, buf, cap);
        unlink(tp.fileSystemRepresentation);
    }
    const char *csvPayload = ";hi,Hello\n";
    const char *tsvPayload = ";hi\tHello\n";
    for (NSString *name in @[@"snippets.csv", @"HELLO.CSV"]) {
        NSString *cp = [base stringByAppendingPathComponent:name];
        assert([[NSData dataWithBytes:csvPayload length:strlen(csvPayload)] writeToFile:cp atomically:YES]);
        assert_prefixed(cp.fileSystemRepresentation, 'C', csvPayload, strlen(csvPayload), buf, cap);
        unlink(cp.fileSystemRepresentation);
    }
    for (NSString *name in @[@"snippets.tsv", @"HELLO.TSV"]) {
        NSString *vp = [base stringByAppendingPathComponent:name];
        assert([[NSData dataWithBytes:tsvPayload length:strlen(tsvPayload)] writeToFile:vp atomically:YES]);
        assert_prefixed(vp.fileSystemRepresentation, 'V', tsvPayload, strlen(tsvPayload), buf, cap);
        unlink(vp.fileSystemRepresentation);
    }
    NSString *emptyYml = [base stringByAppendingPathComponent:@"empty.yml"];
    assert([[NSData data] writeToFile:emptyYml atomically:YES]);
    assert(launcher_import_read_path(emptyYml.fileSystemRepresentation, buf, cap) == -1);
    unlink(emptyYml.fileSystemRepresentation);

    NSString *linkCsv = [base stringByAppendingPathComponent:@"link.csv"];
    assert(symlink(jsonPath.fileSystemRepresentation, linkCsv.fileSystemRepresentation) == 0);
    assert(launcher_import_read_path(linkCsv.fileSystemRepresentation, buf, cap) == -1);
    unlink(linkCsv.fileSystemRepresentation);

    size_t bigCap = (size_t)LAUNCHER_IMPORT_MAX_TEXT_BYTES + LAUNCHER_IMPORT_PREFIX_BYTES + 16u;
    uint8_t *bigBuf = (uint8_t *)malloc(bigCap);
    uint8_t *bigData = (uint8_t *)malloc((size_t)LAUNCHER_IMPORT_MAX_TEXT_BYTES + 1u);
    assert(bigBuf != NULL && bigData != NULL);
    memset(bigData, 'a', (size_t)LAUNCHER_IMPORT_MAX_TEXT_BYTES + 1u);
    NSString *exactCsv = [base stringByAppendingPathComponent:@"exact.csv"];
    NSString *overCsv = [base stringByAppendingPathComponent:@"over.csv"];
    assert([[NSData dataWithBytesNoCopy:bigData length:LAUNCHER_IMPORT_MAX_TEXT_BYTES freeWhenDone:NO]
            writeToFile:exactCsv atomically:YES]);
    assert([[NSData dataWithBytesNoCopy:bigData length:(size_t)LAUNCHER_IMPORT_MAX_TEXT_BYTES + 1u freeWhenDone:NO]
            writeToFile:overCsv atomically:YES]);
    assert_prefixed(exactCsv.fileSystemRepresentation, 'C', bigData, LAUNCHER_IMPORT_MAX_TEXT_BYTES, bigBuf, bigCap);
    assert(launcher_import_read_path(overCsv.fileSystemRepresentation, bigBuf, bigCap) == -1);
    unlink(exactCsv.fileSystemRepresentation);
    unlink(overCsv.fileSystemRepresentation);
    free(bigData);
    free(bigBuf);

    // Exact boundary caps: prefix + len succeeds, prefix + len - 1 and prefix-only caps fail.
    assert_prefixed(jsonPath.fileSystemRepresentation, 'J', payload, plen,
                    buf, plen + LAUNCHER_IMPORT_PREFIX_BYTES);
    assert(launcher_import_read_path(jsonPath.fileSystemRepresentation, buf,
                                     plen + LAUNCHER_IMPORT_PREFIX_BYTES - 1u) == -1);
    assert(launcher_import_read_path(jsonPath.fileSystemRepresentation, buf, 0u) == -1);
    assert(launcher_import_read_path(jsonPath.fileSystemRepresentation, buf, 1u) == -1);
    assert(launcher_import_read_path(jsonPath.fileSystemRepresentation, buf, 2u) == -1);

    assert(launcher_import_read_path(emptyPath.fileSystemRepresentation, buf, cap) == -1);
    assert(launcher_import_read_path(txtPath.fileSystemRepresentation, buf, cap) == -1);
    assert(launcher_import_read_path(linkPath.fileSystemRepresentation, buf, cap) == -1);
    assert(launcher_import_read_path(dirPath.fileSystemRepresentation, buf, cap) == -1);
    assert(launcher_import_read_path(fifoPath.fileSystemRepresentation, buf, cap) == -1);
    assert(launcher_import_read_path("/tmp/definitely-missing-sb-import.json", buf, cap) == -1);
    assert(launcher_import_read_path(NULL, buf, cap) == -1);
    assert(launcher_import_read_path("", buf, cap) == -1);
    assert(launcher_import_read_path(jsonPath.fileSystemRepresentation, NULL, cap) == -1);

    unlink(jsonPath.fileSystemRepresentation);
    unlink(rayPath.fileSystemRepresentation);
    unlink(alfPath.fileSystemRepresentation);
    unlink(zipPath.fileSystemRepresentation);
    unlink(emptyPath.fileSystemRepresentation);
    unlink(txtPath.fileSystemRepresentation);
    unlink(linkPath.fileSystemRepresentation);
    unlink(fifoPath.fileSystemRepresentation);
    rmdir(dirPath.fileSystemRepresentation);
    rmdir(dir);
}

int main(void) {
    size_t cap = 64u * 1024u;
    uint8_t *buf = (uint8_t *)malloc(cap);
    assert(buf != NULL);
    test_guard_state();
    test_import_review_window_level();
    test_import_password_modal();
    test_file_paths(buf, cap);
    free(buf);
    printf("launcher_import tests passed\n");
    return 0;
}
