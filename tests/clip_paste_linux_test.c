// Focused regression tests for Linux clipboard-write synchronization (#466) and
// terminal-aware paste chords (#467). Uses fake wl-copy/xclip/wtype/ydotool/xdotool
// scripts in a private temp PATH; never touches the real system clipboard.
//
// Build and run (no display required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/clip_paste_linux_test.c libs/gui2/linux/os_linux.c libs/gui2/linux/os_linux_clip.c \
//     $(pkg-config --cflags --libs xcb wayland-client) -lpthread \
//     -o .build/clip_paste_linux_test && .build/clip_paste_linux_test
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "os_linux_paste.h"
#define SB_CLIP_FILE_PURE_ONLY
#include "os_linux_clip_file.h"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static int             g_paste_events = 0, g_ctx_events = 0;
static int32_t         g_last_paste_val = 0;
static bool            g_headless = false;

static bool     g_active_ok = false;
static char     g_active_id[128] = { 0 };
static char     g_active_name[128] = { 0 };
static uint64_t g_active_pid = 0, g_active_win = 0;
static int      g_self_first_count = 0;

// Minimal stubs for shell/wm/http symbols referenced by os_linux.c and os_linux_clip.c.
bool gui2_linux_shell_is_headless(uint64_t host) { (void)host; return g_headless; }
uint64_t gui2_linux_shell_set_panel_height(uint64_t h, uint64_t pt, bool s) {
    (void)h; (void)pt; (void)s; return 1uLL;
}
void gui2_linux_shell_post_menu(uint64_t host, int32_t menu_id, int32_t val) {
    (void)host;
    if (menu_id == SWITCHBLADE_MENU_PASTE_DISPATCHED || menu_id == GUI2_MENU_CONTEXT_READY) {
        pthread_mutex_lock(&g_mu);
        if (menu_id == SWITCHBLADE_MENU_PASTE_DISPATCHED) { g_last_paste_val = val; g_paste_events++; }
        else { g_ctx_events++; }
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
    }
}
void switchblade_http_shutdown(uint64_t host) { (void)host; }

bool os_lin_active_app(char *id_out, size_t id_sz, char *name_out, size_t name_sz) {
    pthread_mutex_lock(&g_mu);
    if (g_self_first_count > 0) {
        g_self_first_count--;
        snprintf(id_out, id_sz, "switchblade");
        snprintf(name_out, name_sz, "Switchblade");
        pthread_mutex_unlock(&g_mu);
        return true;
    }
    bool ok = g_active_ok;
    if (ok) {
        snprintf(id_out, id_sz, "%s", g_active_id);
        snprintf(name_out, name_sz, "%s", g_active_name);
    } else {
        id_out[0] = '\0';
        name_out[0] = '\0';
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}

static void set_active_app(const char *id, const char *name, int self_first) {
    pthread_mutex_lock(&g_mu);
    g_self_first_count = self_first;
    g_active_pid = 0; g_active_win = 0;
    if (id) {
        g_active_ok = true;
        snprintf(g_active_id, sizeof(g_active_id), "%s", id);
        snprintf(g_active_name, sizeof(g_active_name), "%s", name ? name : id);
    } else {
        g_active_ok = false;
        g_active_id[0] = '\0';
        g_active_name[0] = '\0';
    }
    pthread_mutex_unlock(&g_mu);
}

static int reset_paste_events(void) {
    pthread_mutex_lock(&g_mu);
    int cur = g_paste_events;
    pthread_mutex_unlock(&g_mu);
    return cur;
}

static int32_t wait_paste_event(int prev_count, int timeout_ms) {
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_REALTIME, &ts) == 0);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }

    pthread_mutex_lock(&g_mu);
    while (g_paste_events == prev_count) {
        int rc = pthread_cond_timedwait(&g_cv, &g_mu, &ts);
        if (rc == ETIMEDOUT) {
            pthread_mutex_unlock(&g_mu);
            fprintf(stderr, "FAIL: timed out waiting for PasteDispatched event\n");
            exit(1);
        }
    }
    int32_t val = g_last_paste_val;
    pthread_mutex_unlock(&g_mu);
    return val;
}

static void write_script(const char *dir, const char *name, const char *body) {
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    CHECK(fd >= 0);
    size_t len = strlen(body);
    CHECK(write(fd, body, len) == (ssize_t)len);
    CHECK(fchmod(fd, 0755) == 0);
    close(fd);
}

static void read_file_str(const char *path, char *out, size_t cap) {
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    ssize_t n = read(fd, out, cap - 1u);
    CHECK(n >= 0);
    out[n] = '\0';
    close(fd);
}

static void assert_no_children(void) {
    int st = 0;
    errno = 0;
    pid_t r = waitpid(-1, &st, WNOHANG);
    CHECK(r == -1 && errno == ECHILD);
}

static bool pid_gone_within_ms(pid_t pid, int timeout_ms) {
    uint64_t deadline = os_lin_mono_ns() + (uint64_t)timeout_ms * 1000000uLL;
    for (;;) {
        if (kill(pid, 0) == -1 && errno == ESRCH) return true;
        if (os_lin_mono_ns() >= deadline) return false;
        os_lin_sleep_ns(10000000L);
    }
}

static void check_argv(PasteTool tool, bool is_term, const char *const *want, size_t want_n) {
    char *got[OS_LIN_PASTE_ARGV_CAP];
    memset(got, 0, sizeof(got));
    size_t n = os_lin_build_paste_argv(tool, is_term, got, OS_LIN_PASTE_ARGV_CAP);
    CHECK(n == want_n);
    CHECK(got[n] == NULL);
    for (size_t i = 0; i < want_n; i++) {
        CHECK(strcmp(got[i], want[i]) == 0);
    }
    // Exact-minus-one capacity must fail cleanly (needs room for trailing NULL).
    CHECK(os_lin_build_paste_argv(tool, is_term, got, want_n) == 0u);
}

static void test_terminal_matching(void) {
    static const char *const kYes[] = {
        "com.mitchellh.ghostty", "ghostty", "GHOSTTY", "com.mitchellh.ghostty.desktop",
        "foot", "footclient", "foot-server", "org.codeberg.dnkl.foot", "foot.DESKTOP",
        "kitty", "kitty.desktop",
        "Alacritty", "alacritty",
        "org.wezfurlong.wezterm", "wezterm", "wezterm-gui",
        "org.gnome.Terminal", "gnome-terminal", "gnome-terminal-server",
        "org.gnome.Console", "kgx",
        "app.devsuite.Ptyxis", "org.gnome.Ptyxis", "ptyxis",
        "org.kde.konsole", "konsole", "org.kde.yakuake", "yakuake",
        "xfce4-terminal", "mate-terminal", "lxterminal", "qterminal", "org.lxqt.qterminal",
        "sakura", "terminator", "tilix", "com.gexperts.Tilix", "terminology",
        "guake", "tilda", "cool-retro-term", "roxterm", "mlterm", "aterm", "eterm",
        "rxvt", "URxvt", "urxvtc", "XTerm", "uxterm", "st", "st-256color",
        "com.raggesilver.BlackBox", "blackbox", "com.system76.CosmicTerm", "cosmic-term",
        "rio", "com.raphamorim.rio", "contour", "org.contourterminal.Contour",
        "dev.warp.Warp", "warp", "tabby", "hyper",
        "io.elementary.terminal", "pantheon-terminal", "deepin-terminal",
    };
    for (size_t i = 0; i < sizeof(kYes) / sizeof(kYes[0]); i++) {
        CHECK(os_lin_is_terminal_app(kYes[i]));
    }

    static const char *const kNo[] = {
        "", "firefox", "org.mozilla.firefox", "code", "Code", "chromium",
        "switchblade", "Switchblade", "switchblade.desktop",
        "ghostty-docs", "my-kitty", "foot.desktop.bak", ".desktop",
        "alacritty-extra", "steam", "start", "hyperterm-docs", "rio-browser",
    };
    CHECK(!os_lin_is_terminal_app(NULL));
    for (size_t i = 0; i < sizeof(kNo) / sizeof(kNo[0]); i++) {
        CHECK(!os_lin_is_terminal_app(kNo[i]));
    }
    printf("PASS test_terminal_matching\n");
}

static void test_paste_argv_builder(void) {
    static const char *const wt_norm[] = {
        "wtype", "-M", "ctrl", "-s", "50", "-k", "v", "-m", "ctrl"
    };
    static const char *const wt_term[] = {
        "wtype", "-M", "ctrl", "-M", "shift", "-s", "50", "-k", "v", "-m", "shift", "-m", "ctrl"
    };
    static const char *const yd_norm[] = { "ydotool", "key", "29:1", "47:1", "47:0", "29:0" };
    static const char *const yd_term[] = {
        "ydotool", "key", "29:1", "42:1", "47:1", "47:0", "42:0", "29:0"
    };
    static const char *const xd_norm[] = { "xdotool", "key", "--clearmodifiers", "ctrl+v" };
    static const char *const xd_term[] = { "xdotool", "key", "--clearmodifiers", "ctrl+shift+v" };

    check_argv(PASTE_TOOL_WTYPE, false, wt_norm, 9u);
    check_argv(PASTE_TOOL_WTYPE, true, wt_term, 13u);
    check_argv(PASTE_TOOL_YDOTOOL, false, yd_norm, 6u);
    check_argv(PASTE_TOOL_YDOTOOL, true, yd_term, 8u);
    check_argv(PASTE_TOOL_XDOTOOL, false, xd_norm, 4u);
    check_argv(PASTE_TOOL_XDOTOOL, true, xd_term, 4u);

    char *got[16];
    CHECK(os_lin_build_paste_argv(PASTE_TOOL_NONE, false, got, 16u) == 0u);
    CHECK(os_lin_build_paste_argv(PASTE_TOOL_WTYPE, false, NULL, 16u) == 0u);
    printf("PASS test_paste_argv_builder\n");
}

static void test_explicit_mime_and_standalone_fail(const char *root) {
    char bin[256], logp[256], script[512], out[512];
    snprintf(bin, sizeof(bin), "%s/bin_mime", root);
    snprintf(logp, sizeof(logp), "%s/mime.log", root);
    CHECK(mkdir(bin, 0700) == 0);
    setenv("PATH", bin, 1);
    setenv("WAYLAND_DISPLAY", "wayland-test-0", 1);
    unsetenv("DISPLAY");

    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "if [ \"$1\" = \"--help\" ]; then echo '  --sensitive  hint'; exit 0; fi\n"
             "{ printf 'ARGS:%%s\\nDATA:' \"$*\"; /bin/cat; } > '%s'\n", logp);
    write_script(bin, "wl-copy", script);

    const char *emoji = "\xF0\x9F\x91\x8D";
    CHECK(switchblade_mac_write_clipboard(1u, (const uint8_t *)emoji, strlen(emoji)) == 1u);
    read_file_str(logp, out, sizeof(out));
    CHECK(strcmp(out, "ARGS:--type text/plain;charset=utf-8\nDATA:\xF0\x9F\x91\x8D") == 0);
    unlink(logp);

    CHECK(switchblade_mac_clipboard_set_secret((const uint8_t *)"s3cr3t", 6u) == 1u);
    read_file_str(logp, out, sizeof(out));
    CHECK(strcmp(out, "ARGS:--sensitive --type text/plain;charset=utf-8\nDATA:s3cr3t") == 0);
    unlink(logp);

    // Standalone write fails closed when wl-copy exits non-zero.
    write_script(bin, "wl-copy", "#!/bin/sh\n/bin/cat >/dev/null\nexit 1\n");
    CHECK(switchblade_mac_write_clipboard(1u, (const uint8_t *)"hi", 2u) == 0u);
    assert_no_children();
    printf("PASS test_explicit_mime_and_standalone_fail\n");
}

static void test_slow_wl_copy_waits_before_paste(const char *root) {
    char bin[256], marker[256], wlog[256], script[512], out[512];
    snprintf(bin, sizeof(bin), "%s/bin_slow", root);
    snprintf(marker, sizeof(marker), "%s/ready.marker", root);
    snprintf(wlog, sizeof(wlog), "%s/wtype.log", root);
    CHECK(mkdir(bin, 0700) == 0);
    setenv("PATH", bin, 1);
    setenv("WAYLAND_DISPLAY", "wayland-test-0", 1);
    unsetenv("DISPLAY");
    set_active_app("firefox", "firefox", 0);

    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "/bin/cat >/dev/null\n"
             "/bin/sleep 0.35\n"
             "printf 'done' > '%s'\n"
             "exit 0\n", marker);
    write_script(bin, "wl-copy", script);

    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "if [ -f '%s' ]; then st=present; else st=MISSING; fi\n"
             "printf 'MARKER:%%s\\nARGS:%%s\\n' \"$st\" \"$*\" > '%s'\n", marker, wlog);
    write_script(bin, "wtype", script);

    int prev = reset_paste_events();
    uint64_t t0 = os_lin_mono_ns();
    uint64_t ticket = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"ok", 2u, 0u);
    uint64_t call_ms = (os_lin_mono_ns() - t0) / 1000000uLL;
    CHECK(ticket >= 2u);
    // UI thread must not block waiting for the 350ms wl-copy.
    CHECK(call_ms < 150u);

    int32_t ev = wait_paste_event(prev, 2000);
    uint64_t total_ms = (os_lin_mono_ns() - t0) / 1000000uLL;
    CHECK(ev == (int32_t)ticket);
    CHECK(total_ms >= 320u);

    read_file_str(wlog, out, sizeof(out));
    CHECK(strcmp(out, "MARKER:present\nARGS:-M ctrl -s 50 -k v -m ctrl\n") == 0);
    assert_no_children();
    printf("PASS test_slow_wl_copy_waits_before_paste\n");
}

static void test_paste_waits_for_focus_delay(const char *root) {
    char bin[256], wlog[256], script[512], out[256];
    snprintf(bin, sizeof(bin), "%s/bin_delay", root);
    snprintf(wlog, sizeof(wlog), "%s/wtype_delay.log", root);
    CHECK(mkdir(bin, 0700) == 0);
    setenv("PATH", bin, 1);
    setenv("WAYLAND_DISPLAY", "wayland-test-0", 1);
    unsetenv("DISPLAY");
    // Compositors like COSMIC do not expose active app_id, so focus return relies on the delay.
    set_active_app(NULL, NULL, 0);

    write_script(bin, "wl-copy", "#!/bin/sh\n/bin/cat >/dev/null\nexit 0\n");
    snprintf(script, sizeof(script), "#!/bin/sh\nprintf '%%s' \"$*\" > '%s'\n", wlog);
    write_script(bin, "wtype", script);

    CHECK(OS_LIN_PASTE_DELAY_NS >= 200000000L);
    // Keep worst-case writer/delay wait + focus retries + paste helper timeout under 3s.
    uint64_t wait_ms = (uint64_t)OS_LIN_PASTE_DELAY_NS / 1000000uLL;
    if ((uint64_t)OS_LIN_CLIP_WAIT_TIMEOUT_MS > wait_ms) {
        wait_ms = (uint64_t)OS_LIN_CLIP_WAIT_TIMEOUT_MS;
    }
    uint64_t retry_ms = (uint64_t)(OS_LIN_FOCUS_RETRY_MAX - 1) *
                        ((uint64_t)OS_LIN_FOCUS_RETRY_NS / 1000000uLL);
    CHECK(wait_ms + retry_ms + (uint64_t)OS_LIN_PASTE_TIMEOUT_MS < 3000uLL);

    int prev = reset_paste_events();
    uint64_t t0 = os_lin_mono_ns();
    uint64_t ticket = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"hi", 2u, 0u);
    uint64_t call_ms = (os_lin_mono_ns() - t0) / 1000000uLL;
    CHECK(ticket >= 2u);
    CHECK(call_ms < 150u);

    // Must not dispatch before the focus-return window (guard against host sleep overrun).
    os_lin_sleep_ns(150000000L);
    bool early = (access(wlog, F_OK) == 0);
    if (os_lin_mono_ns() - t0 < (uint64_t)OS_LIN_PASTE_DELAY_NS) CHECK(!early);

    CHECK(wait_paste_event(prev, 2000) == (int32_t)ticket);
    uint64_t total_ns = os_lin_mono_ns() - t0;
    CHECK(total_ns >= (uint64_t)OS_LIN_PASTE_DELAY_NS);

    read_file_str(wlog, out, sizeof(out));
    CHECK(strcmp(out, "-M ctrl -s 50 -k v -m ctrl") == 0);
    assert_no_children();
    printf("PASS test_paste_waits_for_focus_delay\n");
}

static void test_failing_and_timeout_wl_copy_fail_closed(const char *root) {
    char bin[256], wlog[256], pidf[256], cpidf[256], script[640], buf[128];
    snprintf(bin, sizeof(bin), "%s/bin_fail", root);
    snprintf(wlog, sizeof(wlog), "%s/wtype_fail.log", root);
    snprintf(pidf, sizeof(pidf), "%s/wl.pid", root);
    snprintf(cpidf, sizeof(cpidf), "%s/sleep.pid", root);
    CHECK(mkdir(bin, 0700) == 0);
    setenv("PATH", bin, 1);
    setenv("WAYLAND_DISPLAY", "wayland-test-0", 1);
    unsetenv("DISPLAY");
    set_active_app("firefox", "firefox", 0);

    snprintf(script, sizeof(script),
             "#!/bin/sh\nprintf 'INVOKED:%%s\\n' \"$*\" > '%s'\n", wlog);
    write_script(bin, "wtype", script);

    // 1. Failing wl-copy (exit 1) for both text and secret paste-back.
    write_script(bin, "wl-copy",
                 "#!/bin/sh\n"
                 "if [ \"$1\" = \"--help\" ]; then echo '  --sensitive'; exit 0; fi\n"
                 "/bin/cat >/dev/null\n"
                 "exit 1\n");

    int prev = reset_paste_events();
    uint64_t ticket = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"new", 3u, 0u);
    CHECK(ticket >= 2u);
    CHECK(wait_paste_event(prev, 2000) == -(int32_t)ticket);
    CHECK(access(wlog, F_OK) != 0);
    assert_no_children();

    prev = reset_paste_events();
    ticket = switchblade_mac_ax_paste_back_secret(1u, (const uint8_t *)"pw", 2u);
    CHECK(ticket >= 2u);
    CHECK(wait_paste_event(prev, 2000) == -(int32_t)ticket);
    CHECK(access(wlog, F_OK) != 0);
    assert_no_children();

    // 2. Timing-out wl-copy (sleeps past OS_LIN_CLIP_WAIT_TIMEOUT_MS with a child process).
    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "printf '%%d' \"$$\" > '%s'\n"
             "/bin/cat >/dev/null\n"
             "/bin/sleep 30 &\n"
             "printf '%%d' \"$!\" > '%s'\n"
             "wait\n", pidf, cpidf);
    write_script(bin, "wl-copy", script);

    prev = reset_paste_events();
    ticket = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"slow", 4u, 0u);
    CHECK(ticket >= 2u);
    CHECK(wait_paste_event(prev, 3000) == -(int32_t)ticket);
    CHECK(access(wlog, F_OK) != 0);
    assert_no_children();

    read_file_str(pidf, buf, sizeof(buf));
    pid_t wl_pid = (pid_t)atoi(buf);
    CHECK(wl_pid > 1 && pid_gone_within_ms(wl_pid, 500));
    read_file_str(cpidf, buf, sizeof(buf));
    pid_t sleep_pid = (pid_t)atoi(buf);
    CHECK(sleep_pid > 1 && pid_gone_within_ms(sleep_pid, 500));
    printf("PASS test_failing_and_timeout_wl_copy_fail_closed\n");
}

static void test_e2e_terminal_chords(const char *root) {
    char bin_wl[256], bin_yd[256], bin_x11[256], logp[256], script[512], out[256];
    snprintf(bin_wl, sizeof(bin_wl), "%s/bin_wl", root);
    snprintf(bin_yd, sizeof(bin_yd), "%s/bin_yd", root);
    snprintf(bin_x11, sizeof(bin_x11), "%s/bin_x11", root);
    snprintf(logp, sizeof(logp), "%s/chord.log", root);
    CHECK(mkdir(bin_wl, 0700) == 0);
    CHECK(mkdir(bin_yd, 0700) == 0);
    CHECK(mkdir(bin_x11, 0700) == 0);

    snprintf(script, sizeof(script), "#!/bin/sh\nprintf '%%s' \"$*\" > '%s'\n", logp);
    write_script(bin_wl, "wl-copy", "#!/bin/sh\n/bin/cat >/dev/null\n");
    write_script(bin_wl, "wtype", script);
    write_script(bin_yd, "wl-copy", "#!/bin/sh\n/bin/cat >/dev/null\n");
    write_script(bin_yd, "ydotool", script);
    write_script(bin_x11, "xclip", "#!/bin/sh\n/bin/cat >/dev/null\n");
    write_script(bin_x11, "xdotool", script);

    // Wayland + wtype: Ghostty -> Ctrl+Shift+V.
    setenv("PATH", bin_wl, 1);
    setenv("WAYLAND_DISPLAY", "wayland-test-0", 1);
    unsetenv("DISPLAY");
    set_active_app("com.mitchellh.ghostty", "com.mitchellh.ghostty", 0);
    int prev = reset_paste_events();
    uint64_t t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"hi", 2u, 0u);
    CHECK(wait_paste_event(prev, 2000) == (int32_t)t);
    read_file_str(logp, out, sizeof(out));
    CHECK(strcmp(out, "-M ctrl -M shift -s 50 -k v -m shift -m ctrl") == 0);
    unlink(logp);

    // Wayland + wtype: focus initially still on switchblade, then returns to foot.
    set_active_app("foot", "foot", 1);
    prev = reset_paste_events();
    t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"hi", 2u, 0u);
    CHECK(wait_paste_event(prev, 2000) == (int32_t)t);
    read_file_str(logp, out, sizeof(out));
    CHECK(strcmp(out, "-M ctrl -M shift -s 50 -k v -m shift -m ctrl") == 0);
    unlink(logp);

    // Wayland + ydotool: Alacritty -> Ctrl+Shift+V, unknown -> Ctrl+V.
    setenv("PATH", bin_yd, 1);
    set_active_app("Alacritty", "Alacritty", 0);
    prev = reset_paste_events();
    t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"hi", 2u, 0u);
    CHECK(wait_paste_event(prev, 2000) == (int32_t)t);
    read_file_str(logp, out, sizeof(out));
    CHECK(strcmp(out, "key 29:1 42:1 47:1 47:0 42:0 29:0") == 0);
    unlink(logp);

    set_active_app(NULL, NULL, 0);
    prev = reset_paste_events();
    t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"hi", 2u, 0u);
    CHECK(wait_paste_event(prev, 2000) == (int32_t)t);
    read_file_str(logp, out, sizeof(out));
    CHECK(strcmp(out, "key 29:1 47:1 47:0 29:0") == 0);
    unlink(logp);

    // X11 + xdotool: Konsole -> ctrl+shift+v, code -> ctrl+v.
    setenv("PATH", bin_x11, 1);
    unsetenv("WAYLAND_DISPLAY");
    setenv("DISPLAY", ":99", 1);
    set_active_app("org.kde.konsole", "konsole", 0);
    prev = reset_paste_events();
    t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"hi", 2u, 0u);
    CHECK(wait_paste_event(prev, 2000) == (int32_t)t);
    read_file_str(logp, out, sizeof(out));
    CHECK(strcmp(out, "key --clearmodifiers ctrl+shift+v") == 0);
    unlink(logp);

    set_active_app("code", "Code", 0);
    prev = reset_paste_events();
    t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"hi", 2u, 0u);
    CHECK(wait_paste_event(prev, 2000) == (int32_t)t);
    read_file_str(logp, out, sizeof(out));
    CHECK(strcmp(out, "key --clearmodifiers ctrl+v") == 0);
    unlink(logp);

    assert_no_children();
    printf("PASS test_e2e_terminal_chords\n");
}

static void test_paste_back_file_uri_and_fail_closed(const char *root) {
    char bin[256], sample[256], missing[256], clog[256], wlog[256], script[640], out[512], want[512];
    snprintf(bin, sizeof(bin), "%s/bin_file", root);
    snprintf(sample, sizeof(sample), "%s/my report.pdf", root);
    snprintf(missing, sizeof(missing), "%s/nope.pdf", root);
    snprintf(clog, sizeof(clog), "%s/wl_file.log", root);
    snprintf(wlog, sizeof(wlog), "%s/wtype_file.log", root);
    CHECK(mkdir(bin, 0700) == 0);
    FILE *fp = fopen(sample, "wb");
    CHECK(fp != NULL);
    fputs("pdf", fp);
    fclose(fp);

    setenv("PATH", bin, 1);
    setenv("WAYLAND_DISPLAY", "wayland-test-0", 1);
    unsetenv("DISPLAY");
    set_active_app("firefox", "firefox", 0);

    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "printf 'ARGS:%%s\\nBODY:' \"$*\" > '%s'\n"
             "/bin/cat >> '%s'\n"
             "exit 0\n", clog, clog);
    write_script(bin, "wl-copy", script);
    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "if [ -f '%s' ]; then st=present; else st=MISSING; fi\n"
             "printf '%%s:%%s' \"$st\" \"$*\" > '%s'\n", clog, wlog);
    write_script(bin, "wtype", script);

    CHECK(switchblade_mac_ax_paste_back_file(0u, (const uint8_t *)sample, strlen(sample)) == 0u);
    CHECK(switchblade_mac_ax_paste_back_file(1u, (const uint8_t *)missing, strlen(missing)) == 0u);
    g_headless = true;
    CHECK(switchblade_mac_ax_paste_back_file(1u, (const uint8_t *)sample, strlen(sample)) == 0u);
    g_headless = false;
    CHECK(access(wlog, F_OK) != 0);

    int prev = reset_paste_events();
    uint64_t ticket = switchblade_mac_ax_paste_back_file(1u, (const uint8_t *)sample, strlen(sample));
    CHECK(ticket >= 2u);
    CHECK(wait_paste_event(prev, 2000) == (int32_t)ticket);
    read_file_str(clog, out, sizeof(out));
    snprintf(want, sizeof(want), "ARGS:--type text/uri-list\nBODY:file://%s/my%%20report.pdf\r\n", root);
    CHECK(strcmp(out, want) == 0);
    read_file_str(wlog, out, sizeof(out));
    CHECK(strcmp(out, "present:-M ctrl -s 50 -k v -m ctrl") == 0);
    unlink(wlog);

    write_script(bin, "wl-copy", "#!/bin/sh\n/bin/cat >/dev/null\nexit 1\n");
    prev = reset_paste_events();
    ticket = switchblade_mac_ax_paste_back_file(1u, (const uint8_t *)sample, strlen(sample));
    CHECK(ticket >= 2u);
    CHECK(wait_paste_event(prev, 2000) == -(int32_t)ticket);
    CHECK(access(wlog, F_OK) != 0);
    assert_no_children();
    printf("PASS test_paste_back_file_uri_and_fail_closed\n");
}

static int bind_unix_sock(const char *path, int type) {
    unlink(path);
    int fd = socket(AF_UNIX, type | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    int n = snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    CHECK(n > 0 && (size_t)n < sizeof(sa.sun_path));
    CHECK(bind(fd, (const struct sockaddr *)&sa, sizeof(sa)) == 0);
    if (type == SOCK_STREAM) CHECK(listen(fd, 4) == 0);
    return fd;
}

static void test_cosmic_desktop_detection(void) {
    CHECK(!os_lin_desktop_has_cosmic(NULL));
    CHECK(!os_lin_desktop_has_cosmic(""));
    CHECK(os_lin_desktop_has_cosmic("COSMIC"));
    CHECK(os_lin_desktop_has_cosmic("cosmic"));
    CHECK(os_lin_desktop_has_cosmic("pop:COSMIC"));
    CHECK(os_lin_desktop_has_cosmic("COSMIC:GNOME"));
    CHECK(os_lin_desktop_has_cosmic("  COSMIC\t"));
    CHECK(!os_lin_desktop_has_cosmic("pop:GNOME"));
    CHECK(!os_lin_desktop_has_cosmic("COSMIC-other"));
    CHECK(!os_lin_desktop_has_cosmic("niri-cosmic"));
    CHECK(!os_lin_desktop_has_cosmic("Hyprland"));
    CHECK(!os_lin_desktop_has_cosmic("sway"));

    unsetenv("XDG_CURRENT_DESKTOP");
    unsetenv("XDG_SESSION_DESKTOP");
    CHECK(!os_lin_is_cosmic_desktop());

    setenv("XDG_SESSION_DESKTOP", "COSMIC", 1);
    CHECK(os_lin_is_cosmic_desktop());
    setenv("XDG_CURRENT_DESKTOP", "", 1);
    CHECK(os_lin_is_cosmic_desktop());
    // Nested compositor with its own XDG_CURRENT_DESKTOP overrides inherited XDG_SESSION_DESKTOP.
    setenv("XDG_CURRENT_DESKTOP", "sway", 1);
    CHECK(!os_lin_is_cosmic_desktop());
    setenv("XDG_CURRENT_DESKTOP", "COSMIC", 1);
    unsetenv("XDG_SESSION_DESKTOP");
    CHECK(os_lin_is_cosmic_desktop());

    unsetenv("XDG_CURRENT_DESKTOP");
    printf("PASS test_cosmic_desktop_detection\n");
}

static void test_cosmic_paste_tool_selection(const char *root) {
    char bin_both[256], bin_wt[256], rt[256], sock_path[256], rt_sock[256], reg_path[256];
    char clog[256], wlog[256], ylog[256], script[512], out[256], resolved[128];
    snprintf(bin_both, sizeof(bin_both), "%s/bin_cb", root);
    snprintf(bin_wt, sizeof(bin_wt), "%s/bin_cw", root);
    snprintf(rt, sizeof(rt), "%s/rt", root);
    snprintf(sock_path, sizeof(sock_path), "%s/yd.sock", root);
    snprintf(rt_sock, sizeof(rt_sock), "%s/.ydotool_socket", rt);
    snprintf(reg_path, sizeof(reg_path), "%s/not_a_sock", root);
    snprintf(clog, sizeof(clog), "%s/c_wl.log", root);
    snprintf(wlog, sizeof(wlog), "%s/c_wt.log", root);
    snprintf(ylog, sizeof(ylog), "%s/c_yd.log", root);
    CHECK(mkdir(bin_both, 0700) == 0);
    CHECK(mkdir(bin_wt, 0700) == 0);
    CHECK(mkdir(rt, 0700) == 0);

    snprintf(script, sizeof(script), "#!/bin/sh\n/bin/cat >/dev/null\nprintf '1' > '%s'\n", clog);
    write_script(bin_both, "wl-copy", script);
    write_script(bin_wt, "wl-copy", script);
    snprintf(script, sizeof(script), "#!/bin/sh\nprintf '%%s' \"$*\" > '%s'\n", wlog);
    write_script(bin_both, "wtype", script);
    write_script(bin_wt, "wtype", script);
    snprintf(script, sizeof(script), "#!/bin/sh\nprintf '%%s' \"$*\" > '%s'\n", ylog);
    write_script(bin_both, "ydotool", script);
    write_script(bin_both, "xdotool", script);

    int rfd = open(reg_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(rfd >= 0);
    close(rfd);

    setenv("PATH", bin_both, 1);
    setenv("WAYLAND_DISPLAY", "wayland-test-0", 1);
    unsetenv("DISPLAY");
    setenv("XDG_CURRENT_DESKTOP", "COSMIC", 1);
    unsetenv("XDG_SESSION_DESKTOP");
    setenv("XDG_RUNTIME_DIR", rt, 1);

    // Missing ydotoold socket: skip wtype and fail closed so callers copy instead of typing "v".
    setenv("YDOTOOL_SOCKET", sock_path, 1);
    CHECK(pick_paste_tool() == PASTE_TOOL_NONE);
    CHECK(switchblade_mac_ax_paste_back(1u, (const uint8_t *)"hi", 2u, 0u) == 0u);
    CHECK(switchblade_mac_ax_paste_back_image(1u, (const uint8_t *)reg_path, strlen(reg_path)) == 0u);
    CHECK(switchblade_mac_ax_paste_back_file(1u, (const uint8_t *)reg_path, strlen(reg_path)) == 0u);
    CHECK(switchblade_mac_ax_paste_back_secret(1u, (const uint8_t *)"pw", 2u) == 0u);
    CHECK(access(clog, F_OK) != 0);
    CHECK(access(wlog, F_OK) != 0);
    CHECK(access(ylog, F_OK) != 0);

    // Regular file and SOCK_STREAM listener are rejected (ydotool 1.x uses AF_UNIX SOCK_DGRAM).
    setenv("YDOTOOL_SOCKET", reg_path, 1);
    CHECK(pick_paste_tool() == PASTE_TOOL_NONE);
    int sfd = bind_unix_sock(sock_path, SOCK_STREAM);
    setenv("YDOTOOL_SOCKET", sock_path, 1);
    CHECK(pick_paste_tool() == PASTE_TOOL_NONE);
    close(sfd);

    // Stale SOCK_DGRAM socket left behind by an exited daemon is rejected.
    int dfd = bind_unix_sock(sock_path, SOCK_DGRAM);
    close(dfd);
    CHECK(pick_paste_tool() == PASTE_TOOL_NONE);

    // Live SOCK_DGRAM socket: prefer ydotool over wtype and send zero bytes while probing.
    dfd = bind_unix_sock(sock_path, SOCK_DGRAM);
    CHECK(pick_paste_tool() == PASTE_TOOL_YDOTOOL);
    char probe_buf[8];
    errno = 0;
    CHECK(recv(dfd, probe_buf, sizeof(probe_buf), MSG_DONTWAIT) == -1 &&
          (errno == EAGAIN || errno == EWOULDBLOCK));

    set_active_app("microsoft-edge", "Microsoft Edge", 0);
    int prev = reset_paste_events();
    uint64_t t = switchblade_mac_ax_paste_back(1u, (const uint8_t *)"hi", 2u, 0u);
    CHECK(t >= 2u);
    CHECK(wait_paste_event(prev, 2000) == (int32_t)t);
    CHECK(access(wlog, F_OK) != 0);
    read_file_str(ylog, out, sizeof(out));
    CHECK(strcmp(out, "key 29:1 47:1 47:0 29:0") == 0);
    unlink(ylog);

    // wtype-only PATH on COSMIC stays PASTE_TOOL_NONE even when a socket exists.
    setenv("PATH", bin_wt, 1);
    CHECK(pick_paste_tool() == PASTE_TOOL_NONE);
    setenv("PATH", bin_both, 1);

    // Non-COSMIC Wayland keeps preferring wtype.
    setenv("XDG_CURRENT_DESKTOP", "Hyprland", 1);
    CHECK(pick_paste_tool() == PASTE_TOOL_WTYPE);
    setenv("XDG_CURRENT_DESKTOP", "COSMIC", 1);

    // Socket path precedence: YDOTOOL_SOCKET > $XDG_RUNTIME_DIR/.ydotool_socket > /tmp/.ydotool_socket.
    close(dfd);
    unlink(sock_path);
    int rt_fd = bind_unix_sock(rt_sock, SOCK_DGRAM);
    CHECK(pick_paste_tool() == PASTE_TOOL_NONE); // missing YDOTOOL_SOCKET does not fall back
    setenv("YDOTOOL_SOCKET", "", 1);
    CHECK(pick_paste_tool() == PASTE_TOOL_NONE); // empty YDOTOOL_SOCKET does not fall back
    unsetenv("YDOTOOL_SOCKET");
    CHECK(pick_paste_tool() == PASTE_TOOL_YDOTOOL);
    setenv("XDG_RUNTIME_DIR", "", 1);
    CHECK(pick_paste_tool() == PASTE_TOOL_NONE);
    unsetenv("XDG_RUNTIME_DIR");
    CHECK(os_lin_ydotool_socket_path(resolved, sizeof(resolved)));
    CHECK(strcmp(resolved, "/tmp/.ydotool_socket") == 0);
    close(rt_fd);
    unlink(rt_sock);

    // Overlong YDOTOOL_SOCKET (would be truncated by ydotool's sizeof(sun_path) - 1) fails closed.
    struct sockaddr_un tmp_sa;
    char long_path[sizeof(tmp_sa.sun_path) + 8u];
    memset(long_path, 'a', sizeof(tmp_sa.sun_path) - 1u);
    long_path[0] = '/';
    long_path[sizeof(tmp_sa.sun_path) - 1u] = '\0';
    setenv("YDOTOOL_SOCKET", long_path, 1);
    CHECK(!os_lin_ydotoold_reachable());
    unsetenv("YDOTOOL_SOCKET");

    // X11 sessions still select xdotool regardless of XDG_CURRENT_DESKTOP.
    unsetenv("WAYLAND_DISPLAY");
    setenv("DISPLAY", ":99", 1);
    CHECK(pick_paste_tool() == PASTE_TOOL_XDOTOOL);

    unsetenv("XDG_CURRENT_DESKTOP");
    unsetenv("XDG_SESSION_DESKTOP");
    unsetenv("DISPLAY");
    assert_no_children();
    printf("PASS test_cosmic_paste_tool_selection\n");
}

#include "clip_paste_xterm_test_cases.h"
#include "clip_paste_cosmic_test_cases.h"
#include "clip_paste_ai_pin_test_cases.h"

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    // Isolate paste-tool selection from the caller's desktop session.
    unsetenv("XDG_CURRENT_DESKTOP");
    unsetenv("XDG_SESSION_DESKTOP");
    unsetenv("YDOTOOL_SOCKET");
    char root[] = "/tmp/sb-clip-paste-XXXXXX";
    CHECK(mkdtemp(root) != NULL);

    test_terminal_matching();
    test_paste_argv_builder();
    test_cosmic_desktop_detection();
    test_explicit_mime_and_standalone_fail(root);
    test_slow_wl_copy_waits_before_paste(root);
    test_paste_waits_for_focus_delay(root);
    test_failing_and_timeout_wl_copy_fail_closed(root);
    test_e2e_terminal_chords(root);
    test_primary_paste_terminals(root);
    // #1380: X11 Copy File payloads and TARGETS cover Thunar, Nemo (GNOME), and Caja (MATE).
    {
        char uri[256], cp[256];
        size_t ul = 0, cl = 0, bl = 0;
        CHECK(os_lin_build_file_clip_payloads("/tmp/my report #1.pdf", uri, sizeof(uri), &ul, cp, sizeof(cp), &cl));
        CHECK(strcmp(uri, "file:///tmp/my%20report%20%231.pdf\r\n") == 0 && ul == strlen(uri));
        CHECK(strcmp(cp, "copy\nfile:///tmp/my%20report%20%231.pdf") == 0 && cl == strlen(cp));
        CHECK(!os_lin_build_file_clip_payloads("relative.pdf", uri, sizeof(uri), &ul, cp, sizeof(cp), &cl));
        OsLinX11FileJob j = { .a_targets = 1, .a_timestamp = 2, .a_uri_list = 3,
                              .a_gnome_files = 4, .a_mate_files = 5,
                              .uri_list = uri, .uri_len = ul, .copied = cp, .copied_len = cl };
        xcb_atom_t tgts[5] = { 0 };
        uint32_t tn = 0;
        const char *bp = NULL;
        CHECK(os_lin_x11_file_select_reply(&j, 1, tgts, &tn, &bp, &bl) == OS_LIN_FILE_REPLY_TARGETS && tn == 5u);
        CHECK(os_lin_x11_file_select_reply(&j, 2, tgts, &tn, &bp, &bl) == OS_LIN_FILE_REPLY_TIMESTAMP);
        CHECK(os_lin_x11_file_select_reply(&j, 3, tgts, &tn, &bp, &bl) == OS_LIN_FILE_REPLY_BYTES && bp == uri && bl == ul);
        CHECK(os_lin_x11_file_select_reply(&j, 4, tgts, &tn, &bp, &bl) == OS_LIN_FILE_REPLY_BYTES && bp == cp && bl == cl);
        CHECK(os_lin_x11_file_select_reply(&j, 5, tgts, &tn, &bp, &bl) == OS_LIN_FILE_REPLY_BYTES && bp == cp && bl == cl);
        CHECK(os_lin_x11_file_select_reply(&j, 99, tgts, &tn, &bp, &bl) == OS_LIN_FILE_REPLY_NONE);
    }
    test_paste_back_file_uri_and_fail_closed(root);
    test_cosmic_paste_tool_selection(root);
    test_cosmic_focus_wait_and_chords(root);
    test_ai_pin_target_and_paste_back(root);

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/bin/rm -rf '%s'", root);
    int rc = system(cmd);
    (void)rc;
    printf("ALL PASS\n");
    return 0;
}
