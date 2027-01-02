// Focused Linux unit and integration tests for script/extension environment scrubbing (#200),
// detached script SWITCHBLADE_ARG/SWITCHBLADE_SELECTION (#201), Now Playing artwork caching (#203),
// and MPRIS player ranking (#204).
//
// Build and run (no display or network required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/media_scripts_linux_test.c libs/gui2/linux/os_linux.c \
//     libs/gui2/linux/os_linux_scripts.c libs/gui2/linux/media_linux.c \
//     libs/gui2/linux/os_linux_image.c libs/gui2/linux/os_linux_http_parse.c \
//     $(pkg-config --cflags --libs cairo) -lpthread -lm \
//     -o .build/media_scripts_linux_test && .build/media_scripts_linux_test
#define _GNU_SOURCE
#include "media_linux_art.h"
#include <cairo/cairo.h>

static bool            g_headless = false;
static bool            g_visible = true;
static pthread_mutex_t g_ev_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ev_cv = PTHREAD_COND_INITIALIZER;
static int             g_script_done = 0;
static int             g_media_ready = 0;

bool gui2_linux_shell_is_headless(uint64_t host) { (void)host; return g_headless; }
bool gui2_linux_shell_is_visible(uint64_t host) { (void)host; return g_visible; }
uint64_t gui2_linux_shell_set_panel_height(uint64_t host, uint64_t h_pt, bool sync_tx) {
    (void)host; (void)h_pt; (void)sync_tx; return 1uLL;
}
void gui2_linux_shell_post_menu(uint64_t host, int32_t menu_id, int32_t val) {
    (void)host; (void)val;
    pthread_mutex_lock(&g_ev_mu);
    if (menu_id == GUI2_MENU_SCRIPT_DONE) g_script_done++;
    if (menu_id == GUI2_MENU_MEDIA_READY) g_media_ready++;
    pthread_cond_broadcast(&g_ev_cv);
    pthread_mutex_unlock(&g_ev_mu);
}
void switchblade_http_shutdown(uint64_t host) { (void)host; }
uint64_t switchblade_mac_ax_paste_back(uint64_t host, const uint8_t *buf, uint64_t len, uint64_t cursor_back) {
    (void)host; (void)buf; (void)len; (void)cursor_back; return 0uLL;
}

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static bool wait_counter(int *counter, int target, int timeout_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&g_ev_mu);
    while (*counter < target) {
        if (pthread_cond_timedwait(&g_ev_cv, &g_ev_mu, &ts) == ETIMEDOUT) break;
    }
    bool ok = (*counter >= target);
    pthread_mutex_unlock(&g_ev_mu);
    return ok;
}

static bool wait_for_file(const char *path, int timeout_ms) {
    for (int i = 0; i < timeout_ms / 10; i++) {
        struct stat st;
        if (stat(path, &st) == 0 && st.st_size > 0) return true;
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 10000000L };
        nanosleep(&ts, NULL);
    }
    return false;
}

static void write_bytes(const char *path, const void *data, size_t len, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    const uint8_t *p = (const uint8_t *)data;
    size_t off = 0u;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        CHECK(w > 0);
        off += (size_t)w;
    }
    CHECK(fchmod(fd, mode) == 0);
    CHECK(close(fd) == 0);
}

static void write_script(const char *dir, const char *name, const char *body) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    write_bytes(path, body, strlen(body), 0755);
}

static size_t read_file_str(const char *path, char *buf, size_t cap) {
    buf[0] = '\0';
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0u;
    size_t got = 0u;
    while (got + 1u < cap) {
        ssize_t r = read(fd, buf + got, cap - 1u - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    buf[got] = '\0';
    return got;
}

static void write_real_png(const char *path, int w, int h) {
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    CHECK(s && cairo_surface_status(s) == CAIRO_STATUS_SUCCESS);
    cairo_t *cr = cairo_create(s);
    cairo_set_source_rgba(cr, 0.2, 0.5, 0.8, 1.0);
    cairo_paint(cr);
    cairo_destroy(cr);
    CHECK(cairo_surface_write_to_png(s, path) == CAIRO_STATUS_SUCCESS);
    cairo_surface_destroy(s);
}

static bool has_line(const char *text, const char *line) {
    size_t ll = strlen(line);
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len == ll && memcmp(p, line, ll) == 0) return true;
        if (!nl) break;
        p = nl + 1;
    }
    return false;
}

static bool has_key_prefix(const char *text, const char *key_eq) {
    size_t kl = strlen(key_eq);
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len >= kl && memcmp(p, key_eq, kl) == 0) return true;
        if (!nl) break;
        p = nl + 1;
    }
    return false;
}

static void rm_rf(const char *dir) {
    char *argv[] = { (char *)"rm", (char *)"-rf", (char *)"--", (char *)dir, NULL };
    char sink[64];
    int code = 0;
    Gui2LinuxChildOpts opts = { .timeout_ms = 5000 };
    (void)gui2_linux_run_child(argv, &opts, sink, sizeof(sink), &code);
}

static void set_test_secrets(void) {
    CHECK(setenv("OPENCODE_SERVER_PASSWORD", "leak-oc-pw", 1) == 0);
    CHECK(setenv("OPENCODE_PASSWORD", "leak-oc-pw2", 1) == 0);
    CHECK(setenv("OPENCODE_SESSION_ID", "leak-oc-ses", 1) == 0);
    CHECK(setenv("GITHUB_TOKEN", "leak-gh-tok", 1) == 0);
    CHECK(setenv("lower_token", "leak-low-tok", 1) == 0);
    CHECK(setenv("AWS_SECRET_ACCESS_KEY", "leak-aws-key", 1) == 0);
    CHECK(setenv("DEMO_API_KEY", "leak-api-key", 1) == 0);
    CHECK(setenv("DEMO_APIKEY", "leak-apikey", 1) == 0);
    CHECK(setenv("DEMO_SECRET", "leak-secret", 1) == 0);
    CHECK(setenv("DEMO_PASSWD", "leak-passwd", 1) == 0);
    CHECK(setenv("DEMO_PASSWORD", "leak-password", 1) == 0);
    CHECK(setenv("SSH_AUTH_SOCK", "/tmp/leak-ssh.sock", 1) == 0);
    CHECK(setenv("SSH_AGENT_PID", "99999", 1) == 0);
    CHECK(setenv("SWITCHBLADE_ARG", "stale-arg", 1) == 0);
    CHECK(setenv("SWITCHBLADE_SELECTION", "stale-sel", 1) == 0);
    CHECK(setenv("DISPLAY", ":99", 1) == 0);
    CHECK(setenv("WAYLAND_DISPLAY", "wayland-9", 1) == 0);
    CHECK(setenv("XDG_RUNTIME_DIR", "/tmp/sb-xdg-rt", 1) == 0);
    CHECK(setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/tmp/sb-bus", 1) == 0);
    CHECK(setenv("HYPRLAND_INSTANCE_SIGNATURE", "hypr-sig-1", 1) == 0);
    CHECK(setenv("SWAYSOCK", "/tmp/sb-sway.sock", 1) == 0);
    CHECK(setenv("SWITCHBLADE_DEBUG", "0", 1) == 0);
}

static void assert_env_scrubbed(const char *dump) {
    CHECK(strstr(dump, "leak-") == NULL);
    CHECK(!has_key_prefix(dump, "OPENCODE_SERVER_PASSWORD="));
    CHECK(!has_key_prefix(dump, "OPENCODE_PASSWORD="));
    CHECK(!has_key_prefix(dump, "OPENCODE_SESSION_ID="));
    CHECK(!has_key_prefix(dump, "GITHUB_TOKEN="));
    CHECK(!has_key_prefix(dump, "lower_token="));
    CHECK(!has_key_prefix(dump, "AWS_SECRET_ACCESS_KEY="));
    CHECK(!has_key_prefix(dump, "DEMO_API_KEY="));
    CHECK(!has_key_prefix(dump, "DEMO_APIKEY="));
    CHECK(!has_key_prefix(dump, "DEMO_SECRET="));
    CHECK(!has_key_prefix(dump, "DEMO_PASSWD="));
    CHECK(!has_key_prefix(dump, "DEMO_PASSWORD="));
    CHECK(!has_key_prefix(dump, "SSH_AUTH_SOCK="));
    CHECK(!has_key_prefix(dump, "SSH_AGENT_PID="));
    CHECK(has_key_prefix(dump, "PATH="));
    CHECK(has_line(dump, "DISPLAY=:99"));
    CHECK(has_line(dump, "WAYLAND_DISPLAY=wayland-9"));
    CHECK(has_line(dump, "XDG_RUNTIME_DIR=/tmp/sb-xdg-rt"));
    CHECK(has_line(dump, "DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/sb-bus"));
    CHECK(has_line(dump, "HYPRLAND_INSTANCE_SIGNATURE=hypr-sig-1"));
    CHECK(has_line(dump, "SWAYSOCK=/tmp/sb-sway.sock"));
    CHECK(has_line(dump, "SWITCHBLADE_DEBUG=0"));
}

static void test_env_strip_rules(void) {
    CHECK(os_lin_env_should_strip(NULL));
    CHECK(os_lin_env_should_strip(""));
    CHECK(os_lin_env_should_strip("=val"));
    CHECK(os_lin_env_should_strip("SSH_AUTH_SOCK=/tmp/a"));
    CHECK(os_lin_env_should_strip("ssh_auth_sock=/tmp/a"));
    CHECK(os_lin_env_should_strip("SSH_AGENT_PID=42"));
    CHECK(os_lin_env_should_strip("OPENCODE_SERVER_PASSWORD=x"));
    CHECK(os_lin_env_should_strip("opencode_anything=x"));
    CHECK(os_lin_env_should_strip("DB_PASSWORD=x"));
    CHECK(os_lin_env_should_strip("DB_PASSWD=x"));
    CHECK(os_lin_env_should_strip("APP_SECRET=x"));
    CHECK(os_lin_env_should_strip("GH_TOKEN=x"));
    CHECK(os_lin_env_should_strip("SVC_API_KEY=x"));
    CHECK(os_lin_env_should_strip("SVC_APIKEY=x"));
    CHECK(os_lin_env_should_strip("PRIVATE_KEY=x"));
    CHECK(os_lin_env_should_strip("SWITCHBLADE_ARG=x"));
    CHECK(os_lin_env_should_strip("SWITCHBLADE_SELECTION=x"));

    const char *keep[] = {
        "PATH=/usr/bin", "HOME=/tmp", "USER=u", "LOGNAME=u", "SHELL=/bin/sh",
        "LANG=en_US.UTF-8", "LC_ALL=C", "TERM=xterm-256color", "TMPDIR=/tmp",
        "XDG_CONFIG_HOME=/tmp/c", "XDG_RUNTIME_DIR=/tmp/r", "DISPLAY=:0",
        "WAYLAND_DISPLAY=wayland-0", "DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/b",
        "XAUTHORITY=/tmp/x", "HYPRLAND_INSTANCE_SIGNATURE=abc", "SWAYSOCK=/tmp/s",
        "SWITCHBLADE_DEBUG=1", "KEYBOARD_LAYOUT=us", "TOKEN_COUNT=3",
    };
    for (size_t i = 0u; i < sizeof(keep) / sizeof(keep[0]); i++) {
        CHECK(!os_lin_env_should_strip(keep[i]));
    }
}

static void test_scripts_and_ext_env(const char *tmp) {
    set_test_secrets();

    char dump_path[1024], done_path[1024], script_path[1024], body[2048];
    snprintf(dump_path, sizeof(dump_path), "%s/env.out", tmp);
    snprintf(done_path, sizeof(done_path), "%s/env.done", tmp);
    snprintf(script_path, sizeof(script_path), "%s/dump.sh", tmp);
    snprintf(body, sizeof(body),
             "#!/bin/sh\n"
             "env > '%s'\n"
             "printf 'ARGV1=%%s\\n' \"$1\" >> '%s'\n"
             "printf 'ok\\n' > '%s'\n",
             dump_path, dump_path, done_path);
    write_bytes(script_path, body, strlen(body), 0755);

    char *dump = (char *)malloc(65536u);
    CHECK(dump != NULL);
    uint8_t rec[4096];

    // 1. Async user script (#200).
    int prev = g_script_done;
    const char *arg1 = "hello-arg";
    const char *sel1 = "hello-sel";
    CHECK(switchblade_mac_run_script(
        1u, (const uint8_t *)script_path, strlen(script_path), 0u,
        (const uint8_t *)arg1, strlen(arg1), NULL, 0u, NULL, 0u,
        (const uint8_t *)sel1, strlen(sel1)) == 1u);
    CHECK(wait_counter(&g_script_done, prev + 1, 5000));
    (void)switchblade_mac_script_read(1u, rec, sizeof(rec));
    CHECK(read_file_str(dump_path, dump, 65536u) > 0u);
    assert_env_scrubbed(dump);
    CHECK(has_line(dump, "SWITCHBLADE_ARG=hello-arg"));
    CHECK(has_line(dump, "SWITCHBLADE_SELECTION=hello-sel"));
    CHECK(has_line(dump, "ARGV1=hello-arg"));
    unlink(dump_path);
    unlink(done_path);

    // 2. Extension argv command (#200): scrubs secrets and clears stale SWITCHBLADE_ARG.
    prev = g_script_done;
    char argv_nul[1200];
    size_t sl = strlen(script_path);
    memcpy(argv_nul, script_path, sl);
    argv_nul[sl] = '\0';
    const char *ext_arg = "ext-pos";
    memcpy(argv_nul + sl + 1u, ext_arg, strlen(ext_arg) + 1u);
    size_t argv_len = sl + 1u + strlen(ext_arg) + 1u;
    const char *tag = "ext:test";
    const char *ext_sel = "ext-selected";
    CHECK(switchblade_mac_ext_run_argv(
        1u, (const uint8_t *)tag, strlen(tag),
        (const uint8_t *)argv_nul, argv_len, 0u,
        NULL, 0u, NULL, 0u,
        (const uint8_t *)ext_sel, strlen(ext_sel), NULL, 0u) == 1u);
    CHECK(wait_counter(&g_script_done, prev + 1, 5000));
    (void)switchblade_mac_script_read(1u, rec, sizeof(rec));
    CHECK(read_file_str(dump_path, dump, 65536u) > 0u);
    assert_env_scrubbed(dump);
    CHECK(!has_key_prefix(dump, "SWITCHBLADE_ARG="));
    CHECK(has_line(dump, "SWITCHBLADE_SELECTION=ext-selected"));
    CHECK(has_line(dump, "ARGV1=ext-pos"));
    unlink(dump_path);
    unlink(done_path);

    // 3. Detached script (#200 + #201): scrubs secrets, passes SWITCHBLADE_ARG/SELECTION (> 4 KiB).
    char big_arg[5001], big_sel[5001];
    memset(big_arg, 'A', 5000u); big_arg[5000] = '\0';
    memset(big_sel, 'S', 5000u); big_sel[5000] = '\0';
    CHECK(switchblade_mac_run_script(
        1u, (const uint8_t *)script_path, strlen(script_path), 512u,
        (const uint8_t *)big_arg, 5000u, NULL, 0u, NULL, 0u,
        (const uint8_t *)big_sel, 5000u) == 1u);
    CHECK(wait_for_file(done_path, 5000));
    CHECK(read_file_str(dump_path, dump, 65536u) > 0u);
    assert_env_scrubbed(dump);
    char exp_arg[5032], exp_sel[5032], exp_pos[5032];
    snprintf(exp_arg, sizeof(exp_arg), "SWITCHBLADE_ARG=%s", big_arg);
    snprintf(exp_sel, sizeof(exp_sel), "SWITCHBLADE_SELECTION=%s", big_sel);
    snprintf(exp_pos, sizeof(exp_pos), "ARGV1=%s", big_arg);
    CHECK(has_line(dump, exp_arg));
    CHECK(has_line(dump, exp_sel));
    CHECK(has_line(dump, exp_pos));
    unlink(dump_path);
    unlink(done_path);

    // 4. Detached script with empty arg/sel clears stale inherited values (#201).
    CHECK(switchblade_mac_run_script(
        1u, (const uint8_t *)script_path, strlen(script_path), 512u,
        NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u) == 1u);
    CHECK(wait_for_file(done_path, 5000));
    CHECK(read_file_str(dump_path, dump, 65536u) > 0u);
    assert_env_scrubbed(dump);
    CHECK(!has_key_prefix(dump, "SWITCHBLADE_ARG="));
    CHECK(!has_key_prefix(dump, "SWITCHBLADE_SELECTION="));
    CHECK(has_line(dump, "ARGV1="));
    unlink(dump_path);
    unlink(done_path);

    // 4b. Multi-arg NUL-encoded script argv (#351): preserves empty $1, passes $2/$3 without a shell, caps at 3.
    char argv_script[1024];
    snprintf(argv_script, sizeof(argv_script), "%s/argv.sh", tmp);
    snprintf(body, sizeof(body),
             "#!/bin/sh\n"
             "printf 'ARGC=%%s\\nA1=%%s\\nA2=%%s\\nA3=%%s\\nENV1=%%s\\n' \"$#\" \"$1\" \"$2\" \"$3\" \"${SWITCHBLADE_ARG:-NONE}\" > '%s'\n",
             dump_path);
    write_bytes(argv_script, body, strlen(body), 0755);
    prev = g_script_done;
    const uint8_t multi[] = "\0two words\0$(echo bad)\0fourth\0";
    CHECK(switchblade_mac_run_script(
        1u, (const uint8_t *)argv_script, strlen(argv_script), 2048u,
        multi, sizeof(multi) - 1u, NULL, 0u, NULL, 0u, NULL, 0u) == 1u);
    CHECK(wait_counter(&g_script_done, prev + 1, 5000));
    (void)switchblade_mac_script_read(1u, rec, sizeof(rec));
    CHECK(read_file_str(dump_path, dump, 65536u) > 0u);
    CHECK(has_line(dump, "ARGC=3"));
    CHECK(has_line(dump, "A1="));
    CHECK(has_line(dump, "A2=two words"));
    CHECK(has_line(dump, "A3=$(echo bad)"));
    CHECK(has_line(dump, "ENV1=NONE"));
    CHECK(switchblade_mac_run_script(
        1u, (const uint8_t *)argv_script, strlen(argv_script), 2048u,
        multi, (64u * 1024u) + 1u, NULL, 0u, NULL, 0u, NULL, 0u) == 0u);
    unlink(dump_path);

    // 5. Regular app-launch os_lin_spawn_detached_exec keeps SSH_AUTH_SOCK intact.
    char *app_argv[] = { script_path, NULL };
    CHECK(os_lin_spawn_detached_exec(script_path, app_argv, tmp, false, 1u));
    CHECK(wait_for_file(done_path, 5000));
    CHECK(read_file_str(dump_path, dump, 65536u) > 0u);
    CHECK(has_line(dump, "SSH_AUTH_SOCK=/tmp/leak-ssh.sock"));
    unlink(dump_path);
    unlink(done_path);

    free(dump);
}

static void assert_cached_png(const char *path, int exp_w, int exp_h) {
    CHECK(path && path[0] == '/');
    struct stat st;
    CHECK(lstat(path, &st) == 0 && S_ISREG(st.st_mode));
    CHECK((st.st_mode & 0777) == 0600);
    cairo_surface_t *s = cairo_image_surface_create_from_png(path);
    CHECK(s && cairo_surface_status(s) == CAIRO_STATUS_SUCCESS);
    CHECK(cairo_image_surface_get_width(s) == exp_w);
    CHECK(cairo_image_surface_get_height(s) == exp_h);
    cairo_surface_destroy(s);
}

static void test_media_art(const char *tmp, const char *bin_dir, const char *orig_path) {
    char art_dir[512], src_png[512], space_png[512], url[1024], out[MEDIA_ART_PATH_MAX];
    snprintf(art_dir, sizeof(art_dir), "%s/art", tmp);
    snprintf(src_png, sizeof(src_png), "%s/cover.png", tmp);
    snprintf(space_png, sizeof(space_png), "%s/my cover.png", tmp);
    write_real_png(src_png, 256, 128);
    write_real_png(space_png, 64, 64);

    // Valid file:// PNG scaled proportionally to 128x64 and stored 0600.
    snprintf(url, sizeof(url), "file://%s", src_png);
    media_art_resolve(url, art_dir, out, sizeof(out));
    assert_cached_png(out, 128, 64);
    CHECK(strstr(out, "/np-") != NULL);

    // file://localhost/ with percent-encoded space.
    snprintf(url, sizeof(url), "file://localhost%s/my%%20cover.png", tmp);
    media_art_resolve(url, art_dir, out, sizeof(out));
    assert_cached_png(out, 64, 64);

    // Unsafe file:// URLs and special files must be rejected.
    char sym[512], fifo[512], txt[512], big[512];
    snprintf(sym, sizeof(sym), "%s/link.png", tmp);
    snprintf(fifo, sizeof(fifo), "%s/pipe.png", tmp);
    snprintf(txt, sizeof(txt), "%s/secret.txt", tmp);
    snprintf(big, sizeof(big), "%s/big.png", tmp);
    CHECK(symlink(src_png, sym) == 0);
    CHECK(mkfifo(fifo, 0600) == 0);
    write_bytes(txt, "not-an-image", 12u, 0600);
    int bfd = open(big, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(bfd >= 0 && ftruncate(bfd, (off_t)(MEDIA_ART_MAX_BYTES + 1u)) == 0 && close(bfd) == 0);

    const char *bad_urls[] = {
        "file://evil.example/tmp/cover.png",
        "file:///tmp/a/../cover.png",
        "file:///tmp/cover%00.png",
        "file:///tmp/cover%ZZ.png",
        "file:///proc/self/cmdline",
        "file:///dev/null",
        "file:///sys/kernel/notes",
        "http://1.1.1.1/cover.png",
        "https://127.0.0.1/cover.png",
        "https://10.0.0.1/cover.png",
        "https://169.254.169.254/latest/meta-data/",
        "https://user:pass@1.1.1.1/cover.png",
        "https://1.1.1.1:8443/cover.png",
    };

    // Install fake curl and fake gdk-pixbuf-thumbnailer in bin_dir.
    char curl_log[512], curl_body[2048], gdk_body[1024];
    snprintf(curl_log, sizeof(curl_log), "%s/curl.log", tmp);
    snprintf(curl_body, sizeof(curl_body),
             "#!/bin/sh\n"
             "printf '%%s\\n' \"$*\" >> '%s'\n"
             "if [ -n \"$GITHUB_TOKEN\" ] || [ -n \"$OPENCODE_SERVER_PASSWORD\" ]; then exit 9; fi\n"
             "cat '%s'\n",
             curl_log, src_png);
    write_script(bin_dir, "curl", curl_body);
    snprintf(gdk_body, sizeof(gdk_body),
             "#!/bin/sh\n"
             "# gdk-pixbuf-thumbnailer -s 128 in out\n"
             "cp '%s' \"$4\"\n",
             src_png);
    write_script(bin_dir, "gdk-pixbuf-thumbnailer", gdk_body);

    char new_path[4096];
    snprintf(new_path, sizeof(new_path), "%s:%s", bin_dir, orig_path);
    CHECK(setenv("PATH", new_path, 1) == 0);

    for (size_t i = 0u; i < sizeof(bad_urls) / sizeof(bad_urls[0]); i++) {
        media_art_resolve(bad_urls[i], art_dir, out, sizeof(out));
        CHECK(out[0] == '\0');
    }
    const char *bad_files[] = { sym, fifo, txt, big };
    for (size_t i = 0u; i < sizeof(bad_files) / sizeof(bad_files[0]); i++) {
        snprintf(url, sizeof(url), "file://%s", bad_files[i]);
        media_art_resolve(url, art_dir, out, sizeof(out));
        CHECK(out[0] == '\0');
    }
    snprintf(url, sizeof(url), "file://%s", src_png);
    media_art_resolve(url, "", out, sizeof(out));
    CHECK(out[0] == '\0');
    media_art_resolve(url, "relative/dir", out, sizeof(out));
    CHECK(out[0] == '\0');

    // curl must never have been invoked for any rejected URL.
    struct stat lst;
    CHECK(stat(curl_log, &lst) != 0);

    // Public https:// URL (numeric IP avoids DNS): fetched with pinned --resolve, then cached.
    media_art_resolve("https://1.1.1.1/cover.png", art_dir, out, sizeof(out));
    assert_cached_png(out, 128, 64);
    char log_buf[2048];
    size_t ln1 = read_file_str(curl_log, log_buf, sizeof(log_buf));
    CHECK(ln1 > 0u);
    CHECK(strstr(log_buf, "--proto =https") != NULL);
    CHECK(strstr(log_buf, "--max-redirs 0") != NULL);
    CHECK(strstr(log_buf, "--noproxy *") != NULL);
    CHECK(strstr(log_buf, "--resolve 1.1.1.1:443:1.1.1.1") != NULL);
    CHECK(strstr(log_buf, "--max-filesize 4194304") != NULL);

    char out2[MEDIA_ART_PATH_MAX];
    media_art_resolve("https://1.1.1.1/cover.png", art_dir, out2, sizeof(out2));
    CHECK(strcmp(out, out2) == 0);
    CHECK(read_file_str(curl_log, log_buf, sizeof(log_buf)) == ln1);

    // JPEG magic bytes converted via gdk-pixbuf-thumbnailer, temp files cleaned up.
    char jpg[512];
    snprintf(jpg, sizeof(jpg), "%s/cover.jpg", tmp);
    const uint8_t fake_jpg[8] = { 0xFFu, 0xD8u, 0xFFu, 0xE0u, 0x00u, 0x10u, 'J', 'F' };
    write_bytes(jpg, fake_jpg, sizeof(fake_jpg), 0600);
    snprintf(url, sizeof(url), "file://%s", jpg);
    media_art_resolve(url, art_dir, out, sizeof(out));
    assert_cached_png(out, 128, 64);

    DIR *dp = opendir(art_dir);
    CHECK(dp != NULL);
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        CHECK(strncmp(de->d_name, ".np-", 4u) != 0);
    }
    closedir(dp);
}

static int media_ready_count(void) {
    pthread_mutex_lock(&g_ev_mu);
    int v = g_media_ready;
    pthread_mutex_unlock(&g_ev_mu);
    return v;
}

static void media_req_sync(const char *art_dir, char *row, size_t cap) {
    int prev = media_ready_count();
    CHECK(switchblade_mac_media_request(
        1u, (const uint8_t *)art_dir, art_dir ? strlen(art_dir) : 0u) == 1u);
    CHECK(wait_counter(&g_media_ready, prev + 1, 5000));
    uint64_t n = switchblade_mac_media_read(1u, (uint8_t *)row, cap - 1u);
    row[n] = '\0';
}

static void media_cmd_sync(uint64_t cmd, char *row, size_t cap) {
    int prev = media_ready_count();
    CHECK(switchblade_mac_media_command(1u, cmd) == 2u);
    CHECK(wait_counter(&g_media_ready, prev + 1, 5000));
    if (row && cap > 0u) {
        uint64_t n = switchblade_mac_media_read(1u, (uint8_t *)row, cap - 1u);
        row[n] = '\0';
    }
}

static void split_tabs(char *row, char **f, size_t max, size_t *nf_out) {
    size_t l = strlen(row);
    while (l > 0u && (row[l - 1u] == '\n' || row[l - 1u] == '\r')) row[--l] = '\0';
    size_t n = 0u;
    char *p = row;
    while (n < max) {
        f[n++] = p;
        char *t = strchr(p, '\t');
        if (!t) break;
        *t = '\0';
        p = t + 1;
    }
    *nf_out = n;
}

static void test_media_ranking(const char *tmp) {
    // Keep PATH restricted to bin_dir so any system playerctl or busctl cannot interfere.
    char bin_dir[512], art_dir[512], src_png[512], cmd_log[512], mode_file[512];
    snprintf(bin_dir, sizeof(bin_dir), "%s/mbin", tmp);
    snprintf(art_dir, sizeof(art_dir), "%s/mart", tmp);
    snprintf(src_png, sizeof(src_png), "%s/mcover.png", tmp);
    snprintf(cmd_log, sizeof(cmd_log), "%s/cmd.log", tmp);
    snprintf(mode_file, sizeof(mode_file), "%s/mode", tmp);
    CHECK(mkdir(bin_dir, 0700) == 0);
    write_real_png(src_png, 200, 200);

    char bus_body[4096];
    snprintf(bus_body, sizeof(bus_body),
             "#!/bin/sh\n"
             "MODE=$(/bin/cat '%s')\n"
             "if [ \"$2\" = \"list\" ]; then\n"
             "  case \"$MODE\" in\n"
             "    vlc_vs_ff|ff_paused_vlc_playing)\n"
             "      printf 'org.mpris.MediaPlayer2.vlc 1 vlc u :1.1\\n'\n"
             "      printf 'org.mpris.MediaPlayer2.firefox.instance_1_99 2 ff u :1.2\\n' ;;\n"
             "    paused_title)\n"
             "      printf 'org.mpris.MediaPlayer2.aaa 1 a u :1.1\\n'\n"
             "      printf 'org.mpris.MediaPlayer2.bbb 2 b u :1.2\\n'\n"
             "      printf 'org.mpris.MediaPlayer2.ccc 3 c u :1.3\\n' ;;\n"
             "    tie)\n"
             "      printf 'org.mpris.MediaPlayer2.beta 1 b u :1.1\\n'\n"
             "      printf 'org.mpris.MediaPlayer2.alpha 2 a u :1.2\\n' ;;\n"
             "  esac\n"
             "  exit 0\n"
             "fi\n"
             "if [ \"$2\" = \"get-property\" ]; then\n"
             "  NAME=\"$3\"; PROP=\"$6\"\n"
             "  case \"$MODE:$NAME:$PROP\" in\n"
             "    vlc_vs_ff:org.mpris.MediaPlayer2.vlc:PlaybackStatus) printf 's \"Stopped\"\\n' ;;\n"
             "    vlc_vs_ff:org.mpris.MediaPlayer2.firefox.instance_1_99:PlaybackStatus) printf 's \"Playing\"\\n' ;;\n"
             "    vlc_vs_ff:org.mpris.MediaPlayer2.firefox.instance_1_99:Metadata)\n"
             "      printf 'a{sv} 3 \"xesam:title\" s \"FF Song\" \"xesam:artist\" as 1 \"Artist\" \"mpris:artUrl\" s \"file://%s\"\\n' ;;\n"
             "    vlc_vs_ff:*:Position) printf 'x 5000000\\n' ;;\n"
             "    ff_paused_vlc_playing:org.mpris.MediaPlayer2.vlc:PlaybackStatus) printf 's \"Playing\"\\n' ;;\n"
             "    ff_paused_vlc_playing:org.mpris.MediaPlayer2.vlc:Metadata)\n"
             "      printf 'a{sv} 1 \"xesam:title\" s \"VLC Live\"\\n' ;;\n"
             "    ff_paused_vlc_playing:org.mpris.MediaPlayer2.firefox.instance_1_99:PlaybackStatus) printf 's \"Paused\"\\n' ;;\n"
             "    ff_paused_vlc_playing:org.mpris.MediaPlayer2.firefox.instance_1_99:Metadata)\n"
             "      printf 'a{sv} 1 \"xesam:title\" s \"FF Song\"\\n' ;;\n"
             "    paused_title:org.mpris.MediaPlayer2.aaa:PlaybackStatus) printf 's \"Paused\"\\n' ;;\n"
             "    paused_title:org.mpris.MediaPlayer2.aaa:Metadata) printf 'a{sv} 0\\n' ;;\n"
             "    paused_title:org.mpris.MediaPlayer2.bbb:PlaybackStatus) printf 's \"Paused\"\\n' ;;\n"
             "    paused_title:org.mpris.MediaPlayer2.bbb:Metadata) printf 'a{sv} 1 \"xesam:title\" s \"Paused Track\"\\n' ;;\n"
             "    paused_title:org.mpris.MediaPlayer2.ccc:PlaybackStatus) printf 's \"Stopped\"\\n' ;;\n"
             "    tie:*:PlaybackStatus) printf 's \"Playing\"\\n' ;;\n"
             "    tie:org.mpris.MediaPlayer2.alpha:Metadata) printf 'a{sv} 1 \"xesam:title\" s \"Alpha\"\\n' ;;\n"
             "    tie:org.mpris.MediaPlayer2.beta:Metadata) printf 'a{sv} 1 \"xesam:title\" s \"Beta\"\\n' ;;\n"
             "  esac\n"
             "  exit 0\n"
             "fi\n"
             "if [ \"$2\" = \"call\" ]; then\n"
             "  printf 'busctl:%%s:%%s\\n' \"$3\" \"$6\" > '%s'\n"
             "  exit 0\n"
             "fi\n",
             mode_file, src_png, cmd_log);
    write_script(bin_dir, "busctl", bus_body);
    CHECK(setenv("PATH", bin_dir, 1) == 0);

    char row[4096], *f[12], log_buf[512];
    size_t nf = 0u;

    // 1. busctl: playing longer bus name beats stopped shorter bus name, and loads artwork.
    write_bytes(mode_file, "vlc_vs_ff", 9u, 0600);
    media_req_sync(art_dir, row, sizeof(row));
    split_tabs(row, f, 12u, &nf);
    CHECK(nf == 11u);
    CHECK(strcmp(f[1], "playing") == 0);
    CHECK(strcmp(f[3], "org.mpris.MediaPlayer2.firefox.instance_1_99") == 0);
    CHECK(strcmp(f[4], "FF Song") == 0);
    CHECK(strcmp(f[7], "5000") == 0);
    assert_cached_png(f[9], 128, 128);

    // Transport command targets the same playing player and refreshes after completion.
    unlink(cmd_log);
    media_cmd_sync(1u, row, sizeof(row));
    CHECK(read_file_str(cmd_log, log_buf, sizeof(log_buf)) > 0u);
    CHECK(has_line(log_buf, "busctl:org.mpris.MediaPlayer2.firefox.instance_1_99:PlayPause"));

    // 1b. busctl: if vlc starts playing and firefox pauses before the UI reads a new snapshot,
    // a visible command still targets the displayed firefox player, then refreshes to vlc.
    write_bytes(mode_file, "ff_paused_vlc_playing", 21u, 0600);
    unlink(cmd_log);
    media_cmd_sync(1u, row, sizeof(row));
    CHECK(read_file_str(cmd_log, log_buf, sizeof(log_buf)) > 0u);
    CHECK(has_line(log_buf, "busctl:org.mpris.MediaPlayer2.firefox.instance_1_99:PlayPause"));
    split_tabs(row, f, 12u, &nf);
    CHECK(nf == 11u);
    CHECK(strcmp(f[3], "org.mpris.MediaPlayer2.vlc") == 0);
    CHECK(strcmp(f[4], "VLC Live") == 0);

    // Once the UI reads vlc, the next visible command targets vlc.
    unlink(cmd_log);
    media_cmd_sync(1u, row, sizeof(row));
    CHECK(read_file_str(cmd_log, log_buf, sizeof(log_buf)) > 0u);
    CHECK(has_line(log_buf, "busctl:org.mpris.MediaPlayer2.vlc:PlayPause"));

    // 2. busctl: paused with title beats paused without title and stopped.
    write_bytes(mode_file, "paused_title", 12u, 0600);
    media_req_sync(art_dir, row, sizeof(row));
    split_tabs(row, f, 12u, &nf);
    CHECK(nf == 11u);
    CHECK(strcmp(f[1], "paused") == 0);
    CHECK(strcmp(f[3], "org.mpris.MediaPlayer2.bbb") == 0);
    CHECK(strcmp(f[4], "Paused Track") == 0);
    CHECK(f[9][0] == '\0');

    // 3. busctl: deterministic lexicographical tie-break.
    write_bytes(mode_file, "tie", 3u, 0600);
    media_req_sync(art_dir, row, sizeof(row));
    split_tabs(row, f, 12u, &nf);
    CHECK(nf == 11u);
    CHECK(strcmp(f[3], "org.mpris.MediaPlayer2.alpha") == 0);

    // 4. playerctl --all-players: playing beats paused, loads artwork, and command uses --player=.
    char pctl_body[4096];
    snprintf(pctl_body, sizeof(pctl_body),
             "#!/bin/sh\n"
             "MODE=$(/bin/cat '%s')\n"
             "if [ \"$1\" = \"--all-players\" ] && [ \"$2\" = \"metadata\" ]; then\n"
             "  case \"$4\" in\n"
             "    *artUrl*)\n"
             "      case \"$MODE\" in\n"
             "        noart)\n"
             "          printf 'Playing\\037mpv\\037mpv\\037No Art\\037\\037\\0370\\0371000000\\037\\n' ;;\n"
             "        vlc_live)\n"
             "          printf 'Playing\\037vlc\\037vlc\\037VLC New\\037A\\037B\\0370\\0371000000\\037\\n'\n"
             "          printf 'Paused\\037spotify\\037spotify\\037Live\\037C\\037D\\0372000000\\0379000000\\037\\n' ;;\n"
             "        spotify_resumed)\n"
             "          printf 'Playing\\037spotify\\037spotify\\037Resumed\\037C\\037D\\0372000000\\0379000000\\037\\n' ;;\n"
             "        spotify_stopped)\n"
             "          printf 'Playing\\037vlc\\037vlc\\037VLC New\\037A\\037B\\0370\\0371000000\\037\\n'\n"
             "          printf 'Stopped\\037spotify\\037spotify\\037\\037\\037\\0370\\0370\\037\\n' ;;\n"
             "        *)\n"
             "          printf 'Paused\\037vlc\\037vlc\\037Old\\037A\\037B\\0370\\0371000000\\037\\n'\n"
             "          printf 'Playing\\037spotify\\037spotify\\037Live\\037C\\037D\\0372000000\\0379000000\\037file://%s\\n' ;;\n"
             "      esac ;;\n"
             "    *)\n"
             "      case \"$MODE\" in\n"
             "        vlc_live)\n"
             "          printf 'Playing\\037vlc\\037vlc\\037VLC New\\n'\n"
             "          printf 'Paused\\037spotify\\037spotify\\037Live\\n' ;;\n"
             "        spotify_stopped)\n"
             "          printf 'Playing\\037vlc\\037vlc\\037VLC New\\n'\n"
             "          printf 'Stopped\\037spotify\\037spotify\\037\\n' ;;\n"
             "        *)\n"
             "          printf 'Paused\\037vlc\\037vlc\\037Old\\n'\n"
             "          printf 'Playing\\037spotify\\037spotify\\037Live\\n' ;;\n"
             "      esac ;;\n"
             "  esac\n"
             "  exit 0\n"
             "fi\n"
             "printf 'playerctl:%%s\\n' \"$*\" > '%s'\n"
             "if [ \"$MODE\" = \"vlc_live\" ] && [ \"$1\" = \"--player=spotify\" ] && [ \"$2\" = \"play-pause\" ]; then\n"
             "  printf 'spotify_resumed' > '%s'\n"
             "fi\n",
             mode_file, src_png, cmd_log, mode_file);
    write_script(bin_dir, "playerctl", pctl_body);

    write_bytes(mode_file, "withart", 7u, 0600);
    media_req_sync(art_dir, row, sizeof(row));
    split_tabs(row, f, 12u, &nf);
    CHECK(nf == 11u);
    CHECK(strcmp(f[1], "playing") == 0);
    CHECK(strcmp(f[2], "spotify") == 0);
    CHECK(strcmp(f[4], "Live") == 0);
    assert_cached_png(f[9], 128, 128);

    unlink(cmd_log);
    media_cmd_sync(4u, row, sizeof(row));
    CHECK(read_file_str(cmd_log, log_buf, sizeof(log_buf)) > 0u);
    CHECK(has_line(log_buf, "playerctl:--player=spotify next"));

    // 4b. (#331) Unread refresh for vlc must not retarget a visible click on the still-displayed
    // spotify card; the post-command refresh must observe the state written by play-pause.
    write_bytes(mode_file, "vlc_live", 8u, 0600);
    int prev = media_ready_count();
    CHECK(switchblade_mac_media_request(1u, (const uint8_t *)art_dir, strlen(art_dir)) == 1u);
    CHECK(wait_counter(&g_media_ready, prev + 1, 5000));
    unlink(cmd_log);
    media_cmd_sync(1u, row, sizeof(row));
    CHECK(read_file_str(cmd_log, log_buf, sizeof(log_buf)) > 0u);
    CHECK(has_line(log_buf, "playerctl:--player=spotify play-pause"));
    split_tabs(row, f, 12u, &nf);
    CHECK(nf == 11u);
    CHECK(strcmp(f[2], "spotify") == 0);
    CHECK(strcmp(f[4], "Resumed") == 0);

    // 4c. While hidden (e.g. global hotkey), transport targets the live highest-ranked player.
    write_bytes(mode_file, "vlc_live", 8u, 0600);
    g_visible = false;
    unlink(cmd_log);
    media_cmd_sync(1u, row, sizeof(row));
    g_visible = true;
    CHECK(read_file_str(cmd_log, log_buf, sizeof(log_buf)) > 0u);
    CHECK(has_line(log_buf, "playerctl:--player=vlc play-pause"));

    // 4d. When the displayed player has stopped, a visible command falls back to the live player.
    write_bytes(mode_file, "withart", 7u, 0600);
    media_req_sync(art_dir, row, sizeof(row));
    write_bytes(mode_file, "spotify_stopped", 15u, 0600);
    unlink(cmd_log);
    media_cmd_sync(1u, row, sizeof(row));
    CHECK(read_file_str(cmd_log, log_buf, sizeof(log_buf)) > 0u);
    CHECK(has_line(log_buf, "playerctl:--player=vlc play-pause"));

    // Empty trailing mpris:artUrl still emits 11 fields with empty art_path.
    write_bytes(mode_file, "noart", 5u, 0600);
    media_req_sync(art_dir, row, sizeof(row));
    split_tabs(row, f, 12u, &nf);
    CHECK(nf == 11u);
    CHECK(strcmp(f[4], "No Art") == 0);
    CHECK(f[9][0] == '\0');
}

int main(void) {
    char tmp[] = "/tmp/sb-ms-test-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL);
    char bin_dir[512];
    snprintf(bin_dir, sizeof(bin_dir), "%s/bin", tmp);
    CHECK(mkdir(bin_dir, 0700) == 0);

    const char *p = getenv("PATH");
    char *orig_path = strdup(p ? p : "/usr/bin:/bin");
    CHECK(orig_path != NULL);

    test_env_strip_rules();
    test_scripts_and_ext_env(tmp);
    test_media_art(tmp, bin_dir, orig_path);
    test_media_ranking(tmp);

    CHECK(setenv("PATH", orig_path, 1) == 0);
    free(orig_path);
    rm_rf(tmp);
    printf("media_scripts_linux_test: PASS\n");
    return 0;
}
