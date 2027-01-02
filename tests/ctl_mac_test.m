// Standalone regression test for libs/switchblade_host/mac/ctl_mac.m and the
// macOS self-update relaunch fd-inheritance contract (#357).
//
// Verifies:
//   1. switchblade_mac_ctl_start sets FD_CLOEXEC on the listening socket and wake pipe.
//   2. Accepted client sockets receive FD_CLOEXEC before ctl_handle_client runs.
//   3. A detached /bin/sh helper spawned before _exit(0) does not inherit the listening
//      socket, so a replacement process can bind the same control.sock while the helper
//      is still alive (both via FD_CLOEXEC alone and via POSIX_SPAWN_CLOEXEC_DEFAULT).
//   4. switchblade_mac_ctl_stop unlinks its socket before closing the listener and draining
//      in-flight clients, so it never unlinks a replacement socket bound during drain.
//
// Compile & run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework ApplicationServices -framework CoreGraphics \
//     tests/ctl_mac_test.m -o /tmp/sb_ctl_mac_test && /tmp/sb_ctl_mac_test
#import <Cocoa/Cocoa.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static _Atomic int g_accepted_fd_flags = -1;
static _Atomic int g_accepted_count = 0;

static int real_getpeereid(int fd, uid_t *euid, gid_t *egid) {
    return getpeereid(fd, euid, egid);
}

static int test_getpeereid(int fd, uid_t *euid, gid_t *egid) {
    int flags = fcntl(fd, F_GETFD, 0);
    atomic_store(&g_accepted_fd_flags, flags);
    atomic_fetch_add(&g_accepted_count, 1);
    return real_getpeereid(fd, euid, egid);
}

#define getpeereid test_getpeereid
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "ctl_mac.m"
#pragma clang diagnostic pop
#undef getpeereid

uint64_t switchblade_desktop_attached_host(uint64_t host) {
    return host;
}

void switchblade_desktop_notify_host(uint64_t host, int32_t menu_a) {
    (void)host;
    (void)menu_a;
}

OSStatus g2_ae_permission(NSString *target_id, bool ask_user) {
    (void)target_id;
    (void)ask_user;
    return procNotFound;
}

NSString *gui2_subtask_run_blocking(
    NSString *exe_path,
    NSArray<NSString *> *args,
    NSData *stdin_data,
    NSString *cwd_str,
    NSString *fallback_cwd,
    NSDictionary<NSString *, NSString *> *extra_env,
    double timeout_s,
    int *exit_code
) {
    (void)exe_path; (void)args; (void)stdin_data; (void)cwd_str;
    (void)fallback_cwd; (void)extra_env; (void)timeout_s;
    if (exit_code) *exit_code = 1;
    return @"";
}

static void sleep_ms(int ms) {
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static bool wait_for_pid_file(const char *path, pid_t *out_pid) {
    for (int i = 0; i < 200; i++) {
        FILE *fp = fopen(path, "r");
        if (fp) {
            long pid = 0;
            int got = fscanf(fp, "%ld", &pid);
            fclose(fp);
            if (got == 1 && pid > 1) {
                *out_pid = (pid_t)pid;
                return true;
            }
        }
        sleep_ms(10);
    }
    return false;
}

static int spawn_detached_sleeper(const char *pid_file, short spawn_flags) {
    static const char *kScript = "printf '%d\\n' \"$$\" > \"$1.tmp\" && mv \"$1.tmp\" \"$1\" && sleep 10";
    char *argv[] = {
        "/bin/sh", "-c", (char *)kScript, "sb-ctl-test-helper", (char *)pid_file, NULL
    };
    posix_spawnattr_t attr;
    assert(posix_spawnattr_init(&attr) == 0);
    assert(posix_spawnattr_setflags(&attr, spawn_flags) == 0);
    posix_spawn_file_actions_t fa;
    assert(posix_spawn_file_actions_init(&fa) == 0);
    assert(posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0) == 0);
    assert(posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0) == 0);
    assert(posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0) == 0);
    pid_t child = 0;
    int sp = posix_spawn(&child, "/bin/sh", &fa, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    return sp;
}

static int connect_unix(const char *sock_path) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    assert(strlen(sock_path) < sizeof(addr.sun_path));
    memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    return fd;
}

static int run_old_instance_child(const char *mode, const char *sock_path, const char *pid_file) {
    if (strcmp(mode, "ctl-setsid-only") == 0) {
        // Start the real control server, then spawn a helper WITHOUT POSIX_SPAWN_CLOEXEC_DEFAULT
        // and _exit(0) without calling ctl_stop. FD_CLOEXEC alone must keep the socket uninherited.
        if (switchblade_mac_ctl_start(1, (const uint8_t *)sock_path, strlen(sock_path)) != 1) {
            return 2;
        }
        if (spawn_detached_sleeper(pid_file, POSIX_SPAWN_SETSID) != 0) return 3;
    } else if (strcmp(mode, "raw-cloexec-default") == 0) {
        // Create a raw listening socket WITHOUT FD_CLOEXEC, then spawn with the updater's
        // POSIX_SPAWN_SETSID | POSIX_SPAWN_CLOEXEC_DEFAULT flags and _exit(0).
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1);
        int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (lfd < 0) return 4;
        if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) return 5;
        if (listen(lfd, 8) != 0) return 6;
        if (spawn_detached_sleeper(pid_file, POSIX_SPAWN_SETSID | POSIX_SPAWN_CLOEXEC_DEFAULT) != 0) return 7;
    } else {
        return 8;
    }
    pid_t helper_pid = 0;
    if (!wait_for_pid_file(pid_file, &helper_pid)) return 9;
    _exit(0);
}

static void run_relaunch_handoff_case(const char *self_exe, const char *dir, const char *mode) {
    char sock_path[256];
    char pid_file[256];
    snprintf(sock_path, sizeof(sock_path), "%s/%s.sock", dir, mode);
    snprintf(pid_file, sizeof(pid_file), "%s/%s.pid", dir, mode);

    char *argv[] = {
        (char *)self_exe, "--old-instance", (char *)mode, sock_path, pid_file, NULL
    };
    pid_t old_pid = 0;
    assert(posix_spawn(&old_pid, self_exe, NULL, NULL, argv, environ) == 0);
    int status = 0;
    assert(waitpid(old_pid, &status, 0) == old_pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    pid_t helper_pid = 0;
    assert(wait_for_pid_file(pid_file, &helper_pid));
    // Helper is still alive, just like update_mac.m's `sleep 2` window.
    assert(kill(helper_pid, 0) == 0);

    // Replacement process must be able to take over the stale socket immediately.
    assert(switchblade_mac_ctl_start(1, (const uint8_t *)sock_path, strlen(sock_path)) == 1);
    assert(switchblade_mac_ctl_stop(1) == 1);

    struct stat st;
    assert(lstat(sock_path, &st) == -1 && errno == ENOENT);

    // Clean up the detached helper process group (it ran with POSIX_SPAWN_SETSID).
    (void)kill(-helper_pid, SIGTERM);
    (void)kill(helper_pid, SIGTERM);
    (void)unlink(pid_file);
}

static void *stop_thread_main(void *arg) {
    (void)arg;
    assert(switchblade_mac_ctl_stop(1) == 1);
    return NULL;
}

static void test_cloexec_and_stop_unlink_order(const char *dir) {
    char sock_path[256];
    snprintf(sock_path, sizeof(sock_path), "%s/control.sock", dir);

    assert(switchblade_mac_ctl_start(1, (const uint8_t *)sock_path, strlen(sock_path)) == 1);

    pthread_mutex_lock(&g_ctl_mu);
    int lfd = g_ctl_listen_fd;
    int wr = g_ctl_wake_pipe[0];
    int ww = g_ctl_wake_pipe[1];
    pthread_mutex_unlock(&g_ctl_mu);

    assert(lfd >= 0 && (fcntl(lfd, F_GETFD, 0) & FD_CLOEXEC) != 0);
    assert(wr >= 0 && (fcntl(wr, F_GETFD, 0) & FD_CLOEXEC) != 0);
    assert(ww >= 0 && (fcntl(ww, F_GETFD, 0) & FD_CLOEXEC) != 0);

    // Connect a client and hold it open without sending a newline so ctl_handle_client
    // stays in flight inside recv().
    atomic_store(&g_accepted_fd_flags, -1);
    atomic_store(&g_accepted_count, 0);
    int cfd = connect_unix(sock_path);
    assert(cfd >= 0);
    for (int i = 0; i < 200 && atomic_load(&g_accepted_count) == 0; i++) sleep_ms(10);
    assert(atomic_load(&g_accepted_count) == 1);
    int cflags = atomic_load(&g_accepted_fd_flags);
    assert(cflags >= 0 && (cflags & FD_CLOEXEC) != 0);

    // Stop from a background thread; the socket path must be unlinked before the
    // in-flight client finishes draining, and a replacement socket bound at the same
    // path during the drain must survive when ctl_stop returns.
    pthread_t stop_th;
    assert(pthread_create(&stop_th, NULL, stop_thread_main, NULL) == 0);
    struct stat st;
    bool unlinked = false;
    for (int i = 0; i < 200; i++) {
        if (lstat(sock_path, &st) == -1 && errno == ENOENT) {
            unlinked = true;
            break;
        }
        sleep_ms(5);
    }
    assert(unlinked);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1);
    int repl_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(repl_fd >= 0);
    assert(bind(repl_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);

    // Release the in-flight client so ctl_stop completes immediately.
    close(cfd);
    assert(pthread_join(stop_th, NULL) == 0);

    // Replacement socket must still be present.
    assert(lstat(sock_path, &st) == 0 && S_ISSOCK(st.st_mode));
    close(repl_fd);
    assert(unlink(sock_path) == 0);
}

typedef struct {
    const char *data;
    size_t len;
    size_t pos;
    size_t step;
    bool inject_eintr;
} FakeRecv;

static ptrdiff_t fake_recv_cb(void *ctx, char *buf, size_t len) {
    FakeRecv *f = (FakeRecv *)ctx;
    if (f->inject_eintr) { f->inject_eintr = false; return -2; }
    if (f->pos >= f->len) return 0;
    size_t take = f->len - f->pos;
    if (take > len) take = len;
    if (f->step > 0 && take > f->step) take = f->step;
    memcpy(buf, f->data + f->pos, take);
    f->pos += take;
    return (ptrdiff_t)take;
}

static void test_ctl_framing_unit(void) {
    SbCtlReadStatus st = SB_CTL_READ_EOF_OR_ERR;
    size_t out_len = 0;

    // Immediate EOF allocates nothing and reports EOF.
    FakeRecv empty = { "", 0, 0, 0, false };
    assert(sb_ctl_read_line_alloc(fake_recv_cb, &empty, 16, &out_len, &st) == NULL);
    assert(st == SB_CTL_READ_EOF_OR_ERR && out_len == 0);

    // Exact max_len with CRLF and an EINTR retry succeeds.
    FakeRecv exact = { "{\"a\":\"1234\"}\r\n", 14, 0, 3, true };
    char *got = sb_ctl_read_line_alloc(fake_recv_cb, &exact, 12, &out_len, &st);
    assert(got != NULL && st == SB_CTL_READ_OK && out_len == 12);
    assert(strcmp(got, "{\"a\":\"1234\"}") == 0);
    free(got);

    // One byte past max_len reports TOO_LARGE.
    FakeRecv over = { "{\"a\":\"12345\"}\n", 14, 0, 0, false };
    assert(sb_ctl_read_line_alloc(fake_recv_cb, &over, 12, &out_len, &st) == NULL);
    assert(st == SB_CTL_READ_TOO_LARGE);

    // Truncated EOF without closing brace fails instead of returning partial JSON.
    FakeRecv trunc = { "{\"ok\":true,\"d\":\"ab", 18, 0, 0, false };
    char small[32];
    assert(sb_ctl_read_line_into(fake_recv_cb, &trunc, small, sizeof(small), &st) == 0);
    assert(st == SB_CTL_READ_EOF_OR_ERR && small[0] == '\0');

    // Fixed-buffer overflow sets TOO_LARGE and never returns a truncated prefix.
    FakeRecv big = { "{\"ok\":true,\"d\":\"abcdef\"}\n", 25, 0, 5, false };
    assert(sb_ctl_read_line_into(fake_recv_cb, &big, small, 16, &st) == 0);
    assert(st == SB_CTL_READ_TOO_LARGE && small[0] == '\0');

    // OS deep-link queue keeps its 64 KiB bound.
    char *huge_url = (char *)malloc(SB_CTL_MAX_URL_REQ);
    assert(huge_url != NULL);
    memset(huge_url, 'u', SB_CTL_MAX_URL_REQ);
    assert(!switchblade_ctl_enqueue_url(huge_url, SB_CTL_MAX_URL_REQ));
    free(huge_url);
}

typedef struct {
    const char *sock;
    const uint8_t *req;
    size_t req_len;
    uint8_t *out;
    size_t out_cap;
    uint64_t ret;
} CtlCallJob;

static void *ctl_call_worker(void *arg) {
    CtlCallJob *j = (CtlCallJob *)arg;
    j->ret = switchblade_mac_ctl_call(
        (const uint8_t *)j->sock, strlen(j->sock),
        j->req, (uint64_t)j->req_len, j->out, (uint64_t)j->out_cap);
    return NULL;
}

static uint64_t wait_take_growing(uint8_t **out_buf, size_t *out_len, bool *saw_grow) {
    uint8_t probe[4096];
    *saw_grow = false;
    for (int i = 0; i < 400; i++) {
        uint64_t n = switchblade_mac_ctl_take(1, probe, sizeof(probe));
        if (n == 0) { sleep_ms(5); continue; }
        uint8_t *buf = NULL;
        uint64_t got = 0;
        if (n <= sizeof(probe)) {
            buf = (uint8_t *)malloc((size_t)n + 1u);
            assert(buf != NULL);
            memcpy(buf, probe, (size_t)n);
            buf[n] = '\0';
            got = n;
        } else {
            *saw_grow = true;
            buf = (uint8_t *)malloc((size_t)n);
            assert(buf != NULL);
            got = switchblade_mac_ctl_take(1, buf, n);
            assert(got > 0 && got < n);
        }
        char *tab = memchr(buf, '\t', (size_t)got);
        assert(tab != NULL);
        uint64_t id = strtoull((const char *)buf, NULL, 10);
        *out_buf = buf;
        *out_len = (size_t)got;
        return id;
    }
    return 0;
}

static char *make_json_payload(const char *prefix, size_t total_len) {
    size_t plen = strlen(prefix);
    assert(total_len > plen + 2u);
    char *s = (char *)malloc(total_len + 1u);
    assert(s != NULL);
    memcpy(s, prefix, plen);
    memset(s + plen, 'x', total_len - plen - 2u);
    s[total_len - 2u] = '"';
    s[total_len - 1u] = '}';
    s[total_len] = '\0';
    return s;
}

static void test_ctl_large_and_oversize(const char *dir) {
    char sock_path[256];
    snprintf(sock_path, sizeof(sock_path), "%s/size.sock", dir);

    // Missing socket still returns 0 even for an oversized request.
    size_t over_req_len = (size_t)SB_CTL_MAX_REQ + 1u;
    char *over_req = make_json_payload("{\"op\":\"x\",\"v\":\"", over_req_len);
    uint8_t err_out[256];
    assert(switchblade_mac_ctl_call((const uint8_t *)sock_path, strlen(sock_path),
        (const uint8_t *)over_req, over_req_len, err_out, sizeof(err_out)) == 0u);

    assert(switchblade_mac_ctl_start(1, (const uint8_t *)sock_path, strlen(sock_path)) == 1);

    // 1. Request > 64 KiB (70 KB) and response > 256 KiB (350 KB) round-trip intact (#1388, #1389).
    const size_t req_len = 70000u;
    const size_t resp_len = 350000u;
    char *req = make_json_payload("{\"op\":\"snippets.add\",\"content\":\"", req_len);
    char *resp = make_json_payload("{\"ok\":true,\"data\":\"", resp_len);
    size_t out_cap = (size_t)SB_CTL_MAX_RESP + 1u;
    uint8_t *out = (uint8_t *)malloc(out_cap);
    assert(out != NULL);

    CtlCallJob job = { sock_path, (const uint8_t *)req, req_len, out, out_cap, 0 };
    pthread_t th;
    assert(pthread_create(&th, NULL, ctl_call_worker, &job) == 0);
    uint8_t *taken = NULL;
    size_t taken_len = 0;
    bool saw_grow = false;
    uint64_t id = wait_take_growing(&taken, &taken_len, &saw_grow);
    assert(id > 0 && saw_grow);
    char *tab = memchr(taken, '\t', taken_len);
    size_t body_len = taken_len - (size_t)(tab + 1 - (char *)taken);
    assert(body_len == req_len && memcmp(tab + 1, req, req_len) == 0);
    free(taken);
    assert(switchblade_mac_ctl_reply(1, id, (const uint8_t *)resp, resp_len) == 1);
    assert(pthread_join(th, NULL) == 0);
    assert(job.ret == resp_len && memcmp(out, resp, resp_len) == 0);
    free(req);
    free(resp);

    // 2. Response > SB_CTL_MAX_RESP returns a JSON error instead of truncated JSON.
    const char *ping = "{\"op\":\"status\"}";
    size_t over_resp_len = (size_t)SB_CTL_MAX_RESP + 1u;
    char *over_resp = make_json_payload("{\"ok\":true,\"data\":\"", over_resp_len);
    job = (CtlCallJob){ sock_path, (const uint8_t *)ping, strlen(ping), out, out_cap, 0 };
    assert(pthread_create(&th, NULL, ctl_call_worker, &job) == 0);
    id = wait_take_growing(&taken, &taken_len, &saw_grow);
    assert(id > 0 && !saw_grow);
    free(taken);
    assert(switchblade_mac_ctl_reply(1, id, (const uint8_t *)over_resp, over_resp_len) == 1);
    assert(pthread_join(th, NULL) == 0);
    assert(job.ret == sizeof(SB_CTL_ERR_RESP_TOO_LARGE) - 1u);
    assert(memcmp(out, SB_CTL_ERR_RESP_TOO_LARGE, job.ret) == 0);
    free(over_resp);

    // 3. Client buffer smaller than server reply returns JSON error, not truncated JSON or 0.
    char *mid_resp = make_json_payload("{\"ok\":true,\"data\":\"", 1024u);
    job = (CtlCallJob){ sock_path, (const uint8_t *)ping, strlen(ping), err_out, sizeof(err_out), 0 };
    assert(pthread_create(&th, NULL, ctl_call_worker, &job) == 0);
    id = wait_take_growing(&taken, &taken_len, &saw_grow);
    assert(id > 0);
    free(taken);
    assert(switchblade_mac_ctl_reply(1, id, (const uint8_t *)mid_resp, 1024u) == 1);
    assert(pthread_join(th, NULL) == 0);
    assert(job.ret == sizeof(SB_CTL_ERR_RESP_TOO_LARGE) - 1u);
    assert(memcmp(err_out, SB_CTL_ERR_RESP_TOO_LARGE, job.ret) == 0);
    free(mid_resp);

    // 4. Client request > SB_CTL_MAX_REQ against a live server returns JSON error (not 0).
    uint64_t r = switchblade_mac_ctl_call((const uint8_t *)sock_path, strlen(sock_path),
        (const uint8_t *)over_req, over_req_len, err_out, sizeof(err_out));
    assert(r == sizeof(SB_CTL_ERR_REQ_TOO_LARGE) - 1u);
    assert(memcmp(err_out, SB_CTL_ERR_REQ_TOO_LARGE, r) == 0);

    // 5. Raw socket client sending > SB_CTL_MAX_REQ gets SB_CTL_ERR_REQ_TOO_LARGE_NL.
    int raw_fd = connect_unix(sock_path);
    assert(raw_fd >= 0);
    int one = 1;
    setsockopt(raw_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    (void)ctl_write_all(raw_fd, over_req, over_req_len);
    (void)ctl_write_all(raw_fd, "\n", 1);
    SbCtlReadStatus rst = SB_CTL_READ_EOF_OR_ERR;
    size_t rn = sb_ctl_read_line_into(ctl_recv_cb, &raw_fd, (char *)err_out, sizeof(err_out), &rst);
    close(raw_fd);
    assert(rst == SB_CTL_READ_OK && rn == sizeof(SB_CTL_ERR_REQ_TOO_LARGE) - 1u);
    assert(memcmp(err_out, SB_CTL_ERR_REQ_TOO_LARGE, rn) == 0);

    free(over_req);
    free(out);
    assert(switchblade_mac_ctl_stop(1) == 1);
}
int main(int argc, char **argv) {
    if (argc == 5 && strcmp(argv[1], "--old-instance") == 0) {
        return run_old_instance_child(argv[2], argv[3], argv[4]);
    }
    @autoreleasepool {
        char tmpl[] = "/tmp/sb-ctl-test-XXXXXX";
        char *dir = mkdtemp(tmpl);
        assert(dir != NULL);

        test_ctl_framing_unit();
        test_ctl_large_and_oversize(dir);
        test_cloexec_and_stop_unlink_order(dir);
        run_relaunch_handoff_case(argv[0], dir, "ctl-setsid-only");
        run_relaunch_handoff_case(argv[0], dir, "raw-cloexec-default");

        assert(rmdir(dir) == 0);
        printf("ctl_mac_test: ok\n");
    }
    return 0;
}
