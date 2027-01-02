// Focused regression tests for Linux empty battery slot skipping (#721),
// escaped semicolons in .desktop Keywords lists (#728), escaped spaces in
// .desktop Icon paths (#731), TryExec rejecting directories (#758), and
// localized .desktop Icon keys (#760) (no display required):
//   clang-23 -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     $(pkg-config --cflags freetype2 harfbuzz fontconfig cairo) \
//     tests/desktop_meta_linux_test.c \
//     libs/gui2/linux/os_linux.c \
//     libs/gui2/linux/os_linux_sysmon.c \
//     libs/gui2/linux/os_linux_apps.c \
//     libs/gui2/linux/os_linux_procs.c \
//     libs/gui2/linux/icon_linux.c \
//     $(pkg-config --libs freetype2 harfbuzz fontconfig cairo) \
//     -lpthread -lm -o .build/desktop_meta_linux_test && .build/desktop_meta_linux_test
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "os_linux_desktop.h"
#include "icon_linux_internal.h"
#include <assert.h>
#include <time.h>

// Minimal link stubs for unrelated shell, clipboard, and icon-render modules.
uint64_t gui2_linux_shell_set_panel_height(uint64_t host, uint64_t h_pt, bool sync_tx) {
    (void)host; (void)h_pt; (void)sync_tx; return 1uLL;
}
void gui2_linux_shell_post_menu(uint64_t host, int32_t menu_id, int32_t val) {
    (void)host; (void)menu_id; (void)val;
}
uint64_t switchblade_mac_ax_paste_back(uint64_t h, const uint8_t *b, uint64_t l, uint64_t cb) {
    (void)h; (void)b; (void)l; (void)cb; return 0u;
}
void sb_icon_cairo_rrect(cairo_t *cr, double x, double y, double w, double h, double r) {
    (void)cr; (void)x; (void)y; (void)w; (void)h; (void)r;
}
void sb_icon_draw_sf_symbol(cairo_t *cr, const char *name, uint32_t px_w, uint32_t px_h, uint8_t weight) {
    (void)cr; (void)name; (void)px_w; (void)px_h; (void)weight;
}
void sb_icon_draw_app_tile(cairo_t *cr, const char *path, uint32_t px_w, uint32_t px_h) {
    (void)cr; (void)path; (void)px_w; (void)px_h;
}
bool sb_icon_try_draw_svg_or_png(cairo_t *cr, const char *path, uint32_t px_w, uint32_t px_h) {
    (void)cr; (void)path; (void)px_w; (void)px_h; return false;
}
bool sb_icon_draw_thumb_png_cover(cairo_t *cr, const char *path, uint32_t px_w, uint32_t px_h, double rad_px) {
    (void)cr; (void)path; (void)px_w; (void)px_h; (void)rad_px; return false;
}

static void write_bytes(const char *path, const void *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    assert(write(fd, data, len) == (ssize_t)len);
    assert(close(fd) == 0);
}

static void write_file(const char *path, const char *text) {
    write_bytes(path, text, strlen(text));
}

static void rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) { unlink(path); return; }
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char child[1024];
        snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        rm_rf(child);
    }
    closedir(d);
    rmdir(path);
}

static void set_or_unset(const char *k, const char *v) {
    if (v) assert(setenv(k, v, 1) == 0);
    else assert(unsetenv(k) == 0);
}

static void populate_battery_slot(const char *dir, const char *present, bool installed) {
    char p[640];
    snprintf(p, sizeof(p), "%s/type", dir);
    write_file(p, "Battery\n");
    snprintf(p, sizeof(p), "%s/present", dir);
    if (present) write_file(p, present);
    else unlink(p);
    snprintf(p, sizeof(p), "%s/status", dir);
    if (installed) write_file(p, "Discharging\n");
    else unlink(p);
    snprintf(p, sizeof(p), "%s/capacity", dir);
    if (installed) write_file(p, "63\n");
    else unlink(p);
}

static void test_sysmon_battery_skips_empty_slot(void) {
    // #721: skip power_supply Battery slots with present=0 regardless of readdir order.
    char base[] = "/tmp/sb-bat-slot-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char p0[512], p1[512];
    snprintf(p0, sizeof(p0), "%s/BAT0", base);
    snprintf(p1, sizeof(p1), "%s/BAT1", base);
    assert(mkdir(p0, 0700) == 0 && mkdir(p1, 0700) == 0);

    // Record actual readdir order so the empty slot is guaranteed to be visited first.
    char order[2][512];
    int seen = 0;
    DIR *d = opendir(base);
    assert(d != NULL);
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        assert(seen < 2);
        snprintf(order[seen++], sizeof(order[0]), "%s/%s", base, de->d_name);
    }
    closedir(d);
    assert(seen == 2);

    char out[2048];
    const char *want = "PSU\tstatus\tDischarging\nPSU\tcapacity\t63\n";

    // Empty slot first, installed slot (present=1) second.
    populate_battery_slot(order[0], "0\n", false);
    populate_battery_slot(order[1], "1\n", true);
    size_t n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strcmp(out, want) == 0);

    // Installed slot first, empty slot second.
    populate_battery_slot(order[0], "1\n", true);
    populate_battery_slot(order[1], "0\n", false);
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strcmp(out, want) == 0);

    // Empty slot first, installed slot with missing `present` attribute second (ABI: present).
    populate_battery_slot(order[0], "0\n", false);
    populate_battery_slot(order[1], NULL, true);
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strcmp(out, want) == 0);

    // Only an empty slot: no battery records (even if stale status/capacity exist).
    rm_rf(order[1]);
    populate_battery_slot(order[0], "0\n", false);
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    assert(n == 0u);
    populate_battery_slot(order[0], "0\n", true);
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    assert(n == 0u);

    // AC online is still reported when the only battery slot is empty.
    char ac[512], acf[640];
    snprintf(ac, sizeof(ac), "%s/AC", base);
    assert(mkdir(ac, 0700) == 0);
    snprintf(acf, sizeof(acf), "%s/type", ac);
    write_file(acf, "Mains\n");
    snprintf(acf, sizeof(acf), "%s/online", ac);
    write_file(acf, "1\n");
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strcmp(out, "PSU\tac_online\t1\n") == 0);

    rm_rf(base);
}

static bool find_tsv_col(const char *tsv, const char *want_id, int col, char *out, size_t cap) {
    const char *line = tsv;
    while (*line) {
        const char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        char row[4096];
        if (len > 0u && len < sizeof(row)) {
            memcpy(row, line, len);
            row[len] = '\0';
            assert(strchr(row, '\r') == NULL);
            char *cols[16];
            int ncols = 0;
            char *p = row;
            while (ncols < 16) {
                cols[ncols++] = p;
                char *tab = strchr(p, '\t');
                if (!tab) break;
                *tab = '\0';
                p = tab + 1;
            }
            if (ncols == 11 && col >= 0 && col < ncols && strcmp(cols[3], want_id) == 0) {
                snprintf(out, cap, "%s", cols[col]);
                return true;
            }
        }
        if (!nl) break;
        line = nl + 1;
    }
    return false;
}

static bool find_tsv_keywords(const char *tsv, const char *want_id, char *kw_out, size_t kw_cap) {
    return find_tsv_col(tsv, want_id, 6, kw_out, kw_cap);
}

static void test_desktop_keywords_escaped_semicolon(void) {
    // #728: split Keywords on unescaped ';' before unescaping '\;' and '\\'.
    char u[128];
    (void)os_lin_desktop_unescape_list("debit\\;credit;finance;", u, sizeof(u), ' ');
    assert(strcmp(u, "debit;credit finance ") == 0);
    (void)os_lin_desktop_unescape_list("debit;credit;finance;", u, sizeof(u), ' ');
    assert(strcmp(u, "debit credit finance ") == 0);
    (void)os_lin_desktop_unescape_list("foo\\\\;bar;", u, sizeof(u), ' ');
    assert(strcmp(u, "foo\\ bar ") == 0);
    (void)os_lin_desktop_unescape_list("foo\\\\\\;bar;", u, sizeof(u), ' ');
    assert(strcmp(u, "foo\\;bar ") == 0);
    (void)os_lin_desktop_unescape_list("\\;", u, sizeof(u), ' ');
    assert(strcmp(u, ";") == 0);
    (void)os_lin_desktop_unescape_list("a\\q;b;", u, sizeof(u), ' ');
    assert(strcmp(u, "a\\q b ") == 0);
    (void)os_lin_desktop_unescape_list("trail\\", u, sizeof(u), ' ');
    assert(strcmp(u, "trail\\") == 0);
    (void)os_lin_desktop_unescape_list("k1\\sk2\\;k3;k4\\tk5;", u, sizeof(u), ' ');
    assert(strcmp(u, "k1 k2;k3 k4\tk5 ") == 0);
    // Scalar strings keep '\;' verbatim.
    (void)os_lin_desktop_unescape_string("a\\;b", u, sizeof(u));
    assert(strcmp(u, "a\\;b") == 0);

    // End-to-end catalog scan (default and localized Keywords, plus TSV safety).
    char base[] = "/tmp/sb-kw-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char apps[512], empty_dirs[512], p[640];
    snprintf(apps, sizeof(apps), "%s/applications", base);
    snprintf(empty_dirs, sizeof(empty_dirs), "%s/empty", base);
    assert(mkdir(apps, 0700) == 0 && mkdir(empty_dirs, 0700) == 0);

    snprintf(p, sizeof(p), "%s/org.example.Ledger.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Ledger\nExec=/bin/true\n"
                  "Keywords=debit\\;credit;finance;\n"
                  "Keywords[fr]=d\xC3\xA9""bit\\;cr\xC3\xA9""dit;compta;\n");
    snprintf(p, sizeof(p), "%s/org.example.LedgerPlain.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=LedgerPlain\nExec=/bin/true\n"
                  "Keywords=debit;credit;finance;\n");
    snprintf(p, sizeof(p), "%s/org.example.LedgerSlash.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=LedgerSlash\nExec=/bin/true\n"
                  "Keywords=foo\\\\;bar;baz\\\\\\;qux;a\\tb\\;c;\n");

    const char *env_names[5] = { "XDG_DATA_HOME", "XDG_DATA_DIRS", "LC_ALL", "LC_MESSAGES", "LANG" };
    char *saved[5];
    for (int i = 0; i < 5; i++) saved[i] = getenv(env_names[i]) ? strdup(getenv(env_names[i])) : NULL;
    set_or_unset("XDG_DATA_HOME", base);
    set_or_unset("XDG_DATA_DIRS", empty_dirs);
    set_or_unset("LC_ALL", "C");
    set_or_unset("LC_MESSAGES", NULL);
    set_or_unset("LANG", NULL);

    uint8_t *scan = (uint8_t *)calloc(1u, 131072u);
    assert(scan != NULL);
    uint64_t n = gui2_linux_scan_apps_buf(scan, 131072u);
    scan[n < 131072u ? n : 131071u] = '\0';
    char kw[512];
    assert(find_tsv_keywords((const char *)scan, "org.example.Ledger", kw, sizeof(kw)));
    assert(strcmp(kw, "debit;credit finance ") == 0);
    assert(find_tsv_keywords((const char *)scan, "org.example.LedgerPlain", kw, sizeof(kw)));
    assert(strcmp(kw, "debit credit finance ") == 0);
    assert(find_tsv_keywords((const char *)scan, "org.example.LedgerSlash", kw, sizeof(kw)));
    assert(strcmp(kw, "foo\\ bar baz\\;qux a b;c ") == 0);

    set_or_unset("LC_ALL", "fr_FR.UTF-8");
    memset(scan, 0, 131072u);
    n = gui2_linux_scan_apps_buf(scan, 131072u);
    scan[n < 131072u ? n : 131071u] = '\0';
    assert(find_tsv_keywords((const char *)scan, "org.example.Ledger", kw, sizeof(kw)));
    assert(strcmp(kw, "d\xC3\xA9""bit;cr\xC3\xA9""dit compta ") == 0);

    free(scan);
    for (int i = 0; i < 5; i++) { set_or_unset(env_names[i], saved[i]); free(saved[i]); }
    rm_rf(base);
}

static void test_desktop_icon_escaped_space(void) {
    // #731: unescape .desktop Icon values (such as \s and \\) before probing.
    static const uint8_t png_sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    char base[] = "/tmp/sb-icon-XXXXXX";
    assert(mkdtemp(base) != NULL);

    char png_space[512], png_slash[512], desk[512], body[1024], out[512];
    snprintf(png_space, sizeof(png_space), "%s/Example Icon.png", base);
    snprintf(png_slash, sizeof(png_slash), "%s/Example\\sIcon.png", base);
    snprintf(desk, sizeof(desk), "%s/org.example.IconTest.desktop", base);
    write_bytes(png_space, png_sig, sizeof(png_sig));

    // Escaped space (\s) resolves to the real file.
    snprintf(body, sizeof(body),
        "[Desktop Entry]\nType=Application\nName=Icon Test\nExec=/bin/true\nIcon=%s/Example\\sIcon.png\n",
        base);
    write_file(desk, body);
    out[0] = '\0';
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)));
    assert(strcmp(out, png_space) == 0);

    // Spaces around '=' plus escaped space.
    snprintf(body, sizeof(body),
        "[Desktop Entry]\nType=Application\nName=Icon Test\nExec=/bin/true\nIcon = %s/Example\\sIcon.png\n",
        base);
    write_file(desk, body);
    out[0] = '\0';
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)));
    assert(strcmp(out, png_space) == 0);

    // Literal space resolves to the same file.
    snprintf(body, sizeof(body),
        "[Desktop Entry]\nType=Application\nName=Icon Test\nExec=/bin/true\nIcon=%s/Example Icon.png\n",
        base);
    write_file(desk, body);
    out[0] = '\0';
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)));
    assert(strcmp(out, png_space) == 0);

    // Escaped backslash (\\s) names a literal backslash + 's', not a space.
    snprintf(body, sizeof(body),
        "[Desktop Entry]\nType=Application\nName=Icon Test\nExec=/bin/true\nIcon=%s/Example\\\\sIcon.png\n",
        base);
    write_file(desk, body);
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));
    write_bytes(png_slash, png_sig, sizeof(png_sig));
    out[0] = '\0';
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)));
    assert(strcmp(out, png_slash) == 0);
    unlink(png_slash);

    // Icon in another group and empty Icon= do not resolve.
    snprintf(body, sizeof(body),
        "[Desktop Entry]\nType=Application\nName=Icon Test\nExec=/bin/true\n"
        "[Desktop Action Open]\nIcon=%s/Example\\sIcon.png\n",
        base);
    write_file(desk, body);
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));
    write_file(desk, "[Desktop Entry]\nType=Application\nName=Icon Test\nExec=/bin/true\nIcon=\n");
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));

    // Once the PNG is removed, both escaped and literal-space entries fall back.
    unlink(png_space);
    snprintf(body, sizeof(body),
        "[Desktop Entry]\nType=Application\nName=Icon Test\nExec=/bin/true\nIcon=%s/Example\\sIcon.png\n",
        base);
    write_file(desk, body);
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));
    snprintf(body, sizeof(body),
        "[Desktop Entry]\nType=Application\nName=Icon Test\nExec=/bin/true\nIcon=%s/Example Icon.png\n",
        base);
    write_file(desk, body);
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));

    rm_rf(base);
}

static void check_tryexec_case(const char *entry, const char *try_exec, uint8_t *scan, size_t cap, bool want_ok) {
    char body[1024], kw[64];
    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=TryExec Probe\nExec=/bin/true\nTryExec=%s\n",
             try_exec);
    write_file(entry, body);
    memset(scan, 0, cap);
    uint64_t n = gui2_linux_scan_apps_buf(scan, cap);
    scan[n < cap ? n : cap - 1u] = '\0';
    assert(find_tsv_keywords((const char *)scan, "org.example.TryExecProbe", kw, sizeof(kw)) == want_ok);
    assert(switchblade_mac_open_app_url((const uint8_t *)entry, strlen(entry)) == (want_ok ? 1u : 0u));
}

static void test_desktop_tryexec_requires_regular_exec(void) {
    // #758: catalog scan and launcher share os_lin_has_cmd so TryExec rejects directories.
    char base[] = "/tmp/sb-tryexec-XXXXXX";
    assert(mkdtemp(base) != NULL);

    char apps[512], empty_dirs[512], entry[640];
    char dir[512], dir_link[512], nonexec[512], dangling[512], missing[512], real_exec[512], exec_link[512];
    char path1[512], path2[512], p1_dir[640], p1_dlink[640], p2_exec[640], p2_elink[640], both_path[1100];
    snprintf(apps, sizeof(apps), "%s/applications", base);
    snprintf(empty_dirs, sizeof(empty_dirs), "%s/empty", base);
    snprintf(entry, sizeof(entry), "%s/org.example.TryExecProbe.desktop", apps);
    snprintf(dir, sizeof(dir), "%s/dir", base);
    snprintf(dir_link, sizeof(dir_link), "%s/dir_link", base);
    snprintf(nonexec, sizeof(nonexec), "%s/nonexec", base);
    snprintf(dangling, sizeof(dangling), "%s/dangling", base);
    snprintf(missing, sizeof(missing), "%s/does_not_exist", base);
    snprintf(real_exec, sizeof(real_exec), "%s/real_exec", base);
    snprintf(exec_link, sizeof(exec_link), "%s/exec_link", base);
    snprintf(path1, sizeof(path1), "%s/path1", base);
    snprintf(path2, sizeof(path2), "%s/path2", base);
    snprintf(p1_dir, sizeof(p1_dir), "%s/sbprobe", path1);
    snprintf(p1_dlink, sizeof(p1_dlink), "%s/sbprobe_link", path1);
    snprintf(p2_exec, sizeof(p2_exec), "%s/sbprobe", path2);
    snprintf(p2_elink, sizeof(p2_elink), "%s/sbprobe_link", path2);
    snprintf(both_path, sizeof(both_path), "%s:%s", path1, path2);

    assert(mkdir(apps, 0700) == 0 && mkdir(empty_dirs, 0700) == 0 && mkdir(dir, 0700) == 0);
    assert(mkdir(path1, 0700) == 0 && mkdir(path2, 0700) == 0 && mkdir(p1_dir, 0700) == 0);
    write_file(nonexec, "#!/bin/sh\nexit 0\n");
    write_file(real_exec, "#!/bin/sh\nexit 0\n");
    assert(chmod(real_exec, 0700) == 0);
    write_file(p2_exec, "#!/bin/sh\nexit 0\n");
    assert(chmod(p2_exec, 0700) == 0);
    assert(symlink(dir, dir_link) == 0);
    assert(symlink(missing, dangling) == 0);
    assert(symlink(real_exec, exec_link) == 0);
    assert(symlink(dir, p1_dlink) == 0);
    assert(symlink(p2_exec, p2_elink) == 0);

    const char *env_names[3] = { "XDG_DATA_HOME", "XDG_DATA_DIRS", "PATH" };
    char *saved[3];
    for (int i = 0; i < 3; i++) saved[i] = getenv(env_names[i]) ? strdup(getenv(env_names[i])) : NULL;
    set_or_unset("XDG_DATA_HOME", base);
    set_or_unset("XDG_DATA_DIRS", empty_dirs);

    const size_t cap = 131072u;
    uint8_t *scan = (uint8_t *)calloc(1u, cap);
    assert(scan != NULL);

    // Absolute paths: reject searchable dirs, symlinks to dirs, non-exec files, and broken links.
    check_tryexec_case(entry, "/tmp", scan, cap, false);
    check_tryexec_case(entry, dir, scan, cap, false);
    check_tryexec_case(entry, dir_link, scan, cap, false);
    check_tryexec_case(entry, nonexec, scan, cap, false);
    check_tryexec_case(entry, dangling, scan, cap, false);
    check_tryexec_case(entry, real_exec, scan, cap, true);
    check_tryexec_case(entry, exec_link, scan, cap, true);

    // PATH lookup: reject a dir-only match, and skip an earlier dir to find a later executable.
    set_or_unset("PATH", path1);
    check_tryexec_case(entry, "sbprobe", scan, cap, false);
    check_tryexec_case(entry, "sbprobe_link", scan, cap, false);
    set_or_unset("PATH", both_path);
    check_tryexec_case(entry, "sbprobe", scan, cap, true);
    check_tryexec_case(entry, "sbprobe_link", scan, cap, true);

    free(scan);
    for (int i = 0; i < 3; i++) { set_or_unset(env_names[i], saved[i]); free(saved[i]); }
    rm_rf(base);
}

static void launch_and_read_args(const char *desk, const char *args_out, char *buf, size_t cap) {
    unlink(args_out);
    assert(switchblade_mac_open_app_url((const uint8_t *)desk, strlen(desk)) == 1u);
    const struct timespec step = { .tv_sec = 0, .tv_nsec = 5 * 1000 * 1000 };
    int fd = -1;
    for (int i = 0; i < 1000; i++) {
        fd = open(args_out, O_RDONLY);
        if (fd >= 0) break;
        nanosleep(&step, NULL);
    }
    assert(fd >= 0);
    ssize_t n = read(fd, buf, cap - 1u);
    assert(n >= 0);
    buf[n] = '\0';
    assert(close(fd) == 0);
}

static void assert_launch_icon(const char *desk, const char *args_out, const char *want_icon) {
    char got[1024], want[1024];
    launch_and_read_args(desk, args_out, got, sizeof(got));
    if (want_icon) snprintf(want, sizeof(want), "--icon\n%s\n", want_icon);
    else want[0] = '\0';
    assert(strcmp(got, want) == 0);
}

static void test_desktop_icon_localized(void) {
    // #760: resolve localized Icon[locale] in icon lookup, catalog scan, and Exec %i.
    static const uint8_t png_sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    char base[] = "/tmp/sb-licon-XXXXXX";
    assert(mkdtemp(base) != NULL);

    char apps[512], empty_dirs[512], rec[512], args_out[512];
    char png_def[512], png_fr[512], png_fr_fr[512], png_fr_sp[512];
    char desk[640], desk_only[640], desk_empty[640], body[2048], out[512];
    snprintf(apps, sizeof(apps), "%s/applications", base);
    snprintf(empty_dirs, sizeof(empty_dirs), "%s/empty", base);
    snprintf(rec, sizeof(rec), "%s/record.sh", base);
    snprintf(args_out, sizeof(args_out), "%s/args.out", base);
    snprintf(png_def, sizeof(png_def), "%s/default.png", base);
    snprintf(png_fr, sizeof(png_fr), "%s/french.png", base);
    snprintf(png_fr_fr, sizeof(png_fr_fr), "%s/french-fr.png", base);
    snprintf(png_fr_sp, sizeof(png_fr_sp), "%s/Icone Francaise.png", base);
    snprintf(desk, sizeof(desk), "%s/org.example.LocIcon.desktop", apps);
    snprintf(desk_only, sizeof(desk_only), "%s/org.example.LocOnly.desktop", apps);
    snprintf(desk_empty, sizeof(desk_empty), "%s/org.example.LocEmpty.desktop", apps);
    assert(mkdir(apps, 0700) == 0 && mkdir(empty_dirs, 0700) == 0);
    write_bytes(png_def, png_sig, sizeof(png_sig));
    write_bytes(png_fr, png_sig, sizeof(png_sig));
    write_bytes(png_fr_fr, png_sig, sizeof(png_sig));
    write_bytes(png_fr_sp, png_sig, sizeof(png_sig));
    write_file(rec, "#!/bin/sh\nout=\"$1\"\nshift\ntmp=\"${out}.tmp.$$\"\n: > \"$tmp\"\n"
                    "for a in \"$@\"; do printf '%s\\n' \"$a\" >> \"$tmp\"; done\n"
                    "mv \"$tmp\" \"$out\"\n");
    assert(chmod(rec, 0700) == 0);

    const char *env_names[5] = { "XDG_DATA_HOME", "XDG_DATA_DIRS", "LC_ALL", "LC_MESSAGES", "LANG" };
    char *saved[5];
    for (int i = 0; i < 5; i++) saved[i] = getenv(env_names[i]) ? strdup(getenv(env_names[i])) : NULL;
    set_or_unset("XDG_DATA_HOME", base);
    set_or_unset("XDG_DATA_DIRS", empty_dirs);
    set_or_unset("LC_ALL", "fr_FR.UTF-8");
    set_or_unset("LC_MESSAGES", NULL);
    set_or_unset("LANG", NULL);

    // Icon[fr] after Icon= must win (no early break on unlocalized Icon=).
    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=Probe\nExec=%s %s %%i\n"
             "Icon=%s\nIcon[fr]=%s\n",
             rec, args_out, png_def, png_fr);
    write_file(desk, body);
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, png_fr) == 0);
    assert_launch_icon(desk, args_out, png_fr);

    // C and POSIX fall back to the unlocalized Icon=.
    set_or_unset("LC_ALL", "C");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, png_def) == 0);
    assert_launch_icon(desk, args_out, png_def);
    set_or_unset("LC_ALL", "POSIX");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, png_def) == 0);
    assert_launch_icon(desk, args_out, png_def);

    // LC_MESSAGES takes precedence over LANG when LC_ALL is unset; Icon[fr] before Icon=.
    set_or_unset("LC_ALL", NULL);
    set_or_unset("LC_MESSAGES", "fr_FR.UTF-8");
    set_or_unset("LANG", "C");
    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=Probe\nExec=%s %s %%i\n"
             "Icon[fr]=%s\nIcon=%s\n",
             rec, args_out, png_fr, png_def);
    write_file(desk, body);
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, png_fr) == 0);
    assert_launch_icon(desk, args_out, png_fr);

    // More specific Icon[fr_FR] beats Icon[fr], and Icon[fr_FR] in another group is ignored.
    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=Probe\nExec=%s %s %%i\n"
             "Icon=%s\nIcon[fr]=%s\nIcon[fr_FR]=%s\n",
             rec, args_out, png_def, png_fr, png_fr_fr);
    write_file(desk, body);
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, png_fr_fr) == 0);
    assert_launch_icon(desk, args_out, png_fr_fr);

    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=Probe\nExec=%s %s %%i\n"
             "Icon=%s\n[Desktop Action Alt]\nIcon[fr_FR]=%s\n",
             rec, args_out, png_def, png_fr_fr);
    write_file(desk, body);
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, png_def) == 0);
    assert_launch_icon(desk, args_out, png_def);

    // Empty Icon[fr]= keeps the default Icon= regardless of key order.
    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=Probe\nExec=%s %s %%i\n"
             "Icon=%s\nIcon[fr]=\n",
             rec, args_out, png_def);
    write_file(desk, body);
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, png_def) == 0);
    assert_launch_icon(desk, args_out, png_def);

    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=Probe\nExec=%s %s %%i\n"
             "Icon[fr]=\nIcon=%s\n",
             rec, args_out, png_def);
    write_file(desk, body);
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, png_def) == 0);
    assert_launch_icon(desk, args_out, png_def);

    // Escaped \s in localized Icon[fr] unescapes for both lookup and Exec %i.
    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=Probe\nExec=%s %s %%i\n"
             "Icon=%s\nIcon[fr]=%s/Icone\\sFrancaise.png\n",
             rec, args_out, png_def, base);
    write_file(desk, body);
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, png_fr_sp) == 0);
    assert_launch_icon(desk, args_out, png_fr_sp);

    // Catalog scan (column 8 = has_icon) and Exec %i when only Icon[fr] is present.
    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=OnlyFr\nExec=%s %s %%i\n"
             "Icon[fr]=%s\n",
             rec, args_out, png_fr);
    write_file(desk_only, body);
    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=EmptyFr\nExec=/bin/true\n"
             "Icon=%s\nIcon[fr]=\n",
             png_def);
    write_file(desk_empty, body);

    const size_t cap = 131072u;
    uint8_t *scan = (uint8_t *)calloc(1u, cap);
    assert(scan != NULL);
    char has_icon[16];
    uint64_t n = gui2_linux_scan_apps_buf(scan, cap);
    scan[n < cap ? n : cap - 1u] = '\0';
    assert(find_tsv_col((const char *)scan, "org.example.LocOnly", 8, has_icon, sizeof(has_icon)));
    assert(strcmp(has_icon, "1") == 0);
    assert(find_tsv_col((const char *)scan, "org.example.LocEmpty", 8, has_icon, sizeof(has_icon)));
    assert(strcmp(has_icon, "1") == 0);
    assert(gui2_linux_find_desktop_icon(desk_only, out, sizeof(out)) && strcmp(out, png_fr) == 0);
    assert_launch_icon(desk_only, args_out, png_fr);

    set_or_unset("LC_ALL", "C");
    memset(scan, 0, cap);
    n = gui2_linux_scan_apps_buf(scan, cap);
    scan[n < cap ? n : cap - 1u] = '\0';
    assert(find_tsv_col((const char *)scan, "org.example.LocOnly", 8, has_icon, sizeof(has_icon)));
    assert(strcmp(has_icon, "0") == 0);
    assert(!gui2_linux_find_desktop_icon(desk_only, out, sizeof(out)));
    assert_launch_icon(desk_only, args_out, NULL);

    free(scan);
    for (int i = 0; i < 5; i++) { set_or_unset(env_names[i], saved[i]); free(saved[i]); }
    rm_rf(base);
}

static void test_desktop_icon_theme_directories(void) {
    // #1060: resolve icons in any safe subdirectory listed in index.theme Directories=,
    // preferring >=48px raster over smaller/scalable/symbolic while keeping apps/ intact.
    static const uint8_t png_sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    char base[] = "/tmp/sb-itdir-XXXXXX";
    assert(mkdtemp(base) != NULL);

    char home[512], cfg[512], data[512], empty_dirs[512], theme[512], p[640], out[1024];
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(cfg, sizeof(cfg), "%s/.config/gtk-3.0", home);
    snprintf(data, sizeof(data), "%s/share", base);
    snprintf(empty_dirs, sizeof(empty_dirs), "%s/empty", base);
    snprintf(theme, sizeof(theme), "%s/icons/mate-test", data);
    assert(os_lin_mkdir_p_0700(cfg) && os_lin_mkdir_p_0700(empty_dirs));

    const char *dirs[] = {
        "16x16/categories", "48x48/categories", "48x48/apps",
        "48x48/legacy", "scalable/legacy", "symbolic/categories",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(p, sizeof(p), "%s/%s", theme, dirs[i]);
        assert(os_lin_mkdir_p_0700(p));
    }
    snprintf(p, sizeof(p), "%s/outside", base);
    assert(os_lin_mkdir_p_0700(p));

    snprintf(p, sizeof(p), "%s/settings.ini", cfg);
    write_file(p, "[Settings]\ngtk-icon-theme-name=mate-test\n");

    // Build a >1 KiB Directories= line (exceeding small fixed fgets buffers) plus unsafe entries.
    char idx[4096];
    size_t off = (size_t)snprintf(idx, sizeof(idx),
        "[Icon Theme]\nName=MateTest\n"
        "Directories=16x16/categories,../../../outside,/etc,symbolic/categories,scalable/legacy,");
    for (int i = 0; i < 60; i++) {
        off += (size_t)snprintf(idx + off, sizeof(idx) - off, "16x16/pad%02d,", i);
    }
    off += (size_t)snprintf(idx + off, sizeof(idx) - off,
        "48x48/categories,48x48/legacy,48x48/apps\n"
        "[16x16/categories]\nSize=16\nType=Fixed\n"
        "[48x48/categories]\nSize=48\nType=Fixed\n"
        "[48x48/legacy]\nSize=48\nType=Fixed\n"
        "[scalable/legacy]\nSize=128\nType=Scalable\n"
        "[symbolic/categories]\nSize=16\nType=Scalable\n"
        "[48x48/apps]\nSize=48\nType=Fixed\n");
    assert(off < sizeof(idx));
    snprintf(p, sizeof(p), "%s/index.theme", theme);
    write_file(p, idx);

    char cat16[640], cat48[640], leg48[640], leg_svg[640], app48[640], esc_png[640], desk[640];
    snprintf(cat16, sizeof(cat16), "%s/16x16/categories/sb-pref-desktop.png", theme);
    snprintf(cat48, sizeof(cat48), "%s/48x48/categories/sb-pref-desktop.png", theme);
    snprintf(leg48, sizeof(leg48), "%s/48x48/legacy/sb-net-cfg.png", theme);
    snprintf(leg_svg, sizeof(leg_svg), "%s/scalable/legacy/sb-net-cfg.svg", theme);
    snprintf(app48, sizeof(app48), "%s/48x48/apps/sb-plain-app.png", theme);
    snprintf(esc_png, sizeof(esc_png), "%s/outside/sb-escape-probe.png", base);
    write_bytes(cat16, png_sig, sizeof(png_sig));
    write_bytes(cat48, png_sig, sizeof(png_sig));
    write_bytes(leg48, png_sig, sizeof(png_sig));
    write_file(leg_svg, "<svg xmlns=\"http://www.w3.org/2000/svg\"/>");
    write_bytes(app48, png_sig, sizeof(png_sig));
    write_bytes(esc_png, png_sig, sizeof(png_sig));

    const char *env_names[4] = { "HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_DATA_DIRS" };
    char *saved[4];
    for (int i = 0; i < 4; i++) saved[i] = getenv(env_names[i]) ? strdup(getenv(env_names[i])) : NULL;
    set_or_unset("HOME", home);
    set_or_unset("XDG_CONFIG_HOME", NULL);
    set_or_unset("XDG_DATA_HOME", data);
    set_or_unset("XDG_DATA_DIRS", empty_dirs);

    snprintf(desk, sizeof(desk), "%s/probe.desktop", base);
    write_file(desk, "[Desktop Entry]\nType=Application\nName=CC\nExec=/bin/true\nIcon=sb-pref-desktop\n");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, cat48) == 0);

    write_file(desk, "[Desktop Entry]\nType=Application\nName=Net\nExec=/bin/true\nIcon=sb-net-cfg\n");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, leg48) == 0);

    write_file(desk, "[Desktop Entry]\nType=Application\nName=App\nExec=/bin/true\nIcon=sb-plain-app\n");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, app48) == 0);

    write_file(desk, "[Desktop Entry]\nType=Application\nName=Esc\nExec=/bin/true\nIcon=sb-escape-probe\n");
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));

    for (int i = 0; i < 4; i++) { set_or_unset(env_names[i], saved[i]); free(saved[i]); }
    rm_rf(base);
}

static void test_desktop_long_comment_does_not_split_keys(void) {
    char base[] = "/tmp/sb-longcmt-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char data[512], apps[512], empty_dirs[512], desk[640];
    snprintf(data, sizeof(data), "%s/share", base);
    snprintf(apps, sizeof(apps), "%s/applications", data);
    snprintf(empty_dirs, sizeof(empty_dirs), "%s/empty", base);
    assert(os_lin_mkdir_p_0700(apps) && os_lin_mkdir_p_0700(empty_dirs));
    snprintf(desk, sizeof(desk), "%s/org.example.LongCmt.desktop", apps);

    const char *env_names[3] = { "HOME", "XDG_DATA_HOME", "XDG_DATA_DIRS" };
    char *saved[3];
    for (int i = 0; i < 3; i++) saved[i] = getenv(env_names[i]) ? strdup(getenv(env_names[i])) : NULL;
    set_or_unset("HOME", base);
    set_or_unset("XDG_DATA_HOME", data);
    set_or_unset("XDG_DATA_DIRS", empty_dirs);

    const size_t cap = 131072u;
    uint8_t *scan = (uint8_t *)calloc(1u, cap);
    assert(scan != NULL);
    char body[2048], name_col[64];
    const size_t pads[3] = { 1021u, 1022u, 1023u };
    for (size_t i = 0; i < 3; i++) {
        size_t off = (size_t)snprintf(body, sizeof(body),
            "[Desktop Entry]\nType=Application\nName=LongCmt\nExec=/bin/true\n#");
        memset(body + off, 'x', pads[i]);
        off += pads[i];
        snprintf(body + off, sizeof(body) - off, "Hidden=true\n");
        write_file(desk, body);
        memset(scan, 0, cap);
        uint64_t n = gui2_linux_scan_apps_buf(scan, cap);
        scan[n < cap ? n : cap - 1u] = '\0';
        assert(find_tsv_col((const char *)scan, "org.example.LongCmt", 4, name_col, sizeof(name_col)));
        assert(strcmp(name_col, "LongCmt") == 0);
    }

    // A real Hidden=true on the line immediately after an overlong comment still hides the app.
    size_t off = (size_t)snprintf(body, sizeof(body),
        "[Desktop Entry]\nType=Application\nName=LongCmt\nExec=/bin/true\n#");
    memset(body + off, 'x', 1022u);
    off += 1022u;
    snprintf(body + off, sizeof(body) - off, "tail\nHidden=true\n");
    write_file(desk, body);
    memset(scan, 0, cap);
    uint64_t n = gui2_linux_scan_apps_buf(scan, cap);
    scan[n < cap ? n : cap - 1u] = '\0';
    assert(!find_tsv_col((const char *)scan, "org.example.LongCmt", 4, name_col, sizeof(name_col)));

    // An overlong value line (e.g. Comment=) crossing byte 1023 must not inject NoDisplay=true.
    off = (size_t)snprintf(body, sizeof(body),
        "[Desktop Entry]\nType=Application\nName=LongCmt\nExec=/bin/true\nComment=");
    memset(body + off, 'y', 1015u);
    off += 1015u;
    snprintf(body + off, sizeof(body) - off, "NoDisplay=true\n");
    write_file(desk, body);
    memset(scan, 0, cap);
    n = gui2_linux_scan_apps_buf(scan, cap);
    scan[n < cap ? n : cap - 1u] = '\0';
    assert(find_tsv_col((const char *)scan, "org.example.LongCmt", 4, name_col, sizeof(name_col)));

    free(scan);
    for (int i = 0; i < 3; i++) { set_or_unset(env_names[i], saved[i]); free(saved[i]); }
    rm_rf(base);
}

#include "icon_linux_test_cases.h"

int main(void) {
    test_sysmon_battery_skips_empty_slot();
    test_desktop_keywords_escaped_semicolon();
    test_desktop_icon_escaped_space();
    test_desktop_tryexec_requires_regular_exec();
    test_desktop_icon_localized();
    test_desktop_icon_lookup_fixes();
    test_desktop_icon_theme_directories();
    test_desktop_long_comment_does_not_split_keys();
    printf("desktop_meta_linux_test: ok\n");
    return 0;
}
