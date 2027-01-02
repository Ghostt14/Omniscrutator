// Active browser tab capture + local Unix-domain socket control server/client + stdio line reader.
// Kept self-contained so shell_mac.m stays small and every platform call has strict bounds and timeouts.
#import <Cocoa/Cocoa.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include "ctl_framing.h"
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

// ---- Active Browser Tab Capture -------------------------------------------

static const G2BrowserSpec *find_active_browser(pid_t prev_pid, pid_t *out_pid, bool *out_frontmost) {
    if (out_pid) *out_pid = 0;
    if (out_frontmost) *out_frontmost = false;
    pid_t self_pid = getpid();
    pid_t focus_pid = (prev_pid > 0 && prev_pid != self_pid) ? prev_pid : 0;
    if (focus_pid == 0) {
        NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
        if (front && front.processIdentifier > 0 && front.processIdentifier != self_pid) {
            focus_pid = front.processIdentifier;
        }
    }
    if (focus_pid > 0) {
        NSRunningApplication *prev = [NSRunningApplication runningApplicationWithProcessIdentifier:focus_pid];
        const G2BrowserSpec *sp = g2_browser_spec_for_bundle(prev.bundleIdentifier);
        if (sp) {
            if (out_pid) *out_pid = focus_pid;
            if (out_frontmost) *out_frontmost = true;
            return sp;
        }
    }
    // Fall back to the topmost visible on-screen browser window (not frontmost: never prompt it).
    return g2_topmost_browser_spec(out_pid);
}

typedef struct {
    NSString *web_url;
    NSString *web_title;
    NSString *omnibox_url;
    int visited;
    uint64_t deadline_ns;
} AxBrowserScan;

static inline bool ctl_past_deadline(uint64_t deadline_ns) {
    return deadline_ns != 0uLL && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline_ns;
}

static void ctl_ax_scan_browser(AXUIElementRef el, int depth, AxBrowserScan *scan) {
    if (!el || depth > 14 || scan->visited > 450 || scan->web_url.length > 0 || ctl_past_deadline(scan->deadline_ns)) return;
    scan->visited++;
    NSString *role = g2_ax_copy_nsstring(el, kAXRoleAttribute);
    if ([role isEqualToString:@"AXWebArea"]) {
        NSString *u = g2_ax_copy_nsstring(el, kAXURLAttribute);
        NSString *low = u.lowercaseString;
        if ([low hasPrefix:@"https://"] || [low hasPrefix:@"http://"]) {
            scan->web_url = u;
            scan->web_title = g2_ax_copy_nsstring(el, kAXTitleAttribute);
            return;
        }
    }
    if (scan->omnibox_url.length == 0 &&
        ([role isEqualToString:@"AXTextField"] || [role isEqualToString:@"AXComboBox"])) {
        NSString *desc = g2_ax_copy_nsstring(el, kAXDescriptionAttribute).lowercaseString;
        NSString *title = g2_ax_copy_nsstring(el, kAXTitleAttribute).lowercaseString;
        BOOL is_addr = (desc && ([desc containsString:@"address"] || [desc containsString:@"location"] || [desc containsString:@"url"]))
            || (title && ([title containsString:@"address"] || [title containsString:@"location"]));
        if (is_addr) {
            NSString *val = [g2_ax_copy_nsstring(el, kAXValueAttribute) stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
            if (val.length > 0 && ![val containsString:@" "]) {
                NSString *low = val.lowercaseString;
                if ([low hasPrefix:@"https://"] || [low hasPrefix:@"http://"]) {
                    scan->omnibox_url = val;
                } else if ([val containsString:@"."]) {
                    scan->omnibox_url = [@"https://" stringByAppendingString:val];
                }
            }
        }
    }
    CFTypeRef ch = NULL;
    if (AXUIElementCopyAttributeValue(el, kAXChildrenAttribute, &ch) == kAXErrorSuccess && ch) {
        if (CFGetTypeID(ch) == CFArrayGetTypeID()) {
            CFArrayRef arr = (CFArrayRef)ch;
            CFIndex n = CFArrayGetCount(arr);
            for (CFIndex i = 0; i < n && scan->visited <= 450 && scan->web_url.length == 0 && !ctl_past_deadline(scan->deadline_ns); i++) {
                ctl_ax_scan_browser((AXUIElementRef)CFArrayGetValueAtIndex(arr, i), depth + 1, scan);
            }
        }
        CFRelease(ch);
    }
}

static BOOL ctl_read_tab_via_ax(pid_t pid, NSString **urlOut, NSString **titleOut, NSString **omniboxOut) {
    if (pid <= 0 || !AXIsProcessTrusted()) return NO;
    AXUIElementRef app_el = AXUIElementCreateApplication(pid);
    if (!app_el) return NO;
    AXUIElementSetMessagingTimeout(app_el, 0.15f);
    CFTypeRef win_ref = NULL;
    if (AXUIElementCopyAttributeValue(app_el, kAXFocusedWindowAttribute, &win_ref) != kAXErrorSuccess || !win_ref) {
        CFTypeRef wins = NULL;
        if (AXUIElementCopyAttributeValue(app_el, kAXWindowsAttribute, &wins) == kAXErrorSuccess && wins) {
            if (CFGetTypeID(wins) == CFArrayGetTypeID() && CFArrayGetCount((CFArrayRef)wins) > 0) {
                win_ref = CFRetain(CFArrayGetValueAtIndex((CFArrayRef)wins, 0));
            }
            CFRelease(wins);
        }
    }
    if (!win_ref) {
        CFRelease(app_el);
        return NO;
    }
    AXUIElementSetMessagingTimeout((AXUIElementRef)win_ref, 0.15f);
    NSString *win_title = g2_ax_copy_nsstring((AXUIElementRef)win_ref, kAXTitleAttribute);
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    AxBrowserScan scan = { nil, nil, nil, 0, now ? (now + 120uLL * NSEC_PER_MSEC) : 0uLL };
    ctl_ax_scan_browser((AXUIElementRef)win_ref, 0, &scan);
    CFRelease(win_ref);
    CFRelease(app_el);

    if (titleOut) *titleOut = (scan.web_title.length > 0 ? scan.web_title : (win_title ?: @""));
    if (omniboxOut) *omniboxOut = scan.omnibox_url;
    if (scan.web_url.length > 0) {
        if (urlOut) *urlOut = scan.web_url;
        return YES;
    }
    return NO;
}

// Runs /usr/bin/osascript through gui2_subtask_run_blocking so an Automation prompt can never wedge the UI.
static NSString *run_osascript_bounded(NSString *script, int timeout_ms) {
    int code = -1;
    NSString *out = gui2_subtask_run_blocking(@"/usr/bin/osascript", @[ @"-e", script ],
                                              nil, nil, @"/tmp", nil, (double)timeout_ms / 1000.0, &code);
    return (code == 0 && out.length > 0) ? out : nil;
}

@interface SbCtlTabBox : NSObject
@property (atomic, copy) NSString *rec;
@end
@implementation SbCtlTabBox
@end

static _Atomic bool g_ctl_tab_busy = false;

static dispatch_queue_t ctl_tab_queue(void) {
    static dispatch_queue_t q = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ q = g2_serial_queue("com.kitlangton.switchblade.ctl.tab", QOS_CLASS_USER_INITIATED); });
    return q;
}

uint64_t gui2_ctl_read_active_browser_tab(pid_t prev_pid, uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0) return 0;
    @autoreleasepool {
        pid_t bpid = 0;
        bool is_frontmost = false;
        const G2BrowserSpec *sp = find_active_browser(prev_pid, &bpid, &is_frontmost);
        if (!sp) return 0;
        NSString *appName = [NSString stringWithUTF8String:sp->app_name];
        NSString *bundleId = [NSString stringWithUTF8String:sp->bundle_id];
        if (!appName || !bundleId) return 0;
        bool webkit = sp->webkit_syntax;
        if (atomic_exchange(&g_ctl_tab_busy, true)) return 0;

        SbCtlTabBox *box = [[SbCtlTabBox alloc] init];
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        dispatch_async(ctl_tab_queue(), ^{
            @autoreleasepool {
                uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                NSString *url = nil;
                NSString *title = nil;
                NSString *omnibox = nil;

                // 1. Instant AXWebArea URL read (uses existing Accessibility grant, zero Automation prompt).
                if (!ctl_read_tab_via_ax(bpid, &url, &title, &omnibox)) {
                    // 2. AppleScript fallback: only prompt for the frontmost browser when AX found no
                    // omnibox URL; background fallback browsers are queried only if already granted.
                    bool may_prompt = is_frontmost && omnibox.length == 0;
                    G2AeDecision dec = g2_ae_decide(g2_ae_permission(bundleId, false), may_prompt);
                    if (dec == G2AeAsk && g2_ae_permission(bundleId, true) == noErr) {
                        dec = G2AeRun;
                    }
                    uint64_t elapsed_ms = t0 ? (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / NSEC_PER_MSEC : 0uLL;
                    int script_ms = (elapsed_ms < 600uLL) ? (int)(600uLL - elapsed_ms) : 0;
                    if (script_ms > 500) script_ms = 500;
                    if (dec == G2AeRun && script_ms >= 50) {
                        NSString *script = webkit
                            ? [NSString stringWithFormat:
                                @"tell application id \"%@\" to if (count of windows) > 0 then return (URL of current tab of front window) & (character id 9) & (name of current tab of front window)",
                                bundleId]
                            : [NSString stringWithFormat:
                                @"tell application id \"%@\" to if (count of windows) > 0 then return (URL of active tab of front window) & (character id 9) & (title of active tab of front window)",
                                bundleId];
                        NSString *out = run_osascript_bounded(script, script_ms);
                        for (NSString *line in [(out ?: @"") componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
                            NSString *lowLine = line.lowercaseString;
                            if ([lowLine hasPrefix:@"https://"] || [lowLine hasPrefix:@"http://"]) {
                                NSRange sep = [line rangeOfString:@"\t"];
                                url = sep.location == NSNotFound ? line : [line substringToIndex:sep.location];
                                title = sep.location == NSNotFound ? (title ?: @"") : [line substringFromIndex:sep.location + 1];
                                break;
                            }
                        }
                    }
                }
                // 3. Omnibox AXTextField fallback (works even if Automation is denied and AXWebArea is lazy).
                if (url.length == 0 && omnibox.length > 0) {
                    url = omnibox;
                }
                NSCharacterSet *ws = [NSCharacterSet whitespaceCharacterSet];
                url = [g2_tsv_field_ns(url, 2048) stringByTrimmingCharactersInSet:ws];
                title = [g2_tsv_field_ns(title, 1024) stringByTrimmingCharactersInSet:ws];
                NSString *low = url.lowercaseString;
                if ([low hasPrefix:@"https://"] || [low hasPrefix:@"http://"]) {
                    box.rec = [NSString stringWithFormat:@"%@\t%@\t%@", url, title, appName];
                }
                atomic_store(&g_ctl_tab_busy, false);
                dispatch_semaphore_signal(sem);
            }
        });
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(700uLL * NSEC_PER_MSEC))) != 0) {
            return 0;
        }
        NSString *rec = box.rec;
        return rec.length > 0 ? g2_copy_utf8_out(rec, buf, cap, true) : 0;
    }
}

// ---- Local Unix-Domain Socket Control Server ------------------------------

typedef struct CtlPending {
    uint64_t id;
    char *req;
    size_t req_len;
    char *resp;
    size_t resp_len;
    bool taken;
    bool replied;
    bool fire_and_forget;
    struct CtlPending *next;
} CtlPending;

#define CTL_MAX_QUEUED_URLS 16

static pthread_mutex_t g_ctl_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ctl_cv = PTHREAD_COND_INITIALIZER;
static int             g_ctl_listen_fd = -1;
static int             g_ctl_wake_pipe[2] = { -1, -1 };
static char            g_ctl_sock_path[512] = { 0 };
static pthread_t       g_ctl_thread;
static bool            g_ctl_running = false;
static uint64_t        g_ctl_next_id = 1u;
static CtlPending     *g_ctl_head = NULL;
static uint64_t        g_ctl_host = 0uLL;
static int             g_ctl_queued_urls = 0;

// Queue an OS-delivered deep-link JSON request (`id == 0`, no socket waiter). Works before
// `ctl_start` so cold-launch URLs are preserved, and caps pending entries to prevent floods.
bool switchblade_ctl_enqueue_url(const char *json, size_t len) {
    if (!json || len == 0 || len >= SB_CTL_MAX_URL_REQ) return false;
    char *copy = g2_dup_nul_bytes((const uint8_t *)json, (uint64_t)len);
    if (!copy) return false;
    CtlPending *node = (CtlPending *)calloc(1, sizeof(CtlPending));
    if (!node) { free(copy); return false; }
    node->id = 0uLL;
    node->req = copy;
    node->req_len = len;
    node->fire_and_forget = true;
    pthread_mutex_lock(&g_ctl_mu);
    if (g_ctl_queued_urls >= CTL_MAX_QUEUED_URLS) {
        pthread_mutex_unlock(&g_ctl_mu);
        free(copy);
        free(node);
        return false;
    }
    if (!g_ctl_head) {
        g_ctl_head = node;
    } else {
        CtlPending *cur = g_ctl_head;
        while (cur->next) cur = cur->next;
        cur->next = node;
    }
    g_ctl_queued_urls++;
    pthread_mutex_unlock(&g_ctl_mu);
    return true;
}

bool switchblade_ctl_has_pending_url(void) {
    pthread_mutex_lock(&g_ctl_mu);
    bool any = g_ctl_queued_urls > 0;
    pthread_mutex_unlock(&g_ctl_mu);
    return any;
}

static bool ctl_set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD, 0);
    return flags >= 0 && fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

static bool ctl_write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = send(fd, buf + off, len - off, 0);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (w == 0) return false;
        off += (size_t)w;
    }
    return true;
}

static ptrdiff_t ctl_recv_cb(void *ctx, char *buf, size_t len) {
    ssize_t r = recv(*(const int *)ctx, buf, len, 0);
    if (r < 0) return errno == EINTR ? -2 : -1;
    return (ptrdiff_t)r;
}

static void ctl_handle_client(int cfd) {
    uid_t peer_uid = (uid_t)-1;
    gid_t peer_gid = (gid_t)-1;
    if (getpeereid(cfd, &peer_uid, &peer_gid) != 0 || peer_uid != geteuid()) {
        close(cfd);
        return;
    }
    int one = 1;
    setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    size_t req_len = 0;
    SbCtlReadStatus rstat = SB_CTL_READ_EOF_OR_ERR;
    char *req_buf = sb_ctl_read_line_alloc(ctl_recv_cb, &cfd, SB_CTL_MAX_REQ, &req_len, &rstat);
    if (!req_buf) {
        if (rstat == SB_CTL_READ_TOO_LARGE) {
            (void)ctl_write_all(cfd, SB_CTL_ERR_REQ_TOO_LARGE_NL, sizeof(SB_CTL_ERR_REQ_TOO_LARGE_NL) - 1);
            (void)shutdown(cfd, SHUT_WR);
        }
        close(cfd);
        return;
    }

    CtlPending *node = (CtlPending *)calloc(1, sizeof(CtlPending));
    if (!node) {
        free(req_buf);
        close(cfd);
        return;
    }
    node->req = req_buf;
    node->req_len = req_len;

    uint64_t h = 0uLL;
    pthread_mutex_lock(&g_ctl_mu);
    if (!g_ctl_running) {
        pthread_mutex_unlock(&g_ctl_mu);
        free(req_buf);
        free(node);
        close(cfd);
        return;
    }
    node->id = g_ctl_next_id++;
    node->next = NULL;
    if (!g_ctl_head) {
        g_ctl_head = node;
    } else {
        CtlPending *cur = g_ctl_head;
        while (cur->next) cur = cur->next;
        cur->next = node;
    }
    h = g_ctl_host;
    pthread_mutex_unlock(&g_ctl_mu);

    if (h) switchblade_desktop_notify_host(h, SWITCHBLADE_MENU_CONTROL_REQ);

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 5;

    pthread_mutex_lock(&g_ctl_mu);
    while (!node->replied && g_ctl_running) {
        if (pthread_cond_timedwait(&g_ctl_cv, &g_ctl_mu, &ts) == ETIMEDOUT) break;
    }
    // Detach node from queue before freeing.
    CtlPending **pp = &g_ctl_head;
    while (*pp) {
        if (*pp == node) {
            *pp = node->next;
            break;
        }
        pp = &(*pp)->next;
    }
    char *resp = node->resp;
    size_t resp_len = node->resp_len;
    bool replied = node->replied;
    pthread_mutex_unlock(&g_ctl_mu);

    if (replied && resp && resp_len > 0) {
        ctl_write_all(cfd, resp, resp_len);
        ctl_write_all(cfd, "\n", 1);
    } else {
        static const char kTimeout[] = "{\"ok\":false,\"error\":\"timeout\"}\n";
        ctl_write_all(cfd, kTimeout, sizeof(kTimeout) - 1);
    }
    free(resp);
    free(node->req);
    free(node);
    close(cfd);
}

static int g_ctl_inflight = 0;
#define CTL_MAX_INFLIGHT 16

static void *ctl_accept_thread(void *arg) {
    (void)arg;
    while (1) {
        pthread_mutex_lock(&g_ctl_mu);
        int lfd = g_ctl_listen_fd;
        int wfd = g_ctl_wake_pipe[0];
        bool run = g_ctl_running;
        pthread_mutex_unlock(&g_ctl_mu);
        if (!run || lfd < 0) break;

        struct pollfd pfds[2] = {
            { .fd = lfd, .events = POLLIN, .revents = 0 },
            { .fd = wfd, .events = POLLIN, .revents = 0 },
        };
        nfds_t nfds = wfd >= 0 ? 2 : 1;
        int pr = poll(pfds, nfds, -1);
        if (pr <= 0) continue;
        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) break;
        if ((pfds[0].revents & POLLIN) == 0) continue;
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            break;
        }
        if (!ctl_set_cloexec(cfd)) {
            close(cfd);
            continue;
        }
        pthread_mutex_lock(&g_ctl_mu);
        if (!g_ctl_running || g_ctl_inflight >= CTL_MAX_INFLIGHT) {
            pthread_mutex_unlock(&g_ctl_mu);
            close(cfd);
            continue;
        }
        g_ctl_inflight++;
        pthread_mutex_unlock(&g_ctl_mu);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            @autoreleasepool { ctl_handle_client(cfd); }
            pthread_mutex_lock(&g_ctl_mu);
            g_ctl_inflight--;
            pthread_cond_broadcast(&g_ctl_cv);
            pthread_mutex_unlock(&g_ctl_mu);
        });
    }
    return NULL;
}

uint64_t switchblade_mac_ctl_start(uint64_t host, const uint8_t *path, uint64_t path_len) {
    uint64_t h = switchblade_desktop_attached_host(host);
    char sock_path[512];
    if (!h || !g2_copy_nul_bytes(sock_path, sizeof(sock_path), path, path_len) ||
        path_len >= sizeof(g_ctl_sock_path)) return 0;
    pthread_mutex_lock(&g_ctl_mu);
    if (g_ctl_running) {
        pthread_mutex_unlock(&g_ctl_mu);
        return 1;
    }
    pthread_mutex_unlock(&g_ctl_mu);
    @autoreleasepool {

        // Create parent directories with private permissions.
        NSString *nsPath = [NSString stringWithUTF8String:sock_path];
        NSString *parent = [nsPath stringByDeletingLastPathComponent];
        if (parent.length > 0) {
            [[NSFileManager defaultManager] createDirectoryAtPath:parent
                                      withIntermediateDirectories:YES
                                                       attributes:@{ NSFilePosixPermissions: @0700 }
                                                            error:nil];
        }

        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        if (path_len >= sizeof(addr.sun_path)) return 0;
        memcpy(addr.sun_path, sock_path, (size_t)path_len + 1);

        // Probe existing socket with non-blocking connect() so a live instance is never stolen;
        // only unlink stale socket files (ECONNREFUSED / ENOENT).
        struct stat sock_st;
        if (lstat(sock_path, &sock_st) == 0) {
            if (!S_ISSOCK(sock_st.st_mode)) return 0;
            int pfd = socket(AF_UNIX, SOCK_STREAM, 0);
            if (pfd < 0) return 0;
            (void)ctl_set_cloexec(pfd);
            int pflags = fcntl(pfd, F_GETFL, 0);
            if (pflags >= 0) (void)fcntl(pfd, F_SETFL, pflags | O_NONBLOCK);
            int cr = connect(pfd, (struct sockaddr *)&addr, sizeof(addr));
            int cerr = errno;
            close(pfd);
            if (cr == 0 || (cerr != ECONNREFUSED && cerr != ENOENT)) {
                return 0;
            }
            unlink(sock_path);
        } else if (errno != ENOENT) {
            return 0;
        }

        int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (lfd < 0) return 0;
        if (!ctl_set_cloexec(lfd)) { close(lfd); return 0; }
        (void)fchmod(lfd, 0600);
        if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            close(lfd);
            return 0;
        }
        chmod(sock_path, 0600);
        if (listen(lfd, 8) != 0) {
            close(lfd);
            unlink(sock_path);
            return 0;
        }

        int wpipe[2] = { -1, -1 };
        if (pipe(wpipe) == 0) {
            (void)ctl_set_cloexec(wpipe[0]);
            (void)ctl_set_cloexec(wpipe[1]);
            int rfl = fcntl(wpipe[0], F_GETFL, 0);
            int wfl = fcntl(wpipe[1], F_GETFL, 0);
            if (rfl >= 0) (void)fcntl(wpipe[0], F_SETFL, rfl | O_NONBLOCK);
            if (wfl >= 0) (void)fcntl(wpipe[1], F_SETFL, wfl | O_NONBLOCK);
        }

        pthread_mutex_lock(&g_ctl_mu);
        if (g_ctl_running) {
            pthread_mutex_unlock(&g_ctl_mu);
            if (wpipe[0] >= 0) { close(wpipe[0]); close(wpipe[1]); }
            close(lfd);
            return 1;
        }
        g_ctl_listen_fd = lfd;
        g_ctl_wake_pipe[0] = wpipe[0];
        g_ctl_wake_pipe[1] = wpipe[1];
        memcpy(g_ctl_sock_path, sock_path, (size_t)path_len + 1);
        g_ctl_host = h;
        g_ctl_running = true;
        int rc = pthread_create(&g_ctl_thread, NULL, ctl_accept_thread, NULL);
        if (rc != 0) {
            g_ctl_running = false;
            g_ctl_listen_fd = -1;
            g_ctl_wake_pipe[0] = -1;
            g_ctl_wake_pipe[1] = -1;
            pthread_mutex_unlock(&g_ctl_mu);
            if (wpipe[0] >= 0) { close(wpipe[0]); close(wpipe[1]); }
            close(lfd);
            unlink(sock_path);
            return 0;
        }
        pthread_mutex_unlock(&g_ctl_mu);
        return 1;
    }
}

uint64_t switchblade_mac_ctl_take(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap < 32) return 0;
    pthread_mutex_lock(&g_ctl_mu);
    CtlPending **pp = &g_ctl_head;
    while (*pp && (*pp)->taken) pp = &(*pp)->next;
    CtlPending *cur = *pp;
    if (!cur) {
        pthread_mutex_unlock(&g_ctl_mu);
        return 0;
    }
    char hbuf[32];
    int hdr = snprintf(hbuf, sizeof(hbuf), "%llu\t", (unsigned long long)cur->id);
    if (hdr <= 0) {
        pthread_mutex_unlock(&g_ctl_mu);
        return 0;
    }
    uint64_t out_len = (uint64_t)hdr + (uint64_t)cur->req_len;
    if (out_len + 1u > cap) {
        pthread_mutex_unlock(&g_ctl_mu);
        return out_len + 1u;
    }
    cur->taken = true;
    memcpy(buf, hbuf, (size_t)hdr);
    memcpy(buf + hdr, cur->req, cur->req_len);
    buf[out_len] = '\0';
    CtlPending *to_free = NULL;
    if (cur->fire_and_forget) {
        *pp = cur->next;
        if (g_ctl_queued_urls > 0) g_ctl_queued_urls--;
        to_free = cur;
    }
    pthread_mutex_unlock(&g_ctl_mu);
    if (to_free) {
        free(to_free->req);
        free(to_free);
    }
    return out_len;
}

uint64_t switchblade_mac_ctl_reply(uint64_t host, uint64_t req_id, const uint8_t *resp, uint64_t resp_len) {
    (void)host;
    if (resp_len > SB_CTL_MAX_RESP) {
        resp = (const uint8_t *)SB_CTL_ERR_RESP_TOO_LARGE;
        resp_len = sizeof(SB_CTL_ERR_RESP_TOO_LARGE) - 1u;
    }
    char *copy = g2_dup_nul_bytes(resp, resp_len);
    if (!copy) return 0;

    pthread_mutex_lock(&g_ctl_mu);
    CtlPending *cur = g_ctl_head;
    bool matched = false;
    while (cur) {
        if (cur->id == req_id) {
            free(cur->resp);
            cur->resp = copy;
            cur->resp_len = (size_t)resp_len;
            cur->replied = true;
            matched = true;
            break;
        }
        cur = cur->next;
    }
    if (matched) pthread_cond_broadcast(&g_ctl_cv);
    pthread_mutex_unlock(&g_ctl_mu);
    if (!matched) free(copy);
    return matched ? 1 : 0;
}

uint64_t switchblade_mac_ctl_stop(uint64_t host) {
    (void)host;
    pthread_t th;
    bool was_running = false;
    int close_lfd = -1;
    int wake_r = -1;
    int wake_w = -1;
    char sock_path[512] = { 0 };
    pthread_mutex_lock(&g_ctl_mu);
    if (g_ctl_running) {
        was_running = true;
        g_ctl_running = false;
        th = g_ctl_thread;
        close_lfd = g_ctl_listen_fd;
        wake_r = g_ctl_wake_pipe[0];
        wake_w = g_ctl_wake_pipe[1];
        g_ctl_listen_fd = -1;
        g_ctl_wake_pipe[0] = -1;
        g_ctl_wake_pipe[1] = -1;
        memcpy(sock_path, g_ctl_sock_path, sizeof(sock_path));
        g_ctl_sock_path[0] = '\0';
        if (wake_w >= 0) {
            uint8_t b = 1u;
            (void)write(wake_w, &b, 1);
        }
        pthread_cond_broadcast(&g_ctl_cv);
    }
    pthread_mutex_unlock(&g_ctl_mu);
    if (was_running) {
        pthread_join(th, NULL);
        // Unlink while still holding the listening fd so we never remove a replacement socket.
        if (sock_path[0] != '\0') unlink(sock_path);
        if (close_lfd >= 0) close(close_lfd);
        if (wake_r >= 0) close(wake_r);
        if (wake_w >= 0) close(wake_w);
        pthread_mutex_lock(&g_ctl_mu);
        while (g_ctl_inflight > 0) pthread_cond_wait(&g_ctl_cv, &g_ctl_mu);
        CtlPending **pp = &g_ctl_head;
        while (*pp) {
            if ((*pp)->fire_and_forget) {
                CtlPending *dead = *pp;
                *pp = dead->next;
                free(dead->req);
                free(dead);
            } else {
                pp = &(*pp)->next;
            }
        }
        g_ctl_queued_urls = 0;
        pthread_mutex_unlock(&g_ctl_mu);
    }
    return 1uLL;
}

// ---- Client & Stdio Helpers (used by CLI subcommands and `Switchblade mcp`) ----

uint64_t switchblade_mac_ctl_call(
    const uint8_t *path, uint64_t path_len,
    const uint8_t *req, uint64_t req_len,
    uint8_t *out, uint64_t out_cap
) {
    if (!path || path_len == 0 || !req || !out || out_cap == 0) return 0;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (!g2_copy_nul_bytes(addr.sun_path, sizeof(addr.sun_path), path, path_len)) return 0;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    (void)ctl_set_cloexec(fd);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return 0;
    }
    if (req_len > SB_CTL_MAX_REQ) {
        close(fd);
        return sb_ctl_copy_err(out, out_cap, SB_CTL_ERR_REQ_TOO_LARGE, sizeof(SB_CTL_ERR_REQ_TOO_LARGE) - 1u);
    }
    if (!ctl_write_all(fd, (const char *)req, (size_t)req_len) || !ctl_write_all(fd, "\n", 1)) {
        close(fd);
        return 0;
    }
    SbCtlReadStatus rstat = SB_CTL_READ_EOF_OR_ERR;
    size_t n = sb_ctl_read_line_into(ctl_recv_cb, &fd, (char *)out, (size_t)out_cap, &rstat);
    close(fd);
    if (rstat == SB_CTL_READ_TOO_LARGE) {
        return sb_ctl_copy_err(out, out_cap, SB_CTL_ERR_RESP_TOO_LARGE, sizeof(SB_CTL_ERR_RESP_TOO_LARGE) - 1u);
    }
    return (uint64_t)n;
}

uint64_t switchblade_mac_stdin_readline(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0) return 0;
    size_t len = 0;
    int c = 0;
    bool got_any = false;
    while ((c = fgetc(stdin)) != EOF) {
        got_any = true;
        if (c == '\n') break;
        if (c != '\r' && len < (size_t)cap) {
            buf[len++] = (uint8_t)c;
        }
    }
    if (!got_any && c == EOF) return 0;
    return (uint64_t)len + 1u;
}
