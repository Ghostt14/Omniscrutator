// Focused regression tests for Linux PRIMARY selection capture (#747).
// Uses fake wl-paste/xclip/xsel/wl-copy/wtype/ydotool/xdotool scripts in a private
// temp PATH; never touches the real system clipboard or display server.
//
// Build and run (no display required):
//   clang-23 -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/selection_linux_test.c libs/gui2/linux/os_linux.c libs/gui2/linux/os_linux_clip.c \
//     $(pkg-config --cflags --libs xcb wayland-client) -lpthread \
//     -o .build/selection_linux_test && .build/selection_linux_test
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include <ftw.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static int             g_ctx_events = 0;
static uint64_t        g_last_host = 0;
static bool            g_headless = false;

static pthread_mutex_t g_app_mu = PTHREAD_MUTEX_INITIALIZER;
static bool            g_app_ok = false;
static char            g_app_id[128] = { 0 };
static char            g_app_name[128] = { 0 };

static char g_tmp[256] = { 0 };
static char g_log[320] = { 0 };
static char g_bad[320] = { 0 };

// Minimal stubs for shell/wm/http symbols referenced by os_linux.c and os_linux_clip.c.
bool gui2_linux_shell_is_headless(uint64_t host) { (void)host; return g_headless; }
uint64_t gui2_linux_shell_set_panel_height(uint64_t h, uint64_t pt, bool s) {
    (void)h; (void)pt; (void)s; return 1uLL;
}
void gui2_linux_shell_post_menu(uint64_t host, int32_t menu_id, int32_t val) {
    (void)val;
    if (menu_id == GUI2_MENU_CONTEXT_READY) {
        pthread_mutex_lock(&g_mu);
        g_last_host = host;
        g_ctx_events++;
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
    }
}
void switchblade_http_shutdown(uint64_t host) { (void)host; }

bool os_lin_active_app(char *id_out, size_t id_sz, char *name_out, size_t name_sz) {
    pthread_mutex_lock(&g_app_mu);
    bool ok = g_app_ok;
    if (ok) {
        snprintf(id_out, id_sz, "%s", g_app_id);
        snprintf(name_out, name_sz, "%s", g_app_name);
    } else {
        if (id_sz) id_out[0] = '\0';
        if (name_sz) name_out[0] = '\0';
    }
    pthread_mutex_unlock(&g_app_mu);
    return ok;
}

bool os_lin_active_target(OsLinActiveTarget *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    return os_lin_active_app(out->app_id, sizeof(out->app_id), out->app_name, sizeof(out->app_name));
}

static void set_active_app(const char *id, const char *name) {
    pthread_mutex_lock(&g_app_mu);
    g_app_ok = (id != NULL || name != NULL);
    snprintf(g_app_id, sizeof(g_app_id), "%s", id ? id : "");
    snprintf(g_app_name, sizeof(g_app_name), "%s", name ? name : "");
    pthread_mutex_unlock(&g_app_mu);
}

static int rm_cb(const char *p, const struct stat *sb, int tf, struct FTW *fb) {
    (void)sb; (void)tf; (void)fb;
    return remove(p);
}

static void cleanup_tmp(void) {
    if (g_tmp[0]) (void)nftw(g_tmp, rm_cb, 32, FTW_DEPTH | FTW_PHYS);
}

static void write_bytes(const char *path, const void *data, size_t len, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    const uint8_t *p = (const uint8_t *)data;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        CHECK(w > 0);
        off += (size_t)w;
    }
    CHECK(fchmod(fd, mode) == 0);
    close(fd);
}

static void write_str(const char *path, const char *s, mode_t mode) {
    write_bytes(path, s, strlen(s), mode);
}

static void write_script(const char *dir, const char *name, const char *body) {
    char p[384];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    write_str(p, body, 0755);
}

static size_t read_file_str(const char *path, char *buf, size_t cap) {
    buf[0] = '\0';
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    size_t off = 0;
    while (off + 1u < cap) {
        ssize_t r = read(fd, buf + off, cap - 1u - off);
        if (r <= 0) break;
        off += (size_t)r;
    }
    close(fd);
    buf[off] = '\0';
    return off;
}

static void install_forbidden_traps(const char *bin) {
    static const char *const kForbidden[] = {
        "xsel", "wl-copy", "wtype", "ydotool", "xdotool",
    };
    for (size_t i = 0; i < sizeof(kForbidden) / sizeof(kForbidden[0]); i++) {
        char body[512];
        snprintf(body, sizeof(body),
                 "#!/bin/sh\nprintf 'FORBIDDEN %s %%s\\n' \"$*\" >> \"%s\"\nexit 99\n",
                 kForbidden[i], g_bad);
        write_script(bin, kForbidden[i], body);
    }
}

static void install_fake_wl_paste(const char *bin) {
    char body[2048];
    snprintf(body, sizeof(body),
             "#!/bin/sh\n"
             "printf 'wl-paste %%s\\n' \"$*\" >> \"%s\"\n"
             "has_primary=0\n"
             "is_list=0\n"
             "for a in \"$@\"; do\n"
             "  case \"$a\" in\n"
             "    --primary|-p) has_primary=1 ;;\n"
             "    --list-types|-l) is_list=1 ;;\n"
             "  esac\n"
             "done\n"
             "if [ \"$has_primary\" -ne 1 ]; then\n"
             "  printf 'BAD wl-paste without --primary: %%s\\n' \"$*\" >> \"%s\"\n"
             "  exit 98\n"
             "fi\n"
             "if [ \"$is_list\" -eq 1 ]; then\n"
             "  if [ -n \"${SB_SLEEP_LIST:-}\" ]; then /bin/sleep \"$SB_SLEEP_LIST\"; fi\n"
             "  if [ -n \"${SB_SLEEP_FLAG:-}\" ] && [ -f \"$SB_SLEEP_FLAG\" ]; then /bin/sleep 0.15; fi\n"
             "  if [ -n \"${SB_EMPTY:-}\" ]; then exit 1; fi\n"
             "  if [ -n \"${SB_TOCTOU_FLAG:-}\" ] && [ -f \"$SB_TOCTOU_FLAG\" ]; then\n"
             "    /bin/cat \"$SB_TYPES_AFTER\"\n"
             "    exit 0\n"
             "  fi\n"
             "  /bin/cat \"$SB_TYPES_FILE\"\n"
             "  exit 0\n"
             "fi\n"
             "if [ -n \"${SB_READ_MARK:-}\" ]; then printf '1' >> \"$SB_READ_MARK\"; fi\n"
             "if [ -n \"${SB_SLEEP_READ:-}\" ]; then /bin/sleep \"$SB_SLEEP_READ\"; fi\n"
             "if [ -n \"${SB_TOCTOU_FLAG:-}\" ]; then : > \"$SB_TOCTOU_FLAG\"; fi\n"
             "/bin/cat \"$SB_DATA_FILE\"\n",
             g_log, g_bad);
    write_script(bin, "wl-paste", body);
}

static void install_fake_xclip(const char *bin) {
    char body[2048];
    snprintf(body, sizeof(body),
             "#!/bin/sh\n"
             "printf 'xclip %%s\\n' \"$*\" >> \"%s\"\n"
             "sel=\"\"\n"
             "tgt=\"\"\n"
             "prev=\"\"\n"
             "for a in \"$@\"; do\n"
             "  if [ \"$prev\" = \"-selection\" ]; then sel=\"$a\"; fi\n"
             "  if [ \"$prev\" = \"-t\" ]; then tgt=\"$a\"; fi\n"
             "  prev=\"$a\"\n"
             "done\n"
             "if [ \"$sel\" != \"primary\" ]; then\n"
             "  printf 'BAD xclip selection=%%s args=%%s\\n' \"$sel\" \"$*\" >> \"%s\"\n"
             "  exit 98\n"
             "fi\n"
             "if [ \"$tgt\" = \"TARGETS\" ]; then\n"
             "  if [ -n \"${SB_SLEEP_LIST:-}\" ]; then /bin/sleep \"$SB_SLEEP_LIST\"; fi\n"
             "  if [ -n \"${SB_SLEEP_FLAG:-}\" ] && [ -f \"$SB_SLEEP_FLAG\" ]; then /bin/sleep 0.15; fi\n"
             "  if [ -n \"${SB_EMPTY:-}\" ]; then exit 1; fi\n"
             "  /bin/cat \"$SB_TYPES_FILE\"\n"
             "  exit 0\n"
             "fi\n"
             "if [ -n \"${SB_READ_MARK:-}\" ]; then printf '1' >> \"$SB_READ_MARK\"; fi\n"
             "if [ -n \"${SB_SLEEP_READ:-}\" ]; then /bin/sleep \"$SB_SLEEP_READ\"; fi\n"
             "/bin/cat \"$SB_DATA_FILE\"\n",
             g_log, g_bad);
    write_script(bin, "xclip", body);
}

static int ctx_event_count(void) {
    pthread_mutex_lock(&g_mu);
    int n = g_ctx_events;
    pthread_mutex_unlock(&g_mu);
    return n;
}

static bool wait_ctx_events(int target, int timeout_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&g_mu);
    while (g_ctx_events < target) {
        if (pthread_cond_timedwait(&g_cv, &g_mu, &ts) == ETIMEDOUT) break;
    }
    bool ok = (g_ctx_events >= target);
    pthread_mutex_unlock(&g_mu);
    return ok;
}

typedef struct {
    unsigned           status;
    char               app_name[128];
    char               app_id[128];
    size_t             sel_len;
    unsigned long long seq;
    size_t             hdr_len;
    size_t             body_len;
    const uint8_t     *body;
} ParsedWire;

static ParsedWire parse_wire(const uint8_t *buf, size_t n) {
    ParsedWire w;
    memset(&w, 0, sizeof(w));
    const uint8_t *nl = (const uint8_t *)memchr(buf, '\n', n);
    CHECK(nl != NULL);
    w.hdr_len = (size_t)(nl - buf) + 1u;
    w.body = nl + 1;
    w.body_len = n - w.hdr_len;

    char head[512];
    CHECK(w.hdr_len <= sizeof(head));
    memcpy(head, buf, w.hdr_len - 1u);
    head[w.hdr_len - 1u] = '\0';

    char *cols[8] = { 0 };
    int nc = 0;
    char *p = head;
    cols[nc++] = p;
    while (*p && nc < 8) {
        if (*p == '\t') {
            *p = '\0';
            cols[nc++] = p + 1;
        }
        p++;
    }
    CHECK(nc == 8);
    CHECK(strchr(cols[7], '\t') == NULL);
    w.status = (unsigned)strtoul(cols[0], NULL, 10);
    CHECK(strcmp(cols[1], "0") == 0);
    snprintf(w.app_name, sizeof(w.app_name), "%s", cols[2]);
    snprintf(w.app_id, sizeof(w.app_id), "%s", cols[3]);
    CHECK(cols[4][0] == '\0' && cols[5][0] == '\0');
    w.sel_len = (size_t)strtoull(cols[6], NULL, 10);
    w.seq = strtoull(cols[7], NULL, 10);
    return w;
}

static uint64_t capture_and_read(uint64_t host, uint8_t *buf, size_t cap, ParsedWire *out) {
    int before = ctx_event_count();
    uint64_t seq = switchblade_mac_ai_capture_selection(host);
    CHECK(seq > 0);
    CHECK(wait_ctx_events(before + 1, 2000));
    CHECK(g_last_host == host);
    uint64_t n = switchblade_mac_ax_read_context(host, buf, (uint64_t)cap);
    CHECK(n > 0);
    *out = parse_wire(buf, (size_t)n);
    CHECK(out->seq == seq);
    return seq;
}

static void reset_env_flags(const char *read_mark, const char *toctou_flag) {
    unsetenv("SB_EMPTY");
    unsetenv("SB_SLEEP_LIST");
    unsetenv("SB_SLEEP_READ");
    unsetenv("SB_TOCTOU_FLAG");
    unsetenv("SB_TYPES_AFTER");
    unlink(read_mark);
    unlink(toctou_flag);
    set_active_app("firefox", "Firefox");
}

int main(void) {
    snprintf(g_tmp, sizeof(g_tmp), "/tmp/sb-sel-test-XXXXXX");
    CHECK(mkdtemp(g_tmp) != NULL);
    atexit(cleanup_tmp);

    char bin_wl[320], bin_x11[320], bin_xsel[320], bin_empty[320];
    char types_file[320], types_after[320], data_file[320], read_mark[320], toctou_flag[320];
    snprintf(bin_wl, sizeof(bin_wl), "%s/bin_wl", g_tmp);
    snprintf(bin_x11, sizeof(bin_x11), "%s/bin_x11", g_tmp);
    snprintf(bin_xsel, sizeof(bin_xsel), "%s/bin_xsel", g_tmp);
    snprintf(bin_empty, sizeof(bin_empty), "%s/bin_empty", g_tmp);
    snprintf(g_log, sizeof(g_log), "%s/calls.log", g_tmp);
    snprintf(g_bad, sizeof(g_bad), "%s/bad.log", g_tmp);
    snprintf(types_file, sizeof(types_file), "%s/types", g_tmp);
    snprintf(types_after, sizeof(types_after), "%s/types_after", g_tmp);
    snprintf(data_file, sizeof(data_file), "%s/data", g_tmp);
    snprintf(read_mark, sizeof(read_mark), "%s/read_mark", g_tmp);
    snprintf(toctou_flag, sizeof(toctou_flag), "%s/toctou_flag", g_tmp);

    CHECK(mkdir(bin_wl, 0700) == 0);
    CHECK(mkdir(bin_x11, 0700) == 0);
    CHECK(mkdir(bin_xsel, 0700) == 0);
    CHECK(mkdir(bin_empty, 0700) == 0);

    install_forbidden_traps(bin_wl);
    install_fake_wl_paste(bin_wl);
    install_forbidden_traps(bin_x11);
    install_fake_xclip(bin_x11);
    install_forbidden_traps(bin_xsel); // xsel present, no xclip or wl-paste

    setenv("SB_TYPES_FILE", types_file, 1);
    setenv("SB_DATA_FILE", data_file, 1);
    setenv("SB_READ_MARK", read_mark, 1);
    setenv("PATH", bin_wl, 1);
    setenv("WAYLAND_DISPLAY", "wayland-test-0", 1);
    unsetenv("DISPLAY");

    const uint64_t host = 42uLL;
    uint8_t buf[20480];
    ParsedWire w;
    char mark[64];

    // 1. Guards: host 0, before first capture, headless, wrong host.
    CHECK(switchblade_mac_ai_capture_selection(0) == 0);
    CHECK(switchblade_mac_ax_read_context(host, buf, sizeof(buf)) == 0);
    CHECK(switchblade_mac_ax_read_context(0, buf, sizeof(buf)) == 0);
    CHECK(switchblade_mac_ax_read_context(host, NULL, sizeof(buf)) == 0);
    CHECK(switchblade_mac_ax_read_context(host, buf, 0) == 0);
    g_headless = true;
    CHECK(switchblade_mac_ai_capture_selection(host) == 0);
    g_headless = false;

    // 2. Wayland wl-paste --primary: prefers text/plain;charset=utf-8, preserves exact bytes.
    reset_env_flags(read_mark, toctou_flag);
    write_str(types_file, "text/html\nSTRING\ntext/plain\ntext/plain;charset=utf-8\n", 0600);
    const char *sample = "  Hello\tworld\n\xF0\x9F\x94\xA5 café  ";
    write_str(data_file, sample, 0600);
    uint64_t seq1 = capture_and_read(host, buf, sizeof(buf), &w);
    CHECK(w.status == 2 && w.sel_len == strlen(sample) && w.body_len == strlen(sample));
    CHECK(memcmp(w.body, sample, strlen(sample)) == 0);
    CHECK(strcmp(w.app_id, "firefox") == 0 && strcmp(w.app_name, "Firefox") == 0);
    CHECK(switchblade_mac_ax_read_context(host + 1uLL, buf, sizeof(buf)) == 0);
    g_headless = true;
    CHECK(switchblade_mac_ax_read_context(host, buf, sizeof(buf)) == 0);
    g_headless = false;

    // Verify wl-paste selected text/plain;charset=utf-8 with --no-newline.
    char logbuf[65536];
    read_file_str(g_log, logbuf, sizeof(logbuf));
    CHECK(strstr(logbuf, "wl-paste --primary --no-newline --type text/plain;charset=utf-8") != NULL);

    // 3. Small caller buffer floors cleanly without splitting a 4-byte UTF-8 emoji; tiny cap -> 0.
    CHECK(switchblade_mac_ax_read_context(host, buf, 8) == 0);
    CHECK(switchblade_mac_ax_read_context(host, buf, w.hdr_len) == 0);
    // "  Hello\tworld\n" is 14 bytes; emoji is bytes 14..17. Cut at offset 16 (mid-emoji).
    uint8_t small[128];
    uint64_t sn = switchblade_mac_ax_read_context(host, small, w.hdr_len + 16u);
    CHECK(sn == w.hdr_len + 14u);
    ParsedWire sw = parse_wire(small, (size_t)sn);
    CHECK(sw.status == 2 && sw.sel_len == strlen(sample) && sw.body_len == 14u);
    CHECK(memcmp(sw.body, "  Hello\tworld\n", 14u) == 0);

    // 4. Self active app is stripped from provenance fields.
    reset_env_flags(read_mark, toctou_flag);
    set_active_app("switchblade.desktop", "Switchblade");
    uint64_t seq2 = capture_and_read(host, buf, sizeof(buf), &w);
    CHECK(seq2 > seq1 && w.status == 2 && w.app_id[0] == '\0' && w.app_name[0] == '\0');

    // 5. Empty primary selection -> status 3 (never falls back to regular clipboard).
    reset_env_flags(read_mark, toctou_flag);
    setenv("SB_EMPTY", "1", 1);
    (void)capture_and_read(host, buf, sizeof(buf), &w);
    CHECK(w.status == 3 && w.sel_len == 0 && w.body_len == 0);
    CHECK(read_file_str(read_mark, mark, sizeof(mark)) == 0);

    // 6. Non-text MIME types skipped without reading payload.
    reset_env_flags(read_mark, toctou_flag);
    write_str(types_file, "image/png\ntext/html\ntext/uri-list\napplication/octet-stream\n", 0600);
    (void)capture_and_read(host, buf, sizeof(buf), &w);
    CHECK(w.status == 3 && w.sel_len == 0 && w.body_len == 0);
    CHECK(read_file_str(read_mark, mark, sizeof(mark)) == 0);

    // 7. Concealed / password-manager MIME markers skipped without reading payload.
    const char *markers[] = { "x-kde-passwordManagerHint", "org.nspasteboard.ConcealedType" };
    for (size_t i = 0; i < 2u; i++) {
        reset_env_flags(read_mark, toctou_flag);
        char t[256];
        snprintf(t, sizeof(t), "text/plain;charset=utf-8\n%s\n", markers[i]);
        write_str(types_file, t, 0600);
        write_str(data_file, "top-secret-value", 0600);
        (void)capture_and_read(host, buf, sizeof(buf), &w);
        CHECK(w.status == 4 && w.sel_len == 0 && w.body_len == 0);
        CHECK(read_file_str(read_mark, mark, sizeof(mark)) == 0);
    }

    // 8. TOCTOU: concealed marker appears between initial inspect and post-read re-inspect.
    reset_env_flags(read_mark, toctou_flag);
    write_str(types_file, "text/plain;charset=utf-8\n", 0600);
    write_str(types_after, "text/plain;charset=utf-8\nx-kde-passwordManagerHint\n", 0600);
    write_str(data_file, "raced-secret", 0600);
    setenv("SB_TOCTOU_FLAG", toctou_flag, 1);
    setenv("SB_TYPES_AFTER", types_after, 1);
    (void)capture_and_read(host, buf, sizeof(buf), &w);
    CHECK(w.status == 4 && w.sel_len == 0 && w.body_len == 0);

    // 9. Truncated TARGETS list (>= 4096 bytes) fails closed without reading payload.
    reset_env_flags(read_mark, toctou_flag);
    {
        char huge_types[5000];
        size_t off = (size_t)snprintf(huge_types, sizeof(huge_types), "text/plain\n");
        while (off + 32u < sizeof(huge_types)) {
            off += (size_t)snprintf(huge_types + off, sizeof(huge_types) - off,
                                    "application/x-pad-0123456789\n");
        }
        write_bytes(types_file, huge_types, off, 0600);
        (void)capture_and_read(host, buf, sizeof(buf), &w);
        CHECK(w.status == 3 && w.sel_len == 0 && w.body_len == 0);
        CHECK(read_file_str(read_mark, mark, sizeof(mark)) == 0);
    }

    // 10. Password-manager active app -> status 4 without spawning wl-paste.
    const char *pw_apps[] = {
        "org.keepassxc.KeePassXC", "1Password.desktop", "com.bitwarden.desktop", "deadbolt",
        "anomaly.deadbolt", "anomaly.deadbolt.helper", "ly.anoma.deadbolt",
        "ly.anoma.deadbolt.helper", "keepersecurity", "roboform", "stickypassword",
        "sticky_password", "passwords", "buttercup", "pass", "pass.desktop",
    };
    for (size_t i = 0; i < sizeof(pw_apps) / sizeof(pw_apps[0]); i++) {
        reset_env_flags(read_mark, toctou_flag);
        set_active_app(pw_apps[i], "Vault");
        write_str(types_file, "text/plain;charset=utf-8\n", 0600);
        write_str(data_file, "vault-secret", 0600);
        size_t log_before = read_file_str(g_log, logbuf, sizeof(logbuf));
        (void)capture_and_read(host, buf, sizeof(buf), &w);
        size_t log_after = read_file_str(g_log, logbuf, sizeof(logbuf));
        CHECK(w.status == 4 && w.sel_len == 0 && w.body_len == 0);
        CHECK(log_after == log_before);
    }
    // Unrelated names containing "pass" must not match the exact "pass" entry.
    const char *non_pw_apps[] = { "compass", "passport", "compass.desktop" };
    for (size_t i = 0; i < sizeof(non_pw_apps) / sizeof(non_pw_apps[0]); i++) {
        reset_env_flags(read_mark, toctou_flag);
        set_active_app(non_pw_apps[i], non_pw_apps[i]);
        write_str(types_file, "text/plain;charset=utf-8\n", 0600);
        write_str(data_file, "plain-note", 0600);
        (void)capture_and_read(host, buf, sizeof(buf), &w);
        CHECK(w.status == 2 && w.sel_len == 10u && memcmp(w.body, "plain-note", 10u) == 0);
    }

    // 11. Timeouts on hung --list-types and hung payload read -> status 6 promptly.
    reset_env_flags(read_mark, toctou_flag);
    write_str(types_file, "text/plain;charset=utf-8\n", 0600);
    setenv("SB_SLEEP_LIST", "2", 1);
    uint64_t t0 = os_lin_mono_ns();
    (void)capture_and_read(host, buf, sizeof(buf), &w);
    uint64_t dt_ms = (os_lin_mono_ns() - t0) / 1000000uLL;
    CHECK(w.status == 6 && w.sel_len == 0 && dt_ms < 1200uLL);

    reset_env_flags(read_mark, toctou_flag);
    setenv("SB_SLEEP_READ", "2", 1);
    t0 = os_lin_mono_ns();
    (void)capture_and_read(host, buf, sizeof(buf), &w);
    dt_ms = (os_lin_mono_ns() - t0) / 1000000uLL;
    CHECK(w.status == 6 && w.sel_len == 0 && dt_ms < 1200uLL);

    // 12. Size cap: exact 16384 bytes succeeds; 16385 bytes -> status 11 (TooLarge).
    reset_env_flags(read_mark, toctou_flag);
    {
        uint8_t *big = (uint8_t *)malloc(16385u);
        CHECK(big != NULL);
        memset(big, 'a', 16385u);
        write_bytes(data_file, big, 16384u, 0600);
        (void)capture_and_read(host, buf, sizeof(buf), &w);
        CHECK(w.status == 2 && w.sel_len == 16384u && w.body_len == 16384u);

        write_bytes(data_file, big, 16385u, 0600);
        (void)capture_and_read(host, buf, sizeof(buf), &w);
        CHECK(w.status == 11 && w.sel_len == 0 && w.body_len == 0);
        free(big);
    }

    // 13. Invalid / split UTF-8 and embedded NUL rejected (status 10, no payload).
    {
        const uint8_t split_emoji[] = { 'o', 'k', 0xF0u, 0x9Fu, 0x94u };
        const uint8_t bad_byte[]    = { 'o', 'k', 0xFFu, '!' };
        const uint8_t overlong[]    = { 0xC0u, 0xAFu };
        const uint8_t surrogate[]   = { 0xEDu, 0xA0u, 0x80u };
        const uint8_t with_nul[]    = { 'a', 0x00u, 'b' };
        struct { const uint8_t *p; size_t n; } cases[] = {
            { split_emoji, sizeof(split_emoji) },
            { bad_byte,    sizeof(bad_byte) },
            { overlong,    sizeof(overlong) },
            { surrogate,   sizeof(surrogate) },
            { with_nul,    sizeof(with_nul) },
        };
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            reset_env_flags(read_mark, toctou_flag);
            write_bytes(data_file, cases[i].p, cases[i].n, 0600);
            (void)capture_and_read(host, buf, sizeof(buf), &w);
            CHECK(w.status == 10 && w.sel_len == 0 && w.body_len == 0);
        }
    }

    // 14. Superseded capture: slow older seq cannot overwrite newer seq.
    // Use a flag file instead of mutating environ while the first worker is alive.
    reset_env_flags(read_mark, toctou_flag);
    write_str(data_file, "fresh", 0600);
    char sleep_flag[320];
    snprintf(sleep_flag, sizeof(sleep_flag), "%s/sleep_flag", g_tmp);
    write_str(sleep_flag, "1", 0600);
    setenv("SB_SLEEP_FLAG", sleep_flag, 1);
    int ev_before = ctx_event_count();
    uint64_t old_seq = switchblade_mac_ai_capture_selection(host);
    CHECK(old_seq > 0);
    struct timespec pause = { .tv_sec = 0, .tv_nsec = 30000000L };
    nanosleep(&pause, NULL);
    unlink(sleep_flag);
    uint64_t new_seq = switchblade_mac_ai_capture_selection(host);
    CHECK(new_seq == old_seq + 1uLL);
    CHECK(wait_ctx_events(ev_before + 1, 2000));
    // Wait long enough for the older worker's sleep/timeout to finish.
    struct timespec settle = { .tv_sec = 0, .tv_nsec = 300000000L };
    nanosleep(&settle, NULL);
    CHECK(ctx_event_count() == ev_before + 1);
    uint64_t rn = switchblade_mac_ax_read_context(host, buf, sizeof(buf));
    w = parse_wire(buf, (size_t)rn);
    CHECK(w.seq == new_seq && w.status == 2 && w.sel_len == 5u && memcmp(w.body, "fresh", 5u) == 0);

    // 15. X11 xclip -o -selection primary: UTF8_STRING, Latin-1 STRING, and Latin-1 oversize.
    unsetenv("WAYLAND_DISPLAY");
    setenv("DISPLAY", ":99", 1);
    setenv("PATH", bin_x11, 1);

    reset_env_flags(read_mark, toctou_flag);
    write_str(types_file, "TARGETS\nTIMESTAMP\nUTF8_STRING\nSTRING\n", 0600);
    write_str(data_file, "x11 primary text", 0600);
    (void)capture_and_read(host, buf, sizeof(buf), &w);
    CHECK(w.status == 2 && w.sel_len == 16u && memcmp(w.body, "x11 primary text", 16u) == 0);

    reset_env_flags(read_mark, toctou_flag);
    write_str(types_file, "TARGETS\nSTRING\n", 0600);
    const uint8_t latin1[] = { 'c', 'a', 'f', 0xE9u };
    write_bytes(data_file, latin1, sizeof(latin1), 0600);
    (void)capture_and_read(host, buf, sizeof(buf), &w);
    CHECK(w.status == 2 && w.sel_len == 5u && memcmp(w.body, "caf\xC3\xA9", 5u) == 0);

    reset_env_flags(read_mark, toctou_flag);
    {
        uint8_t *lbig = (uint8_t *)malloc(9000u);
        CHECK(lbig != NULL);
        memset(lbig, 0xE9u, 9000u); // expands to 18000 UTF-8 bytes > 16384
        write_bytes(data_file, lbig, 9000u, 0600);
        (void)capture_and_read(host, buf, sizeof(buf), &w);
        CHECK(w.status == 11 && w.sel_len == 0 && w.body_len == 0);
        free(lbig);
    }

    // 16. X11 xsel-only fails closed (cannot query TARGETS for MIME/concealed markers).
    setenv("PATH", bin_xsel, 1);
    reset_env_flags(read_mark, toctou_flag);
    (void)capture_and_read(host, buf, sizeof(buf), &w);
    CHECK(w.status == 3 && w.sel_len == 0 && w.body_len == 0);

    // 17. Missing helper on both X11 and Wayland -> status 3.
    setenv("PATH", bin_empty, 1);
    reset_env_flags(read_mark, toctou_flag);
    (void)capture_and_read(host, buf, sizeof(buf), &w);
    CHECK(w.status == 3 && w.sel_len == 0 && w.body_len == 0);
    setenv("WAYLAND_DISPLAY", "wayland-test-0", 1);
    unsetenv("DISPLAY");
    (void)capture_and_read(host, buf, sizeof(buf), &w);
    CHECK(w.status == 3 && w.sel_len == 0 && w.body_len == 0);

    // 18. Global audit: zero regular-clipboard reads, zero xsel/wl-copy/Ctrl+C tool calls.
    char badbuf[4096];
    size_t badn = read_file_str(g_bad, badbuf, sizeof(badbuf));
    if (badn > 0) {
        fprintf(stderr, "Forbidden/non-primary invocations:\n%s\n", badbuf);
        exit(1);
    }
    read_file_str(g_log, logbuf, sizeof(logbuf));
    CHECK(strstr(logbuf, "clipboard") == NULL);

    printf("selection_linux_test: OK\n");
    return 0;
}
