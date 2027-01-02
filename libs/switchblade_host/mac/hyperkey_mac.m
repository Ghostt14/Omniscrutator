// Hyperkey: one serial HID writer, independent of the main queue and the summon
// tap. Blood asks for a baseline, builds the two mapping documents and submits
// them. Only cached results cross back to Settings. No queue calls back
// synchronously, and no lock spans HID, filesystem, tap or process operations.
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#include "desktop_internal.h"
#import <IOKit/IOKitLib.h>
#import <IOKit/hidsystem/IOHIDLib.h>
#import <IOKit/hidsystem/IOHIDEventSystemClient.h>
#import <IOKit/hid/IOHIDProperties.h>
#import <IOKit/hidsystem/IOHIDParameter.h>
#import <IOKit/hidsystem/IOHIDServiceClient.h>
#import <IOKit/hid/IOHIDUsageTables.h>
#include <os/lock.h>
#include <sys/file.h>
#include <errno.h>
#include <fcntl.h>
#include <os/log.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "summon_keys_core.h"
#include "hyperkey_watch_mac.h"

extern char **environ;

#define HK_HIDUTIL     "/usr/bin/hidutil"
#define HK_JSON_PREFIX "{\"UserKeyMapping\":["
#define HK_JSON_MAX    4096u
#define HK_PATH_MAX    1024u
#define HK_READ_MAX    65536u

// The guard inherits a flock (fd 9). An immediate relaunch cannot replay the marker
// or install a new map while the previous guard is still undoing the old one.
// Leave the marker for *verified* recovery even on a zero CLI exit.
static const char HK_GUARD_SCRIPT[] =
    "while kill -0 \"$1\" 2>/dev/null; do sleep 1; done; "
    "test -f \"$3\" || exit 0; "
    "/usr/bin/hidutil property --set \"$2\" >/dev/null 2>&1 & p=$!; "
    "(sleep 2; kill -KILL \"$p\" 2>/dev/null) & t=$!; wait \"$p\"; kill \"$t\" 2>/dev/null";

// The mailbox only guards immutable snapshots. Superseded work cannot publish
// a late success or overwrite a newer request. A wedged driver fails closed.
static os_unfair_lock g_hk_lock = OS_UNFAIR_LOCK_INIT;
static uint64_t g_hk_generation;
static uint64_t g_hk_status;
static bool g_hk_busy;
static uint64_t g_hk_next_check;
static NSData *g_hk_baseline;
static _Atomic uint64_t g_hk_heartbeat;

static bool hk_tap_live(void) {
    uint64_t last = atomic_load(&g_hk_heartbeat);
    return last && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - last < 2 * NSEC_PER_SEC;
}

static _Atomic bool g_hk_consuming;

// HID queue only.
static NSString *g_hk_marker;
static NSString *g_hk_restore;
static NSString *g_hk_apply;
static uint64_t g_hk_key;
static uint32_t g_hk_quick;
static bool g_hk_has_key;
static void hk_update_caps_lock(bool toggle);
static uint64_t g_hk_failure;
static pid_t g_hk_guard;
static int g_hk_lease = -1;

static dispatch_queue_t hk_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ queue = dispatch_queue_create("switchblade.hyperkey", DISPATCH_QUEUE_SERIAL); });
    return queue;
}

static os_log_t hk_log(void) {
    static os_log_t log;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ log = os_log_create("com.anomaly.switchblade", "hyperkey"); });
    return log;
}

// A UserKeyMapping document: the fixed prefix, then only digits, hex, key names and JSON punctuation.
static bool hk_json_ok(const uint8_t *p, uint64_t n) {
    size_t pre = sizeof(HK_JSON_PREFIX) - 1u;
    if (!p || n <= pre || n > HK_JSON_MAX || memcmp(p, HK_JSON_PREFIX, pre) != 0 || p[n - 1u] != '}') return false;
    for (uint64_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || c == '{' || c == '}' || c == '[' || c == ']' || c == '"' || c == ':' || c == ',';
        if (!ok) return false;
    }
    return true;
}

static bool hk_path_ok(const uint8_t *p, uint64_t n) {
    if (!p || n < 2u || n >= HK_PATH_MAX || p[0] != '/') return false;
    for (uint64_t i = 0; i < n; i++) {
        if (p[i] == 0u || p[i] == '\n') return false;
    }
    return true;
}

static NSString *hk_string(const uint8_t *p, uint64_t n) {
    return [[NSString alloc] initWithBytes:p length:(NSUInteger)n encoding:NSUTF8StringEncoding];
}

// Spawns `path` with `argv`, stdin/stdout/stderr on /dev/null. `own_session`
// puts it in a session of its own, so a signal to Switchblade's process group leaves it running.
static pid_t hk_spawn(const char *path, char *const argv[], bool own_session) {
    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0) return -1;
    (void)posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    (void)posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    (void)posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (g_hk_lease >= 0 && posix_spawn_file_actions_adddup2(&fa, g_hk_lease, 9) != 0) {
        posix_spawn_file_actions_destroy(&fa);
        return -1;
    }
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&fa);
        return -1;
    }
    short flags = POSIX_SPAWN_CLOEXEC_DEFAULT;
    if (own_session) flags |= POSIX_SPAWN_SETSID;
    (void)posix_spawnattr_setflags(&attr, flags);
    pid_t pid = 0;
    int rc = posix_spawn(&pid, path, &fa, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    return rc == 0 ? pid : -1;
}

// No pipes: even verbose children cannot fill a buffer while we wait. Poll
// against a monotonic deadline, escalate, and never block the writer on reap.
static bool hk_wait_ok(pid_t pid, unsigned timeout_ms) {
    if (pid <= 0) return false;
    uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + timeout_ms * 1000000ULL;
    do {
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (r < 0 && errno != EINTR) return false;
        usleep(10000);
    } while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < end);
    (void)kill(pid, SIGKILL);
    for (unsigned i = 0; i < 10; ++i) {
        pid_t r = waitpid(pid, NULL, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR)) break;
        usleep(10000);
    }
    return false;
}

static bool hk_hidutil_set(NSString *json) {
    if (!json) return false;
    const char *j = json.UTF8String;
    if (!j || !hk_json_ok((const uint8_t *)j, strlen(j))) return false;
    char *argv[] = { (char *)"hidutil", (char *)"property", (char *)"--set", (char *)j, NULL };
    return hk_wait_ok(hk_spawn(HK_HIDUTIL, argv, false), 700);
}

// Blood emits Apple's hex HID usages. JSON5 also accepts those in pre-update recovery files.
// Never pass unrelated properties, partially decoded mappings or invalid values to IOKit.
static bool hk_valid_maps(id maps) {
    if (![maps isKindOfClass:NSArray.class]) return false;
    for (id pair in maps) {
        if (![pair isKindOfClass:NSDictionary.class] || [pair count] != 2) return false;
        for (NSString *key in @[@kIOHIDKeyboardModifierMappingSrcKey, @kIOHIDKeyboardModifierMappingDstKey]) {
            id value = pair[key];
            if (![value isKindOfClass:NSNumber.class] || CFGetTypeID((__bridge CFTypeRef)value) != CFNumberGetTypeID()
                || CFNumberIsFloatType((__bridge CFNumberRef)value) || [value longLongValue] < 0) return false;
        }
    }
    return true;
}

static NSArray *hk_decode(NSString *doc) {
    if (!doc) return nil;
    id obj = [NSJSONSerialization JSONObjectWithData:[doc dataUsingEncoding:NSUTF8StringEncoding]
                                            options:NSJSONReadingJSON5Allowed error:nil];
    if (![obj isKindOfClass:NSDictionary.class] || [obj count] != 1) return nil;
    id maps = obj[@kIOHIDUserKeyUsageMapKey];
    return hk_valid_maps(maps) ? maps : nil;
}

// TN2450: the property belongs to keyboard services. A client's global
// property can echo a successful write even when no keyboard accepted it.
// Always enumerate again on a fresh client for readback. Refuse a mixed
// baseline rather than flattening distinct per-keyboard customizations.
static NSArray *hk_keyboards(IOHIDEventSystemClientRef client) {
    NSArray *services = CFBridgingRelease(IOHIDEventSystemClientCopyServices(client));
    NSMutableArray *keyboards = [NSMutableArray array];
    for (id item in services) {
        IOHIDServiceClientRef svc = (__bridge IOHIDServiceClientRef)item;
        if (IOHIDServiceClientConformsTo(svc, kHIDPage_GenericDesktop, kHIDUsage_GD_Keyboard)) [keyboards addObject:item];
    }
    return keyboards;
}

#define HK_F18_USAGE 0x70000006DULL
#define HK_KEY_COUNT 9u

static NSNumber *hk_source(uint64_t key) {
    static const uint64_t sources[HK_KEY_COUNT] = {
        0x700000039, 0x7000000E7, 0x7000000E6, 0x7000000E5,
        0x7000000E0, 0x7000000E4, 0x7000000E3, 0x7000000E2, 0x7000000E1,
    };
    return key < HK_KEY_COUNT ? @(sources[key]) : nil;
}

static NSArray *hk_source_entries(NSArray *maps, NSNumber *source) {
    NSMutableArray *out = [NSMutableArray array];
    for (NSDictionary *pair in maps) {
        if ([pair[@kIOHIDKeyboardModifierMappingSrcKey] isEqual:source]) [out addObject:pair];
    }
    return out;
}

// True when `maps` carries `source -> F18` as its sole entry for `source`.
static bool hk_maps_source_to_f18(NSArray *maps, NSNumber *source) {
    if (!maps || !source) return false;
    NSUInteger count = 0;
    for (NSDictionary *pair in maps) {
        if (![pair[@kIOHIDKeyboardModifierMappingSrcKey] isEqual:source]) continue;
        if (![pair[@kIOHIDKeyboardModifierMappingDstKey] isEqual:@(HK_F18_USAGE)]) return false;
        count++;
    }
    return count == 1;
}

static NSArray *hk_replace_source(NSArray *maps, NSNumber *source, NSArray *replacement) {
    NSMutableArray *out = [NSMutableArray arrayWithCapacity:maps.count + replacement.count];
    bool inserted = false;
    for (NSDictionary *pair in maps) {
        if ([pair[@kIOHIDKeyboardModifierMappingSrcKey] isEqual:source]) {
            if (!inserted) {
                [out addObjectsFromArray:replacement];
                inserted = true;
            }
            continue;
        }
        [out addObject:pair];
    }
    return out;
}

static NSString *hk_encode(NSArray *maps) {
    if (!maps) return nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:@{ @kIOHIDUserKeyUsageMapKey: maps }
                                                   options:0 error:nil];
    if (!data || !hk_json_ok(data.bytes, data.length)) return nil;
    return hk_string(data.bytes, data.length);
}

// Sorts a valid mapping with unique Src keys by Src so equality and readback
// sets ignore array order. Invalid maps and maps with duplicate Src keys stay
// in their original order because HID precedence may depend on order.
static NSArray *hk_canonical_map(NSArray *maps) {
    if (!maps || maps.count < 2 || !hk_valid_maps(maps)) return maps;
    NSMutableSet *seen = [NSMutableSet setWithCapacity:maps.count];
    for (NSDictionary *pair in maps) {
        NSNumber *src = pair[@kIOHIDKeyboardModifierMappingSrcKey];
        if ([seen containsObject:src]) return maps;
        [seen addObject:src];
    }
    return [maps sortedArrayUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
        return [a[@kIOHIDKeyboardModifierMappingSrcKey] compare:b[@kIOHIDKeyboardModifierMappingSrcKey]];
    }];
}

static bool hk_maps_equal(NSArray *a, NSArray *b) {
    if (!a || !b) return false;
    if ([a isEqual:b]) return true;
    if (a.count != b.count || !hk_valid_maps(a) || !hk_valid_maps(b)) return false;
    return [hk_canonical_map(a) isEqual:hk_canonical_map(b)];
}

// Never accept a valid but unrelated document as proof of the selected key.
static bool hk_matches(NSArray *maps, NSArray *original, uint64_t key) {
    NSNumber *source = hk_source(key);
    if (!maps || !original || !source) return false;
    NSMutableArray *expected = [NSMutableArray array];
    for (NSDictionary *pair in original) {
        if (![pair[@kIOHIDKeyboardModifierMappingSrcKey] isEqual:source]) [expected addObject:pair];
    }
    [expected addObject:@{ @kIOHIDKeyboardModifierMappingSrcKey: source,
                           @kIOHIDKeyboardModifierMappingDstKey: @(HK_F18_USAGE) }];
    return hk_maps_equal(maps, expected);
}

static NSArray *hk_service_map(IOHIDServiceClientRef svc) {
    id maps = CFBridgingRelease(IOHIDServiceClientCopyProperty(svc, CFSTR(kIOHIDUserKeyUsageMapKey))) ?: @[];
    return hk_valid_maps(maps) ? maps : nil;
}

// A new keyboard may have its own custom map, or another app may have
// taken over. Only replace our own mapping, the baseline, or a reset service.
static bool hk_replaceable(NSArray *maps, NSArray *original) {
    if (!maps) return false;
    if (!maps.count || hk_maps_equal(maps, original)) return true;
    for (uint64_t key = 0; key < HK_KEY_COUNT; key++) {
        if (hk_matches(maps, original, key)) return true;
    }
    return false;
}

static NSNumber *hk_owned_source(NSArray *before, NSArray *original, bool allow_infer) {
    if (g_hk_has_key) {
        NSNumber *src = hk_source(g_hk_key);
        return hk_maps_source_to_f18(before, src) ? src : nil;
    }
    // Crash recovery loads only the baseline marker, not which source key was active.
    if (!allow_infer || g_hk_apply || !original) return nil;
    NSNumber *found = nil;
    for (uint64_t key = 0; key < HK_KEY_COUNT; key++) {
        NSNumber *src = hk_source(key);
        if (hk_maps_source_to_f18(before, src) && !hk_maps_source_to_f18(original, src)) {
            if (found) return nil;
            found = src;
        }
    }
    return found;
}

// Computes the per-keyboard target map, preserving unrelated entries added by
// another app while our own `source -> F18` entry stays intact. Returns nil on conflict.
static NSArray *hk_target_for_service(NSArray *before, NSArray *maps, NSArray *original, NSNumber *new_source) {
    if (!before) return nil;
    if (hk_replaceable(before, original)) return maps;
    NSNumber *owned = hk_owned_source(before, original, new_source == nil);
    if (!owned) return nil;
    if (!new_source) return hk_replace_source(before, owned, hk_source_entries(original, owned));
    if ([owned isEqual:new_source]) return before;
    if (![hk_source_entries(before, new_source) isEqual:hk_source_entries(original, new_source)]) return nil;
    NSArray *restored = hk_replace_source(before, owned, hk_source_entries(original, owned));
    NSMutableArray *next = [hk_replace_source(restored, new_source, @[]) mutableCopy];
    [next addObject:@{ @kIOHIDKeyboardModifierMappingSrcKey: new_source,
                       @kIOHIDKeyboardModifierMappingDstKey: @(HK_F18_USAGE) }];
    return next;
}

static NSArray *hk_current(void) {
    IOHIDEventSystemClientRef client = IOHIDEventSystemClientCreateSimpleClient(kCFAllocatorDefault);
    if (!client) return nil;
    NSArray *keyboards = hk_keyboards(client);
    NSArray *common = nil;
    if (!keyboards.count) g_hk_failure = SWITCHBLADE_HYPERKEY_NO_KEYBOARD;
    for (id item in keyboards) {
        IOHIDServiceClientRef svc = (__bridge IOHIDServiceClientRef)item;
        NSArray *maps = hk_service_map(svc);
        if (!maps || (common && !hk_maps_equal(common, maps))) {
            common = nil;
            break;
        }
        if (!common) common = maps;
    }
    CFRelease(client);
    return common;
}

static bool hk_readback_matches(NSCountedSet *expected) {
    IOHIDEventSystemClientRef client = IOHIDEventSystemClientCreateSimpleClient(kCFAllocatorDefault);
    if (!client) return false;
    NSArray *keyboards = hk_keyboards(client);
    if (!keyboards.count) {
        g_hk_failure = SWITCHBLADE_HYPERKEY_NO_KEYBOARD;
        CFRelease(client);
        return false;
    }
    NSCountedSet *actual = [NSCountedSet setWithCapacity:keyboards.count];
    bool valid = true;
    for (id item in keyboards) {
        NSArray *maps = hk_service_map((__bridge IOHIDServiceClientRef)item);
        if (!maps) { valid = false; break; }
        [actual addObject:hk_canonical_map(maps)];
    }
    CFRelease(client);
    return valid && [actual isEqual:expected];
}

static void hk_guard_stop(void);

static bool hk_set_mapping(NSString *doc, NSNumber *new_source) {
    NSArray *maps = hk_decode(doc);
    g_hk_failure = SWITCHBLADE_HYPERKEY_FAILED;
    if (!maps) return false;
    if (hk_maps_equal(hk_current(), maps)) return true;
    if (g_hk_failure == SWITCHBLADE_HYPERKEY_NO_KEYBOARD) return false;
    IOHIDEventSystemClientRef client = IOHIDEventSystemClientCreateSimpleClient(kCFAllocatorDefault);
    if (!client) return false;
    NSArray *keyboards = hk_keyboards(client);
    NSArray *original = hk_decode(g_hk_restore);
    NSCountedSet *expected = [NSCountedSet setWithCapacity:keyboards.count];
    bool conflict = false, had_extra = false, wrote = false;
    for (id item in keyboards) {
        IOHIDServiceClientRef svc = (__bridge IOHIDServiceClientRef)item;
        NSArray *before = hk_service_map(svc);
        NSArray *target = hk_target_for_service(before, maps, original, new_source);
        if (!target) {
            conflict = true;
            continue;
        }
        if (!hk_maps_equal(target, maps)) had_extra = true;
        [expected addObject:hk_canonical_map(target)];
        if (!hk_maps_equal(target, before)) {
            (void)IOHIDServiceClientSetProperty(svc, CFSTR(kIOHIDUserKeyUsageMapKey), (__bridge CFArrayRef)target);
            wrote = true;
        }
    }
    CFRelease(client);
    if (conflict) {
        // Both the fallback and the guard use a global CLI write. Keep the
        // undo for retry instead of flattening a foreign per-device mapping.
        hk_guard_stop();
        return false;
    }
    if (!keyboards.count) return false;
    if (!wrote || hk_readback_matches(expected)) return true;
    if (g_hk_failure == SWITCHBLADE_HYPERKEY_NO_KEYBOARD) return false;
    // Only use the global CLI fallback when every keyboard shares one target map.
    NSString *cli_doc = expected.count == 1 ? (had_extra ? hk_encode(expected.anyObject) : doc) : nil;
    bool cli = cli_doc ? hk_hidutil_set(cli_doc) : false;
    if (cli_doc && hk_readback_matches(expected)) return true;
    IOHIDAccessType access = IOHIDCheckAccess(kIOHIDRequestTypeListenEvent);
    if (access != kIOHIDAccessTypeGranted) g_hk_failure = SWITCHBLADE_HYPERKEY_NEEDS_INPUT;
    os_log_error(hk_log(), "hyperkey: keyboard readback mismatch (cli=%{public}d, listen=%{public}d)", cli, access);
    return false;
}

static void hk_guard_stop(void) {
    if (g_hk_guard <= 0) return;
    // The guard leads its own session, so this reaches its `sleep` too.
    (void)kill(-g_hk_guard, SIGTERM);
    (void)kill(g_hk_guard, SIGTERM);
    (void)hk_wait_ok(g_hk_guard, 100);
    g_hk_guard = 0;
}

static void hk_guard_start(NSString *restore, NSString *marker) {
    hk_guard_stop();
    char pid_s[24];
    snprintf(pid_s, sizeof(pid_s), "%d", (int)getpid());
    const char *r = restore.UTF8String;
    const char *m = marker ? marker.UTF8String : "";
    if (!r || !m) return;
    char *argv[] = {
        (char *)"sh", (char *)"-c", (char *)HK_GUARD_SCRIPT, (char *)"switchblade-hyperkey-guard",
        pid_s, (char *)r, (char *)m, NULL,
    };
    pid_t pid = hk_spawn("/bin/sh", argv, true);
    g_hk_guard = pid > 0 ? pid : 0;
}

static bool hk_marker_write(NSString *path, NSString *restore) {
    NSString *tmp = [path stringByAppendingString:@".new"];
    int fd = open(tmp.fileSystemRepresentation, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    const char *r = restore.UTF8String;
    size_t n = strlen(r);
    bool ok = write(fd, r, n) == (ssize_t)n && fsync(fd) == 0;
    close(fd);
    if (ok && rename(tmp.fileSystemRepresentation, path.fileSystemRepresentation) == 0) return true;
    unlink(tmp.fileSystemRepresentation);
    return false;
}

static void hk_release(void) {
    hk_watch_stop();
    if (g_hk_lease >= 0) close(g_hk_lease);
    g_hk_lease = -1;
    g_hk_marker = nil;
    g_hk_has_key = false;
}

static bool hk_restore(void) {
    hk_watch_stop();
    g_hk_apply = nil;
    atomic_store(&g_hk_consuming, false);
    (void)switchblade_summon_keys_set_hyper(false, false, 0);
    switchblade_summon_keys_request_hyper(false);
    if (g_hk_restore) {
        if (!hk_set_mapping(g_hk_restore, nil)) return false;
        hk_guard_stop();
        if (unlink(g_hk_marker.fileSystemRepresentation) != 0 && errno != ENOENT) return false;
        g_hk_restore = nil;
        g_hk_has_key = false;
    }
    hk_release();
    return true;
}

// Lock before reading the marker, including on a boot with the preference
// already on. A partial/invalid undo must never turn into an empty baseline.
static bool hk_acquire(NSString *marker) {
    if (!marker) return false;
    if (g_hk_lease >= 0) return [marker isEqual:g_hk_marker];
    if (![NSFileManager.defaultManager createDirectoryAtPath:marker.stringByDeletingLastPathComponent
                                withIntermediateDirectories:YES attributes:nil error:nil]) return false;
    NSString *path = [marker stringByAppendingString:@".lock"];
    int fd = open(path.fileSystemRepresentation, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return false;
    }
    g_hk_lease = fd;
    g_hk_marker = marker;
    unlink([marker stringByAppendingString:@".new"].fileSystemRepresentation);
    fd = open(marker.fileSystemRepresentation, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT) return true;
    uint8_t bytes[HK_JSON_MAX + 1];
    struct stat st;
    if (fd >= 0) {
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= HK_JSON_MAX &&
            read(fd, bytes, sizeof(bytes)) == st.st_size && hk_json_ok(bytes, st.st_size)) {
            NSString *doc = hk_string(bytes, st.st_size);
            if (hk_decode(doc)) g_hk_restore = doc;
        }
        close(fd);
    }
    if (g_hk_restore) return true;
    hk_release();
    return false;
}

static bool hk_latest(uint64_t generation) {
    os_unfair_lock_lock(&g_hk_lock);
    bool latest = generation == g_hk_generation;
    os_unfair_lock_unlock(&g_hk_lock);
    return latest;
}

// Re-applies the active mapping after a keyboard arrives or the Mac wakes.
// Leaves failure teardown to the next poll so a transient attach race does not
// disarm Hyperkey; clearing g_hk_next_check ensures that poll runs promptly.
static void hk_repair_active(void) {
    if (!g_hk_apply || !g_hk_restore || !g_hk_has_key || !atomic_load(&g_hk_consuming)) return;
    os_unfair_lock_lock(&g_hk_lock);
    uint64_t generation = g_hk_generation;
    bool active = !g_hk_busy && g_hk_status == SWITCHBLADE_HYPERKEY_ACTIVE;
    os_unfair_lock_unlock(&g_hk_lock);
    if (!active) return;
    bool ready = AXIsProcessTrusted() && switchblade_session_on_console() && hk_tap_live();
    if (ready && hk_set_mapping(g_hk_apply, hk_source(g_hk_key))) return;
    os_unfair_lock_lock(&g_hk_lock);
    if (g_hk_generation == generation) g_hk_next_check = 0;
    os_unfair_lock_unlock(&g_hk_lock);
}

static uint64_t hk_run(uint64_t generation, uint64_t config, NSString *marker, NSString *apply,
                       NSString *restore, bool preparing, NSData **baseline) {
    g_hk_failure = SWITCHBLADE_HYPERKEY_FAILED;
    if (!(config & SWITCHBLADE_HYPERKEY_ON) && g_hk_lease < 0 && marker &&
        access(marker.fileSystemRepresentation, F_OK) != 0 && errno == ENOENT) return 0;
    if (!hk_acquire(marker)) return g_hk_failure;
    if (!(config & SWITCHBLADE_HYPERKEY_ON)) return hk_restore() ? 0 : g_hk_failure;
    // A failed undo or stale marker must be replayed before a new baseline.
    if (g_hk_restore && !g_hk_apply) {
        if (!hk_restore() || !hk_acquire(marker)) return g_hk_failure;
    }
    if (!AXIsProcessTrusted()) return SWITCHBLADE_HYPERKEY_NEEDS_AX;
    if (!switchblade_session_on_console()) return SWITCHBLADE_HYPERKEY_FAILED;
    switchblade_summon_keys_request_hyper(true);
    uint64_t until = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 500 * NSEC_PER_MSEC;
    while (!hk_tap_live() && hk_latest(generation) && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < until) usleep(10000);
    if (!hk_tap_live() || !hk_latest(generation)) return g_hk_failure;
    uint64_t key = config >> 4;
    if (preparing && g_hk_apply && key == g_hk_key) {
        // Shift, quick press or a health check: no guard restart, marker
        // rewrite or baseline change. Repair a vanished mapping after hotplug.
        apply = g_hk_apply;
        restore = g_hk_restore;
    } else if (preparing) {
        NSArray *maps = g_hk_restore ? hk_decode(g_hk_restore) : hk_current();
        if (!maps) return g_hk_failure;
        *baseline = [NSJSONSerialization dataWithJSONObject:maps options:0 error:nil];
        if (!*baseline || (*baseline).length >= HK_READ_MAX) return g_hk_failure;
        return SWITCHBLADE_HYPERKEY_READY;
    }
    NSArray *original = hk_decode(restore);
    if (!hk_matches(hk_decode(apply), original, key)) return g_hk_failure;
    if (g_hk_restore) {
        if (!hk_maps_equal(original, hk_decode(g_hk_restore))) return g_hk_failure;
    } else {
        // Check for drift since Blood read the snapshot; never overwrite an
        // unknown mapping or write anything without durable undo.
        if (!hk_maps_equal(original, hk_current()) || !hk_latest(generation) || !hk_marker_write(marker, restore)) return g_hk_failure;
        g_hk_restore = restore;
        hk_guard_start(restore, marker);
    }
    bool was_caps_no_quick = g_hk_apply && g_hk_has_key && g_hk_key == 0 && g_hk_quick != SK_QUICK_CAPS_LOCK;
    if (!hk_latest(generation) || !switchblade_session_on_console() || !hk_tap_live() || !hk_set_mapping(apply, hk_source(key))) return g_hk_failure;
    g_hk_key = key;
    g_hk_has_key = true;
    bool shift = (config & SWITCHBLADE_HYPERKEY_SHIFT) != 0uLL;
    uint32_t quick = (uint32_t)((config >> 2) & 3uLL);
    if (!AXIsProcessTrusted()) return SWITCHBLADE_HYPERKEY_NEEDS_AX;
    if (!hk_latest(generation) || !switchblade_session_on_console() || !hk_tap_live()) return SWITCHBLADE_HYPERKEY_FAILED;
    atomic_store(&g_hk_consuming, true);
    if (!switchblade_summon_keys_set_hyper(true, shift, quick)) return SWITCHBLADE_HYPERKEY_FAILED;
    // Clear a Caps Lock latched before remap (e.g. during boot) when no quick-press toggle remains.
    if (key == 0 && quick != SK_QUICK_CAPS_LOCK && !was_caps_no_quick) hk_update_caps_lock(false);
    g_hk_quick = quick;
    g_hk_apply = apply;
    hk_watch_start(hk_queue(), hk_repair_active);
    return SWITCHBLADE_HYPERKEY_ACTIVE;
}

static void hk_timeout(uint64_t generation) {
    os_unfair_lock_lock(&g_hk_lock);
    if (g_hk_generation == generation && g_hk_busy) {
        g_hk_next_check = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 6 * NSEC_PER_SEC;
        g_hk_generation++;
        g_hk_status = SWITCHBLADE_HYPERKEY_FAILED;
        g_hk_busy = false;
        atomic_store(&g_hk_consuming, false);
    }
    os_unfair_lock_unlock(&g_hk_lock);
}

bool switchblade_hyperkey_consuming(void) {
    return atomic_load(&g_hk_consuming);
}

void switchblade_hyperkey_on_tap(bool live) {
    atomic_store(&g_hk_heartbeat, live ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0);
    if (!live && atomic_exchange(&g_hk_consuming, false)) {
        dispatch_async(hk_queue(), ^{
            @autoreleasepool {
                if (!atomic_load(&g_hk_consuming) && g_hk_apply) (void)hk_restore();
            }
        });
    }
}

void switchblade_hyperkey_on_console(bool on_console) {
    if (!on_console) {
        switchblade_hyperkey_on_tap(false);
        return;
    }
    os_unfair_lock_lock(&g_hk_lock);
    g_hk_next_check = 0;
    os_unfair_lock_unlock(&g_hk_lock);
}

void switchblade_hyperkey_shutdown(void) {
    os_unfair_lock_lock(&g_hk_lock);
    g_hk_generation++;
    os_unfair_lock_unlock(&g_hk_lock);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(hk_queue(), ^{
        @autoreleasepool {
            (void)hk_restore();
        }
        dispatch_semaphore_signal(done);
    });
    // If the driver is stuck the guard and marker survive exit.
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC));
}

static void hk_update_caps_lock(bool toggle) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kIOHIDSystemClass));
    if (!svc) return;
    io_connect_t conn = 0;
    if (IOServiceOpen(svc, mach_task_self(), kIOHIDParamConnectType, &conn) == KERN_SUCCESS) {
        bool on = false;
        if (IOHIDGetModifierLockState(conn, kIOHIDCapsLockState, &on) == KERN_SUCCESS && (toggle || on)) {
            (void)IOHIDSetModifierLockState(conn, kIOHIDCapsLockState, toggle ? !on : false);
        }
        IOServiceClose(conn);
    }
    IOObjectRelease(svc);
}

void switchblade_hyperkey_toggle_caps_lock(void) {
    dispatch_async(hk_queue(), ^{
        if (switchblade_session_on_console()) hk_update_caps_lock(true);
    });
}

uint64_t switchblade_mac_hyperkey_set(uint64_t host, uint64_t config, const uint8_t *apply, uint64_t apply_len,
                                      const uint8_t *restore, uint64_t restore_len, const uint8_t *marker, uint64_t marker_len) {
    (void)host;
    if (switchblade_desktop_is_headless()) return 0;
    bool poll = (config & SWITCHBLADE_HYPERKEY_POLL) != 0;
    config &= ~((uint64_t)SWITCHBLADE_HYPERKEY_POLL);
    uint64_t prior = SWITCHBLADE_HYPERKEY_PENDING;
    if (poll) {
        os_unfair_lock_lock(&g_hk_lock);
        prior = g_hk_status;
        bool check = !g_hk_busy && prior != SWITCHBLADE_HYPERKEY_READY && prior != 0 &&
                     (!(config & SWITCHBLADE_HYPERKEY_ON) || switchblade_session_on_console()) &&
                     clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= g_hk_next_check;
        os_unfair_lock_unlock(&g_hk_lock);
        if (prior == SWITCHBLADE_HYPERKEY_ACTIVE && (!hk_tap_live() || !atomic_load(&g_hk_consuming)))
            prior = SWITCHBLADE_HYPERKEY_FAILED;
        if (!check) return prior;
    }
    if (!(config & SWITCHBLADE_HYPERKEY_ON)) atomic_store(&g_hk_consuming, false);
    NSString *ap = nil, *rs = nil, *mk = nil;
    @autoreleasepool {
        ap = hk_json_ok(apply, apply_len) ? hk_string(apply, apply_len) : nil;
        rs = hk_json_ok(restore, restore_len) ? hk_string(restore, restore_len) : nil;
        mk = hk_path_ok(marker, marker_len) ? hk_string(marker, marker_len) : nil;
    }
    bool preparing = apply_len == 0 && restore_len == 0;
    os_unfair_lock_lock(&g_hk_lock);
    uint64_t generation = ++g_hk_generation;
    g_hk_status = prior;
    g_hk_busy = true;
    g_hk_baseline = nil;
    os_unfair_lock_unlock(&g_hk_lock);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        hk_timeout(generation);
    });
    dispatch_async(hk_queue(), ^{
        @autoreleasepool {
            if (!hk_latest(generation)) return;
            NSData *baseline = nil;
            uint64_t status = hk_run(generation, config, mk, ap, rs, preparing, &baseline);
            bool ok = status == SWITCHBLADE_HYPERKEY_ACTIVE || status == SWITCHBLADE_HYPERKEY_READY;
            if (!ok && (config & SWITCHBLADE_HYPERKEY_ON) && (!g_hk_restore || g_hk_apply || ap)) (void)hk_restore();
            os_unfair_lock_lock(&g_hk_lock);
            bool stale = g_hk_generation != generation;
            if (!stale) {
                g_hk_baseline = baseline;
                g_hk_status = status;
                g_hk_next_check = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + (ok ? 3 : 6) * NSEC_PER_SEC;
                g_hk_busy = false;
            }
            os_unfair_lock_unlock(&g_hk_lock);
            if (stale && ok) (void)hk_restore();
        }
    });
    return prior;
}

uint64_t switchblade_mac_hyperkey_read_mapping(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || !cap || switchblade_desktop_is_headless()) return 0;
    os_unfair_lock_lock(&g_hk_lock);
    NSData *json = g_hk_baseline;
    os_unfair_lock_unlock(&g_hk_lock);
    if (!json || json.length >= cap) return 0;
    memcpy(buf, json.bytes, json.length);
    buf[json.length] = 0;
    return json.length;
}
