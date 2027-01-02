// Scans can span the Data volume. Cleanup is narrower: the user's own
// regular files and folders, and only disposable subtrees inside Library.
#pragma once
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static bool storage_cleanup_path(NSString *path, NSString *home) {
    if (home.length < 2 || ![path hasPrefix:[home stringByAppendingString:@"/"]] ||
        [path rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location != NSNotFound ||
        [path rangeOfCharacterFromSet:NSCharacterSet.newlineCharacterSet].location != NSNotFound) return false;
    NSString *relative = [path substringFromIndex:home.length + 1];
    NSArray<NSString *> *parts = [relative componentsSeparatedByString:@"/"];
    NSString *first = parts.firstObject.lowercaseString;
    if ([first hasPrefix:@"."]) return false;
    if (parts.count == 1 && [@[@"desktop", @"documents", @"downloads", @"movies", @"music",
                              @"pictures", @"public", @"applications", @"sites"] containsObject:first]) return false;
    if ([first isEqual:@"library"] && (parts.count < 3 ||
        ![@[@"caches", @"logs", @"developer"] containsObject:parts[1].lowercaseString])) return false;
    for (NSString *part in parts) {
        if (!part.length || [part isEqual:@"."] || [part isEqual:@".."] ||
            [part.lowercaseString isEqual:@".trash"] || [part.lowercaseString hasSuffix:@".app"]) return false;
    }
    return true;
}

// The scan's device and file ID travel with the item across filtering and
// navigation. Recheck the entire path without following links before moving.
typedef BOOL (^StorageRecycle)(NSURL *url);
static BOOL storage_recycle_one(NSString *record, NSString *home, StorageRecycle recycle) {
    NSArray<NSString *> *f = [record componentsSeparatedByString:@"\t"];
    if (f.count != 4 || (![f[2] isEqual:@"0"] && ![f[2] isEqual:@"1"])) return NO;
    NSString *path = f[3];
    if (!storage_cleanup_path(path, home)) return NO;
    const char *name = path.fileSystemRepresentation;
    if (!name) return NO;
    int fd = open(name, O_EVTONLY | O_CLOEXEC | O_NOFOLLOW_ANY);
    if (fd < 0) return NO;
    struct stat info, root;
    BOOL ok = fstat(fd, &info) == 0 && stat(home.fileSystemRepresentation, &root) == 0 &&
        info.st_dev == root.st_dev && info.st_uid == getuid() &&
        !(info.st_flags & (SF_FIRMLINK | SF_RESTRICTED)) &&
        ([f[2] isEqual:@"1"] ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode)) &&
        [f[0] isEqual:[@(info.st_dev) stringValue]] && [f[1] isEqual:[@(info.st_ino) stringValue]];
    if (ok) ok = recycle([NSURL fileURLWithPath:path isDirectory:S_ISDIR(info.st_mode)]);
    close(fd);
    return ok;
}

static NSString *storage_recycle(NSArray<NSString *> *records, NSString *home, StorageRecycle recycle) {
    NSMutableString *out = [NSMutableString string];
    for (NSString *record in records) {
        @autoreleasepool {
            [out appendString:storage_recycle_one(record, home, recycle) ? @"1" : @"0"];
        }
    }
    return out;
}
