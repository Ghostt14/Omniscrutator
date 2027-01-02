// Focused regression tests for Linux per-process CPU sampling (#649) and
// .desktop whitespace around '=' (#650) (no display required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/proc_desktop_linux_test.c \
//     libs/gui2/linux/os_linux_sysmon.c \
//     libs/gui2/linux/os_linux_apps.c \
//     libs/gui2/linux/os_linux_procs.c \
//     -lpthread -o .build/proc_desktop_linux_test && .build/proc_desktop_linux_test
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "os_linux_desktop.h"
#include "os_linux_procs.h"
#include "os_linux_procs_cache.h"
#include <assert.h>

static int  g_spawn_calls = 0;
static bool g_spawn_term = false;
static bool g_has_gio = false;
static bool g_has_gtk_launch = false;
static char g_spawn_wd[512];
static char g_spawn_argv0[256];
static char g_spawn_argv1[256];

// Minimal link stubs for unrelated host modules.
bool gui2_linux_has_cmd(const char *cmd) {
    if (!cmd) return false;
    if (strcmp(cmd, "/bin/true") == 0) return true;
    if (strcmp(cmd, "gio") == 0) return g_has_gio;
    if (strcmp(cmd, "gtk-launch") == 0) return g_has_gtk_launch;
    return false;
}
bool gui2_linux_spawn_detached(char *const argv[]) { (void)argv; return false; }
bool gui2_linux_find_desktop_icon(const char *p, char *o, uint64_t sz) { (void)p; (void)o; (void)sz; return false; }
void os_lin_detach_stdio(void) {}
void os_lin_write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += (size_t)w;
    }
}
int  os_lin_move_fd_above_stdio_cloexec(int fd) { return fd; }
bool os_lin_has_terminal(void) { return true; }
bool os_lin_spawn_detached_exec(const char *p, char *const argv[], const char *wd, bool term, size_t argc) {
    (void)p;
    g_spawn_calls++;
    g_spawn_term = term;
    snprintf(g_spawn_wd, sizeof(g_spawn_wd), "%s", wd ? wd : "");
    snprintf(g_spawn_argv0, sizeof(g_spawn_argv0), "%s", (argc > 0 && argv[0]) ? argv[0] : "");
    snprintf(g_spawn_argv1, sizeof(g_spawn_argv1), "%s", (argc > 1 && argv[1]) ? argv[1] : "");
    return true;
}
bool os_lin_spawn_detached_exec_scoped(const char *p, char *const argv[], const char *wd, bool term, size_t argc, const char *hint) {
    (void)hint; return os_lin_spawn_detached_exec(p, argv, wd, term, argc);
}
size_t gui2_linux_run_child(char *const argv[], const Gui2LinuxChildOpts *opts,
                            char *out, size_t cap, int *out_exit_code) {
    (void)argv; (void)opts; (void)out; (void)cap;
    if (out_exit_code) *out_exit_code = -1;
    return 0u;
}

static void write_file(const char *path, const char *content) {
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    size_t n = strlen(content);
    assert(fwrite(content, 1, n, f) == n);
    assert(fclose(f) == 0);
}

static void rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
                char child[1024];
                snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
                rm_rf(child);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void write_proc_stat(const char *proc_root, uint64_t pid, const char *comm,
                            uint64_t utime, uint64_t stime, uint64_t starttime) {
    char dir[512], path[600], body[512];
    snprintf(dir, sizeof(dir), "%s/%llu", proc_root, (unsigned long long)pid);
    (void)mkdir(dir, 0700);
    snprintf(path, sizeof(path), "%s/stat", dir);
    // Fields: 1 pid, 2 (comm), 3..13 (11 fields), 14 utime, 15 stime, 16..21 (6 fields), 22 starttime.
    snprintf(body, sizeof(body),
             "%llu (%s) R 1 1 1 0 -1 0 0 0 0 0 %llu %llu 0 0 20 0 1 0 %llu 0 0\n",
             (unsigned long long)pid, comm,
             (unsigned long long)utime, (unsigned long long)stime,
             (unsigned long long)starttime);
    write_file(path, body);
}

static uint32_t expected_bucket(uint64_t pid) {
    uint64_t h = pid * 11400714819323198485uLL;
    return (uint32_t)((h ^ (h >> 32)) & 4095u);
}

static void test_proc_cpu_collisions_and_reuse(void) {
    char proc_root[] = "/tmp/sb-proc-cpu-XXXXXX";
    assert(mkdtemp(proc_root) != NULL);

    long tck = sysconf(_SC_CLK_TCK);
    if (tck <= 0) tck = 100;
    uint64_t half_sec_ticks = (uint64_t)tck / 2u;
    assert(half_sec_ticks > 0);
    uint64_t sec_ns = 1000000000uLL;
    uint64_t t0 = 10uLL * sec_ns;

    // 1. Issue #649: PIDs 1000, 3048 (diff 2048), 3049, and 5096 (diff 4096).
    const uint64_t pids[4] = { 1000u, 3048u, 3049u, 5096u };
    for (int i = 0; i < 4; i++) {
        write_proc_stat(proc_root, pids[i], i == 0 ? "my ) app" : "worker", 100u, 10u, 500u + (uint64_t)i);
        assert(os_lin_proc_cpu_x10_from(proc_root, pids[i], t0) == 0u);
    }
    // Two subsequent 1-second scans, each advancing utime by 0.5 s -> 500 (50.0%).
    for (uint64_t scan = 1; scan <= 2; scan++) {
        uint64_t now = t0 + scan * sec_ns;
        for (int i = 0; i < 4; i++) {
            write_proc_stat(proc_root, pids[i], i == 0 ? "my ) app" : "worker",
                            100u + scan * half_sec_ticks, 10u, 500u + (uint64_t)i);
            assert(os_lin_proc_cpu_x10_from(proc_root, pids[i], now) == 500u);
        }
    }
    // Hold only PID 1000 constant for one interval -> 0, 500, 500, 500.
    uint64_t t3 = t0 + 3uLL * sec_ns;
    for (int i = 1; i < 4; i++) {
        write_proc_stat(proc_root, pids[i], "worker", 100u + 3u * half_sec_ticks, 10u, 500u + (uint64_t)i);
    }
    assert(os_lin_proc_cpu_x10_from(proc_root, pids[0], t3) == 0u);
    for (int i = 1; i < 4; i++) {
        assert(os_lin_proc_cpu_x10_from(proc_root, pids[i], t3) == 500u);
    }

    // 2. Sub-50ms sample returns 0 without overwriting the previous baseline.
    write_proc_stat(proc_root, pids[0], "my ) app", 100u + 3u * half_sec_ticks, 10u, 500u);
    assert(os_lin_proc_cpu_x10_from(proc_root, pids[0], t3 + 10000000uLL) == 0u);
    assert(os_lin_proc_cpu_x10_from(proc_root, pids[0], t3 + sec_ns) == 500u);

    // 3. PID reuse (same PID, new starttime) resets instead of returning a bogus delta.
    write_proc_stat(proc_root, pids[0], "reused", 100u + 10u * half_sec_ticks, 10u, 9999u);
    assert(os_lin_proc_cpu_x10_from(proc_root, pids[0], t3 + 2uLL * sec_ns) == 0u);
    write_proc_stat(proc_root, pids[0], "reused", 100u + 11u * half_sec_ticks, 10u, 9999u);
    assert(os_lin_proc_cpu_x10_from(proc_root, pids[0], t3 + 3uLL * sec_ns) == 500u);

    // 4. Eight PIDs that genuinely collide in the exact same hash bucket all coexist via probing.
    uint64_t coll[8];
    size_t nc = 0;
    uint32_t target = expected_bucket(20000u);
    for (uint64_t cand = 20000u; nc < 8u && cand < 200000u; cand++) {
        if (expected_bucket(cand) == target) coll[nc++] = cand;
    }
    assert(nc == 8u);
    uint64_t tc = t3 + 10uLL * sec_ns;
    for (size_t i = 0; i < nc; i++) {
        write_proc_stat(proc_root, coll[i], "coll", 50u, 0u, 777u);
        assert(os_lin_proc_cpu_x10_from(proc_root, coll[i], tc) == 0u);
    }
    for (size_t i = 0; i < nc; i++) {
        write_proc_stat(proc_root, coll[i], "coll", 50u + half_sec_ticks, 0u, 777u);
        assert(os_lin_proc_cpu_x10_from(proc_root, coll[i], tc + sec_ns) == 500u);
    }

    // 5. Sentinel PID 0 and missing stat fail cleanly.
    assert(os_lin_proc_cpu_x10_from(proc_root, 0u, tc + 2uLL * sec_ns) == 0u);
    assert(os_lin_proc_cpu_x10_from(proc_root, 999999u, tc + 2uLL * sec_ns) == 0u);

    rm_rf(proc_root);
}

static size_t count_desktop_rows(const char *tsv, const char *desktop_id, const char *name) {
    char needle[256];
    snprintf(needle, sizeof(needle), "\t%s\t%s\t", desktop_id, name);
    size_t count = 0;
    const char *p = tsv;
    while ((p = strstr(p, needle)) != NULL) {
        count++;
        p += strlen(needle);
    }
    return count;
}

static void test_desktop_split_kv_unit(void) {
    const char *k = NULL, *v = NULL;
    char a[] = "Name = Notes";
    assert(gui2_linux_desktop_split_kv(a, &k, &v) && strcmp(k, "Name") == 0 && strcmp(v, "Notes") == 0);
    char b[] = "Exec\t =\t env FOO=bar /bin/true";
    assert(gui2_linux_desktop_split_kv(b, &k, &v) && strcmp(k, "Exec") == 0 && strcmp(v, "env FOO=bar /bin/true") == 0);
    char c[] = "Name[fr] = Bloc-notes";
    assert(gui2_linux_desktop_split_kv(c, &k, &v) && strcmp(k, "Name[fr]") == 0 && strcmp(v, "Bloc-notes") == 0);
    char d[] = "Exec =   \t ";
    assert(gui2_linux_desktop_split_kv(d, &k, &v) && strcmp(k, "Exec") == 0 && strcmp(v, "") == 0);
    char e[] = "# Name = Comment";
    assert(!gui2_linux_desktop_split_kv(e, &k, &v));
    char f[] = "   = orphan";
    assert(!gui2_linux_desktop_split_kv(f, &k, &v));
    char g[] = "NoEqualsHere";
    assert(!gui2_linux_desktop_split_kv(g, &k, &v));
    char h[] = "[Desktop Entry]";
    assert(!gui2_linux_desktop_split_kv(h, &k, &v));
}

static void test_desktop_spaces_around_equals(void) {
    char base[] = "/tmp/sb-desktop-eq-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char xh[256], xd[256], apps_h[320], apps_d[320], file[400];
    snprintf(xh, sizeof(xh), "%s/home", base);
    snprintf(xd, sizeof(xd), "%s/sys", base);
    snprintf(apps_h, sizeof(apps_h), "%s/applications", xh);
    snprintf(apps_d, sizeof(apps_d), "%s/applications", xd);
    assert(mkdir(xh, 0700) == 0 && mkdir(xd, 0700) == 0);
    assert(mkdir(apps_h, 0700) == 0 && mkdir(apps_d, 0700) == 0);
    snprintf(file, sizeof(file), "%s/org.example.Notes.desktop", apps_h);

    const char *old_xh = getenv("XDG_DATA_HOME");
    const char *old_xd = getenv("XDG_DATA_DIRS");
    char *save_xh = old_xh ? strdup(old_xh) : NULL;
    char *save_xd = old_xd ? strdup(old_xd) : NULL;
    assert(setenv("XDG_DATA_HOME", xh, 1) == 0);
    assert(setenv("XDG_DATA_DIRS", xd, 1) == 0);

    struct {
        const char *body;
        size_t      want;
    } cases[] = {
        { "[Desktop Entry]\nType=Application\nName=Notes\nExec=/bin/true\n", 1u },
        { "[Desktop Entry]\nType=Application\nName = Notes\nExec=/bin/true\n", 1u },
        { "[Desktop Entry]\nType=Application\nName=Notes\nExec = /bin/true\n", 1u },
        { "[Desktop Entry]\nType = Application\nName\t=\tNotes\nExec \t= /bin/true\n", 1u },
        { "[Desktop Entry]\nType=Application\nName=Notes\nExec=/bin/true\nHidden = true\n", 0u },
        { "[Desktop Entry]\nType=Application\nName=Notes\nExec=/bin/true\nHidden=true\n", 0u },
        { "[Desktop Entry]\nType=Application\nName=Notes\nExec=/bin/true\nNoDisplay = true\n", 0u },
        { "[Desktop Entry]\nType = Link\nName=Notes\nExec=/bin/true\n", 0u },
        { "[Desktop Entry]\nType=Application\nName=Notes\nExec =   \n", 0u },
        { "[Desktop Entry]\nType=Application\nName =   \nExec=/bin/true\n", 0u },
    };

    uint8_t *buf = (uint8_t *)calloc(1, 131072u);
    assert(buf != NULL);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        write_file(file, cases[i].body);
        memset(buf, 0, 131072u);
        uint64_t n = gui2_linux_scan_apps_buf(buf, 131072u);
        assert(n < 131072u);
        assert(count_desktop_rows((const char *)buf, "org.example.Notes", "Notes") == cases[i].want);
    }

    // User-level `Hidden = true` masks a visible system entry with the same desktop ID.
    char sys_file[400];
    snprintf(sys_file, sizeof(sys_file), "%s/org.example.Notes.desktop", apps_d);
    write_file(sys_file, "[Desktop Entry]\nType=Application\nName=Notes\nExec=/bin/true\n");
    write_file(file, "[Desktop Entry]\nType=Application\nName=Notes\nExec=/bin/true\nHidden = true\n");
    memset(buf, 0, 131072u);
    (void)gui2_linux_scan_apps_buf(buf, 131072u);
    assert(count_desktop_rows((const char *)buf, "org.example.Notes", "Notes") == 0u);
    unlink(sys_file);

    // Launching a .desktop file with spaces around '=' parses Exec/Name/TryExec/Path/Terminal.
    char launch_body[512];
    snprintf(launch_body, sizeof(launch_body),
             "[Desktop Entry]\nType = Application\nName = Notes\nTryExec = /bin/true\n"
             "Path = %s\nExec = /bin/true %%c\nTerminal = true\n", base);
    write_file(file, launch_body);
    g_spawn_calls = 0;
    assert(switchblade_mac_open_app_url((const uint8_t *)file, (uint64_t)strlen(file)) == 1u);
    assert(g_spawn_calls == 1);
    assert(g_spawn_term == true);
    assert(strcmp(g_spawn_wd, base) == 0);
    assert(strcmp(g_spawn_argv0, "/bin/true") == 0);
    assert(strcmp(g_spawn_argv1, "Notes") == 0);

    // Running-app matcher (read_desktop_target) also honors spaces around '=' on Exec and Hidden.
    char fake_proc[256], pdir[320], pcomm[360];
    snprintf(fake_proc, sizeof(fake_proc), "%s/proc", base);
    snprintf(pdir, sizeof(pdir), "%s/4242", fake_proc);
    snprintf(pcomm, sizeof(pcomm), "%s/comm", pdir);
    assert(mkdir(fake_proc, 0700) == 0 && mkdir(pdir, 0700) == 0);
    write_file(pcomm, "sbnotes\n");
    Gui2LinuxAppDir dir = { .prio = 0 };
    snprintf(dir.dir, sizeof(dir.dir), "%s", apps_h);
    write_file(file, "[Desktop Entry]\nType = Application\nName = Notes\nExec = /usr/bin/sbnotes\n");
    memset(buf, 0, 131072u);
    uint64_t rn = os_lin_running_apps_from(fake_proc, &dir, 1, geteuid(), getpid(), buf, 131072u);
    assert(rn > 0 && strstr((const char *)buf, "org.example.Notes.desktop") != NULL);
    write_file(file, "[Desktop Entry]\nType = Application\nName = Notes\nExec = /usr/bin/sbnotes\nHidden = true\n");
    memset(buf, 0, 131072u);
    rn = os_lin_running_apps_from(fake_proc, &dir, 1, geteuid(), getpid(), buf, 131072u);
    assert(rn == 0 || strstr((const char *)buf, "org.example.Notes.desktop") == NULL);

    free(buf);
    if (save_xh) { setenv("XDG_DATA_HOME", save_xh, 1); free(save_xh); } else unsetenv("XDG_DATA_HOME");
    if (save_xd) { setenv("XDG_DATA_DIRS", save_xd, 1); free(save_xd); } else unsetenv("XDG_DATA_DIRS");
    rm_rf(base);
}

static void write_sysmon_stat_128(const char *path, int ncpu,
                                  uint64_t lo_user, uint64_t lo_idle,
                                  uint64_t hi_user, uint64_t hi_idle,
                                  uint64_t hi_iowait, uint64_t hi_steal) {
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    uint64_t agg_u = 0, agg_i = 0, agg_w = 0, agg_s = 0;
    for (int i = 0; i < ncpu; i++) {
        if (i < 64) { agg_u += lo_user; agg_i += lo_idle; }
        else { agg_u += hi_user; agg_i += hi_idle; agg_w += hi_iowait; agg_s += hi_steal; }
    }
    fprintf(f, "cpu  %llu 0 0 %llu %llu 0 0 %llu 999 0\n",
            (unsigned long long)agg_u, (unsigned long long)agg_i,
            (unsigned long long)agg_w, (unsigned long long)agg_s);
    for (int i = 0; i < ncpu; i++) {
        if (i < 64) {
            fprintf(f, "cpu%d %llu 0 0 %llu 0 0 0 0 7 0\n", i,
                    (unsigned long long)lo_user, (unsigned long long)lo_idle);
        } else {
            fprintf(f, "cpu%d %llu 0 0 %llu %llu 0 0 %llu 7 0\n", i,
                    (unsigned long long)hi_user, (unsigned long long)hi_idle,
                    (unsigned long long)hi_iowait, (unsigned long long)hi_steal);
        }
    }
    fprintf(f, "intr 12345 0 0 0\nctxt 67890\n");
    assert(fclose(f) == 0);
}

// Mirror sysmon_parse_proc_stat_line + sysmon_sum_cores (capped at 64 rows, like Blood).
static size_t sum_stat_rows(const char *buf, size_t len, uint64_t *busy_out, uint64_t *total_out) {
    size_t rows = 0;
    uint64_t busy = 0, total = 0;
    const char *p = buf;
    const char *end = buf + len;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        assert(nl != NULL);
        char line[640];
        size_t ll = (size_t)(nl - p);
        assert(ll < sizeof(line));
        memcpy(line, p, ll);
        line[ll] = '\0';
        p = nl + 1;
        assert(strncmp(line, "STAT\tcpu", 8) == 0);
        assert(line[8] >= '0' && line[8] <= '9');
        if (rows >= 64u) continue;
        const char *c = line + 8;
        while (*c >= '0' && *c <= '9') c++;
        uint64_t v[8] = { 0 };
        size_t nv = 0;
        while (nv < 8u) {
            while (*c == ' ') c++;
            if (!*c) break;
            const char *ce = NULL;
            v[nv++] = gui2_parse_u64(c, &ce);
            assert(ce > c);
            c = ce;
        }
        assert(nv >= 4u);
        uint64_t rb = v[0] + v[1] + v[2] + v[5] + v[6] + v[7];
        uint64_t ri = v[3] + v[4];
        busy += rb;
        total += rb + ri;
        rows++;
    }
    *busy_out = busy;
    *total_out = total;
    return rows;
}

static void test_sysmon_stat_over_64_cpus(void) {
    char base[] = "/tmp/sb-sysmon-stat-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char path[320];
    snprintf(path, sizeof(path), "%s/stat", base);
    char *buf = (char *)calloc(1, 32768u);
    assert(buf != NULL);

    uint64_t b0 = 0, t0 = 0, b1 = 0, t1 = 0;
    // Baseline: 128 CPUs.
    write_sysmon_stat_128(path, 128, 1000u, 2000u, 1000u, 2000u, 0u, 0u);
    size_t n = os_lin_sysmon_stat_from(path, buf, 32768u);
    assert(n > 0 && n < 32768u);
    assert(sum_stat_rows(buf, n, &b0, &t0) == 64u);

    // Issue #660: CPUs 0..63 idle +100, CPUs 64..127 user +100 -> 50.0% (500).
    write_sysmon_stat_128(path, 128, 1000u, 2100u, 1100u, 2000u, 0u, 0u);
    n = os_lin_sysmon_stat_from(path, buf, 32768u);
    assert(sum_stat_rows(buf, n, &b1, &t1) == 64u);
    assert(b1 - b0 == 6400u && t1 - t0 == 12800u);
    assert(((b1 - b0) * 1000u) / (t1 - t0) == 500u);

    // Swapped halves: CPUs 0..63 user +100, CPUs 64..127 idle +100 -> 50.0% (500).
    b0 = b1; t0 = t1;
    write_sysmon_stat_128(path, 128, 1100u, 2100u, 1100u, 2100u, 0u, 0u);
    n = os_lin_sysmon_stat_from(path, buf, 32768u);
    assert(sum_stat_rows(buf, n, &b1, &t1) == 64u);
    assert(b1 - b0 == 6400u && t1 - t0 == 12800u);
    assert(((b1 - b0) * 1000u) / (t1 - t0) == 500u);

    // All 128 idle (+100 idle each) -> 0.0% (0).
    b0 = b1; t0 = t1;
    write_sysmon_stat_128(path, 128, 1100u, 2200u, 1100u, 2200u, 0u, 0u);
    n = os_lin_sysmon_stat_from(path, buf, 32768u);
    assert(sum_stat_rows(buf, n, &b1, &t1) == 64u);
    assert(b1 - b0 == 0u && t1 - t0 == 12800u);

    // Folded tail preserves iowait (idle) and steal (busy) columns.
    b0 = b1; t0 = t1;
    write_sysmon_stat_128(path, 128, 1100u, 2200u, 1100u, 2200u, 75u, 25u);
    n = os_lin_sysmon_stat_from(path, buf, 32768u);
    assert(sum_stat_rows(buf, n, &b1, &t1) == 64u);
    assert(b1 - b0 == 64u * 25u && t1 - t0 == 64u * 100u);

    // Exactly 64 CPUs: 64th line is emitted verbatim (including trailing guest columns).
    write_sysmon_stat_128(path, 64, 10u, 20u, 0u, 0u, 0u, 0u);
    memset(buf, 0, 32768u);
    n = os_lin_sysmon_stat_from(path, buf, 32768u);
    assert(sum_stat_rows(buf, n, &b1, &t1) == 64u);
    assert(strstr(buf, "STAT\tcpu63 10 0 0 20 0 0 0 0 7 0\n") != NULL);

    // Fewer than 64 CPUs: all rows emitted verbatim.
    write_sysmon_stat_128(path, 4, 10u, 20u, 0u, 0u, 0u, 0u);
    n = os_lin_sysmon_stat_from(path, buf, 32768u);
    assert(sum_stat_rows(buf, n, &b1, &t1) == 4u && b1 == 40u && t1 == 120u);

    // Malformed 64th row does not leak partial columns when folding the 65th row.
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    for (int i = 0; i < 63; i++) fprintf(f, "cpu%d 1 0 0 1 0 0 0 0\n", i);
    fprintf(f, "cpu63 9999 bad 0 0\n");
    fprintf(f, "cpu64 5 0 0 15 0 0 0 0\n");
    assert(fclose(f) == 0);
    n = os_lin_sysmon_stat_from(path, buf, 32768u);
    assert(sum_stat_rows(buf, n, &b1, &t1) == 64u && b1 == 68u && t1 == 146u);

    free(buf);
    rm_rf(base);
}

static void read_file_str(const char *path, char *out, size_t cap) {
    out[0] = '\0';
    FILE *f = fopen(path, "r");
    assert(f != NULL);
    size_t n = fread(out, 1, cap - 1u, f);
    out[n] = '\0';
    fclose(f);
}

static void test_desktop_dbus_activatable(void) {
    // D-Bus well-known bus name validation.
    assert(os_lin_is_valid_dbus_name("org.example.Notes", 17u));
    assert(os_lin_is_valid_dbus_name("a.b", 3u));
    assert(os_lin_is_valid_dbus_name("org.foo_bar.Baz-1", 17u));
    assert(!os_lin_is_valid_dbus_name("", 0u));
    assert(!os_lin_is_valid_dbus_name("notes", 5u));
    assert(!os_lin_is_valid_dbus_name(".org.Notes", 10u));
    assert(!os_lin_is_valid_dbus_name("org.Notes.", 10u));
    assert(!os_lin_is_valid_dbus_name("org..Notes", 10u));
    assert(!os_lin_is_valid_dbus_name("org.123.Notes", 13u));
    assert(!os_lin_is_valid_dbus_name("org.example.Notes!", 18u));
    char long_name[260];
    memset(long_name, 'a', sizeof(long_name));
    long_name[3] = '.';
    assert(os_lin_is_valid_dbus_name(long_name, 255u));
    assert(!os_lin_is_valid_dbus_name(long_name, 256u));

    char id[256];
    assert(os_lin_desktop_path_dbus_id("/usr/share/applications/org.example.Notes.desktop", id, sizeof(id)));
    assert(strcmp(id, "org.example.Notes") == 0);
    assert(!os_lin_desktop_path_dbus_id("/tmp/-org.example.Notes.desktop", id, sizeof(id)));
    assert(!os_lin_desktop_path_dbus_id("/tmp/notes.desktop", id, sizeof(id)));

    char base[] = "/tmp/sb-desktop-dbus-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char xh[256], xd[256], apps_h[320], bin_dir[320], file[400], bad_file[400];
    snprintf(xh, sizeof(xh), "%s/home", base);
    snprintf(xd, sizeof(xd), "%s/sys", base);
    snprintf(apps_h, sizeof(apps_h), "%s/applications", xh);
    snprintf(bin_dir, sizeof(bin_dir), "%s/bin", base);
    assert(mkdir(xh, 0700) == 0 && mkdir(xd, 0700) == 0);
    assert(mkdir(apps_h, 0700) == 0 && mkdir(bin_dir, 0700) == 0);
    snprintf(file, sizeof(file), "%s/org.example.Notes.desktop", apps_h);

    const char *old_xh = getenv("XDG_DATA_HOME");
    const char *old_xd = getenv("XDG_DATA_DIRS");
    const char *old_path = getenv("PATH");
    char *save_xh = old_xh ? strdup(old_xh) : NULL;
    char *save_xd = old_xd ? strdup(old_xd) : NULL;
    char *save_path = old_path ? strdup(old_path) : NULL;
    assert(setenv("XDG_DATA_HOME", xh, 1) == 0);
    assert(setenv("XDG_DATA_DIRS", xd, 1) == 0);

    uint8_t *buf = (uint8_t *)calloc(1, 131072u);
    assert(buf != NULL);

    struct {
        const char *body;
        size_t      want;
    } cases[] = {
        { "[Desktop Entry]\nType=Application\nName=Notes\nDBusActivatable=true\n", 1u },
        { "[Desktop Entry]\nType=Application\nName=Notes\nDBusActivatable = true\nExec =   \n", 1u },
        { "[Desktop Entry]\nType=Application\nName=Notes\nDBusActivatable=true\nExec=/bin/true\n", 1u },
        { "[Desktop Entry]\nType=Application\nName=Notes\nDBusActivatable=false\n", 0u },
        { "[Desktop Entry]\nType=Application\nName=Notes\n", 0u },
        { "[Desktop Entry]\nType=Application\nName=Notes\n[Desktop Action New]\nDBusActivatable=true\n", 0u },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        write_file(file, cases[i].body);
        memset(buf, 0, 131072u);
        (void)gui2_linux_scan_apps_buf(buf, 131072u);
        assert(count_desktop_rows((const char *)buf, "org.example.Notes", "Notes") == cases[i].want);
    }

    // Invalid D-Bus desktop file IDs cannot omit Exec even when DBusActivatable=true.
    unlink(file);
    snprintf(bad_file, sizeof(bad_file), "%s/notes.desktop", apps_h);
    write_file(bad_file, "[Desktop Entry]\nType=Application\nName=Notes\nDBusActivatable=true\n");
    memset(buf, 0, 131072u);
    (void)gui2_linux_scan_apps_buf(buf, 131072u);
    assert(count_desktop_rows((const char *)buf, "notes", "Notes") == 0u);
    write_file(bad_file, "[Desktop Entry]\nType=Application\nName=Notes\nDBusActivatable=true\nExec=/bin/true\n");
    memset(buf, 0, 131072u);
    (void)gui2_linux_scan_apps_buf(buf, 131072u);
    assert(count_desktop_rows((const char *)buf, "notes", "Notes") == 1u);
    unlink(bad_file);

    // Launching without Exec uses `gio launch <path>`, falling back to `gtk-launch <id>` (no shell).
    char log_path[400], gio_bin[400], gtk_bin[400], script[600], new_path[1024];
    snprintf(log_path, sizeof(log_path), "%s/launch.log", base);
    snprintf(gio_bin, sizeof(gio_bin), "%s/gio", bin_dir);
    snprintf(gtk_bin, sizeof(gtk_bin), "%s/gtk-launch", bin_dir);
    snprintf(script, sizeof(script), "#!/bin/sh\nprintf 'gio:%%s:%%s\\n' \"$1\" \"$2\" > '%s'\n", log_path);
    write_file(gio_bin, script);
    assert(chmod(gio_bin, 0700) == 0);
    snprintf(script, sizeof(script), "#!/bin/sh\nprintf 'gtk:%%s\\n' \"$1\" > '%s'\n", log_path);
    write_file(gtk_bin, script);
    assert(chmod(gtk_bin, 0700) == 0);
    snprintf(new_path, sizeof(new_path), "%s:/bin:/usr/bin", bin_dir);
    assert(setenv("PATH", new_path, 1) == 0);

    write_file(file, "[Desktop Entry]\nType=Application\nName=Notes\nDBusActivatable=true\n");
    g_has_gio = true; g_has_gtk_launch = true;
    assert(switchblade_mac_open_app_url((const uint8_t *)file, (uint64_t)strlen(file)) == 1u);
    char got[600], want[600];
    read_file_str(log_path, got, sizeof(got));
    snprintf(want, sizeof(want), "gio:launch:%s\n", file);
    assert(strcmp(got, want) == 0);

    unlink(log_path);
    g_has_gio = false; g_has_gtk_launch = true;
    assert(switchblade_mac_open_app_url((const uint8_t *)file, (uint64_t)strlen(file)) == 1u);
    read_file_str(log_path, got, sizeof(got));
    assert(strcmp(got, "gtk:org.example.Notes\n") == 0);

    // Non-DBusActivatable entry without Exec does not invoke gtk-launch fallback.
    write_file(file, "[Desktop Entry]\nType=Application\nName=Notes\nDBusActivatable=false\n");
    assert(switchblade_mac_open_app_url((const uint8_t *)file, (uint64_t)strlen(file)) == 0u);

    // Neither launcher present -> fails cleanly.
    write_file(file, "[Desktop Entry]\nType=Application\nName=Notes\nDBusActivatable=true\n");
    g_has_gio = false; g_has_gtk_launch = false;
    assert(switchblade_mac_open_app_url((const uint8_t *)file, (uint64_t)strlen(file)) == 0u);

    free(buf);
    if (save_xh) { setenv("XDG_DATA_HOME", save_xh, 1); free(save_xh); } else unsetenv("XDG_DATA_HOME");
    if (save_xd) { setenv("XDG_DATA_DIRS", save_xd, 1); free(save_xd); } else unsetenv("XDG_DATA_DIRS");
    if (save_path) { setenv("PATH", save_path, 1); free(save_path); } else unsetenv("PATH");
    rm_rf(base);
}

static void test_desktop_only_not_show_in(void) {
    char base[] = "/tmp/sb-desktop-vis-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char xh[256], xd[256], apps_h[320], file[400];
    snprintf(xh, sizeof(xh), "%s/home", base);
    snprintf(xd, sizeof(xd), "%s/sys", base);
    snprintf(apps_h, sizeof(apps_h), "%s/applications", xh);
    assert(mkdir(xh, 0700) == 0 && mkdir(xd, 0700) == 0 && mkdir(apps_h, 0700) == 0);
    snprintf(file, sizeof(file), "%s/org.example.VisibilityProbe.desktop", apps_h);

    const char *old_xh = getenv("XDG_DATA_HOME");
    const char *old_xd = getenv("XDG_DATA_DIRS");
    const char *old_de = getenv("XDG_CURRENT_DESKTOP");
    char *save_xh = old_xh ? strdup(old_xh) : NULL;
    char *save_xd = old_xd ? strdup(old_xd) : NULL;
    char *save_de = old_de ? strdup(old_de) : NULL;
    assert(setenv("XDG_DATA_HOME", xh, 1) == 0);
    assert(setenv("XDG_DATA_DIRS", xd, 1) == 0);

    const char *only_gnome =
        "[Desktop Entry]\nType=Application\nName=Visibility Probe\nExec=/bin/true\nOnlyShowIn=GNOME;\n";
    const char *only_gnome_not_kde =
        "[Desktop Entry]\nType=Application\nName=Visibility Probe\nExec=/bin/true\nOnlyShowIn=GNOME;\nNotShowIn=KDE;\n";
    const char *only_empty =
        "[Desktop Entry]\nType=Application\nName=Visibility Probe\nExec=/bin/true\nOnlyShowIn=\n";
    const char *not_kde =
        "[Desktop Entry]\nType=Application\nName=Visibility Probe\nExec=/bin/true\nNotShowIn=KDE;\n";

    struct {
        const char *body;
        const char *desktop; // NULL means unset
        size_t      want;
    } cases[] = {
        { only_gnome, NULL, 0u },
        { only_gnome, "", 0u },
        { only_gnome, ":::", 0u },
        { only_gnome, "GNOME", 1u },
        { only_gnome, "ubuntu:GNOME", 1u },
        { only_gnome, "KDE", 0u },
        { only_gnome_not_kde, "GNOME:KDE", 1u },
        { only_gnome_not_kde, "KDE:GNOME", 0u },
        { only_gnome_not_kde, "XFCE:GNOME:KDE", 1u },
        { only_gnome_not_kde, "XFCE:KDE:GNOME", 0u },
        { only_gnome_not_kde, "XFCE", 0u },
        { only_empty, NULL, 0u },
        { only_empty, "GNOME", 0u },
        { not_kde, NULL, 1u },
        { not_kde, "", 1u },
        { not_kde, "GNOME", 1u },
        { not_kde, "GNOME:KDE", 0u },
    };

    uint8_t *buf = (uint8_t *)calloc(1, 131072u);
    assert(buf != NULL);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        write_file(file, cases[i].body);
        if (cases[i].desktop) assert(setenv("XDG_CURRENT_DESKTOP", cases[i].desktop, 1) == 0);
        else unsetenv("XDG_CURRENT_DESKTOP");
        memset(buf, 0, 131072u);
        (void)gui2_linux_scan_apps_buf(buf, 131072u);
        assert(count_desktop_rows((const char *)buf, "org.example.VisibilityProbe", "Visibility Probe") == cases[i].want);
    }

    free(buf);
    if (save_xh) { setenv("XDG_DATA_HOME", save_xh, 1); free(save_xh); } else unsetenv("XDG_DATA_HOME");
    if (save_xd) { setenv("XDG_DATA_DIRS", save_xd, 1); free(save_xd); } else unsetenv("XDG_DATA_DIRS");
    if (save_de) { setenv("XDG_CURRENT_DESKTOP", save_de, 1); free(save_de); } else unsetenv("XDG_CURRENT_DESKTOP");
    rm_rf(base);
}

// #1770: Flatpak IDs with hyphens are escaped as \x2d in systemd scope names, and apps launched
// through a runtime interpreter (e.g. /usr/bin/python3) must still match via cgroup or .flatpak-info.
static void test_flatpak_hyphenated_cgroup_and_runtime_exe(void) {
    char tmp_id[16];
    assert(os_lin_unescape_systemd_id("a\\x2db", 6, tmp_id, sizeof(tmp_id)) == 3u);
    assert(strcmp(tmp_id, "a-b") == 0);
    assert(os_lin_unescape_systemd_id("a\\x2Db", 6, tmp_id, sizeof(tmp_id)) == 3u);
    assert(strcmp(tmp_id, "a-b") == 0);
    assert(os_lin_unescape_systemd_id("a\\x00b", 6, tmp_id, sizeof(tmp_id)) == 0u);
    assert(os_lin_unescape_systemd_id("a\\x2", 4, tmp_id, sizeof(tmp_id)) == 0u);
    assert(os_lin_unescape_systemd_id("a\\xZZb", 6, tmp_id, sizeof(tmp_id)) == 0u);
    assert(os_lin_unescape_systemd_id("abcd", 4, tmp_id, 4) == 0u);

    char base[] = "/tmp/sb-fp-hyph-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char p[1024];
    struct {
        int pid;
        const char *cgroup;
        const char *fp_info;
    } specs[] = {
        { 301, "0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-flatpak-com.github.git_cola.git\\x2dcola-4242.scope\n", NULL },
        { 302, "0::/user.slice/app.slice/app-flatpak-org.example.two\\x2ddash\\x2dapp-99.scope\n", NULL },
        { 303, "0::/user.slice/app.slice/app-flatpak-org.example.plain-dash-77.scope\n", NULL },
        { 304, NULL, "[Application]\nname=org.example.runtime-only\nruntime=org.freedesktop.Platform\n" },
        { 305, "0::/user.slice/app.slice/app-flatpak-org.example.bad\\xZZid-11.scope\n", NULL },
    };
    for (size_t i = 0; i < sizeof(specs) / sizeof(specs[0]); i++) {
        snprintf(p, sizeof(p), "%s/%d", base, specs[i].pid);
        assert(mkdir(p, 0700) == 0);
        snprintf(p, sizeof(p), "%s/%d/exe", base, specs[i].pid);
        assert(symlink("/usr/bin/python3.12", p) == 0);
        snprintf(p, sizeof(p), "%s/%d/comm", base, specs[i].pid);
        write_file(p, "python3\n");
        if (specs[i].cgroup) {
            snprintf(p, sizeof(p), "%s/%d/cgroup", base, specs[i].pid);
            write_file(p, specs[i].cgroup);
        }
        if (specs[i].fp_info) {
            snprintf(p, sizeof(p), "%s/%d/root", base, specs[i].pid);
            assert(mkdir(p, 0700) == 0);
            snprintf(p, sizeof(p), "%s/%d/root/.flatpak-info", base, specs[i].pid);
            write_file(p, specs[i].fp_info);
        }
    }

    OsLinProcName procs[16];
    size_t np = os_lin_collect_running_procs(base, geteuid(), 9999, procs, 16);
    assert(np == 5u);

    const char *want_ids[] = {
        "flatpak run com.github.git_cola.git-cola",
        "flatpak run org.example.two-dash-app",
        "flatpak run org.example.plain-dash",
        "flatpak run org.example.runtime-only",
    };
    for (size_t k = 0; k < 4u; k++) {
        OsLinAppTarget t;
        os_lin_parse_exec_target(want_ids[k], NULL, &t);
        int hits = 0;
        for (size_t i = 0; i < np; i++) {
            if (os_lin_proc_matches_app(&procs[i], &t)) hits++;
        }
        assert(hits == 1);
    }
    int empty_fp = 0;
    for (size_t i = 0; i < np; i++) {
        if (!procs[i].flatpak_id[0]) empty_fp++;
    }
    assert(empty_fp == 1);
    rm_rf(base);
}

#include "proc_desktop_cache_test_cases.h"

int main(void) {
    test_proc_cpu_collisions_and_reuse();
    test_sysmon_stat_over_64_cpus();
    test_desktop_split_kv_unit();
    test_desktop_spaces_around_equals();
    test_desktop_dbus_activatable();
    test_desktop_only_not_show_in();
    test_flatpak_hyphenated_cgroup_and_runtime_exe();
    test_desktop_target_cache();
    printf("proc_desktop_linux_test: ok\n");
    return 0;
}
