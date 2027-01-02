// Regression test for macOS Uninstall size calculation when readdir fails mid-scan.
//
// Run on macOS:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac -framework Cocoa \
//     tests/uninstall_mac_test.m -o /tmp/sb_uninstall_mac_test && /tmp/sb_uninstall_mac_test

#import <Cocoa/Cocoa.h>
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fail_after = -1;
static int g_real_entries = 0;
static bool g_failed = false;
static bool g_poison_errno = false;

static void reset_readdir_hook(int fail_after, bool poison_errno) {
    g_fail_after = fail_after;
    g_real_entries = 0;
    g_failed = false;
    g_poison_errno = poison_errno;
}

static struct dirent *hook_readdir(DIR *dir) {
    if (g_fail_after >= 0 && g_real_entries == g_fail_after) {
        g_fail_after = -1;
        g_failed = true;
        errno = EIO;
        return NULL;
    }
    struct dirent *de = readdir(dir);
    if (de) {
        bool dot = de->d_name[0] == '.' &&
            (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0'));
        if (!dot) g_real_entries++;
        if (g_poison_errno) errno = EIO;
    }
    return de;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#define readdir hook_readdir
#include "uninstall_mac.m"
#undef readdir
#pragma clang diagnostic pop

uint64_t switchblade_desktop_live_host(uint64_t host) { return host; }
void switchblade_desktop_notify_host(uint64_t host, int32_t code) { (void)host; (void)code; }
bool switchblade_desktop_is_headless(void) { return true; }

static void write_zeros(NSString *path, NSUInteger len) {
    NSData *data = [NSMutableData dataWithLength:len];
    assert([data writeToFile:path atomically:YES]);
}

int main(void) {
    @autoreleasepool {
        uninstall_ensure_init();
        NSFileManager *fm = NSFileManager.defaultManager;
        NSString *tmpl = [NSTemporaryDirectory() stringByAppendingPathComponent:@"sb-uninstall-size.XXXXXX"];
        char raw_dir[PATH_MAX];
        assert(strlcpy(raw_dir, tmpl.fileSystemRepresentation, sizeof(raw_dir)) < sizeof(raw_dir));
        assert(mkdtemp(raw_dir) != NULL);
        char canon_dir[PATH_MAX];
        assert(realpath(raw_dir, canon_dir) != NULL);
        NSString *home = [NSString stringWithUTF8String:canon_dir];

        NSString *cache = [home stringByAppendingPathComponent:@"Library/Caches/com.example.sizetest"];
        assert([fm createDirectoryAtPath:cache withIntermediateDirectories:YES attributes:nil error:nil]);
        write_zeros([cache stringByAppendingPathComponent:@"one.bin"], 1000);
        write_zeros([cache stringByAppendingPathComponent:@"two.bin"], 2000);

        // Normal EOF stays complete even when errno was left nonzero before readdir.
        reset_readdir_hook(-1, true);
        errno = EIO;
        SBUninstallPlan *ok_plan = [SBUninstallPlan new];
        ok_plan.rows = [NSMutableArray array];
        uninstall_add_in(ok_plan, home, @"Caches", cache, nil);
        assert(ok_plan.rows.count == 1 && !g_failed);
        assert([ok_plan.rows[0][@"bytes"] unsignedLongLongValue] == 3000uLL);
        assert(![ok_plan.rows[0][@"partial"] boolValue]);

        // An I/O error after reading one file marks the subtotal as partial.
        reset_readdir_hook(1, false);
        SBUninstallPlan *mid_plan = [SBUninstallPlan new];
        mid_plan.rows = [NSMutableArray array];
        uninstall_add_in(mid_plan, home, @"Caches", cache, nil);
        assert(mid_plan.rows.count == 1 && g_failed);
        uint64_t mid_bytes = [mid_plan.rows[0][@"bytes"] unsignedLongLongValue];
        assert(mid_bytes == 1000uLL || mid_bytes == 2000uLL);
        assert([mid_plan.rows[0][@"partial"] boolValue]);

        // An I/O error on the first entry also marks the zero subtotal as partial.
        reset_readdir_hook(0, false);
        bool first_partial = false;
        uint64_t first_bytes = uninstall_path_size_bytes_limited(
            cache, UNINSTALL_SIZE_MAX_ENT, UNINSTALL_SIZE_MAX_NS, &first_partial);
        assert(g_failed && first_bytes == 0uLL && first_partial);

        // A read error inside a nested directory propagates partial to the parent total.
        NSString *nested = [home stringByAppendingPathComponent:@"Library/Caches/com.example.nested"];
        NSString *sub = [nested stringByAppendingPathComponent:@"sub"];
        assert([fm createDirectoryAtPath:sub withIntermediateDirectories:YES attributes:nil error:nil]);
        write_zeros([sub stringByAppendingPathComponent:@"a.bin"], 512);
        write_zeros([sub stringByAppendingPathComponent:@"b.bin"], 512);
        reset_readdir_hook(2, false);
        bool nested_partial = false;
        uint64_t nested_bytes = uninstall_path_size_bytes_limited(
            nested, UNINSTALL_SIZE_MAX_ENT, UNINSTALL_SIZE_MAX_NS, &nested_partial);
        assert(g_failed && nested_bytes == 512uLL && nested_partial);

        reset_readdir_hook(-1, false);
        assert([fm removeItemAtPath:home error:nil]);
        printf("uninstall_mac_test: ok\n");
    }
    return 0;
}
