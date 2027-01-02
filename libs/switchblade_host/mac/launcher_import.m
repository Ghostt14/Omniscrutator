// Synchronous macOS NSOpenPanel and bounded in-memory raw reader for Raycast JSON, Alfred
// .alfredsnippets archives, and text exports (YAML, CSV/TSV, plist, TextExpander). Reads only the
// file chosen by the user and prefixes raw bytes with "J\n", "R\n", "A\n", "C\n", "V\n", or "T\n" for Blood to validate
// and parse; no extraction, Apple Events, subprocesses,
// or access to private app directories.
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#include "launcher_import.h"
#import <Cocoa/Cocoa.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static _Atomic bool g_import_panel_active = false;

bool launcher_import_begin(void) {
    return !atomic_exchange(&g_import_panel_active, true);
}

void launcher_import_end(void) {
    atomic_store(&g_import_panel_active, false);
}

bool launcher_import_panel_active(void) {
    return atomic_load(&g_import_panel_active);
}

static int64_t li_read_into(const char *path, uint8_t *dst, size_t max_bytes, bool *too_large) {
    if (too_large) *too_large = false;
    if (!path || path[0] == '\0' || !dst || max_bytes == 0u) return -1;
    int fd = -1;
    do {
        fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return -1;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(fd);
        return -1;
    }
    if ((uint64_t)st.st_size > (uint64_t)max_bytes) {
        if (too_large) *too_large = true;
        close(fd);
        return -1;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) {
        close(fd);
        return -1;
    }

    size_t total = 0u;
    while (total < max_bytes) {
        ssize_t n = read(fd, dst + total, max_bytes - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (n == 0) break;
        total += (size_t)n;
    }
    if (total == max_bytes) {
        // Reject files that grew past max_bytes after fstat.
        uint8_t probe = 0u;
        ssize_t n = 0;
        do {
            n = read(fd, &probe, 1u);
        } while (n < 0 && errno == EINTR);
        if (n != 0) {
            if (n > 0 && too_large) *too_large = true;
            close(fd);
            return -1;
        }
    }
    close(fd);
    return total == 0u ? -1 : (int64_t)total;
}

int64_t launcher_import_read_path(const char *path, uint8_t *buf, uint64_t cap) {
    if (!path || path[0] == '\0' || !buf || cap <= (uint64_t)LAUNCHER_IMPORT_PREFIX_BYTES) return -1;
    uint64_t avail = cap - (uint64_t)LAUNCHER_IMPORT_PREFIX_BYTES;
    @autoreleasepool {
        NSString *p = [[NSFileManager defaultManager]
            stringWithFileSystemRepresentation:path
                                        length:strlen(path)];
        if (!p || p.length == 0u) return -1;
        NSString *ext = p.pathExtension.lowercaseString;
        uint8_t tag = 0u;
        size_t max_bytes = 0u;
        if ([ext isEqualToString:@"json"]) {
            tag = (uint8_t)'J';
            max_bytes = (size_t)LAUNCHER_IMPORT_MAX_OUT_BYTES;
        } else if ([ext isEqualToString:@"rayconfig"]) {
            tag = (uint8_t)'R';
            max_bytes = (size_t)LAUNCHER_IMPORT_MAX_INPUT_BYTES;
        } else if ([ext isEqualToString:@"alfredsnippets"] || [ext isEqualToString:@"zip"]) {
            tag = (uint8_t)'A';
            max_bytes = (size_t)LAUNCHER_IMPORT_MAX_INPUT_BYTES;
        } else if ([ext isEqualToString:@"csv"]) {
            tag = (uint8_t)'C';
            max_bytes = (size_t)LAUNCHER_IMPORT_MAX_TEXT_BYTES;
        } else if ([ext isEqualToString:@"tsv"]) {
            tag = (uint8_t)'V';
            max_bytes = (size_t)LAUNCHER_IMPORT_MAX_TEXT_BYTES;
        } else if ([ext isEqualToString:@"yml"] || [ext isEqualToString:@"yaml"] ||
                   [ext isEqualToString:@"plist"] || [ext isEqualToString:@"textexpander"]) {
            tag = (uint8_t)'T';
            max_bytes = (size_t)LAUNCHER_IMPORT_MAX_TEXT_BYTES;
        } else {
            return -1;
        }
        size_t format_max = max_bytes;
        if (avail < (uint64_t)max_bytes) max_bytes = (size_t)avail;
        bool too_large = false;
        int64_t n = li_read_into(path, buf + LAUNCHER_IMPORT_PREFIX_BYTES, max_bytes, &too_large);
        if (n <= 0) {
            if (too_large && tag == (uint8_t)'R' && avail >= (uint64_t)format_max) {
                return LAUNCHER_IMPORT_ERR_RAYCONFIG_TOO_LARGE;
            }
            return -1;
        }
        buf[0] = tag;
        buf[1] = (uint8_t)'\n';
        return n + (int64_t)LAUNCHER_IMPORT_PREFIX_BYTES;
    }
}

int64_t launcher_import_pick_modal(uint8_t *buf, uint64_t cap) {
    if (![NSThread isMainThread]) return 0;
    if (!buf || cap <= (uint64_t)LAUNCHER_IMPORT_PREFIX_BYTES) return -1;
    @autoreleasepool {
        NSOpenPanel *panel = [NSOpenPanel openPanel];
        panel.title = @"Import";
        panel.message = @"Choose a Raycast .rayconfig backup (2.x encrypted supported), Snippets or Quicklinks JSON, Alfred collection, or snippet export.";
        panel.prompt = @"Import";
        panel.canChooseFiles = YES;
        panel.canChooseDirectories = NO;
        panel.allowsMultipleSelection = NO;
        panel.resolvesAliases = NO;
        panel.canCreateDirectories = NO;
        panel.showsHiddenFiles = NO;
        panel.treatsFilePackagesAsDirectories = NO;
        panel.allowsOtherFileTypes = NO;

        NSMutableArray<UTType *> *types = [NSMutableArray arrayWithCapacity:10u];
        [types addObject:UTTypeJSON];
        [types addObject:UTTypeZIP];
        [types addObject:UTTypeCommaSeparatedText];
        [types addObject:UTTypeTabSeparatedText];
        [types addObject:UTTypePropertyList];
        [types addObject:UTTypeYAML];
        NSArray<NSString *> *exts = @[@"rayconfig", @"alfredsnippets", @"yml", @"yaml",
                                      @"csv", @"tsv", @"plist", @"textexpander"];
        for (NSString *ext in exts) {
            UTType *t = [UTType typeWithFilenameExtension:ext];
            if (t && ![types containsObject:t]) [types addObject:t];
        }
        panel.allowedContentTypes = types;

        panel.level = NSModalPanelWindowLevel;
        panel.collectionBehavior = NSWindowCollectionBehaviorMoveToActiveSpace |
                                   NSWindowCollectionBehaviorFullScreenAuxiliary;
        panel.hidesOnDeactivate = NO;

        [NSApp activateIgnoringOtherApps:YES];
        [panel orderFrontRegardless];
        NSModalResponse resp = [panel runModal];
        NSURL *url = (resp == NSModalResponseOK) ? panel.URL : nil;
        [panel orderOut:nil];
        if (!url) return 0;
        if (!url.isFileURL) return -1;
        return launcher_import_read_path(url.fileSystemRepresentation, buf, cap);
    }
}
