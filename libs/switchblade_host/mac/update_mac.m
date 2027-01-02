// Automatic updates (libs/switchblade_host/mac/update_mac.m):
// Implements the OS half of Anomaly Release Protocol v1:
// - Runtime environment probe (Team ID via Security.framework, running .app bundle, MDM DisableUpdates,
//   HID idle seconds, display-sleep assertion status via IOKit, AppTranslocation / writability check,
//   optional SWITCHBLADE_UPDATE_SERVICE override).
// - Background manifest fetch (NSURLSession GET with User-Agent & If-None-Match, 240 KiB cap, 20 s timeout).
// - Streaming byte-capped HTTPS download + incremental SHA-256 verification, ditto unpack, strict notarized
//   Developer ID codesign + SecStaticCode team + Info.plist + Gatekeeper spctl verification.
// - Background re-verify, atomic renamex_np(RENAME_SWAP) bundle swap (with interrupted-.previous recovery
//   and two-step rollback fallback), and launchctl kickstart / detached silent open -g -n --args --background relaunch.
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import <CommonCrypto/CommonDigest.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"
#include "update_verify.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define UPD_MANIFEST_MAX        (240u * 1024u)
#define UPD_FETCH_TIMEOUT_S     20.0
#define UPD_DL_TIMEOUT_S        300.0
#define UPD_VERIFY_TIMEOUT_S    60.0
#define UPD_UNPACK_TIMEOUT_S    120.0
#define UPD_LAUNCHCTL_TIMEOUT_S 10.0
#define UPD_RESULTS_MAX         32u
#define UPD_URL_MAX             2048u
#define UPD_PATH_MAX            4096u
#define UPD_HEALTHY_UPTIME_NS   (60uLL * 1000000000uLL)

static uint64_t g_upd_boot_mono_ns = 0;

__attribute__((constructor))
static void upd_record_boot_time(void) {
    g_upd_boot_mono_ns = g2_mono_ns();
}

static NSString *const kReleaseTeam = @"5NZ4Q7NXJ4";
static NSString *const kReleaseBundleId = @"anomaly.switchblade";
static NSString *const kUpdateRequirement =
    @"anchor apple generic and identifier \"anomaly.switchblade\" "
    @"and certificate 1[field.1.2.840.113635.100.6.2.6] exists "
    @"and certificate leaf[field.1.2.840.113635.100.6.1.13] exists "
    @"and certificate leaf[subject.OU] = \"5NZ4Q7NXJ4\" and notarized";

static G2TsvFifo g_upd_fifo = G2_TSV_FIFO_INIT(UPD_RESULTS_MAX);

static dispatch_queue_t upd_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = g2_serial_queue("com.anomaly.switchblade.updater", QOS_CLASS_UTILITY);
    });
    return q;
}

static void upd_notify(uint64_t host, NSArray<NSString *> *fields) {
    NSMutableArray<NSString *> *esc = [NSMutableArray arrayWithCapacity:fields.count];
    for (NSUInteger i = 0; i < fields.count; i++) {
        [esc addObject:(i == 0 ? fields[i] : g2_tsv_escape(fields[i]))];
    }
    g2_tsv_fifo_push(&g_upd_fifo, [esc componentsJoinedByString:@"\t"]);
    switchblade_desktop_notify_host(host, SWITCHBLADE_MENU_UPDATE_READY);
}

static NSString *upd_team_of_path(NSString *app_path, NSString **err_out) {
    NSURL *url = [NSURL fileURLWithPath:app_path isDirectory:YES];
    SecStaticCodeRef code = NULL;
    OSStatus st = SecStaticCodeCreateWithPath((__bridge CFURLRef)url, kSecCSDefaultFlags, &code);
    if (st != errSecSuccess || !code) {
        if (code) CFRelease(code);
        if (err_out) *err_out = [NSString stringWithFormat:@"could not read code signature (%d)", (int)st];
        return nil;
    }
    NSString *team = g2_seccode_team_id(code);
    CFRelease(code);
    if (team.length == 0) {
        if (err_out) *err_out = @"update signature has no Team ID";
        return nil;
    }
    return team;
}

static NSString *upd_running_bundle_path(void) {
    NSString *exe = [NSBundle mainBundle].executablePath;
    if (!exe) return @"";
    NSString *macos_dir = [[exe stringByResolvingSymlinksInPath] stringByDeletingLastPathComponent];
    if (![macos_dir.lastPathComponent isEqualToString:@"MacOS"]) return @"";
    NSString *app = [[macos_dir stringByDeletingLastPathComponent] stringByDeletingLastPathComponent];
    return [app.pathExtension isEqualToString:@"app"] ? app : @"";
}

static BOOL upd_check_replaceable(NSString *app_path, NSString **err_out) {
    if (!app_path || app_path.length == 0) {
        if (err_out) *err_out = @"Switchblade is not running from an app bundle";
        return NO;
    }
    if (g2_path_has_translocation(app_path)) {
        if (err_out) *err_out = @"Move Switchblade to Applications and open it again";
        return NO;
    }
    NSString *parent = [app_path stringByDeletingLastPathComponent];
    NSString *probe = nil;
    int fd = -1;
    for (int attempt = 0; attempt < 4; attempt++) {
        probe = [parent stringByAppendingPathComponent:
            [NSString stringWithFormat:@".switchblade-update-probe-%d-%08x", (int)getpid(), arc4random()]];
        fd = open(probe.fileSystemRepresentation, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0 || !probe) {
        if (err_out) *err_out = [NSString stringWithFormat:@"%@ is not writable", parent];
        return NO;
    }
    close(fd);
    unlink(probe.fileSystemRepresentation);
    if (access(app_path.fileSystemRepresentation, W_OK) != 0) {
        if (err_out) *err_out = [NSString stringWithFormat:@"%@ is not writable", app_path];
        return NO;
    }
    return YES;
}

static BOOL upd_url_allowed(NSURL *url) {
    if (!url || !url.scheme || !url.host) return NO;
    if ([url.scheme isEqualToString:@"https"]) return YES;
    const char *override_svc = getenv("SWITCHBLADE_UPDATE_SERVICE");
    if (override_svc && override_svc[0] != '\0' && [url.scheme isEqualToString:@"http"]) {
        NSString *h = url.host.lowercaseString;
        if ([h isEqualToString:@"127.0.0.1"] || [h isEqualToString:@"localhost"]) return YES;
    }
    return NO;
}

// Streaming delegate that enforces exact byte limit and computes SHA-256 on the fly, preventing disk floods.
@interface Gui2UpdateStream : NSObject <NSURLSessionDataDelegate>
@property (nonatomic, assign) int fd;
@property (nonatomic, assign) uint64_t limit;
@property (nonatomic, assign) uint64_t received;
@property (nonatomic, assign) NSInteger statusCode;
@property (nonatomic, copy) NSString *etag;
@property (nonatomic, strong) NSMutableData *memBuf;
@property (nonatomic, copy) NSString *errorMsg;
@property (nonatomic, strong) dispatch_semaphore_t done;
@property (nonatomic) BOOL closed;
@end

@implementation Gui2UpdateStream {
    CC_SHA256_CTX _sha;
    BOOL _hashActive;
}
- (instancetype)initWithLimit:(uint64_t)limit fd:(int)fd {
    if ((self = [super init])) {
        _limit = limit;
        _fd = fd;
        _done = dispatch_semaphore_create(0);
        if (fd >= 0) {
            CC_SHA256_Init(&_sha);
            _hashActive = YES;
        } else {
            _memBuf = [NSMutableData data];
        }
    }
    return self;
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task willPerformHTTPRedirection:(NSHTTPURLResponse *)resp newRequest:(NSURLRequest *)req completionHandler:(void (^)(NSURLRequest *))cb {
    (void)session; (void)task; (void)resp;
    NSURLRequest *next = req;
    @synchronized(self) {
        if (self.closed) {
            next = nil;
        } else if (!upd_url_allowed(req.URL)) {
            self.errorMsg = @"redirect to disallowed URL";
            next = nil;
        }
    }
    cb(next);
}
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveResponse:(NSURLResponse *)resp completionHandler:(void (^)(NSURLSessionResponseDisposition))cb {
    (void)session; (void)task;
    NSURLSessionResponseDisposition disp = NSURLSessionResponseAllow;
    @synchronized(self) {
        if (self.closed) {
            disp = NSURLSessionResponseCancel;
        } else if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
            NSHTTPURLResponse *h = (NSHTTPURLResponse *)resp;
            self.statusCode = h.statusCode;
            self.etag = [h valueForHTTPHeaderField:@"ETag"] ?: @"";
            if (h.expectedContentLength > 0 && (uint64_t)h.expectedContentLength > self.limit) {
                self.errorMsg = @"response exceeds size limit";
                disp = NSURLSessionResponseCancel;
            }
        }
    }
    cb(disp);
}
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveData:(NSData *)data {
    (void)session;
    BOOL cancel = NO;
    @synchronized(self) {
        if (self.closed || self.statusCode != 200 || self.errorMsg) return;
        if (self.received + data.length > self.limit) {
            self.errorMsg = @"response exceeds size limit";
            cancel = YES;
        } else {
            self.received += data.length;
            if (self.fd >= 0) {
                const uint8_t *p = (const uint8_t *)data.bytes;
                size_t left = data.length;
                while (left > 0) {
                    ssize_t w = write(self.fd, p, left);
                    if (w < 0) {
                        if (errno == EINTR) continue;
                        self.errorMsg = @"disk write failed";
                        cancel = YES;
                        break;
                    }
                    p += w;
                    left -= (size_t)w;
                }
                if (!cancel) CC_SHA256_Update(&_sha, data.bytes, (CC_LONG)data.length);
            } else {
                [self.memBuf appendData:data];
            }
        }
    }
    if (cancel) [task cancel];
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error {
    (void)session; (void)task;
    @synchronized(self) {
        if (!self.closed && error && !self.errorMsg) self.errorMsg = error.localizedDescription ?: @"network error";
    }
    dispatch_semaphore_signal(self.done);
}
- (NSString *)finalSha256Hex {
    if (!_hashActive) return @"";
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &_sha);
    char hex[CC_SHA256_DIGEST_LENGTH * 2 + 1];
    static const char kHex[] = "0123456789abcdef";
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
        hex[i * 2] = kHex[(digest[i] >> 4) & 0xF];
        hex[i * 2 + 1] = kHex[digest[i] & 0xF];
    }
    hex[CC_SHA256_DIGEST_LENGTH * 2] = '\0';
    return [NSString stringWithUTF8String:hex];
}
@end

static Gui2UpdateStream *upd_run_http(NSURL *url, NSString *ua, NSString *etag, double timeout_s, uint64_t limit, int fd) {
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = UPD_FETCH_TIMEOUT_S;
    cfg.timeoutIntervalForResource = timeout_s;
    cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    Gui2UpdateStream *stream = [[Gui2UpdateStream alloc] initWithLimit:limit fd:fd];
    NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg delegate:stream delegateQueue:nil];
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    [req setValue:ua forHTTPHeaderField:@"User-Agent"];
    if (etag.length > 0) [req setValue:etag forHTTPHeaderField:@"If-None-Match"];
    NSURLSessionDataTask *task = [sess dataTaskWithRequest:req];
    [task resume];
    double wait_s = (timeout_s > 0.0 ? timeout_s : 30.0) + 10.0;
    dispatch_time_t dl = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(wait_s * (double)NSEC_PER_SEC));
    if (dispatch_semaphore_wait(stream.done, dl) != 0) {
        @synchronized(stream) {
            stream.closed = YES;
            if (!stream.errorMsg) stream.errorMsg = @"request timed out";
        }
        [task cancel];
        [sess invalidateAndCancel];
        return stream;
    }
    @synchronized(stream) { stream.closed = YES; }
    [sess finishTasksAndInvalidate];
    return stream;
}

static BOOL upd_run_tool(NSString *exe, NSArray<NSString *> *args, double timeout_s, NSString *fail_prefix, NSString **err_out) {
    int code = -1;
    NSString *outText = gui2_subtask_run_blocking(exe, args, nil, nil, @"/tmp", nil, timeout_s, &code);
    if (code == 0) return YES;
    NSString *lastLine = @"";
    if (code == GUI2_SUBTASK_EXIT_TIMED_OUT) {
        lastLine = [NSString stringWithFormat:@"timed out after %.0f s", timeout_s];
    } else {
        for (NSString *line in [(outText ?: @"") componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
            NSString *t = [line stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
            if (t.length > 0) lastLine = t;
        }
    }
    if (err_out) *err_out = lastLine.length > 0 ? [NSString stringWithFormat:@"%@: %@", fail_prefix, lastLine] : fail_prefix;
    return NO;
}

static BOOL upd_check_bundle(NSString *app_path, NSString *expected_version, NSString **err_out) {
    NSString *reqArg = [NSString stringWithFormat:@"-R=%@", kUpdateRequirement];
    if (!upd_run_tool(@"/usr/bin/codesign", @[@"--verify", @"--strict", @"--deep", reqArg, app_path],
                      UPD_VERIFY_TIMEOUT_S, @"invalid code signature", err_out)) return NO;
    NSString *team = upd_team_of_path(app_path, err_out);
    if (!team) return NO;
    if (![team isEqualToString:kReleaseTeam]) {
        if (err_out) *err_out = [NSString stringWithFormat:@"signed by team %@, not %@", team, kReleaseTeam];
        return NO;
    }
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[app_path stringByAppendingPathComponent:@"Contents/Info.plist"]];
    if (![info isKindOfClass:[NSDictionary class]]) {
        if (err_out) *err_out = @"update Info.plist is unreadable";
        return NO;
    }
    NSString *bid = info[@"CFBundleIdentifier"];
    NSString *ver = info[@"CFBundleShortVersionString"];
    if (![bid isKindOfClass:[NSString class]] || ![bid isEqualToString:kReleaseBundleId]) {
        if (err_out) *err_out = [NSString stringWithFormat:@"unexpected bundle id %@", bid ?: @"(missing)"];
        return NO;
    }
    if (![ver isKindOfClass:[NSString class]] || ![ver isEqualToString:expected_version]) {
        if (err_out) *err_out = [NSString stringWithFormat:@"version mismatch (got %@, expected %@)", ver ?: @"(missing)", expected_version];
        return NO;
    }
    return upd_run_tool(@"/usr/sbin/spctl", @[@"--assess", @"--type", @"execute", app_path],
                        UPD_VERIFY_TIMEOUT_S, @"Gatekeeper rejected the update", err_out);
}

static BOOL upd_move_dir(NSString *from, NSString *to, NSString **err_out) {
    if (rename(from.fileSystemRepresentation, to.fileSystemRepresentation) == 0) return YES;
    if (errno == EXDEV) {
        if (!upd_run_tool(@"/usr/bin/ditto", @[from, to], UPD_UNPACK_TIMEOUT_S,
                          @"could not copy update across volumes", err_out)) {
            [[NSFileManager defaultManager] removeItemAtPath:to error:nil];
            return NO;
        }
        [[NSFileManager defaultManager] removeItemAtPath:from error:nil];
        return YES;
    }
    if (err_out) *err_out = [NSString stringWithFormat:@"rename failed (%s)", strerror(errno)];
    return NO;
}

static NSString *upd_previous_bundle_path(NSString *dest) {
    if (!dest || dest.length == 0) return @"";
    NSString *parent = [dest stringByDeletingLastPathComponent];
    NSString *name = dest.lastPathComponent;
    return [parent stringByAppendingPathComponent:[NSString stringWithFormat:@".%@.previous", name]];
}

static BOOL upd_has_healthy_uptime(void) {
    uint64_t now_ns = g2_mono_ns();
    if (now_ns == 0) return NO;
    if (g_upd_boot_mono_ns == 0) {
        g_upd_boot_mono_ns = now_ns;
        return NO;
    }
    return now_ns >= g_upd_boot_mono_ns && (now_ns - g_upd_boot_mono_ns) >= UPD_HEALTHY_UPTIME_NS;
}

static void upd_cleanup_previous_if_healthy(void) {
    if (!upd_has_healthy_uptime()) return;
    NSString *bundle = upd_running_bundle_path();
    if (bundle.length == 0) return;
    NSString *prev = upd_previous_bundle_path(bundle);
    struct stat st;
    if (lstat(prev.fileSystemRepresentation, &st) == 0 && S_ISDIR(st.st_mode)) {
        [[NSFileManager defaultManager] removeItemAtPath:prev error:nil];
    }
}

static BOOL upd_restore_previous_bundle(NSString *dest) {
    NSString *outgoing = upd_previous_bundle_path(dest);
    if (outgoing.length == 0) return NO;
    struct stat out_st;
    if (lstat(outgoing.fileSystemRepresentation, &out_st) != 0 || !S_ISDIR(out_st.st_mode)) return NO;
    NSFileManager *fm = [NSFileManager defaultManager];
    if (renamex_np(outgoing.fileSystemRepresentation, dest.fileSystemRepresentation, RENAME_SWAP) == 0) {
        [fm removeItemAtPath:outgoing error:nil];
        return YES;
    }
    NSString *failed = [dest stringByAppendingString:@".failed"];
    [fm removeItemAtPath:failed error:nil];
    if (rename(dest.fileSystemRepresentation, failed.fileSystemRepresentation) == 0) {
        if (rename(outgoing.fileSystemRepresentation, dest.fileSystemRepresentation) == 0) {
            [fm removeItemAtPath:failed error:nil];
            return YES;
        }
        (void)rename(failed.fileSystemRepresentation, dest.fileSystemRepresentation);
    }
    return NO;
}

static BOOL upd_swap_bundles(NSString *staged, NSString *dest, NSString **err_out) {
    NSString *parent = [dest stringByDeletingLastPathComponent];
    NSString *name = dest.lastPathComponent;
    NSString *incoming = [parent stringByAppendingPathComponent:[NSString stringWithFormat:@".%@.update", name]];
    NSString *outgoing = upd_previous_bundle_path(dest);
    NSString *stale = [outgoing stringByAppendingString:@".old"];
    NSFileManager *fm = [NSFileManager defaultManager];

    struct stat dest_st;
    if (lstat(dest.fileSystemRepresentation, &dest_st) != 0) {
        if (errno != ENOENT) {
            if (err_out) *err_out = @"could not inspect installed app";
            return NO;
        }
        struct stat out_st;
        if (lstat(outgoing.fileSystemRepresentation, &out_st) == 0 && S_ISDIR(out_st.st_mode)) {
            if (rename(outgoing.fileSystemRepresentation, dest.fileSystemRepresentation) != 0) {
                if (err_out) *err_out = @"previous install could not be restored";
                return NO;
            }
        }
    }
    [fm removeItemAtPath:incoming error:nil];
    [fm removeItemAtPath:stale error:nil];
    if (!upd_move_dir(staged, incoming, err_out)) return NO;

    BOOL had_prev = (rename(outgoing.fileSystemRepresentation, stale.fileSystemRepresentation) == 0);
    if (renamex_np(incoming.fileSystemRepresentation, dest.fileSystemRepresentation, RENAME_SWAP) == 0) {
        if (rename(incoming.fileSystemRepresentation, outgoing.fileSystemRepresentation) == 0) {
            if (had_prev) [fm removeItemAtPath:stale error:nil];
        } else {
            [fm removeItemAtPath:incoming error:nil];
            if (had_prev) (void)rename(stale.fileSystemRepresentation, outgoing.fileSystemRepresentation);
        }
        return YES;
    }
    int swap_err = errno;
    if (swap_err == ENOTSUP || swap_err == ENOSYS) {
        if (rename(dest.fileSystemRepresentation, outgoing.fileSystemRepresentation) != 0) {
            if (had_prev) (void)rename(stale.fileSystemRepresentation, outgoing.fileSystemRepresentation);
            [fm removeItemAtPath:incoming error:nil];
            if (err_out) *err_out = @"could not move current app aside";
            return NO;
        }
        if (rename(incoming.fileSystemRepresentation, dest.fileSystemRepresentation) != 0) {
            (void)rename(outgoing.fileSystemRepresentation, dest.fileSystemRepresentation);
            if (had_prev) (void)rename(stale.fileSystemRepresentation, outgoing.fileSystemRepresentation);
            [fm removeItemAtPath:incoming error:nil];
            if (err_out) *err_out = @"could not swap new app into place";
            return NO;
        }
        if (had_prev) [fm removeItemAtPath:stale error:nil];
        return YES;
    }
    if (had_prev) (void)rename(stale.fileSystemRepresentation, outgoing.fileSystemRepresentation);
    [fm removeItemAtPath:incoming error:nil];
    if (err_out) *err_out = [NSString stringWithFormat:@"atomic swap failed (%s)", strerror(swap_err)];
    return NO;
}

static const char *const kUpdRelaunchScript =
    "i=0; while kill -0 \"$1\" 2>/dev/null && [ \"$i\" -lt \"$4\" ]; do "
    "i=$((i + 1)); sleep 0.1; done; "
    "if \"$3\" -g -n \"$2\" --args --background; then "
    "sleep 2; if ps -xww -o comm= | grep -Fx -- \"$6\" >/dev/null 2>&1; then exit 0; fi; "
    "fi; "
    "if [ -d \"$5\" ]; then "
    "rm -rf \"$2.failed\"; mv \"$2\" \"$2.failed\" && mv \"$5\" \"$2\" && rm -rf \"$2.failed\"; "
    "exec \"$3\" -g -n \"$2\" --args --background; "
    "fi";

static BOOL upd_relaunch_and_exit(NSString *dest_app, NSString **err_out) {
    NSString *svc = [NSString stringWithFormat:@"gui/%u/%@", (unsigned)getuid(), kReleaseBundleId];
    if (upd_run_tool(@"/bin/launchctl", @[@"print", svc], UPD_LAUNCHCTL_TIMEOUT_S, @"launchctl print", nil)
        && upd_run_tool(@"/bin/launchctl", @[@"kickstart", @"-k", svc], UPD_LAUNCHCTL_TIMEOUT_S, @"launchctl kickstart", nil)) {
        _exit(0);
    }
    NSString *prev_app = upd_previous_bundle_path(dest_app);
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[dest_app stringByAppendingPathComponent:@"Contents/Info.plist"]];
    NSString *exe_name = [info isKindOfClass:[NSDictionary class]] ? info[@"CFBundleExecutable"] : nil;
    if (![exe_name isKindOfClass:[NSString class]] || exe_name.length == 0) exe_name = @"switchblade";
    NSString *exe_path = [[dest_app stringByAppendingPathComponent:@"Contents/MacOS"] stringByAppendingPathComponent:exe_name];
    char pid_str[32];
    snprintf(pid_str, sizeof(pid_str), "%d", (int)getpid());
    char *argv[] = {
        "/bin/sh", "-c", (char *)kUpdRelaunchScript, "switchblade-relaunch",
        pid_str, (char *)dest_app.fileSystemRepresentation, "/usr/bin/open", "100",
        (char *)prev_app.fileSystemRepresentation, (char *)exe_path.fileSystemRepresentation, NULL
    };
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID | POSIX_SPAWN_CLOEXEC_DEFAULT);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t child = 0;
    int sp = posix_spawn(&child, "/bin/sh", &fa, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    if (sp != 0) {
        if (err_out) *err_out = [NSString stringWithFormat:@"could not start relaunch helper (%s)", strerror(sp)];
        return NO;
    }
    // Close and unlink the control socket before exiting; the helper waits for our PID to exit.
    (void)switchblade_mac_ctl_stop(0);
    _exit(0);
}

static NSString *upd_stage_work(NSURL *url, NSString *ua, NSString *shaStr, uint64_t expected_size, NSString *verStr, NSString *workRoot, NSString **dirOut, NSString **errOut) {
    if (expected_size == 0 || expected_size > UPD_MAX_UNPACKED_BYTES) {
        *errOut = @"update archive size out of bounds";
        return nil;
    }
    NSFileManager *fm = [NSFileManager defaultManager];
    [fm createDirectoryAtPath:workRoot withIntermediateDirectories:YES attributes:@{NSFilePosixPermissions: @(0700)} error:nil];
    chmod(workRoot.fileSystemRepresentation, 0700);
    NSString *tmpl = [workRoot stringByAppendingPathComponent:@"switchblade-update-XXXXXX"];
    char dir_buf[UPD_PATH_MAX];
    if (![tmpl getFileSystemRepresentation:dir_buf maxLength:sizeof(dir_buf)] || !mkdtemp(dir_buf)) {
        *errOut = @"could not create staging directory";
        return nil;
    }
    chmod(dir_buf, 0700);
    NSString *stageDir = [fm stringWithFileSystemRepresentation:dir_buf length:strlen(dir_buf)];
    NSString *zipPath = [stageDir stringByAppendingPathComponent:@"update.zip"];
    NSString *unpackedDir = [stageDir stringByAppendingPathComponent:@"unpacked"];

    int fd = open(zipPath.fileSystemRepresentation, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        [fm removeItemAtPath:stageDir error:nil];
        *errOut = @"could not create update archive";
        return nil;
    }
    Gui2UpdateStream *s = upd_run_http(url, ua, nil, UPD_DL_TIMEOUT_S, expected_size, fd);
    close(fd);
    NSString *fail = s.errorMsg;
    if (!fail && s.statusCode != 200) fail = [NSString stringWithFormat:@"download HTTP %ld", (long)s.statusCode];
    if (!fail && s.received != expected_size) fail = [NSString stringWithFormat:@"size mismatch (%llu vs %llu)", (unsigned long long)s.received, (unsigned long long)expected_size];
    if (!fail && ![[s finalSha256Hex] isEqualToString:shaStr.lowercaseString]) fail = @"SHA-256 verification failed";

    NSString *foundApp = nil;
    if (!fail && upd_verify_zip_bounds(zipPath.fileSystemRepresentation, &fail)) {
        [fm createDirectoryAtPath:unpackedDir withIntermediateDirectories:YES attributes:nil error:nil];
        if (upd_run_tool(@"/usr/bin/ditto", @[@"-x", @"-k", zipPath, unpackedDir], UPD_UNPACK_TIMEOUT_S, @"could not unpack update", &fail)) {
            [fm removeItemAtPath:zipPath error:nil];
            NSMutableArray<NSString *> *apps = [NSMutableArray array];
            for (NSString *e in [fm contentsOfDirectoryAtPath:unpackedDir error:nil]) {
                if ([e.pathExtension isEqualToString:@"app"]) [apps addObject:[unpackedDir stringByAppendingPathComponent:e]];
            }
            if (apps.count != 1) {
                fail = @"update archive did not contain a single .app bundle";
            } else if (upd_verify_unpacked_tree(stageDir, unpackedDir, apps[0], &fail)) {
                foundApp = apps[0];
            }
        }
    }
    if (!fail && foundApp) upd_check_bundle(foundApp, verStr, &fail);
    if (fail) {
        [fm removeItemAtPath:stageDir error:nil];
        *errOut = fail;
        return nil;
    }
    *dirOut = stageDir;
    return foundApp;
}

static BOOL upd_display_sleep_prevented(void) {
    CFDictionaryRef status = NULL;
    if (IOPMCopyAssertionsStatus(&status) != kIOReturnSuccess || !status) {
        if (status) CFRelease(status);
        return NO;
    }
    BOOL prevented = NO;
    CFStringRef keys[2] = {
        kIOPMAssertionTypePreventUserIdleDisplaySleep,
        kIOPMAssertionTypeNoDisplaySleep,
    };
    for (int i = 0; i < 2; i++) {
        CFTypeRef val = CFDictionaryGetValue(status, keys[i]);
        if (val && CFGetTypeID(val) == CFNumberGetTypeID()) {
            int64_t level = 0;
            if (CFNumberGetValue((CFNumberRef)val, kCFNumberSInt64Type, &level) && level > 0) {
                prevented = YES;
                break;
            }
        }
    }
    CFRelease(status);
    return prevented;
}

// Reading a Developer ID signature can evaluate its certificate chain. Publish
// once from the updater queue. An unsigned build is a completed, empty result.
static NSString *upd_running_team(void) {
    static dispatch_once_t once;
    static NSString *team;
    static _Atomic bool ready;
    dispatch_once(&once, ^{
        dispatch_async(upd_queue(), ^{
            @autoreleasepool {
                team = g2_running_team_id();
                atomic_store(&ready, true);
                dispatch_async(dispatch_get_main_queue(), ^{
                    uint64_t host = switchblade_desktop_live_host(0);
                    if (host) switchblade_desktop_notify_host(host, SWITCHBLADE_MENU_UPDATE_READY);
                });
            }
        });
    });
    return atomic_load(&ready) ? team : nil;
}

uint64_t switchblade_mac_update_env(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0) return 0;
    @autoreleasepool {
        NSString *team = upd_running_team();
        if (!team) return g2_copy_utf8_out(@"\t\t0\t0\t0\t\t\t0\t1", buf, cap, true);
        NSString *bundle = upd_running_bundle_path();
        if (bundle.length > 0 && upd_has_healthy_uptime()) {
            NSString *prev = upd_previous_bundle_path(bundle);
            struct stat pst;
            if (lstat(prev.fileSystemRepresentation, &pst) == 0) {
                dispatch_async(upd_queue(), ^{ @autoreleasepool { upd_cleanup_previous_if_healthy(); } });
            }
        }
        double idle = CGEventSourceSecondsSinceLastEventType(
            kCGEventSourceStateCombinedSessionState, kCGAnyInputEventType);
        uint64_t idle_s = (idle > 0.0 && idle < 1e9) ? (uint64_t)idle : 0;
        BOOL display_busy = upd_display_sleep_prevented();
        NSString *repErr = @"";
        BOOL repOk = upd_check_replaceable(bundle, &repErr);
        const char *envSvc = getenv("SWITCHBLADE_UPDATE_SERVICE");
        NSString *rec = [NSString stringWithFormat:@"%@\t%@\t%d\t%llu\t%d\t%@\t%@\t%d",
            g2_tsv_escape(team),
            g2_tsv_escape(bundle),
            [[NSUserDefaults standardUserDefaults] boolForKey:@"DisableUpdates"] ? 1 : 0,
            (unsigned long long)idle_s,
            repOk ? 1 : 0,
            g2_tsv_escape(repErr),
            g2_tsv_escape((envSvc && envSvc[0] != '\0') ? [NSString stringWithUTF8String:envSvc] : @""),
            display_busy ? 1 : 0];
        return g2_copy_utf8_out(rec, buf, cap, true);
    }
}

uint64_t switchblade_mac_update_fetch(
    uint64_t host,
    const uint8_t *url_b, uint64_t url_len,
    const uint8_t *ua_b, uint64_t ua_len,
    const uint8_t *etag_b, uint64_t etag_len
) {
    uint64_t h = switchblade_desktop_live_host(host);
    if (!h || url_len == 0 || url_len > UPD_URL_MAX) return 0;
    NSString *urlStr = g2_ns_from_utf8(url_b, url_len);
    NSString *uaStr = g2_ns_from_utf8(ua_b, ua_len) ?: @"switchblade/dev/0.0.0";
    NSString *etagStr = etag_len > 0 ? g2_ns_from_utf8(etag_b, etag_len) : nil;
    NSURL *url = urlStr ? [NSURL URLWithString:urlStr] : nil;
    if (!upd_url_allowed(url)) return 0;
    dispatch_async(upd_queue(), ^{
        @autoreleasepool {
            upd_cleanup_previous_if_healthy();
            Gui2UpdateStream *s = upd_run_http(url, uaStr, etagStr, UPD_FETCH_TIMEOUT_S, UPD_MANIFEST_MAX, -1);
            if (s.errorMsg) {
                upd_notify(h, @[@"FETCH_ERR", s.errorMsg]);
            } else if (s.statusCode == 304) {
                upd_notify(h, @[@"NOT_MODIFIED"]);
            } else if (s.statusCode == 200) {
                NSString *body = [[NSString alloc] initWithData:s.memBuf encoding:NSUTF8StringEncoding];
                if (!body) upd_notify(h, @[@"FETCH_ERR", @"manifest is not valid UTF-8"]);
                else upd_notify(h, @[@"MANIFEST", s.etag ?: @"", body]);
            } else {
                upd_notify(h, @[@"FETCH_ERR", [NSString stringWithFormat:@"HTTP %ld", (long)s.statusCode]]);
            }
        }
    });
    return 1;
}

uint64_t switchblade_mac_update_stage(
    uint64_t host,
    const uint8_t *url_b, uint64_t url_len,
    const uint8_t *ua_b, uint64_t ua_len,
    const uint8_t *sha_b, uint64_t sha_len,
    uint64_t expected_size,
    const uint8_t *ver_b, uint64_t ver_len,
    const uint8_t *root_b, uint64_t root_len
) {
    uint64_t h = switchblade_desktop_live_host(host);
    if (!h || url_len == 0 || url_len > UPD_URL_MAX || sha_len != 64 || ver_len == 0 || root_len == 0) return 0;
    NSString *urlStr = g2_ns_from_utf8(url_b, url_len);
    NSString *uaStr = g2_ns_from_utf8(ua_b, ua_len) ?: @"switchblade/dev/0.0.0";
    NSString *shaStr = g2_ns_from_utf8(sha_b, sha_len);
    NSString *verStr = g2_ns_from_utf8(ver_b, ver_len);
    NSString *workRoot = g2_ns_from_utf8(root_b, root_len);
    NSURL *url = urlStr ? [NSURL URLWithString:urlStr] : nil;
    if (!upd_url_allowed(url) || !shaStr || !verStr || !workRoot) return 0;
    dispatch_async(upd_queue(), ^{
        @autoreleasepool {
            NSString *stageDir = nil;
            NSString *err = nil;
            NSString *app = upd_stage_work(url, uaStr, shaStr, expected_size, verStr, workRoot, &stageDir, &err);
            if (app && stageDir) upd_notify(h, @[@"STAGED", verStr, shaStr.lowercaseString, stageDir, app]);
            else upd_notify(h, @[@"STAGE_ERR", err ?: @"staging failed"]);
        }
    });
    return 1;
}

static NSString *upd_confined_stage_dir(NSString *p) {
    if (!p || p.length == 0 || [p containsString:@".."]) return nil;
    NSString *root = [[NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/Switchblade/Updates"] stringByStandardizingPath];
    NSString *clean = [p stringByStandardizingPath];
    if (![[clean stringByDeletingLastPathComponent] isEqualToString:root]) return nil;
    if (![clean.lastPathComponent hasPrefix:@"switchblade-update-"]) return nil;
    struct stat st;
    if (lstat(clean.fileSystemRepresentation, &st) != 0 || !S_ISDIR(st.st_mode)) return nil;
    return clean;
}

uint64_t switchblade_mac_update_install(
    uint64_t host,
    const uint8_t *staged_app_b, uint64_t staged_app_len,
    const uint8_t *staged_dir_b, uint64_t staged_dir_len,
    const uint8_t *dest_app_b, uint64_t dest_app_len,
    const uint8_t *ver_b, uint64_t ver_len,
    const uint8_t *sha_b, uint64_t sha_len
) {
    uint64_t h = switchblade_desktop_live_host(host);
    if (!h || staged_app_len == 0 || dest_app_len == 0 || ver_len == 0 || staged_dir_len > UPD_PATH_MAX) return 0;
    NSString *stagedApp = g2_ns_from_utf8(staged_app_b, staged_app_len);
    NSString *stagedDir = staged_dir_len > 0 ? upd_confined_stage_dir(g2_ns_from_utf8(staged_dir_b, staged_dir_len)) : nil;
    NSString *destApp = g2_ns_from_utf8(dest_app_b, dest_app_len);
    NSString *verStr = g2_ns_from_utf8(ver_b, ver_len);
    NSString *shaStr = sha_len > 0 ? g2_ns_from_utf8(sha_b, sha_len) : @"";
    if (!stagedApp || !destApp || !verStr || (staged_dir_len > 0 && !stagedDir)) return 0;
    dispatch_async(upd_queue(), ^{
        @autoreleasepool {
            NSFileManager *fm = [NSFileManager defaultManager];
            NSString *err = nil;
            if (!upd_check_bundle(stagedApp, verStr, &err)) {
                if (stagedDir) [fm removeItemAtPath:stagedDir error:nil];
                upd_notify(h, @[@"INSTALL_ERR", shaStr, err ?: @"staged update failed verification"]);
                return;
            }
            if (!upd_check_replaceable(destApp, &err)) {
                upd_notify(h, @[@"INSTALL_ERR", shaStr, err ?: @"app bundle is not writable"]);
                return;
            }
            BOOL swapped = upd_swap_bundles(stagedApp, destApp, &err);
            if (stagedDir) [fm removeItemAtPath:stagedDir error:nil];
            if (!swapped) {
                upd_notify(h, @[@"INSTALL_ERR", shaStr, err ?: @"could not swap app bundle"]);
                return;
            }
            if (!upd_relaunch_and_exit(destApp, &err)) {
                if (upd_restore_previous_bundle(destApp)) {
                    NSString *msg = [NSString stringWithFormat:@"relaunch failed, rolled back (%@)",
                        err ?: @"spawn error"];
                    upd_notify(h, @[@"INSTALL_ERR", shaStr, msg]);
                } else {
                    NSString *msg = [NSString stringWithFormat:@"Switchblade %@ is installed; quit and reopen (%@)",
                        verStr, err ?: @"relaunch failed"];
                    upd_notify(h, @[@"INSTALL_ERR", shaStr, msg]);
                }
            }
        }
    });
    return 1;
}

uint64_t switchblade_mac_update_remove_dir(const uint8_t *path_b, uint64_t path_len) {
    if (!path_b || path_len == 0 || path_len > UPD_PATH_MAX) return 0;
    @autoreleasepool {
        NSString *clean = upd_confined_stage_dir(g2_ns_from_utf8(path_b, path_len));
        if (!clean) return 0;
        return [[NSFileManager defaultManager] removeItemAtPath:clean error:nil] ? 1 : 0;
    }
}

uint64_t switchblade_mac_update_drain(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return g2_tsv_fifo_drain(&g_upd_fifo, buf, cap);
}
