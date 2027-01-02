// Focused regression tests for Linux battery capacity fallback (#672),
// escaped .desktop Path/TryExec (#674), >62 Exec arguments (#676),
// and env wrapper option handling (#678) (no display required):
//   clang-23 -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/desktop_launch_linux_test.c \
//     libs/gui2/linux/os_linux_sysmon.c \
//     libs/gui2/linux/os_linux_apps.c \
//     libs/gui2/linux/os_linux_procs.c \
//     -lpthread -o .build/desktop_launch_linux_test && .build/desktop_launch_linux_test
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "os_linux_desktop.h"
#include <assert.h>

static int    g_spawn_calls = 0;
static char   g_spawn_wd[1024];
static size_t g_spawn_argc = 0u;
static char **g_spawn_argv = NULL;
static bool   g_spawn_null_term = false;

static void reset_spawn(void) {
    for (size_t i = 0u; i < g_spawn_argc; i++) free(g_spawn_argv[i]);
    free(g_spawn_argv);
    g_spawn_argv = NULL;
    g_spawn_argc = 0u;
    g_spawn_calls = 0;
    g_spawn_wd[0] = '\0';
    g_spawn_null_term = false;
}

// Minimal link stubs for unrelated host modules.
bool gui2_linux_has_cmd(const char *cmd) {
    if (!cmd || !cmd[0]) return false;
    if (strcmp(cmd, "env") == 0) return true;
    if (strcmp(cmd, "/usr/bin/env") == 0 || strcmp(cmd, "/bin/env") == 0) return true;
    if (strcmp(cmd, "/bin/pwd") == 0 || strcmp(cmd, "/bin/true") == 0 || strcmp(cmd, "/bin/echo") == 0) {
        return true;
    }
    if (cmd[0] == '/') return os_lin_file_is_regular_exec(cmd);
    return false;
}
bool gui2_linux_spawn_detached(char *const argv[]) { (void)argv; return false; }
bool gui2_linux_find_desktop_icon(const char *p, char *o, uint64_t sz) { (void)p; (void)o; (void)sz; return false; }
void os_lin_detach_stdio(void) {}
void os_lin_write_all_fd(int fd, const void *buf, size_t len) { (void)fd; (void)buf; (void)len; }
int  os_lin_move_fd_above_stdio_cloexec(int fd) { return fd; }
bool os_lin_has_terminal(void) { return true; }
bool os_lin_spawn_detached_exec(const char *p, char *const argv[], const char *wd, bool term, size_t argc) {
    (void)p; (void)term;
    for (size_t i = 0u; i < g_spawn_argc; i++) free(g_spawn_argv[i]);
    free(g_spawn_argv);
    g_spawn_calls++;
    snprintf(g_spawn_wd, sizeof(g_spawn_wd), "%s", wd ? wd : "");
    g_spawn_argc = argc;
    g_spawn_null_term = (argv != NULL && argv[argc] == NULL);
    g_spawn_argv = argc ? (char **)calloc(argc, sizeof(char *)) : NULL;
    for (size_t i = 0u; i < argc; i++) {
        g_spawn_argv[i] = strdup(argv[i] ? argv[i] : "");
        assert(g_spawn_argv[i] != NULL);
    }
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

static void write_file(const char *path, const char *body) {
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    size_t n = strlen(body);
    assert(fwrite(body, 1u, n, f) == n);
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
                int n = snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
                assert(n > 0 && (size_t)n < sizeof(child));
                rm_rf(child);
            }
            closedir(d);
        }
        assert(rmdir(path) == 0);
    } else {
        assert(unlink(path) == 0);
    }
}

static int count_substr(const char *hay, const char *needle) {
    int c = 0;
    size_t nl = strlen(needle);
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += nl) c++;
    return c;
}

static void make_psu_file(const char *dir, const char *name, const char *val) {
    char p[1024];
    int n = snprintf(p, sizeof(p), "%s/%s", dir, name);
    assert(n > 0 && (size_t)n < sizeof(p));
    write_file(p, val);
}

static void test_sysmon_battery_capacity_fallback(void) {
    char base[] = "/tmp/sb-bat-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char bat[512], dev[512], ac[512], out[4096];
    snprintf(bat, sizeof(bat), "%s/BAT0", base);
    snprintf(dev, sizeof(dev), "%s/hidpp_mouse", base);
    snprintf(ac, sizeof(ac), "%s/AC", base);
    assert(mkdir(bat, 0700) == 0);
    assert(mkdir(dev, 0700) == 0);
    assert(mkdir(ac, 0700) == 0);

    // Peripheral battery (scope=Device) must be skipped; Mains online=1 is reported.
    make_psu_file(dev, "type", "Battery\n");
    make_psu_file(dev, "scope", "Device\n");
    make_psu_file(dev, "capacity", "12\n");
    make_psu_file(ac, "type", "Mains\n");
    make_psu_file(ac, "online", "1\n");

    // #672 repro: Full battery with charge_now == charge_full and no capacity attribute.
    make_psu_file(bat, "type", "Battery\n");
    make_psu_file(bat, "status", "Full\n");
    make_psu_file(bat, "charge_now", "5000000\n");
    make_psu_file(bat, "charge_full", "5000000\n");
    size_t n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tac_online\t1\n") != NULL);
    assert(strstr(out, "PSU\tstatus\tFull\n") != NULL);
    assert(strstr(out, "PSU\tcapacity\t100\n") != NULL);
    assert(count_substr(out, "PSU\tcapacity\t") == 1);

    // energy_* is preferred over charge_* when both are present and capacity is absent.
    make_psu_file(bat, "status", "Discharging\n");
    make_psu_file(bat, "energy_now", "30000000\n");
    make_psu_file(bat, "energy_full", "50000000\n");
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tcapacity\t60\n") != NULL);
    assert(count_substr(out, "PSU\tcapacity\t") == 1);

    // Over-full reading clamps to 100; large uint64_t counters do not overflow.
    make_psu_file(bat, "energy_now", "55000000\n");
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tcapacity\t100\n") != NULL);

    make_psu_file(bat, "energy_now", "9000000000000000000\n");
    make_psu_file(bat, "energy_full", "18000000000000000000\n");
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tcapacity\t50\n") != NULL);

    // Explicit measured capacity=0 is preserved and never overwritten by counters.
    make_psu_file(bat, "capacity", "0\n");
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tcapacity\t0\n") != NULL);
    assert(count_substr(out, "PSU\tcapacity\t") == 1);

    // Measured zero from charge_now=0 without capacity file still emits 0.
    char p[640];
    snprintf(p, sizeof(p), "%s/capacity", bat); assert(unlink(p) == 0);
    snprintf(p, sizeof(p), "%s/energy_now", bat); assert(unlink(p) == 0);
    snprintf(p, sizeof(p), "%s/energy_full", bat); assert(unlink(p) == 0);
    make_psu_file(bat, "charge_now", "0\n");
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tcapacity\t0\n") != NULL);

    // Zero charge_full cannot derive a percentage: omit capacity.
    make_psu_file(bat, "charge_full", "0\n");
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tcapacity\t") == NULL);

    // Status-only Full battery with no counters omits capacity (unknown, not 0%).
    snprintf(p, sizeof(p), "%s/charge_now", bat); assert(unlink(p) == 0);
    snprintf(p, sizeof(p), "%s/charge_full", bat); assert(unlink(p) == 0);
    make_psu_file(bat, "status", "Full\n");
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tstatus\tFull\n") != NULL);
    assert(strstr(out, "PSU\tcapacity\t") == NULL);

    rm_rf(base);
}

static bool scan_has_id(const char *tsv, const char *id) {
    char needle[300];
    snprintf(needle, sizeof(needle), "\t%s\t", id);
    return strstr(tsv, needle) != NULL;
}

static void test_desktop_escaped_path_and_tryexec(void) {
    char u[128];
    assert(os_lin_desktop_unescape_string("a\\sb\\tc\\nd\\re\\\\f\\q", u, sizeof(u)) == 13u);
    assert(strcmp(u, "a b\tc\nd\re\\f\\q") == 0);

    char base[] = "/tmp/sb-path-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char apps[512], work[512], slash_work[512], probe[512], empty_dirs[512], entry[512];
    snprintf(apps, sizeof(apps), "%s/applications", base);
    snprintf(work, sizeof(work), "%s/Test Folder", base);
    snprintf(slash_work, sizeof(slash_work), "%s/A\\B C", base);
    snprintf(probe, sizeof(probe), "%s/Test Folder/probe", base);
    snprintf(empty_dirs, sizeof(empty_dirs), "%s/empty", base);
    snprintf(entry, sizeof(entry), "%s/org.example.WorkingDirProbe.desktop", apps);
    assert(mkdir(apps, 0700) == 0);
    assert(mkdir(work, 0700) == 0);
    assert(mkdir(slash_work, 0700) == 0);
    assert(mkdir(empty_dirs, 0700) == 0);

    char *save_xh = getenv("XDG_DATA_HOME") ? strdup(getenv("XDG_DATA_HOME")) : NULL;
    char *save_xd = getenv("XDG_DATA_DIRS") ? strdup(getenv("XDG_DATA_DIRS")) : NULL;
    assert(setenv("XDG_DATA_HOME", base, 1) == 0);
    assert(setenv("XDG_DATA_DIRS", empty_dirs, 1) == 0);

    uint8_t *scan = (uint8_t *)calloc(1u, 131072u);
    assert(scan != NULL);
    char body[2048];

    // 1. Escaped space in Path.
    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=Working Dir Probe\nExec=/bin/pwd\nPath=%s/Test\\sFolder\n",
             base);
    write_file(entry, body);
    memset(scan, 0, 131072u);
    (void)gui2_linux_scan_apps_buf(scan, 131072u);
    assert(scan_has_id((const char *)scan, "org.example.WorkingDirProbe"));
    reset_spawn();
    assert(switchblade_mac_open_app_url((const uint8_t *)entry, strlen(entry)) == 1u);
    assert(g_spawn_calls == 1 && strcmp(g_spawn_wd, work) == 0);

    // 2. Literal space in Path.
    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=Working Dir Probe\nExec=/bin/pwd\nPath=%s/Test Folder\n",
             base);
    write_file(entry, body);
    reset_spawn();
    assert(switchblade_mac_open_app_url((const uint8_t *)entry, strlen(entry)) == 1u);
    assert(g_spawn_calls == 1 && strcmp(g_spawn_wd, work) == 0);

    // 3. Escaped backslash and space in Path.
    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=Working Dir Probe\nExec=/bin/pwd\nPath=%s/A\\\\B\\sC\n",
             base);
    write_file(entry, body);
    reset_spawn();
    assert(switchblade_mac_open_app_url((const uint8_t *)entry, strlen(entry)) == 1u);
    assert(g_spawn_calls == 1 && strcmp(g_spawn_wd, slash_work) == 0);

    // 4. Escaped space in TryExec pointing to an executable symlink.
    assert(symlink("/bin/pwd", probe) == 0);
    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=Working Dir Probe\nExec=/bin/pwd\n"
             "Path=%s/Test Folder\nTryExec=%s/Test\\sFolder/probe\n",
             base, base);
    write_file(entry, body);
    memset(scan, 0, 131072u);
    (void)gui2_linux_scan_apps_buf(scan, 131072u);
    assert(scan_has_id((const char *)scan, "org.example.WorkingDirProbe"));
    reset_spawn();
    assert(switchblade_mac_open_app_url((const uint8_t *)entry, strlen(entry)) == 1u);
    assert(g_spawn_calls == 1 && strcmp(g_spawn_wd, work) == 0);

    // 5. Removing the TryExec target excludes the entry from scan and rejects launch.
    assert(unlink(probe) == 0);
    memset(scan, 0, 131072u);
    (void)gui2_linux_scan_apps_buf(scan, 131072u);
    assert(!scan_has_id((const char *)scan, "org.example.WorkingDirProbe"));
    reset_spawn();
    assert(switchblade_mac_open_app_url((const uint8_t *)entry, strlen(entry)) == 0u);
    assert(g_spawn_calls == 0);

    free(scan);
    if (save_xh) { setenv("XDG_DATA_HOME", save_xh, 1); free(save_xh); } else unsetenv("XDG_DATA_HOME");
    if (save_xd) { setenv("XDG_DATA_DIRS", save_xd, 1); free(save_xd); } else unsetenv("XDG_DATA_DIRS");
    rm_rf(base);
}

static char *build_echo_exec(size_t nx) {
    size_t cap = 32u + nx * 2u;
    char *s = (char *)malloc(cap);
    assert(s != NULL);
    size_t off = (size_t)snprintf(s, cap, "/bin/echo");
    for (size_t i = 0u; i < nx; i++) {
        s[off++] = ' ';
        s[off++] = 'x';
    }
    memcpy(s + off, " END", 5u);
    return s;
}

static void write_exec_desktop(const char *path, const char *exec_val) {
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    assert(fprintf(f, "[Desktop Entry]\nType=Application\nName=ArgCount\nExec=%s\n", exec_val) > 0);
    assert(fclose(f) == 0);
}

static void test_desktop_exec_many_args(void) {
    char base[] = "/tmp/sb-args-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char entry[512];
    snprintf(entry, sizeof(entry), "%s/org.example.ArgCount.desktop", base);

    // 61, 62 (exact #676 repro), and 600 (past old 1024-byte line/pool buffers).
    const size_t counts[] = { 61u, 62u, 600u };
    for (size_t ci = 0u; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
        size_t nx = counts[ci];
        char *exec_val = build_echo_exec(nx);
        write_exec_desktop(entry, exec_val);
        reset_spawn();
        assert(switchblade_mac_open_app_url((const uint8_t *)entry, strlen(entry)) == 1u);
        assert(g_spawn_calls == 1);
        assert(g_spawn_null_term);
        assert(g_spawn_argc == nx + 2u);
        assert(strcmp(g_spawn_argv[0], "/bin/echo") == 0);
        for (size_t i = 1u; i <= nx; i++) assert(strcmp(g_spawn_argv[i], "x") == 0);
        assert(strcmp(g_spawn_argv[nx + 1u], "END") == 0);
        free(exec_val);
    }

    // Fixed-buffer parser fits 63 args in 64 slots, and fails closed (0) on 64 args or tiny pool.
    char pool[1024];
    char *argv[64];
    char *e61 = build_echo_exec(61u);
    char *e62 = build_echo_exec(62u);
    assert(os_lin_parse_desktop_exec_argv_ex(e61, NULL, NULL, NULL, pool, sizeof(pool), argv, 64u) == 63u);
    assert(strcmp(argv[62], "END") == 0 && argv[63] == NULL);
    assert(os_lin_parse_desktop_exec_argv_ex(e62, NULL, NULL, NULL, pool, sizeof(pool), argv, 64u) == 0u);
    assert(argv[0] == NULL);
    assert(os_lin_parse_desktop_exec_argv_ex(e61, NULL, NULL, NULL, pool, 16u, argv, 64u) == 0u);
    assert(argv[0] == NULL);
    free(e61);
    free(e62);

    // %i expands to two arguments cleanly across the 64-slot boundary.
    char icon_exec[256];
    size_t off = (size_t)snprintf(icon_exec, sizeof(icon_exec), "/bin/echo");
    for (size_t i = 0u; i < 61u; i++) { icon_exec[off++] = ' '; icon_exec[off++] = 'x'; }
    memcpy(icon_exec + off, " %i", 4u);
    assert(os_lin_parse_desktop_exec_argv_ex(icon_exec, "App", "my-icon", NULL, pool, sizeof(pool), argv, 64u) == 0u);
    OsLinExecArgv parsed = { 0 };
    assert(os_lin_parse_desktop_exec_argv_alloc(icon_exec, "App", "my-icon", NULL, &parsed));
    assert(parsed.argc == 64u);
    assert(strcmp(parsed.argv[62], "--icon") == 0 && strcmp(parsed.argv[63], "my-icon") == 0);
    assert(parsed.argv[64] == NULL);
    os_lin_exec_argv_free(&parsed);

    // Process-target basename extraction still works past 63 args.
    char *e100 = build_echo_exec(100u);
    char bname[64] = { 0 };
    os_lin_exec_line_basename(e100, bname, sizeof(bname));
    assert(strcmp(bname, "echo") == 0);
    free(e100);

    // Safety bound: OS_LIN_DESKTOP_EXEC_MAX_ARGS + 1 fails closed without spawning.
    char *over = build_echo_exec(OS_LIN_DESKTOP_EXEC_MAX_ARGS - 1u);
    assert(!os_lin_parse_desktop_exec_argv_alloc(over, NULL, NULL, NULL, &parsed));
    write_exec_desktop(entry, over);
    reset_spawn();
    assert(switchblade_mac_open_app_url((const uint8_t *)entry, strlen(entry)) == 0u);
    assert(g_spawn_calls == 0);
    free(over);

    // Exact bound OS_LIN_DESKTOP_EXEC_MAX_ARGS succeeds.
    char *exact = build_echo_exec(OS_LIN_DESKTOP_EXEC_MAX_ARGS - 2u);
    assert(os_lin_parse_desktop_exec_argv_alloc(exact, NULL, NULL, NULL, &parsed));
    assert(parsed.argc == OS_LIN_DESKTOP_EXEC_MAX_ARGS);
    assert(strcmp(parsed.argv[parsed.argc - 1u], "END") == 0);
    os_lin_exec_argv_free(&parsed);
    free(exact);

    rm_rf(base);
}

static void test_desktop_env_wrapper_options(void) {
    char base[] = "/tmp/sb-env-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char entry[512];
    snprintf(entry, sizeof(entry), "%s/org.example.EnvCheck.desktop", base);

    static const char *const ok_cases[] = {
        "/usr/bin/env -C / /bin/pwd",
        "/usr/bin/env --chdir=/ /bin/pwd",
        "/usr/bin/env --chdir / /bin/pwd",
        "/usr/bin/env -C/ /bin/pwd",
        "/usr/bin/env --unset=BAR -- /bin/true",
        "/usr/bin/env --unset BAR -u BAZ -uQUX -i -- FOO=1 /bin/true",
        "env - FOO=1 /bin/true",
        "/bin/env -C / /bin/pwd",
        "/usr/bin/env -v -0 --ignore-environment /bin/true",
    };
    for (size_t i = 0u; i < sizeof(ok_cases) / sizeof(ok_cases[0]); i++) {
        write_exec_desktop(entry, ok_cases[i]);
        reset_spawn();
        assert(switchblade_mac_open_app_url((const uint8_t *)entry, strlen(entry)) == 1u);
        assert(g_spawn_calls == 1 && g_spawn_null_term);
    }

    static const char *const bad_cases[] = {
        "/usr/bin/env -C / /nonexistent/cmd",
        "/usr/bin/env --unset=BAR -- /nonexistent/cmd",
        "/usr/bin/env -C",
        "/usr/bin/env --chdir",
        "/usr/bin/env -u",
        "/usr/bin/env -C /",
        "/usr/bin/env --",
        "/usr/bin/env -S \"FOO=1 /bin/true\"",
        "/usr/bin/env --unknown=1 /bin/true",
        "/usr/bin/env -- -C /bin/true",
    };
    for (size_t i = 0u; i < sizeof(bad_cases) / sizeof(bad_cases[0]); i++) {
        write_exec_desktop(entry, bad_cases[i]);
        reset_spawn();
        assert(switchblade_mac_open_app_url((const uint8_t *)entry, strlen(entry)) == 0u);
        assert(g_spawn_calls == 0);
    }

    rm_rf(base);
}

static void test_desktop_scan_seen_ids_past_2048(void) {
    // Direct set checks: zero-hash normalization, growth past 2,048, duplicate detection, reuse.
    OsLinDesktopIdSet set = { 0 };
    assert(os_lin_desktop_id_set_add(&set, 0u) == OS_LIN_DESKTOP_ID_ADDED);
    assert(os_lin_desktop_id_set_add(&set, 0u) == OS_LIN_DESKTOP_ID_SEEN);
    for (uint64_t i = 2u; i <= 5000u; i++) {
        uint64_t h = i * 11400714819323198485uLL;
        assert(os_lin_desktop_id_set_add(&set, h) == OS_LIN_DESKTOP_ID_ADDED);
        assert(os_lin_desktop_id_set_add(&set, h) == OS_LIN_DESKTOP_ID_SEEN);
    }
    assert(set.len == 5000u);
    os_lin_desktop_id_set_free(&set);
    assert(set.slots == NULL && set.len == 0u && set.cap == 0u);

    // #690 repro: 2,048 hidden fillers in A must not drop B's masks or shadowing over C.
    char base[] = "/tmp/sb-ids-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char home[256], da[256], db[256], dc[256];
    char ha[320], aa[320], ba[320], ca[320];
    snprintf(home, sizeof(home), "%s/h", base);
    snprintf(da, sizeof(da), "%s/a", base);
    snprintf(db, sizeof(db), "%s/b", base);
    snprintf(dc, sizeof(dc), "%s/c", base);
    snprintf(ha, sizeof(ha), "%s/applications", home);
    snprintf(aa, sizeof(aa), "%s/applications", da);
    snprintf(ba, sizeof(ba), "%s/applications", db);
    snprintf(ca, sizeof(ca), "%s/applications", dc);
    assert(mkdir(home, 0700) == 0 && mkdir(ha, 0700) == 0);
    assert(mkdir(da, 0700) == 0 && mkdir(aa, 0700) == 0);
    assert(mkdir(db, 0700) == 0 && mkdir(ba, 0700) == 0);
    assert(mkdir(dc, 0700) == 0 && mkdir(ca, 0700) == 0);

    const char *filler_body =
        "[Desktop Entry]\nType=Application\nName=Filler\nExec=/bin/true\nHidden=true\n";
    char p[512];
    for (int i = 0; i < 2048; i++) {
        snprintf(p, sizeof(p), "%s/org.example.Filler%d.desktop", aa, i);
        write_file(p, filler_body);
    }
    char b_notes[512], c_notes[512];
    snprintf(b_notes, sizeof(b_notes), "%s/org.example.Notes.desktop", ba);
    snprintf(c_notes, sizeof(c_notes), "%s/org.example.Notes.desktop", ca);
    write_file(b_notes, "[Desktop Entry]\nType=Application\nName=Notes\nExec=/bin/true\nHidden=true\n");
    write_file(c_notes, "[Desktop Entry]\nType=Application\nName=Notes\nExec=/bin/true\n");

    snprintf(p, sizeof(p), "%s/org.example.NoDisp.desktop", ba);
    write_file(p, "[Desktop Entry]\nType=Application\nName=NoDisp\nExec=/bin/true\nNoDisplay=true\n");
    snprintf(p, sizeof(p), "%s/org.example.NoDisp.desktop", ca);
    write_file(p, "[Desktop Entry]\nType=Application\nName=NoDisp\nExec=/bin/true\n");

    snprintf(p, sizeof(p), "%s/org.example.Shadow.desktop", ba);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Shadow High\nExec=/bin/true\n");
    snprintf(p, sizeof(p), "%s/org.example.Shadow.desktop", ca);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Shadow Low\nExec=/bin/true\n");

    char xdg_dirs[1024];
    snprintf(xdg_dirs, sizeof(xdg_dirs), "%s:%s:%s", da, db, dc);
    char *save_xh = getenv("XDG_DATA_HOME") ? strdup(getenv("XDG_DATA_HOME")) : NULL;
    char *save_xd = getenv("XDG_DATA_DIRS") ? strdup(getenv("XDG_DATA_DIRS")) : NULL;
    assert(setenv("XDG_DATA_HOME", home, 1) == 0);
    assert(setenv("XDG_DATA_DIRS", xdg_dirs, 1) == 0);

    uint8_t *scan = (uint8_t *)calloc(1u, 131072u);
    assert(scan != NULL);
    uint64_t n = gui2_linux_scan_apps_buf(scan, 131072u);
    scan[n < 131072u ? n : 131071u] = '\0';
    const char *tsv = (const char *)scan;
    assert(!scan_has_id(tsv, "org.example.Notes"));
    assert(strstr(tsv, c_notes) == NULL);
    assert(!scan_has_id(tsv, "org.example.NoDisp"));
    assert(count_substr(tsv, "\torg.example.Shadow\t") == 1);
    assert(strstr(tsv, "\torg.example.Shadow\tShadow High\t") != NULL);
    assert(strstr(tsv, "Shadow Low") == NULL);

    // Removing B's mask with all 2,048 fillers still present reveals C's Notes entry.
    assert(unlink(b_notes) == 0);
    memset(scan, 0, 131072u);
    n = gui2_linux_scan_apps_buf(scan, 131072u);
    scan[n < 131072u ? n : 131071u] = '\0';
    assert(scan_has_id(tsv, "org.example.Notes"));
    assert(strstr(tsv, c_notes) != NULL);

    free(scan);
    if (save_xh) { setenv("XDG_DATA_HOME", save_xh, 1); free(save_xh); } else unsetenv("XDG_DATA_HOME");
    if (save_xd) { setenv("XDG_DATA_DIRS", save_xd, 1); free(save_xd); } else unsetenv("XDG_DATA_DIRS");
    rm_rf(base);
}

static bool find_tsv_row_for_id(const char *tsv, const char *id, char *out, size_t out_sz) {
    char needle[300];
    snprintf(needle, sizeof(needle), "\t%s\t", id);
    const char *p = tsv;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len > 0u && len < out_sz) {
            memcpy(out, p, len);
            out[len] = '\0';
            if (strstr(out, needle) != NULL) return true;
        }
        if (!nl) break;
        p = nl + 1;
    }
    return false;
}

static void assert_tsv_row_cols(char *row, const char *want_name,
                                const char *want_generic, const char *want_kws) {
    assert(strchr(row, '\r') == NULL);
    assert(strchr(row, '\n') == NULL);
    char *cols[16];
    int ncols = 0;
    char *p = row;
    for (;;) {
        assert(ncols < 16);
        cols[ncols++] = p;
        char *tab = strchr(p, '\t');
        if (!tab) break;
        *tab = '\0';
        p = tab + 1;
    }
    assert(ncols == 11);
    assert(strcmp(cols[4], want_name) == 0);
    assert(strcmp(cols[5], want_generic) == 0);
    assert(strcmp(cols[6], want_kws) == 0);
}

static void test_desktop_escaped_names_and_tsv_safety(void) {
    // #695: Name, GenericName, and Keywords unescape \s, \\, \t, \n, \r; TSV sanitizes \t/\n/\r.
    char base[] = "/tmp/sb-names-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char apps[512], empty_dirs[512], p[640];
    snprintf(apps, sizeof(apps), "%s/applications", base);
    snprintf(empty_dirs, sizeof(empty_dirs), "%s/empty", base);
    assert(mkdir(apps, 0700) == 0);
    assert(mkdir(empty_dirs, 0700) == 0);

    snprintf(p, sizeof(p), "%s/org.example.InkTest.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Quill\\sProbe\n"
                  "GenericName=Zinnia\\sEditor\nKeywords=blue\\spencil;\nExec=/bin/true\n");

    snprintf(p, sizeof(p), "%s/org.example.InkLiteral.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Quill Probe\n"
                  "GenericName=Zinnia Editor\nKeywords=blue pencil;\nExec=/bin/true\n");

    snprintf(p, sizeof(p), "%s/org.example.InkSlash.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Quill\\\\sProbe\n"
                  "GenericName=A\\\\B\\sC\nKeywords=x\\\\sy;\nExec=/bin/true\n");

    snprintf(p, sizeof(p), "%s/org.example.InkCtrl.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Line\\nOne\\tTwo\\rThree\n"
                  "GenericName=Gen\\tTab\\nLf\\rCr\nKeywords=k1\\tk2;k3\\nk4\\rk5;\nExec=/bin/true\n");

    char *save_xh = getenv("XDG_DATA_HOME") ? strdup(getenv("XDG_DATA_HOME")) : NULL;
    char *save_xd = getenv("XDG_DATA_DIRS") ? strdup(getenv("XDG_DATA_DIRS")) : NULL;
    assert(setenv("XDG_DATA_HOME", base, 1) == 0);
    assert(setenv("XDG_DATA_DIRS", empty_dirs, 1) == 0);

    uint8_t *scan = (uint8_t *)calloc(1u, 131072u);
    assert(scan != NULL);
    uint64_t n = gui2_linux_scan_apps_buf(scan, 131072u);
    scan[n < 131072u ? n : 131071u] = '\0';
    const char *tsv = (const char *)scan;

    char row[4096];
    assert(find_tsv_row_for_id(tsv, "org.example.InkTest", row, sizeof(row)));
    assert_tsv_row_cols(row, "Quill Probe", "Zinnia Editor", "blue pencil ");

    assert(find_tsv_row_for_id(tsv, "org.example.InkLiteral", row, sizeof(row)));
    assert_tsv_row_cols(row, "Quill Probe", "Zinnia Editor", "blue pencil ");

    assert(find_tsv_row_for_id(tsv, "org.example.InkSlash", row, sizeof(row)));
    assert_tsv_row_cols(row, "Quill\\sProbe", "A\\B C", "x\\sy ");

    assert(find_tsv_row_for_id(tsv, "org.example.InkCtrl", row, sizeof(row)));
    assert_tsv_row_cols(row, "Line One Two Three", "Gen Tab Lf Cr", "k1 k2 k3 k4 k5 ");
    assert(strstr(tsv, "\nOne") == NULL && strstr(tsv, "\nLf") == NULL && strstr(tsv, "\nk4") == NULL);

    free(scan);
    if (save_xh) { setenv("XDG_DATA_HOME", save_xh, 1); free(save_xh); } else unsetenv("XDG_DATA_HOME");
    if (save_xd) { setenv("XDG_DATA_DIRS", save_xd, 1); free(save_xd); } else unsetenv("XDG_DATA_DIRS");
    rm_rf(base);
}

static void set_or_unset(const char *k, const char *v) {
    if (v) assert(setenv(k, v, 1) == 0);
    else assert(unsetenv(k) == 0);
}

static void assert_localized_entry(const char *entry, const char *id, const char *want,
                                   const char *want_generic, const char *want_kws) {
    uint8_t *scan = (uint8_t *)calloc(1u, 131072u);
    assert(scan != NULL);
    uint64_t n = gui2_linux_scan_apps_buf(scan, 131072u);
    scan[n < 131072u ? n : 131071u] = '\0';
    char row[4096];
    assert(find_tsv_row_for_id((const char *)scan, id, row, sizeof(row)));
    assert_tsv_row_cols(row, want, want_generic, want_kws);
    free(scan);
    reset_spawn();
    assert(switchblade_mac_open_app_url((const uint8_t *)entry, strlen(entry)) == 1u);
    assert(g_spawn_calls == 1 && g_spawn_argc == 2u && g_spawn_null_term);
    assert(strcmp(g_spawn_argv[1], want) == 0);
}

static void test_desktop_localized_name_and_exec_c(void) {
    // #709: Desktop Entry Spec 1.5 sections 5-6 locale matching for Name, GenericName, Keywords, Exec %c.
    char base[] = "/tmp/sb-loc-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char apps[512], empty_dirs[512], calc[640], prec[640];
    snprintf(apps, sizeof(apps), "%s/applications", base);
    snprintf(empty_dirs, sizeof(empty_dirs), "%s/empty", base);
    assert(mkdir(apps, 0700) == 0 && mkdir(empty_dirs, 0700) == 0);
    snprintf(calc, sizeof(calc), "%s/org.example.Calculator.desktop", apps);
    write_file(calc, "[Desktop Entry]\nType=Application\nName=Calculator\n"
                     "Name[C]=WrongC\nName[fr]=Calculatrice\nName[fr]=DupIgnored\n"
                     "Name[de]=Taschen\\sRechner\nName[es]=\n"
                     "GenericName=Editor\nGenericName[fr]=\xC3\x89""diteur\n"
                     "GenericName[de]=Text\\sEditor\nGenericName[es]=\n"
                     "Keywords=draw;\nKeywords[fr]=dessiner;\n"
                     "Keywords[de]=malen\\splus;\nKeywords[es]=\nExec=/bin/true %c\n");
    snprintf(prec, sizeof(prec), "%s/org.example.Prec.desktop", apps);
    write_file(prec, "[Desktop Entry]\nType=Application\nName[sr]=Lang\n"
                     "Name[sr@latin]=LangMod\nName[sr_RS]=LangCountry\n"
                     "Name[sr_RS@latin]=Full\nName[sr_ME@latin]=OtherCountry\n"
                     "Name=Default\nExec=/bin/true %c\n");

    const char *env_names[5] = { "XDG_DATA_HOME", "XDG_DATA_DIRS", "LC_ALL", "LC_MESSAGES", "LANG" };
    char *saved[5];
    for (int i = 0; i < 5; i++) saved[i] = getenv(env_names[i]) ? strdup(getenv(env_names[i])) : NULL;
    set_or_unset("XDG_DATA_HOME", base);
    set_or_unset("XDG_DATA_DIRS", empty_dirs);

    // fr_FR.UTF-8 falls back to [fr]; C / C.UTF-8 / POSIX use defaults (not Name[C]).
    set_or_unset("LC_ALL", NULL); set_or_unset("LC_MESSAGES", "fr_FR.UTF-8"); set_or_unset("LANG", "de_DE.UTF-8");
    assert_localized_entry(calc, "org.example.Calculator", "Calculatrice", "\xC3\x89""diteur", "dessiner ");
    set_or_unset("LC_MESSAGES", "C");
    assert_localized_entry(calc, "org.example.Calculator", "Calculator", "Editor", "draw ");
    set_or_unset("LC_MESSAGES", "C.UTF-8");
    assert_localized_entry(calc, "org.example.Calculator", "Calculator", "Editor", "draw ");
    set_or_unset("LC_MESSAGES", "POSIX");
    assert_localized_entry(calc, "org.example.Calculator", "Calculator", "Editor", "draw ");

    // Empty LC_ALL/LC_MESSAGES fall through to LANG; LC_ALL overrides LC_MESSAGES; escapes decode.
    set_or_unset("LC_ALL", ""); set_or_unset("LC_MESSAGES", ""); set_or_unset("LANG", "de_DE.UTF-8");
    assert_localized_entry(calc, "org.example.Calculator", "Taschen Rechner", "Text Editor", "malen plus ");
    set_or_unset("LC_ALL", "fr_CA.UTF-8"); set_or_unset("LC_MESSAGES", "de_DE.UTF-8");
    assert_localized_entry(calc, "org.example.Calculator", "Calculatrice", "\xC3\x89""diteur", "dessiner ");
    // Empty localized values do not wipe out the defaults.
    set_or_unset("LC_ALL", "es_ES.UTF-8");
    assert_localized_entry(calc, "org.example.Calculator", "Calculator", "Editor", "draw ");

    // Precedence: lang_COUNTRY@MODIFIER > lang_COUNTRY > lang@MODIFIER > lang > default.
    set_or_unset("LC_ALL", "sr_RS.UTF-8@latin");
    assert_localized_entry(prec, "org.example.Prec", "Full", "", "");
    set_or_unset("LC_ALL", "sr_RS.UTF-8");
    assert_localized_entry(prec, "org.example.Prec", "LangCountry", "", "");
    set_or_unset("LC_ALL", "sr.UTF-8@latin");
    assert_localized_entry(prec, "org.example.Prec", "LangMod", "", "");
    set_or_unset("LC_ALL", "sr_BA.UTF-8@latin");
    assert_localized_entry(prec, "org.example.Prec", "LangMod", "", "");
    set_or_unset("LC_ALL", "sr_BA.UTF-8");
    assert_localized_entry(prec, "org.example.Prec", "Lang", "", "");
    write_file(prec, "[Desktop Entry]\nType=Application\nName=Default\n"
                     "Name[sr@latin]=LangMod\nName[sr_RS]=LangCountry\nExec=/bin/true %c\n");
    set_or_unset("LC_ALL", "sr_RS.UTF-8@latin");
    assert_localized_entry(prec, "org.example.Prec", "LangCountry", "", "");

    OsLinDesktopLocale loc;
    assert(os_lin_desktop_locale_parse("fr_FR.UTF-8", 11u, &loc));
    assert(os_lin_desktop_locale_key_rank("Name[]", "Name", &loc) == 0);
    assert(os_lin_desktop_locale_key_rank("Name[fr_]", "Name", &loc) == 0);
    assert(os_lin_desktop_locale_key_rank("Name[fr@]", "Name", &loc) == 0);
    assert(os_lin_desktop_locale_key_rank("Name[fr.]", "Name", &loc) == 0);
    assert(os_lin_desktop_locale_key_rank("Name[fr", "Name", &loc) == 0);
    assert(os_lin_desktop_locale_key_rank("Name[fr_FR.UTF-8]", "Name", &loc) == 4);

    for (int i = 0; i < 5; i++) { set_or_unset(env_names[i], saved[i]); free(saved[i]); }
    rm_rf(base);
}

static void test_sysmon_net_skips_bond_masters(void) {
    // #710: skip Linux bonding masters (including custom-named ones) so members count once.
    char base[] = "/tmp/sb-net-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char proc_dev[512], sys_net[512], p[640], out[4096];
    snprintf(proc_dev, sizeof(proc_dev), "%s/dev", base);
    snprintf(sys_net, sizeof(sys_net), "%s/net", base);
    assert(mkdir(sys_net, 0700) == 0);
    const char *dirs[] = {
        "bond0", "bond0/bonding", "agg0", "agg0/bonding",
        "eth0", "eth0/bonding_slave", "eth1", "eth1/bonding_slave", "eth2",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(p, sizeof(p), "%s/%s", sys_net, dirs[i]);
        assert(mkdir(p, 0700) == 0);
    }
    write_file(proc_dev,
        "Inter-|   Receive |  Transmit\n"
        " face |bytes packets|bytes packets\n"
        "    lo: 5 1 0 0 0 0 0 0 5 1 0 0 0 0 0 0\n"
        "  eth0: 1000 1 0 0 0 0 0 0 500 1 0 0 0 0 0 0\n"
        "  eth1: 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n"
        " bond0: 1000 1 0 0 0 0 0 0 500 1 0 0 0 0 0 0\n"
        "agg0:2000 2 0 0 0 0 0 0 800 2 0 0 0 0 0 0\n"
        "  eth2: 300 1 0 0 0 0 0 0 100 1 0 0 0 0 0 0\n");

    size_t n = os_lin_sysmon_net_from(proc_dev, sys_net, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "bond0:") == NULL && strstr(out, "agg0:") == NULL);
    assert(strstr(out, "NETDEV\t  eth0: 1000 ") != NULL);
    assert(strstr(out, "NETDEV\t  eth1: 0 ") != NULL);
    assert(strstr(out, "NETDEV\t  eth2: 300 ") != NULL);
    assert(strstr(out, "NETDEV\t    lo: 5 ") != NULL);
    assert(count_substr(out, "NETDEV\t") == 4);

    // Without sysfs, emit all non-header rows so Blood's bond<N> filter still applies.
    n = os_lin_sysmon_net_from(proc_dev, NULL, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(count_substr(out, "NETDEV\t") == 6);
    rm_rf(base);
}

#include "sysmon_battery_test_cases.h"
#include "desktop_env_linux_test_cases.h"

int main(void) {
    test_sysmon_battery_capacity_fallback();
    test_sysmon_battery_composite();
    test_desktop_escaped_path_and_tryexec();
    test_desktop_exec_many_args();
    test_desktop_env_wrapper_options();
    test_desktop_env_wrapper_cwd_and_path();
    test_desktop_scan_seen_ids_past_2048();
    test_desktop_escaped_names_and_tsv_safety();
    test_desktop_localized_name_and_exec_c();
    test_sysmon_net_skips_bond_masters();
    reset_spawn();
    printf("desktop_launch_linux_test: ok\n");
    return 0;
}
