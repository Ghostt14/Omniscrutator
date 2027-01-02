// Unit and fake-socket IPC tests for Linux Hyprland window management (no display required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/wm_linux_test.c libs/gui2/linux/os_linux_wm.c \
//     $(pkg-config --cflags --libs xcb) -lpthread -lm \
//     -o .build/wm_linux_test && .build/wm_linux_test
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "os_linux_wm_extents.h"
#include "os_linux_wm_hypr.h"
#include "os_linux_wm_strut.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <xcb/xcb.h>

// Minimal link stubs for os_linux_wm.c (non-headless so window_set_frame reaches IPC).
bool gui2_linux_shell_is_headless(uint64_t host) { (void)host; return false; }

#define MAX_EXCHANGES 32
#define MAX_MSG       2048

typedef struct {
    int             listen_fd;
    pthread_t       thread;
    pthread_mutex_t mu;
    bool            stop;
    const char     *replies[MAX_EXCHANGES];
    size_t          reply_lens[MAX_EXCHANGES];
    size_t          reply_count;
    char            reqs[MAX_EXCHANGES][MAX_MSG];
    size_t          req_count;
    char            base_dir[128];
    char            hypr_dir[160];
    char            inst_dir[192];
    char            sock_path[224];
} FakeHypr;

static void *fake_hypr_main(void *arg) {
    FakeHypr *s = (FakeHypr *)arg;
    for (;;) {
        int cfd = accept(s->listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        pthread_mutex_lock(&s->mu);
        bool stopping = s->stop;
        pthread_mutex_unlock(&s->mu);
        if (stopping) {
            close(cfd);
            break;
        }
        char buf[MAX_MSG];
        ssize_t r = read(cfd, buf, sizeof(buf) - 1u);
        if (r < 0) r = 0;
        buf[r] = '\0';

        const char *rep = "";
        size_t rlen = 0;
        pthread_mutex_lock(&s->mu);
        size_t idx = s->req_count;
        if (idx < MAX_EXCHANGES) {
            memcpy(s->reqs[idx], buf, (size_t)r + 1u);
            s->req_count++;
        }
        if (idx < s->reply_count) {
            rep = s->replies[idx];
            rlen = s->reply_lens[idx];
        }
        pthread_mutex_unlock(&s->mu);

        size_t off = 0;
        while (off < rlen) {
            ssize_t w = send(cfd, rep + off, rlen - off, MSG_NOSIGNAL);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) break;
            off += (size_t)w;
        }
        close(cfd);
    }
    return NULL;
}

static void fake_hypr_start(FakeHypr *s, const char *sig) {
    memset(s, 0, sizeof(*s));
    assert(pthread_mutex_init(&s->mu, NULL) == 0);
    snprintf(s->base_dir, sizeof(s->base_dir), "/tmp/sb-wm-test-XXXXXX");
    assert(mkdtemp(s->base_dir) != NULL);
    snprintf(s->hypr_dir, sizeof(s->hypr_dir), "%s/hypr", s->base_dir);
    snprintf(s->inst_dir, sizeof(s->inst_dir), "%s/%s", s->hypr_dir, sig);
    snprintf(s->sock_path, sizeof(s->sock_path), "%s/.socket.sock", s->inst_dir);
    assert(mkdir(s->hypr_dir, 0700) == 0);
    assert(mkdir(s->inst_dir, 0700) == 0);

    s->listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(s->listen_fd >= 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    assert(strlen(s->sock_path) < sizeof(sa.sun_path));
    memcpy(sa.sun_path, s->sock_path, strlen(s->sock_path) + 1u);
    assert(bind(s->listen_fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    assert(listen(s->listen_fd, 8) == 0);

    assert(setenv("XDG_RUNTIME_DIR", s->base_dir, 1) == 0);
    assert(setenv("HYPRLAND_INSTANCE_SIGNATURE", sig, 1) == 0);
    unsetenv("SWAYSOCK");
    unsetenv("DISPLAY");
    assert(pthread_create(&s->thread, NULL, fake_hypr_main, s) == 0);
}

static void fake_hypr_reset(FakeHypr *s) {
    pthread_mutex_lock(&s->mu);
    s->reply_count = 0;
    s->req_count = 0;
    pthread_mutex_unlock(&s->mu);
}

static void fake_hypr_queue(FakeHypr *s, const char *reply) {
    pthread_mutex_lock(&s->mu);
    assert(s->reply_count < MAX_EXCHANGES);
    s->replies[s->reply_count] = reply;
    s->reply_lens[s->reply_count] = strlen(reply);
    s->reply_count++;
    pthread_mutex_unlock(&s->mu);
}

static void fake_hypr_stop(FakeHypr *s) {
    pthread_mutex_lock(&s->mu);
    s->stop = true;
    pthread_mutex_unlock(&s->mu);
    // Wake accept() cleanly.
    int wake = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (wake >= 0) {
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        memcpy(sa.sun_path, s->sock_path, strlen(s->sock_path) + 1u);
        (void)connect(wake, (struct sockaddr *)&sa, sizeof(sa));
        close(wake);
    }
    shutdown(s->listen_fd, SHUT_RDWR);
    close(s->listen_fd);
    assert(pthread_join(s->thread, NULL) == 0);
    pthread_mutex_destroy(&s->mu);
    unlink(s->sock_path);
    rmdir(s->inst_dir);
    rmdir(s->hypr_dir);
    rmdir(s->base_dir);
    unsetenv("HYPRLAND_INSTANCE_SIGNATURE");
    unsetenv("XDG_RUNTIME_DIR");
}

static void test_reply_validation_unit(void) {
    assert(wm_hypr_reply_ok("ok", 2u, 1u));
    assert(wm_hypr_reply_ok(" ok \n", 5u, 1u));
    assert(wm_hypr_reply_ok("ok\n\n\nok", 7u, 2u));
    assert(wm_hypr_reply_ok("ok\n\n\nok\n\n\nok", 12u, 3u));
    assert(wm_hypr_reply_ok("ok\n\n\nok\n\n\nok\n", 13u, 3u));
    assert(wm_hypr_reply_ok("ok\n\n\n\nok", 8u, 2u));

    // Empty, wrong count, trailing delimiter, embedded NUL, and non-ok items.
    assert(!wm_hypr_reply_ok(NULL, 0u, 1u));
    assert(!wm_hypr_reply_ok("", 0u, 1u));
    assert(!wm_hypr_reply_ok("   \n ", 5u, 1u));
    assert(!wm_hypr_reply_ok("ok", 2u, 0u));
    assert(!wm_hypr_reply_ok("ok\n\n\nok", 7u, 3u));
    assert(!wm_hypr_reply_ok("ok\n\n\nok\n\n\nok", 12u, 2u));
    assert(!wm_hypr_reply_ok("ok\n\n\nok\n\n\n", 10u, 2u));
    assert(!wm_hypr_reply_ok("ok\n\n\n\n\n\nok", 10u, 3u));
    assert(!wm_hypr_reply_ok("ok\0", 3u, 1u));
    assert(!wm_hypr_reply_ok("okay", 4u, 1u));
    assert(!wm_hypr_reply_ok("unknown request", 15u, 1u));
    assert(!wm_hypr_reply_ok("error: bad\n\n\nok\n\n\nok", 20u, 3u));
    assert(!wm_hypr_reply_ok("ok\n\n\nInvalid dispatcher\n\n\nok", 28u, 3u));
    assert(!wm_hypr_reply_ok("ok\n\n\nok\n\n\nWindow not found", 26u, 3u));
    assert(!wm_hypr_reply_ok("warning: hl.focus: window not found\n\n\nok", 40u, 2u));

    const char *lua_err =
        "error: 3 [string \"return hl.dispatch(setfloating address:0xdead...\"]:1: ')' expected near 'address'\n\n"
        " \xe2\x86\x92 Note: dispatch in lua is a shorthand for hl.dispatch(...), your syntax might need to be updated.";
    assert(wm_hypr_reply_is_lua_mode(lua_err, strlen(lua_err)));
    assert(!wm_hypr_reply_is_lua_mode("Invalid dispatcher", 18u));
    assert(!wm_hypr_reply_is_lua_mode("ok\n\n\nok", 7u));
    assert(!wm_hypr_reply_is_lua_mode("", 0u));
}

static void test_format_unit(void) {
    char buf[768];
    // Worst-case 64-bit address and signed coordinate bounds fit with zero truncation.
    assert(wm_hypr_format_cmd(buf, sizeof(buf), true, UINT64_MAX, -32767, -32767, 32767, 32767, WM_OP_SET_FRAME) == 4u);
    assert(strcmp(buf,
                  "[[BATCH]]dispatch hl.dsp.window.fullscreen_state({ internal = 0, client = 0, action = \"set\", window = \"address:0xffffffffffffffff\" })"
                  ";dispatch hl.dsp.window.float({ action = \"enable\", window = \"address:0xffffffffffffffff\" })"
                  ";dispatch hl.dsp.window.resize({ x = 32767, y = 32767, relative = false, window = \"address:0xffffffffffffffff\" })"
                  ";dispatch hl.dsp.window.move({ x = -32767, y = -32767, relative = false, window = \"address:0xffffffffffffffff\" })") == 0);

    // Truncation and unknown op fail closed.
    char tiny[32];
    assert(wm_hypr_format_cmd(tiny, sizeof(tiny), true, 0x1u, 0, 0, 100, 100, WM_OP_SET_FRAME) == 0u);
    assert(wm_hypr_format_cmd(tiny, sizeof(tiny), false, 0x1u, 0, 0, 100, 100, WM_OP_ENTER_FS) == 0u);
    assert(wm_hypr_format_cmd(buf, sizeof(buf), true, 0x1u, 0, 0, 100, 100, 99u) == 0u);
    assert(wm_hypr_format_cmd(NULL, 0u, false, 0x1u, 0, 0, 100, 100, WM_OP_SET_FRAME) == 0u);
}

static void test_legacy_and_lua_ipc(void) {
    FakeHypr srv;
    fake_hypr_start(&srv, "test_sig_470");
    const uint64_t addr = 0x55d1a2b3c4d0ULL;
    const uint64_t other_pid = (uint64_t)getpid() + 1000u;

    // 1. Legacy Hyprland: SET_FRAME clears fullscreen/maximized first and succeeds on 5x ok (#1319).
    fake_hypr_reset(&srv);
    fake_hypr_queue(&srv, "ok\n\n\nok\n\n\nok\n\n\nok\n\n\nok");
    assert(switchblade_mac_window_set_frame(1u, addr, other_pid, 10.4f, 20.6f, 800.0f, 600.0f, WM_OP_SET_FRAME) == 1u);
    assert(srv.req_count == 1u);
    assert(strcmp(srv.reqs[0],
                  "[[BATCH]]dispatch focuswindow address:0x55d1a2b3c4d0"
                  ";dispatch fullscreenstate 0 0"
                  ";dispatch setfloating address:0x55d1a2b3c4d0"
                  ";dispatch resizewindowpixel exact 800 600,address:0x55d1a2b3c4d0"
                  ";dispatch movewindowpixel exact 10 21,address:0x55d1a2b3c4d0") == 0);

    // 2. Legacy Hyprland: ENTER_FS and EXIT_FS succeed on 2x ok.
    fake_hypr_reset(&srv);
    fake_hypr_queue(&srv, "ok\n\n\nok");
    assert(switchblade_mac_window_set_frame(1u, addr, other_pid, 0.0f, 0.0f, 0.0f, 0.0f, WM_OP_ENTER_FS) == 1u);
    assert(srv.req_count == 1u);
    assert(strcmp(srv.reqs[0], "[[BATCH]]dispatch focuswindow address:0x55d1a2b3c4d0;dispatch fullscreenstate 2 2") == 0);

    fake_hypr_reset(&srv);
    fake_hypr_queue(&srv, "ok\n\n\nok");
    assert(switchblade_mac_window_set_frame(1u, addr, other_pid, 0.0f, 0.0f, 0.0f, 0.0f, WM_OP_EXIT_FS) == 1u);
    assert(srv.req_count == 1u);
    assert(strcmp(srv.reqs[0], "[[BATCH]]dispatch focuswindow address:0x55d1a2b3c4d0;dispatch fullscreenstate 0 0") == 0);

    // 3. Legacy error replies (first, middle, last, empty, short batch) all return 0 without Lua retry.
    const char *bad_legacy[] = {
        "error: failed\n\n\nok\n\n\nok\n\n\nok\n\n\nok",
        "ok\n\n\nok\n\n\nInvalid dispatcher\n\n\nok\n\n\nok",
        "ok\n\n\nok\n\n\nok\n\n\nok\n\n\nWindow not found",
        "unknown request",
        "ok\n\n\nok\n\n\nok\n\n\nok",
        "",
    };
    for (size_t i = 0; i < sizeof(bad_legacy) / sizeof(bad_legacy[0]); i++) {
        fake_hypr_reset(&srv);
        fake_hypr_queue(&srv, bad_legacy[i]);
        assert(switchblade_mac_window_set_frame(1u, addr, other_pid, 0.0f, 0.0f, 400.0f, 300.0f, WM_OP_SET_FRAME) == 0u);
        assert(srv.req_count == 1u);
    }

    // 4. Hyprland 0.57+ Lua mode: full 5-item syntax-error batch (> 1000 bytes) triggers Lua fallback and caches it.
    const char *lua_reject_batch =
        "error: 3 [string \"return hl.dispatch(focuswindow address:0x55d1...\"]:1: ')' expected near 'address'\n\n"
        " \xe2\x86\x92 Note: dispatch in lua is a shorthand for hl.dispatch(...), your syntax might need to be updated.\n\n\n"
        "error: 3 [string \"return hl.dispatch(fullscreenstate 0 0)\"]:1: ')' expected near '0'\n\n"
        " \xe2\x86\x92 Note: dispatch in lua is a shorthand for hl.dispatch(...), your syntax might need to be updated.\n\n\n"
        "error: 3 [string \"return hl.dispatch(setfloating address:0x55d1...\"]:1: ')' expected near 'address'\n\n"
        " \xe2\x86\x92 Note: dispatch in lua is a shorthand for hl.dispatch(...), your syntax might need to be updated.\n\n\n"
        "error: 3 [string \"return hl.dispatch(resizewindowpixel exact 96...\"]:1: ')' expected near 'exact'\n\n"
        " \xe2\x86\x92 Note: dispatch in lua is a shorthand for hl.dispatch(...), your syntax might need to be updated.\n\n\n"
        "error: 3 [string \"return hl.dispatch(movewindowpixel exact -10 ...\"]:1: ')' expected near 'exact'\n\n"
        " \xe2\x86\x92 Note: dispatch in lua is a shorthand for hl.dispatch(...), your syntax might need to be updated.";
    assert(strlen(lua_reject_batch) > 1000u && strlen(lua_reject_batch) < 2048u);

    fake_hypr_reset(&srv);
    fake_hypr_queue(&srv, lua_reject_batch);
    fake_hypr_queue(&srv, "ok\n\n\nok\n\n\nok\n\n\nok");
    assert(switchblade_mac_window_set_frame(1u, addr, other_pid, -10.0f, 40.0f, 960.0f, 1040.0f, WM_OP_SET_FRAME) == 1u);
    assert(srv.req_count == 2u);
    assert(strncmp(srv.reqs[0], "[[BATCH]]dispatch focuswindow ", 30u) == 0);
    assert(strcmp(srv.reqs[1],
                  "[[BATCH]]dispatch hl.dsp.window.fullscreen_state({ internal = 0, client = 0, action = \"set\", window = \"address:0x55d1a2b3c4d0\" })"
                  ";dispatch hl.dsp.window.float({ action = \"enable\", window = \"address:0x55d1a2b3c4d0\" })"
                  ";dispatch hl.dsp.window.resize({ x = 960, y = 1040, relative = false, window = \"address:0x55d1a2b3c4d0\" })"
                  ";dispatch hl.dsp.window.move({ x = -10, y = 40, relative = false, window = \"address:0x55d1a2b3c4d0\" })") == 0);

    // 5. Cached Lua mode: subsequent ENTER_FS and EXIT_FS send Lua directly (1 request each).
    fake_hypr_reset(&srv);
    fake_hypr_queue(&srv, "ok\n\n\nok");
    assert(switchblade_mac_window_set_frame(1u, addr, other_pid, 0.0f, 0.0f, 0.0f, 0.0f, WM_OP_ENTER_FS) == 1u);
    assert(srv.req_count == 1u);
    assert(strcmp(srv.reqs[0],
                  "[[BATCH]]dispatch hl.dsp.focus({ window = \"address:0x55d1a2b3c4d0\" })"
                  ";dispatch hl.dsp.window.fullscreen_state({ internal = 2, client = 2, action = \"set\", window = \"address:0x55d1a2b3c4d0\" })") == 0);

    fake_hypr_reset(&srv);
    fake_hypr_queue(&srv, "ok\n\n\nok");
    assert(switchblade_mac_window_set_frame(1u, addr, other_pid, 0.0f, 0.0f, 0.0f, 0.0f, WM_OP_EXIT_FS) == 1u);
    assert(srv.req_count == 1u);
    assert(strcmp(srv.reqs[0],
                  "[[BATCH]]dispatch hl.dsp.focus({ window = \"address:0x55d1a2b3c4d0\" })"
                  ";dispatch hl.dsp.window.fullscreen_state({ internal = 0, client = 0, action = \"set\", window = \"address:0x55d1a2b3c4d0\" })") == 0);

    // 6. Lua-mode error/warning/empty replies return 0 without looping.
    const char *bad_lua_fs[] = {
        "warning: ?:?: hl.focus: window not found\n\n\nok",
        "ok\n\n\nerror: hl.dispatch: boom",
        "",
    };
    for (size_t i = 0; i < sizeof(bad_lua_fs) / sizeof(bad_lua_fs[0]); i++) {
        fake_hypr_reset(&srv);
        fake_hypr_queue(&srv, bad_lua_fs[i]);
        assert(switchblade_mac_window_set_frame(1u, addr, other_pid, 0.0f, 0.0f, 0.0f, 0.0f, WM_OP_ENTER_FS) == 0u);
        assert(srv.req_count == 1u);
    }

    fake_hypr_reset(&srv);
    fake_hypr_queue(&srv, "ok\n\n\nok\n\n\nwarning: ?:?: Window is fullscreen\n\n\nwarning: ?:?: Window is fullscreen");
    assert(switchblade_mac_window_set_frame(1u, addr, other_pid, 0.0f, 0.0f, 500.0f, 500.0f, WM_OP_SET_FRAME) == 0u);
    assert(srv.req_count == 1u);

    fake_hypr_stop(&srv);
}

typedef struct {
    int             listen_fd;
    pthread_t       thread;
    pthread_mutex_t mu;
    bool            stop;
    uint8_t         raw_reply[MAX_MSG];
    size_t          raw_len;
    uint32_t        last_type;
    char            last_req[MAX_MSG];
    size_t          req_count;
    char            base_dir[128];
    char            sock_path[192];
} FakeSway;

static bool read_exact_fd(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t off = 0;
    while (off < n) {
        ssize_t r = read(fd, p + off, n - off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        off += (size_t)r;
    }
    return true;
}

static void *fake_sway_main(void *arg) {
    FakeSway *s = (FakeSway *)arg;
    for (;;) {
        int cfd = accept(s->listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        pthread_mutex_lock(&s->mu);
        bool stopping = s->stop;
        pthread_mutex_unlock(&s->mu);
        if (stopping) {
            close(cfd);
            break;
        }
        uint8_t hdr[14];
        if (read_exact_fd(cfd, hdr, sizeof(hdr)) && memcmp(hdr, "i3-ipc", 6) == 0) {
            uint32_t plen = 0, ptype = 0;
            memcpy(&plen, hdr + 6, 4);
            memcpy(&ptype, hdr + 10, 4);
            char req[MAX_MSG];
            if (plen < sizeof(req) && read_exact_fd(cfd, req, plen)) {
                req[plen] = '\0';
                uint8_t rep[MAX_MSG];
                size_t rlen = 0;
                pthread_mutex_lock(&s->mu);
                s->last_type = ptype;
                memcpy(s->last_req, req, plen + 1u);
                s->req_count++;
                rlen = s->raw_len;
                if (rlen > 0) memcpy(rep, s->raw_reply, rlen);
                pthread_mutex_unlock(&s->mu);
                size_t off = 0;
                while (off < rlen) {
                    ssize_t w = send(cfd, rep + off, rlen - off, MSG_NOSIGNAL);
                    if (w < 0 && errno == EINTR) continue;
                    if (w <= 0) break;
                    off += (size_t)w;
                }
            }
        }
        close(cfd);
    }
    return NULL;
}

static void fake_sway_start(FakeSway *s) {
    memset(s, 0, sizeof(*s));
    assert(pthread_mutex_init(&s->mu, NULL) == 0);
    snprintf(s->base_dir, sizeof(s->base_dir), "/tmp/sb-sway-test-XXXXXX");
    assert(mkdtemp(s->base_dir) != NULL);
    snprintf(s->sock_path, sizeof(s->sock_path), "%s/sway.sock", s->base_dir);
    s->listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(s->listen_fd >= 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    assert(strlen(s->sock_path) < sizeof(sa.sun_path));
    memcpy(sa.sun_path, s->sock_path, strlen(s->sock_path) + 1u);
    assert(bind(s->listen_fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    assert(listen(s->listen_fd, 8) == 0);
    unsetenv("HYPRLAND_INSTANCE_SIGNATURE");
    unsetenv("DISPLAY");
    assert(setenv("SWAYSOCK", s->sock_path, 1) == 0);
    assert(pthread_create(&s->thread, NULL, fake_sway_main, s) == 0);
}

static void fake_sway_set_frame(FakeSway *s, const char *magic, uint32_t type,
                                const char *payload, size_t plen) {
    pthread_mutex_lock(&s->mu);
    assert(14u + plen <= sizeof(s->raw_reply));
    uint32_t len32 = (uint32_t)plen;
    memcpy(s->raw_reply, magic, 6);
    memcpy(s->raw_reply + 6, &len32, 4);
    memcpy(s->raw_reply + 10, &type, 4);
    if (plen > 0) memcpy(s->raw_reply + 14, payload, plen);
    s->raw_len = 14u + plen;
    pthread_mutex_unlock(&s->mu);
}

static void fake_sway_set_reply(FakeSway *s, const char *json) {
    fake_sway_set_frame(s, "i3-ipc", 0u, json, strlen(json));
}

static void fake_sway_stop(FakeSway *s) {
    pthread_mutex_lock(&s->mu);
    s->stop = true;
    pthread_mutex_unlock(&s->mu);
    int wake = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (wake >= 0) {
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        memcpy(sa.sun_path, s->sock_path, strlen(s->sock_path) + 1u);
        (void)connect(wake, (struct sockaddr *)&sa, sizeof(sa));
        close(wake);
    }
    shutdown(s->listen_fd, SHUT_RDWR);
    close(s->listen_fd);
    assert(pthread_join(s->thread, NULL) == 0);
    pthread_mutex_destroy(&s->mu);
    unlink(s->sock_path);
    rmdir(s->base_dir);
    unsetenv("SWAYSOCK");
}

static void test_sway_ipc(void) {
    FakeSway srv;
    fake_sway_start(&srv);
    const uint64_t con_id = 42u;
    const uint64_t other_pid = (uint64_t)getpid() + 1000u;

    // 1. Rejected command fails closed across SET_FRAME, ENTER_FS, and EXIT_FS.
    const char *rejected = "[{\"success\":false,\"error\":\"No matching node.\"}]";
    fake_sway_set_reply(&srv, rejected);
    assert(switchblade_mac_window_set_frame(1u, con_id, other_pid, 0.0f, 0.0f, 960.0f, 1080.0f, WM_OP_SET_FRAME) == 0u);
    assert(srv.last_type == 0u);
    assert(strcmp(srv.last_req, "[con_id=42] fullscreen disable, floating enable, resize set width 960 px height 1080 px, move absolute position 0 px 0 px") == 0);
    assert(switchblade_mac_window_set_frame(1u, con_id, other_pid, 0.0f, 0.0f, 0.0f, 0.0f, WM_OP_ENTER_FS) == 0u);
    assert(strcmp(srv.last_req, "[con_id=42] fullscreen enable") == 0);
    assert(switchblade_mac_window_set_frame(1u, con_id, other_pid, 0.0f, 0.0f, 0.0f, 0.0f, WM_OP_EXIT_FS) == 0u);
    assert(strcmp(srv.last_req, "[con_id=42] fullscreen disable") == 0);

    // 2. Accepted single- and multi-command replies (including whitespace and extra fields) return 1.
    const char *good[] = {
        "[{\"success\":true}]",
        " [ { \"success\" : true } , { \"success\" : true } , { \"success\" : true } ] \n",
        "[{\"parse_error\":false,\"success\":true,\"note\":\"\\\"success\\\":false\"}]",
    };
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        fake_sway_set_reply(&srv, good[i]);
        assert(switchblade_mac_window_set_frame(1u, con_id, other_pid, 0.0f, 0.0f, 960.0f, 1080.0f, WM_OP_SET_FRAME) == 1u);
    }
    fake_sway_set_reply(&srv, "[{\"success\":true}]");
    assert(switchblade_mac_window_set_frame(1u, con_id, other_pid, 0.0f, 0.0f, 0.0f, 0.0f, WM_OP_ENTER_FS) == 1u);
    assert(switchblade_mac_window_set_frame(1u, con_id, other_pid, 0.0f, 0.0f, 0.0f, 0.0f, WM_OP_EXIT_FS) == 1u);

    // 3. Mixed, empty, and malformed JSON replies all fail closed.
    const char *bad[] = {
        "",
        "   ",
        "[]",
        "[{}]",
        "{\"success\":true}",
        "[true]",
        "[{\"success\":true},{\"success\":false,\"error\":\"boom\"}]",
        "[{\"success\":false},{\"success\":true},{\"success\":true}]",
        "[{\"success\":true},{\"success\":true},{\"success\":false,\"parse_error\":true}]",
        "[{\"success\":\"true\"}]",
        "[{\"success\":1}]",
        "[{\"success\":null}]",
        "[{\"success\":trueish}]",
        "[{\"success\":true,\"success\":false}]",
        "[{\"success\":false,\"success\":true}]",
        "[{\"meta\":{\"success\":true}}]",
        "[{\"error\":\"missing success\"}]",
        "[{\"success\":true,}]",
        "[{\"success\":true},]",
        "[{\"success\":true}{\"success\":true}]",
        "[{\"success\" true}]",
        "[{\"success\":true,\"error\":}]",
        "[{\"success\":true}",
        "[{\"success\":true}] trailing",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        fake_sway_set_reply(&srv, bad[i]);
        assert(switchblade_mac_window_set_frame(1u, con_id, other_pid, 0.0f, 0.0f, 960.0f, 1080.0f, WM_OP_SET_FRAME) == 0u);
    }

    // 4. Embedded NUL, wrong IPC reply type, bad magic, and truncated frame fail closed.
    const char nul_tail[] = "[{\"success\":true}]\0";
    fake_sway_set_frame(&srv, "i3-ipc", 0u, nul_tail, sizeof(nul_tail) - 1u);
    assert(switchblade_mac_window_set_frame(1u, con_id, other_pid, 0.0f, 0.0f, 960.0f, 1080.0f, WM_OP_SET_FRAME) == 0u);

    fake_sway_set_frame(&srv, "i3-ipc", 4u, "[{\"success\":true}]", 18u);
    assert(switchblade_mac_window_set_frame(1u, con_id, other_pid, 0.0f, 0.0f, 960.0f, 1080.0f, WM_OP_SET_FRAME) == 0u);

    fake_sway_set_frame(&srv, "xx-ipc", 0u, "[{\"success\":true}]", 18u);
    assert(switchblade_mac_window_set_frame(1u, con_id, other_pid, 0.0f, 0.0f, 960.0f, 1080.0f, WM_OP_SET_FRAME) == 0u);

    pthread_mutex_lock(&srv.mu);
    srv.raw_len = 0; // immediate EOF
    pthread_mutex_unlock(&srv.mu);
    assert(switchblade_mac_window_set_frame(1u, con_id, other_pid, 0.0f, 0.0f, 960.0f, 1080.0f, WM_OP_SET_FRAME) == 0u);

    fake_sway_stop(&srv);
}

// ---- #1052: X11 wm_x11_apply syncs with a round-trip before xcb_disconnect ----
typedef struct {
    int      step;
    int      send_count;
    int      last_send_step;
    int      sync_req_step;
    int      sync_rep_step;
    int      disconnect_step;
    int      sync_mode; // 0 = ok, 1 = NULL reply, 2 = X error
    uint32_t managed_win;
    bool     has_net_ext, has_gtk_ext, has_moveresize;
    uint32_t net_ext[4], gtk_ext[4], moveresize[5];
    uint32_t state[4], nstate;
    int      state_reads, unmax_sent;
    void   (*on_prop)(xcb_atom_t prop);
    uint32_t next_seq;
    uint32_t last_atom_seq;
    xcb_atom_t seq_atom[64];
    xcb_atom_t seq_prop[64];
} FakeXcb;

static FakeXcb g_fxcb;
static int g_fxcb_conn_sentinel;
static xcb_setup_t g_fxcb_setup;
static xcb_screen_t g_fxcb_screen = { .root = 0x100u };

enum {
    FX_ATOM_CLIENT_LIST = 10,
    FX_ATOM_STATE = 11,
    FX_ATOM_FS = 12,
    FX_ATOM_MAX_V = 13,
    FX_ATOM_MAX_H = 14,
    FX_ATOM_EXTENTS = 15,
    FX_ATOM_MOVERESIZE = 16,
    FX_ATOM_GTK_EXTENTS = 17,
};

xcb_connection_t *xcb_connect(const char *displayname, int *screenp) {
    (void)displayname;
    if (screenp) *screenp = 0;
    return (xcb_connection_t *)&g_fxcb_conn_sentinel;
}
int xcb_connection_has_error(xcb_connection_t *c) { (void)c; return 0; }
const xcb_setup_t *xcb_get_setup(xcb_connection_t *c) { (void)c; return &g_fxcb_setup; }
xcb_screen_iterator_t xcb_setup_roots_iterator(const xcb_setup_t *r) {
    (void)r;
    return (xcb_screen_iterator_t){ .data = &g_fxcb_screen, .rem = 1, .index = 0 };
}
void xcb_screen_next(xcb_screen_iterator_t *i) { if (i && i->rem > 0) i->rem--; }

xcb_intern_atom_cookie_t xcb_intern_atom(xcb_connection_t *c, uint8_t only_if_exists,
                                         uint16_t name_len, const char *name) {
    (void)c; (void)only_if_exists;
    uint32_t seq = ++g_fxcb.next_seq;
    xcb_atom_t a = XCB_ATOM_NONE;
    if (name_len == 16 && memcmp(name, "_NET_CLIENT_LIST", 16) == 0) a = FX_ATOM_CLIENT_LIST;
    else if (name_len == 13 && memcmp(name, "_NET_WM_STATE", 13) == 0) a = FX_ATOM_STATE;
    else if (name_len == 24 && memcmp(name, "_NET_WM_STATE_FULLSCREEN", 24) == 0) a = FX_ATOM_FS;
    else if (name_len == 28 && memcmp(name, "_NET_WM_STATE_MAXIMIZED_VERT", 28) == 0) a = FX_ATOM_MAX_V;
    else if (name_len == 28 && memcmp(name, "_NET_WM_STATE_MAXIMIZED_HORZ", 28) == 0) a = FX_ATOM_MAX_H;
    else if (name_len == 18 && memcmp(name, "_NET_FRAME_EXTENTS", 18) == 0) a = FX_ATOM_EXTENTS;
    else if (name_len == 18 && memcmp(name, "_GTK_FRAME_EXTENTS", 18) == 0) a = FX_ATOM_GTK_EXTENTS;
    else if (name_len == 22 && memcmp(name, "_NET_MOVERESIZE_WINDOW", 22) == 0) a = FX_ATOM_MOVERESIZE;
    g_fxcb.seq_atom[seq & 63u] = a;
    return (xcb_intern_atom_cookie_t){ .sequence = seq };
}
xcb_intern_atom_reply_t *xcb_intern_atom_reply(xcb_connection_t *c, xcb_intern_atom_cookie_t ck,
                                               xcb_generic_error_t **e) {
    (void)c;
    if (e) *e = NULL;
    xcb_intern_atom_reply_t *r = (xcb_intern_atom_reply_t *)calloc(1, sizeof(*r));
    assert(r != NULL);
    r->atom = g_fxcb.seq_atom[ck.sequence & 63u];
    return r;
}
xcb_get_property_cookie_t xcb_get_property(xcb_connection_t *c, uint8_t del, xcb_window_t w,
                                           xcb_atom_t prop, xcb_atom_t type, uint32_t off, uint32_t len) {
    (void)c; (void)del; (void)w; (void)type; (void)off; (void)len;
    uint32_t seq = ++g_fxcb.next_seq;
    g_fxcb.seq_prop[seq & 63u] = prop;
    return (xcb_get_property_cookie_t){ .sequence = seq };
}
xcb_get_property_reply_t *xcb_get_property_reply(xcb_connection_t *c, xcb_get_property_cookie_t ck,
                                                 xcb_generic_error_t **e) {
    (void)c;
    if (e) *e = NULL;
    xcb_atom_t prop = g_fxcb.seq_prop[ck.sequence & 63u];
    if (g_fxcb.on_prop) g_fxcb.on_prop(prop);
    const uint32_t *vals = NULL;
    uint32_t nvals = 0;
    if (prop == FX_ATOM_CLIENT_LIST && g_fxcb.managed_win != 0u) { vals = &g_fxcb.managed_win; nvals = 1; }
    else if (prop == FX_ATOM_STATE && g_fxcb.nstate > 0u) { vals = g_fxcb.state; nvals = g_fxcb.nstate; }
    else if (prop == FX_ATOM_EXTENTS && g_fxcb.has_net_ext) { vals = g_fxcb.net_ext; nvals = 4; }
    else if (prop == FX_ATOM_GTK_EXTENTS && g_fxcb.has_gtk_ext) { vals = g_fxcb.gtk_ext; nvals = 4; }
    if (vals) {
        xcb_get_property_reply_t *r = (xcb_get_property_reply_t *)calloc(1, sizeof(*r) + nvals * sizeof(uint32_t));
        assert(r != NULL);
        r->format = 32;
        r->value_len = nvals;
        memcpy(r + 1, vals, nvals * sizeof(uint32_t));
        return r;
    }
    return NULL;
}
void *xcb_get_property_value(const xcb_get_property_reply_t *r) { return (void *)(r + 1); }
int xcb_get_property_value_length(const xcb_get_property_reply_t *r) { return (int)(r->value_len * 4u); }

xcb_void_cookie_t xcb_send_event(xcb_connection_t *c, uint8_t prop, xcb_window_t dest,
                                 uint32_t mask, const char *event) {
    (void)c; (void)prop; (void)dest; (void)mask;
    if (event) {
        const xcb_client_message_event_t *ev = (const xcb_client_message_event_t *)event;
        if (ev->type == FX_ATOM_STATE && ev->data.data32[0] == 0u) g_fxcb.unmax_sent++;
        if (ev->type == FX_ATOM_MOVERESIZE) {
            g_fxcb.has_moveresize = true;
            memcpy(g_fxcb.moveresize, ev->data.data32, sizeof(g_fxcb.moveresize));
        }
    }
    g_fxcb.send_count++;
    g_fxcb.last_send_step = ++g_fxcb.step;
    return (xcb_void_cookie_t){ .sequence = ++g_fxcb.next_seq };
}
int xcb_flush(xcb_connection_t *c) { (void)c; return 1; }
xcb_get_input_focus_cookie_t xcb_get_input_focus(xcb_connection_t *c) {
    (void)c;
    g_fxcb.sync_req_step = ++g_fxcb.step;
    return (xcb_get_input_focus_cookie_t){ .sequence = ++g_fxcb.next_seq };
}
xcb_get_input_focus_reply_t *xcb_get_input_focus_reply(xcb_connection_t *c,
                                                       xcb_get_input_focus_cookie_t ck,
                                                       xcb_generic_error_t **e) {
    (void)c; (void)ck;
    g_fxcb.sync_rep_step = ++g_fxcb.step;
    if (g_fxcb.sync_mode == 1) { if (e) *e = NULL; return NULL; }
    if (g_fxcb.sync_mode == 2) {
        if (e) *e = (xcb_generic_error_t *)calloc(1, sizeof(xcb_generic_error_t));
        return NULL;
    }
    if (e) *e = NULL;
    return (xcb_get_input_focus_reply_t *)calloc(1, sizeof(xcb_get_input_focus_reply_t));
}
void xcb_disconnect(xcb_connection_t *c) {
    (void)c;
    g_fxcb.disconnect_step = ++g_fxcb.step;
}

static void test_x11_apply_syncs_before_disconnect(void) {
    unsetenv("HYPRLAND_INSTANCE_SIGNATURE");
    unsetenv("SWAYSOCK");
    unsetenv("WAYLAND_DISPLAY");
    unsetenv("XDG_SESSION_TYPE");
    setenv("DISPLAY", ":99", 1);
    uint64_t other_pid = (uint64_t)getpid() + 1u;
    const uint64_t ops[] = { WM_OP_SET_FRAME, WM_OP_ENTER_FS, WM_OP_EXIT_FS };
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        memset(&g_fxcb, 0, sizeof(g_fxcb));
        g_fxcb.managed_win = 0x200u;
        assert(switchblade_mac_window_set_frame(1u, 0x200u, other_pid, 0.0f, 0.0f, 800.0f, 1000.0f, ops[i]) == 1u);
        assert(g_fxcb.send_count >= 1);
        assert(g_fxcb.last_send_step < g_fxcb.sync_req_step);
        assert(g_fxcb.sync_req_step < g_fxcb.sync_rep_step);
        assert(g_fxcb.sync_rep_step < g_fxcb.disconnect_step);
    }
    // Sync failure (NULL reply or X error) fails closed instead of reporting ok.
    for (int mode = 1; mode <= 2; mode++) {
        memset(&g_fxcb, 0, sizeof(g_fxcb));
        g_fxcb.managed_win = 0x200u;
        g_fxcb.sync_mode = mode;
        assert(switchblade_mac_window_set_frame(1u, 0x200u, other_pid, 0.0f, 0.0f, 800.0f, 1000.0f, WM_OP_ENTER_FS) == 0u);
        assert(g_fxcb.sync_rep_step < g_fxcb.disconnect_step);
    }
    // Unmanaged window is never touched.
    memset(&g_fxcb, 0, sizeof(g_fxcb));
    g_fxcb.managed_win = 0x200u;
    assert(switchblade_mac_window_set_frame(1u, 0x999u, other_pid, 0.0f, 0.0f, 800.0f, 1000.0f, WM_OP_ENTER_FS) == 0u);
    assert(g_fxcb.send_count == 0 && g_fxcb.sync_req_step == 0 && g_fxcb.disconnect_step > 0);
    unsetenv("DISPLAY");
}

static void test_x11_per_monitor_struts(void) {
    // #1272: 1280x720 left monitor with a 40px bottom panel beside a 1280x1024 right monitor.
    const int32_t left[4] = { 0, 0, 1280, 720 };
    const int32_t right[4] = { 1280, 0, 1280, 1024 };
    const OsLinX11Strut bot_left = { .v = { 0, 0, 0, 344, 0, 0, 0, 0, 0, 0, 0, 1279 } };
    int32_t vl[4], vr[4];
    os_lin_x11_apply_struts(left, 2560, 1024, &bot_left, 1u, vl);
    os_lin_x11_apply_struts(right, 2560, 1024, &bot_left, 1u, vr);
    assert(vl[0] == 0 && vl[1] == 0 && vl[2] == 1280 && vl[3] == 680);
    assert(vr[0] == 1280 && vr[1] == 0 && vr[2] == 1280 && vr[3] == 1024);

    // Equal-height monitors with a 40px bottom panel on the left only, plus a right-edge dock on the right.
    const int32_t eq_l[4] = { 0, 0, 1280, 1024 };
    const OsLinX11Strut two[2] = {
        { .v = { 0, 0, 0, 40, 0, 0, 0, 0, 0, 0, 0, 1279 } },
        { .v = { 0, 48, 28, 0, 0, 0, 0, 1023, 1280, 2559, 0, 0 } },
    };
    os_lin_x11_apply_struts(eq_l, 2560, 1024, two, 2u, vl);
    os_lin_x11_apply_struts(right, 2560, 1024, two, 2u, vr);
    assert(vl[0] == 0 && vl[1] == 0 && vl[2] == 1280 && vl[3] == 984);
    assert(vr[0] == 1280 && vr[1] == 28 && vr[2] == 1232 && vr[3] == 996);

    // Bottom-aligned shorter monitor with a 40px top panel (top = 304 + 40 = 344).
    const int32_t low_l[4] = { 0, 304, 1280, 720 };
    const OsLinX11Strut top_low = { .v = { 0, 0, 344, 0, 0, 0, 0, 0, 0, 1279, 0, 0 } };
    os_lin_x11_apply_struts(low_l, 2560, 1024, &top_low, 1u, vl);
    os_lin_x11_apply_struts(right, 2560, 1024, &top_low, 1u, vr);
    assert(vl[0] == 0 && vl[1] == 344 && vl[2] == 1280 && vl[3] == 680);
    assert(vr[0] == 1280 && vr[1] == 0 && vr[2] == 1280 && vr[3] == 1024);

    // Internal left strut on the right monitor (1280 + 40) trims only the right monitor.
    const OsLinX11Strut inner = { .v = { 1320, 0, 0, 0, 0, 1023, 0, 0, 0, 0, 0, 0 } };
    os_lin_x11_apply_struts(eq_l, 2560, 1024, &inner, 1u, vl);
    os_lin_x11_apply_struts(right, 2560, 1024, &inner, 1u, vr);
    assert(vl[0] == 0 && vl[2] == 1280);
    assert(vr[0] == 1320 && vr[2] == 1240);

    // Legacy 4-cardinal _NET_WM_STRUT expands across the whole root edge; all-zero is rejected.
    OsLinX11Strut leg = { 0 };
    const uint32_t z4[4] = { 0, 0, 0, 0 }, t4[4] = { 0, 0, 32, 0 };
    assert(!os_lin_x11_strut_from_legacy(z4, 2560, 1024, &leg));
    assert(os_lin_x11_strut_from_legacy(t4, 2560, 1024, &leg));
    os_lin_x11_apply_struts(eq_l, 2560, 1024, &leg, 1u, vl);
    assert(vl[1] == 32 && vl[3] == 992);

    // Inverted spans, UINT32_MAX cardinals, and opposing struts that consume the monitor stay safe.
    const OsLinX11Strut bad[2] = {
        { .v = { 0, UINT32_MAX, 0, 40, 0, 0, 0, 1023, 0, 0, 500, 100 } },
        { .v = { 800, 2000, 0, 0, 0, 1023, 0, 1023, 0, 0, 0, 0 } },
    };
    os_lin_x11_apply_struts(eq_l, 2560, 1024, bad, 1u, vl);
    assert(vl[0] == 0 && vl[1] == 0 && vl[2] == 1280 && vl[3] == 1024);
    os_lin_x11_apply_struts(eq_l, 2560, 1024, &bad[1], 1u, vl);
    assert(vl[0] == 0 && vl[1] == 0 && vl[2] == 1280 && vl[3] == 1024);
}

#include "wm_linux_extents_test_cases.h"
#include "wm_linux_cosmic_test_cases.h"

int main(void) {
    test_reply_validation_unit();
    test_format_unit();
    test_legacy_and_lua_ipc();
    test_sway_ipc();
    test_x11_apply_syncs_before_disconnect();
    test_x11_per_monitor_struts();
    test_x11_frame_extents();
    test_x11_unmax_extents_wait();
    test_cosmic_active_app();
    printf("wm_linux_test: ok\n");
    return 0;
}
