// Focused Linux regression tests for 32 KiB script/extension output truncation (#868)
// and SIGTERM-before-SIGKILL timeout handling (#1058).
//
// Build and run (no display or network required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror -DLINUX_SCRIPT_TIMEOUT_MS=1000 \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/scripts_trunc_linux_test.c libs/gui2/linux/os_linux.c \
//     libs/gui2/linux/os_linux_scripts.c -lpthread \
//     -o .build/scripts_trunc_linux_test && .build/scripts_trunc_linux_test
#define _GNU_SOURCE
#include "os_linux_internal.h"

#define SCRIPT_MODE_FULL_OUTPUT 2uLL
#define SCRIPT_TRUNCATED_BIT    4096uLL
#define SCRIPT_OUT_MAX          (32u * 1024u)
#ifdef LINUX_SCRIPT_TIMEOUT_MS
#define TEST_SCRIPT_TIMEOUT_MS  LINUX_SCRIPT_TIMEOUT_MS
#else
#define TEST_SCRIPT_TIMEOUT_MS  15000
#endif

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static int             g_done = 0;

bool gui2_linux_shell_is_headless(uint64_t host) { (void)host; return false; }
bool gui2_linux_shell_is_visible(uint64_t host) { (void)host; return true; }
uint64_t gui2_linux_shell_set_panel_height(uint64_t host, uint64_t h_pt, bool sync_tx) {
    (void)host; (void)h_pt; (void)sync_tx; return 1uLL;
}
void gui2_linux_shell_post_menu(uint64_t host, int32_t menu_id, int32_t val) {
    (void)host; (void)val;
    if (menu_id != GUI2_MENU_SCRIPT_DONE) return;
    pthread_mutex_lock(&g_mu);
    g_done++;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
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

static void wait_done(int target) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (TEST_SCRIPT_TIMEOUT_MS / 1000) + 10;
    pthread_mutex_lock(&g_mu);
    while (g_done < target) {
        int rc = pthread_cond_timedwait(&g_cv, &g_mu, &ts);
        CHECK(rc == 0);
    }
    pthread_mutex_unlock(&g_mu);
}

static void write_file(const char *path, const void *data, size_t len, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    const uint8_t *p = (const uint8_t *)data;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w < 0 && errno == EINTR) continue;
        CHECK(w > 0);
        off += (size_t)w;
    }
    CHECK(close(fd) == 0);
    CHECK(chmod(path, mode) == 0);
}

static void make_cat_script(const char *dir, const char *name, const void *payload, size_t len, char *out_path, size_t out_sz) {
    char data_path[512];
    snprintf(data_path, sizeof(data_path), "%s/%s.bin", dir, name);
    write_file(data_path, payload, len, 0600);
    snprintf(out_path, out_sz, "%s/%s.sh", dir, name);
    char body[1024];
    int n = snprintf(body, sizeof(body), "#!/bin/sh\nexec cat '%s'\n", data_path);
    CHECK(n > 0 && (size_t)n < sizeof(body));
    write_file(out_path, body, (size_t)n, 0700);
}

static size_t read_record(int *out_exit, uint64_t *out_mode, uint8_t *unesc, size_t unesc_cap) {
    static uint8_t wire[73728];
    uint64_t n = switchblade_mac_script_read(1u, wire, sizeof(wire) - 1u);
    CHECK(n > 0 && n < sizeof(wire));
    wire[n] = '\0';
    char *t1 = strchr((char *)wire, '\t');
    CHECK(t1 != NULL);
    *t1 = '\0';
    char *t2 = strchr(t1 + 1, '\t');
    CHECK(t2 != NULL);
    *t2 = '\0';
    char *t3 = strchr(t2 + 1, '\t');
    CHECK(t3 != NULL);
    *out_exit = atoi((char *)wire);
    *out_mode = (uint64_t)strtoull(t1 + 1, NULL, 10);
    size_t out_n = 0;
    for (const char *p = t3 + 1; *p; p++) {
        uint8_t ch = (uint8_t)*p;
        if (ch == '\\' && p[1] != '\0') {
            p++;
            if (*p == 'n') ch = '\n';
            else if (*p == 't') ch = '\t';
            else ch = (uint8_t)*p;
        }
        CHECK(out_n < unesc_cap);
        unesc[out_n++] = ch;
    }
    return out_n;
}

static size_t run_script_sync(const char *path, int *out_exit, uint64_t *out_mode, uint8_t *unesc, size_t unesc_cap) {
    pthread_mutex_lock(&g_mu);
    int prev = g_done;
    pthread_mutex_unlock(&g_mu);
    CHECK(switchblade_mac_run_script(1u, (const uint8_t *)path, strlen(path),
        SCRIPT_MODE_FULL_OUTPUT, NULL, 0, NULL, 0, NULL, 0, NULL, 0) == 1u);
    wait_done(prev + 1);
    return read_record(out_exit, out_mode, unesc, unesc_cap);
}

static size_t build_lines(char *buf, size_t cap, int count, const char *eol) {
    size_t off = 0;
    for (int i = 1; i <= count; i++) {
        int w = snprintf(buf + off, cap - off, "line %d%s", i, eol);
        CHECK(w > 0 && off + (size_t)w < cap);
        off += (size_t)w;
    }
    return off;
}

int main(void) {
    char tmp[] = "/tmp/sb-trunc-test-XXXXXX";
    CHECK(mkdtemp(tmp) != NULL);

    static char src[131072];
    static uint8_t got[65536];
    char script[512];
    int code = -1;
    uint64_t mode = 0;

    // 1. Short output (100 lines) is not flagged as truncated.
    size_t n = build_lines(src, sizeof(src), 100, "\n");
    make_cat_script(tmp, "short", src, n, script, sizeof(script));
    size_t got_n = run_script_sync(script, &code, &mode, got, sizeof(got));
    CHECK(code == 0 && (mode & SCRIPT_TRUNCATED_BIT) == 0 && got_n == n);
    CHECK(memcmp(got, src, n) == 0);

    // 2. Exact 32 KiB output fits completely with no truncation bit (not clipped at 32,767).
    memset(src, 'a', SCRIPT_OUT_MAX);
    make_cat_script(tmp, "exact", src, SCRIPT_OUT_MAX, script, sizeof(script));
    got_n = run_script_sync(script, &code, &mode, got, sizeof(got));
    CHECK(code == 0 && (mode & SCRIPT_TRUNCATED_BIT) == 0 && got_n == SCRIPT_OUT_MAX);

    // 3. 5,000 LF lines (> 32 KiB) set SCRIPT_TRUNCATED_BIT and keep the full 32 KiB prefix.
    n = build_lines(src, sizeof(src), 5000, "\n");
    CHECK(n > SCRIPT_OUT_MAX);
    make_cat_script(tmp, "lf5k", src, n, script, sizeof(script));
    got_n = run_script_sync(script, &code, &mode, got, sizeof(got));
    CHECK(code == 0 && (mode & SCRIPT_TRUNCATED_BIT) != 0 && got_n == SCRIPT_OUT_MAX);
    CHECK(memcmp(got, src, SCRIPT_OUT_MAX) == 0);

    // 4. 5,000 CRLF lines (> 32 KiB) strip '\r' below 32 KiB and still set SCRIPT_TRUNCATED_BIT.
    n = build_lines(src, sizeof(src), 5000, "\r\n");
    CHECK(n > SCRIPT_OUT_MAX);
    make_cat_script(tmp, "crlf5k", src, n, script, sizeof(script));
    got_n = run_script_sync(script, &code, &mode, got, sizeof(got));
    CHECK(code == 0 && (mode & SCRIPT_TRUNCATED_BIT) != 0);
    CHECK(got_n > 0 && got_n < SCRIPT_OUT_MAX && memchr(got, '\r', got_n) == NULL);

    // 5. Multi-byte UTF-8 split at byte 32,768 (32768 % 3 == 2) trims cleanly to 32,766 and sets bit.
    size_t ulen = 0;
    for (int i = 0; i < 12000; i++) {
        src[ulen++] = (char)0xE3;
        src[ulen++] = (char)0x81;
        src[ulen++] = (char)0x82;
    }
    make_cat_script(tmp, "utf8", src, ulen, script, sizeof(script));
    got_n = run_script_sync(script, &code, &mode, got, sizeof(got));
    CHECK(code == 0 && (mode & SCRIPT_TRUNCATED_BIT) != 0 && got_n == 32766u);
    CHECK(memcmp(got, src, 32766u) == 0);

    // 6. Tier 0 extension runner shares the same 32 KiB truncation flag.
    char crlf_script[512];
    snprintf(crlf_script, sizeof(crlf_script), "%s/crlf5k.sh", tmp);
    const char *tag = "ext:demo:long";
    pthread_mutex_lock(&g_mu);
    int prev = g_done;
    pthread_mutex_unlock(&g_mu);
    CHECK(switchblade_mac_ext_run_argv(1u, (const uint8_t *)tag, strlen(tag),
        (const uint8_t *)crlf_script, strlen(crlf_script) + 1u,
        SCRIPT_MODE_FULL_OUTPUT, NULL, 0, NULL, 0, NULL, 0, NULL, 0) == 1u);
    wait_done(prev + 1);
    got_n = read_record(&code, &mode, got, sizeof(got));
    CHECK(code == 0 && (mode & SCRIPT_TRUNCATED_BIT) != 0 && got_n < SCRIPT_OUT_MAX);

    // 7. #1058: gui2_linux_run_child sends SIGTERM before SIGKILL, keeps stdout open during cleanup,
    //    still kills scripts that ignore SIGTERM, and handles post-EOF timeouts and explicit exit 124.
    char lock_p[512], clean_p[512], body[1024], cbuf[256];
    snprintf(lock_p, sizeof(lock_p), "%s/backup.lock", tmp);
    snprintf(clean_p, sizeof(clean_p), "%s/cleanup", tmp);
    snprintf(script, sizeof(script), "%s/term_trap.sh", tmp);
    int bn = snprintf(body, sizeof(body),
        "#!/bin/sh\n"
        "trap 'echo cleaning; rm -f \"%s\"; printf \"lock removed\" > \"%s\"; exit 1' TERM\n"
        ": > \"%s\"\n"
        "sleep 30 &\n"
        "wait\n", lock_p, clean_p, lock_p);
    CHECK(bn > 0 && (size_t)bn < sizeof(body));
    write_file(script, body, (size_t)bn, 0700);
    bool timed_out = false;
    char *t_argv[] = { script, NULL };
    Gui2LinuxChildOpts t_opts = {
        .timeout_ms = 250, .term_grace_ms = 800, .out_timed_out = &timed_out,
        .merge_stderr = true, .drain_to_eof = true,
    };
    (void)gui2_linux_run_child(t_argv, &t_opts, cbuf, sizeof(cbuf), &code);
    CHECK(code == 124 && timed_out);
    CHECK(access(lock_p, F_OK) != 0);
    int cfd = open(clean_p, O_RDONLY);
    CHECK(cfd >= 0);
    ssize_t cr = read(cfd, cbuf, sizeof(cbuf) - 1u);
    close(cfd);
    CHECK(cr == 12 && memcmp(cbuf, "lock removed", 12u) == 0);

    // Post-EOF timeout (stdout/stderr already closed) also delivers SIGTERM before SIGKILL.
    unlink(clean_p);
    snprintf(script, sizeof(script), "%s/term_eof.sh", tmp);
    bn = snprintf(body, sizeof(body),
        "#!/bin/sh\n"
        "trap 'printf \"eof ok\" > \"%s\"; exit 1' TERM\n"
        "exec >/dev/null 2>&1\n"
        "sleep 30 &\n"
        "wait\n", clean_p);
    CHECK(bn > 0 && (size_t)bn < sizeof(body));
    write_file(script, body, (size_t)bn, 0700);
    timed_out = false;
    (void)gui2_linux_run_child(t_argv, &t_opts, cbuf, sizeof(cbuf), &code);
    CHECK(code == 124 && timed_out && access(clean_p, F_OK) == 0);

    // Script ignoring SIGTERM is still killed via SIGKILL after term_grace_ms.
    snprintf(script, sizeof(script), "%s/term_ign.sh", tmp);
    const char *ign_body = "#!/bin/sh\ntrap '' TERM\nsleep 30\n";
    write_file(script, ign_body, strlen(ign_body), 0700);
    Gui2LinuxChildOpts ign_opts = {
        .timeout_ms = 200, .term_grace_ms = 250, .out_timed_out = &timed_out,
        .merge_stderr = true, .drain_to_eof = true,
    };
    uint64_t t0 = os_lin_mono_ns();
    timed_out = false;
    (void)gui2_linux_run_child(t_argv, &ign_opts, cbuf, sizeof(cbuf), &code);
    uint64_t elapsed_ms = (os_lin_mono_ns() - t0) / 1000000uLL;
    CHECK(code == 124 && timed_out && elapsed_ms >= 350uLL && elapsed_ms < 5000uLL);

    // Explicit exit 124 is not reported as a timeout.
    snprintf(script, sizeof(script), "%s/exit124.sh", tmp);
    const char *e124_body = "#!/bin/sh\nprintf 'plain 124'\nexit 124\n";
    write_file(script, e124_body, strlen(e124_body), 0700);
    got_n = run_script_sync(script, &code, &mode, got, sizeof(got));
    CHECK(code == 124 && got_n == 9u && memcmp(got, "plain 124", 9u) == 0);

    // End-to-end script runner sends SIGTERM and prepends "Timed out after <N> s\n".
    unlink(clean_p);
    snprintf(script, sizeof(script), "%s/slow_export.sh", tmp);
    bn = snprintf(body, sizeof(body),
        "#!/bin/sh\n"
        "trap 'rm -f \"%s\"; printf \"done\" > \"%s\"; exit 1' TERM\n"
        ": > \"%s\"\n"
        "printf 'partial\\n'\n"
        "sleep 30 &\n"
        "wait\n", lock_p, clean_p, lock_p);
    CHECK(bn > 0 && (size_t)bn < sizeof(body));
    write_file(script, body, (size_t)bn, 0700);
    got_n = run_script_sync(script, &code, &mode, got, sizeof(got));
    char want_prefix[64];
    int wp_n = (TEST_SCRIPT_TIMEOUT_MS % 1000 == 0)
        ? snprintf(want_prefix, sizeof(want_prefix), "Timed out after %d s\npartial\n", TEST_SCRIPT_TIMEOUT_MS / 1000)
        : snprintf(want_prefix, sizeof(want_prefix), "Timed out after %.1f s\npartial\n", (double)TEST_SCRIPT_TIMEOUT_MS / 1000.0);
    CHECK(code == 124 && wp_n > 0 && got_n == (size_t)wp_n);
    CHECK(memcmp(got, want_prefix, (size_t)wp_n) == 0);
    CHECK(access(lock_p, F_OK) != 0 && access(clean_p, F_OK) == 0);

    char *rm_argv[] = { (char *)"rm", (char *)"-rf", tmp, NULL };
    Gui2LinuxChildOpts rm_opts = { .timeout_ms = 5000 };
    char sink[64];
    int rm_code = 0;
    (void)gui2_linux_run_child(rm_argv, &rm_opts, sink, sizeof(sink), &rm_code);
    printf("scripts_trunc_linux_test: PASS\n");
    return 0;
}
