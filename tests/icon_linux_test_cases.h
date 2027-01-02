// Fork-isolated regression tests for Linux desktop icon lookup (#1273, #1274, #1275, #1277).
// Included by tests/desktop_meta_linux_test.c and run before g_icon_search is initialized
// in the parent process so each scenario starts with a clean icon search cache.
#pragma once

#include "icon_linux_lookup.h"
#include "icon_linux_theme.h"
#include <sys/wait.h>

static void run_icon_case_in_child(void (*fn)(void)) {
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        fn();
        _exit(0);
    }
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

static void write_exec_script(const char *path, const char *body) {
    write_file(path, body);
    assert(chmod(path, 0700) == 0);
}

static void write_stub_png(const char *path) {
    static const uint8_t png_sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    write_bytes(path, png_sig, sizeof(png_sig));
}

static void write_stub_xpm(const char *path) {
    write_file(path,
        "/* XPM */\n"
        "static char *x[] = {\n"
        "\"2 2 1 1\",\n"
        "\". c #112233\",\n"
        "\"..\",\n"
        "\"..\"\n"
        "};\n");
}

static void write_desktop_icon(const char *path, const char *icon_name) {
    char body[512];
    int n = snprintf(body, sizeof(body),
        "[Desktop Entry]\nType=Application\nName=Probe\nExec=/bin/true\nIcon=%s\n", icon_name);
    assert(n > 0 && (size_t)n < sizeof(body));
    write_file(path, body);
}

static void prepend_path_dir(const char *dir) {
    const char *old_path = getenv("PATH");
    char buf[4096];
    int n = snprintf(buf, sizeof(buf), "%s:%s", dir, (old_path && old_path[0]) ? old_path : "/usr/bin:/bin");
    assert(n > 0 && (size_t)n < sizeof(buf));
    assert(setenv("PATH", buf, 1) == 0);
}

// #1273: GNOME gsettings icon-theme is used when GTK/KDE config files do not set one.
static void case_icon_theme_gsettings(void) {
    char base[] = "/tmp/sb-ic1273-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char home[512], data[512], empty[512], bin[512], p[640], breeze_ic[640], pap_ic[640], desk[640], out[1024];
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(data, sizeof(data), "%s/share", base);
    snprintf(empty, sizeof(empty), "%s/empty", base);
    snprintf(bin, sizeof(bin), "%s/bin", base);
    assert(os_lin_mkdir_p_0700(home) && os_lin_mkdir_p_0700(empty) && os_lin_mkdir_p_0700(bin));

    snprintf(p, sizeof(p), "%s/icons/breeze/apps/48", data);
    assert(os_lin_mkdir_p_0700(p));
    snprintf(p, sizeof(p), "%s/icons/Papirus-Dark/128x128/apps", data);
    assert(os_lin_mkdir_p_0700(p));
    snprintf(breeze_ic, sizeof(breeze_ic), "%s/icons/breeze/apps/48/sb-term-1273.svg", data);
    snprintf(pap_ic, sizeof(pap_ic), "%s/icons/Papirus-Dark/128x128/apps/sb-term-1273.svg", data);
    write_file(breeze_ic, "<svg/>");
    write_file(pap_ic, "<svg/>");

    snprintf(p, sizeof(p), "%s/gsettings", bin);
    write_exec_script(p,
        "#!/bin/sh\n"
        "if [ \"$1\" = get ] && [ \"$2\" = org.gnome.desktop.interface ] && [ \"$3\" = icon-theme ]; then\n"
        "  printf \"'breeze'\\n\"\n"
        "  exit 0\n"
        "fi\n"
        "exit 1\n");

    set_or_unset("HOME", home);
    set_or_unset("XDG_CONFIG_HOME", NULL);
    set_or_unset("XDG_DATA_HOME", data);
    set_or_unset("XDG_DATA_DIRS", empty);
    prepend_path_dir(bin);

    snprintf(desk, sizeof(desk), "%s/term.desktop", base);
    write_desktop_icon(desk, "sb-term-1273");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)));
    assert(strcmp(out, breeze_ic) == 0);
    rm_rf(base);
}

// #1273: explicit settings.ini (including via XDG_CONFIG_HOME) still wins over a default gsettings value.
static void case_icon_theme_settings_ini_beats_gsettings(void) {
    char base[] = "/tmp/sb-ic1273b-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char home[512], cfg[512], data[512], empty[512], bin[512], p[640], breeze_ic[640], adw_ic[640], desk[640], out[1024];
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(cfg, sizeof(cfg), "%s/xdgcfg", base);
    snprintf(data, sizeof(data), "%s/share", base);
    snprintf(empty, sizeof(empty), "%s/empty", base);
    snprintf(bin, sizeof(bin), "%s/bin", base);
    snprintf(p, sizeof(p), "%s/gtk-3.0", cfg);
    assert(os_lin_mkdir_p_0700(home) && os_lin_mkdir_p_0700(p) &&
           os_lin_mkdir_p_0700(empty) && os_lin_mkdir_p_0700(bin));
    snprintf(p, sizeof(p), "%s/gtk-3.0/settings.ini", cfg);
    write_file(p, "[Settings]\ngtk-icon-theme-name=breeze\n");

    snprintf(p, sizeof(p), "%s/icons/breeze/apps/48", data);
    assert(os_lin_mkdir_p_0700(p));
    snprintf(p, sizeof(p), "%s/icons/Adwaita/48x48/apps", data);
    assert(os_lin_mkdir_p_0700(p));
    snprintf(breeze_ic, sizeof(breeze_ic), "%s/icons/breeze/apps/48/sb-term-1273b.png", data);
    snprintf(adw_ic, sizeof(adw_ic), "%s/icons/Adwaita/48x48/apps/sb-term-1273b.png", data);
    write_stub_png(breeze_ic);
    write_stub_png(adw_ic);

    snprintf(p, sizeof(p), "%s/gsettings", bin);
    write_exec_script(p, "#!/bin/sh\nprintf \"'Adwaita'\\n\"\n");

    set_or_unset("HOME", home);
    set_or_unset("XDG_CONFIG_HOME", cfg);
    set_or_unset("XDG_DATA_HOME", data);
    set_or_unset("XDG_DATA_DIRS", empty);
    prepend_path_dir(bin);

    snprintf(desk, sizeof(desk), "%s/term.desktop", base);
    write_desktop_icon(desk, "sb-term-1273b");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)));
    assert(strcmp(out, breeze_ic) == 0);
    rm_rf(base);
}

// #1274: follow index.theme Inherits= recursively, break cycles, reject traversal,
// defer hicolor past sibling parents, and beat the fixed Papirus fallback list.
static void case_icon_theme_inherits(void) {
    char base[] = "/tmp/sb-ic1274-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char home[512], data[512], empty[512], p[640], desk[640], out[1024];
    char parent_ic[640], grand_ic[640], sib_ic[640], hi_ic[640], pap_only_ic[640];
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(data, sizeof(data), "%s/share", base);
    snprintf(empty, sizeof(empty), "%s/empty", base);
    snprintf(p, sizeof(p), "%s/.config/gtk-3.0", home);
    assert(os_lin_mkdir_p_0700(p) && os_lin_mkdir_p_0700(empty));
    snprintf(p, sizeof(p), "%s/.config/gtk-3.0/settings.ini", home);
    write_file(p, "[Settings]\ngtk-icon-theme-name=child-gray\n");

    const char *tdirs[] = {
        "child-gray", "mid-dark", "parent-base/apps/48", "grand-base/48x48/apps",
        "sibling-base/48x48/apps", "hicolor/48x48/apps", "Papirus-Dark/128x128/apps",
    };
    for (size_t i = 0; i < sizeof(tdirs) / sizeof(tdirs[0]); i++) {
        snprintf(p, sizeof(p), "%s/icons/%s", data, tdirs[i]);
        assert(os_lin_mkdir_p_0700(p));
    }
    snprintf(p, sizeof(p), "%s/outside/48x48/apps", data);
    assert(os_lin_mkdir_p_0700(p));
    snprintf(p, sizeof(p), "%s/outside/48x48/apps/sb-esc-1274.png", data);
    write_stub_png(p);

    // child-gray -> mid-dark (cycle back to child-gray, plus hicolor and parent-base), ../outside, sibling-base
    snprintf(p, sizeof(p), "%s/icons/child-gray/index.theme", data);
    write_file(p, "[Icon Theme]\nName=ChildGray\nInherits=mid-dark, ../outside, sibling-base\n");
    snprintf(p, sizeof(p), "%s/icons/mid-dark/index.theme", data);
    write_file(p, "[Icon Theme]\nName=MidDark\nInherits=child-gray, hicolor, parent-base\n");
    snprintf(p, sizeof(p), "%s/icons/parent-base/index.theme", data);
    write_file(p, "[Icon Theme]\nName=ParentBase\nInherits=grand-base\n");

    snprintf(parent_ic, sizeof(parent_ic), "%s/icons/parent-base/apps/48/sb-htop-1274.png", data);
    snprintf(grand_ic, sizeof(grand_ic), "%s/icons/grand-base/48x48/apps/sb-grand-1274.png", data);
    snprintf(sib_ic, sizeof(sib_ic), "%s/icons/sibling-base/48x48/apps/sb-sib-1274.png", data);
    snprintf(hi_ic, sizeof(hi_ic), "%s/icons/hicolor/48x48/apps/sb-hi-1274.png", data);
    snprintf(pap_only_ic, sizeof(pap_only_ic), "%s/icons/Papirus-Dark/128x128/apps/sb-pap-1274.svg", data);
    write_stub_png(parent_ic);
    write_stub_png(grand_ic);
    write_stub_png(sib_ic);
    write_stub_png(hi_ic);
    write_file(pap_only_ic, "<svg/>");

    // Competing icons in Papirus-Dark and hicolor must not beat inherited parents.
    snprintf(p, sizeof(p), "%s/icons/Papirus-Dark/128x128/apps/sb-htop-1274.svg", data);
    write_file(p, "<svg/>");
    snprintf(p, sizeof(p), "%s/icons/Papirus-Dark/128x128/apps/sb-grand-1274.svg", data);
    write_file(p, "<svg/>");
    snprintf(p, sizeof(p), "%s/icons/hicolor/48x48/apps/sb-sib-1274.png", data);
    write_stub_png(p);
    snprintf(p, sizeof(p), "%s/icons/Papirus-Dark/128x128/apps/sb-hi-1274.svg", data);
    write_file(p, "<svg/>");

    set_or_unset("HOME", home);
    set_or_unset("XDG_CONFIG_HOME", NULL);
    set_or_unset("XDG_DATA_HOME", data);
    set_or_unset("XDG_DATA_DIRS", empty);

    snprintf(desk, sizeof(desk), "%s/probe.desktop", base);
    write_desktop_icon(desk, "sb-htop-1274");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, parent_ic) == 0);

    write_desktop_icon(desk, "sb-grand-1274");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, grand_ic) == 0);

    write_desktop_icon(desk, "sb-sib-1274");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, sib_ic) == 0);

    write_desktop_icon(desk, "sb-hi-1274");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, hi_ic) == 0);

    write_desktop_icon(desk, "sb-pap-1274");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, pap_only_ic) == 0);

    write_desktop_icon(desk, "sb-esc-1274");
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));
    rm_rf(base);
}

// #1275: user icon directories created after the first lookup are searched without restart.
static void case_icon_late_user_dir(void) {
    char base[] = "/tmp/sb-ic1275-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char home[512], empty[512], p[640], user_ic[640], fp_ic[640], desk[640], out[1024];
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(empty, sizeof(empty), "%s/empty", base);
    assert(os_lin_mkdir_p_0700(home) && os_lin_mkdir_p_0700(empty));

    set_or_unset("HOME", home);
    set_or_unset("XDG_CONFIG_HOME", NULL);
    set_or_unset("XDG_DATA_HOME", NULL);
    set_or_unset("XDG_DATA_DIRS", empty);

    // Trigger icon_search_init() while ~/.local/share/icons and flatpak icons do not exist yet.
    snprintf(desk, sizeof(desk), "%s/zebra.desktop", base);
    write_desktop_icon(desk, "sb-zebra-1275");
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));

    snprintf(p, sizeof(p), "%s/.local/share/icons/hicolor/128x128/apps", home);
    assert(os_lin_mkdir_p_0700(p));
    snprintf(user_ic, sizeof(user_ic), "%s/sb-zebra-1275.png", p);
    write_stub_png(user_ic);
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, user_ic) == 0);

    snprintf(p, sizeof(p), "%s/.local/share/flatpak/exports/share/icons/hicolor/128x128/apps", home);
    assert(os_lin_mkdir_p_0700(p));
    snprintf(fp_ic, sizeof(fp_ic), "%s/sb-fp-1275.png", p);
    write_stub_png(fp_ic);
    write_desktop_icon(desk, "sb-fp-1275");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, fp_ic) == 0);
    rm_rf(base);
}

// #1277: XPM icons are discovered in pixmaps and themes, while PNG still wins over XPM.
static void case_icon_xpm_lookup(void) {
    char base[] = "/tmp/sb-ic1277-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char home[512], data[512], sys[512], p[640], xpm_only[640], both_png[640], theme_xpm[640], desk[640], out[1024];
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(data, sizeof(data), "%s/share", base);
    snprintf(sys, sizeof(sys), "%s/sys", base);
    snprintf(p, sizeof(p), "%s/pixmaps", sys);
    assert(os_lin_mkdir_p_0700(home) && os_lin_mkdir_p_0700(p));
    snprintf(p, sizeof(p), "%s/icons/hicolor/48x48/apps", data);
    assert(os_lin_mkdir_p_0700(p));

    snprintf(xpm_only, sizeof(xpm_only), "%s/pixmaps/sb-xterm-1277.xpm", sys);
    write_stub_xpm(xpm_only);
    snprintf(both_png, sizeof(both_png), "%s/pixmaps/sb-both-1277.png", sys);
    write_stub_png(both_png);
    snprintf(p, sizeof(p), "%s/pixmaps/sb-both-1277.xpm", sys);
    write_stub_xpm(p);
    snprintf(theme_xpm, sizeof(theme_xpm), "%s/icons/hicolor/48x48/apps/sb-txpm-1277.xpm", data);
    write_stub_xpm(theme_xpm);

    set_or_unset("HOME", home);
    set_or_unset("XDG_CONFIG_HOME", NULL);
    set_or_unset("XDG_DATA_HOME", data);
    set_or_unset("XDG_DATA_DIRS", sys);

    snprintf(desk, sizeof(desk), "%s/x.desktop", base);
    write_desktop_icon(desk, "sb-xterm-1277");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, xpm_only) == 0);

    write_desktop_icon(desk, "sb-xterm-1277.xpm");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, xpm_only) == 0);

    write_desktop_icon(desk, "sb-both-1277");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, both_png) == 0);

    write_desktop_icon(desk, "sb-txpm-1277");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, theme_xpm) == 0);
    rm_rf(base);
}

static void backdate_mtime(const char *path, time_t age_sec) {
    struct timespec now;
    assert(clock_gettime(CLOCK_REALTIME, &now) == 0);
    struct timespec ts[2] = {
        { .tv_sec = now.tv_sec - age_sec, .tv_nsec = 0 },
        { .tv_sec = now.tv_sec - age_sec, .tv_nsec = 0 },
    };
    assert(utimensat(AT_FDCWD, path, ts, 0) == 0);
}

// Directory-entry lookup cache: settled dirs (empty, hash-list, and >256-entry Bloom),
// immediate discovery in existing and brand-new subdirs (including 3-segment index.theme
// paths), deletion/truncation/replacement, extension precedence, dangling symlinks,
// and cache teardown via gui2_linux_icon_destroy().
static void case_icon_lookup_cache_invalidation(void) {
    char base[] = "/tmp/sb-iccache-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char home[512], data[512], empty[512], hi[512], p[640], desk[640], out[1024];
    char d48[640], d48_apps[640], d48_cat[640], d128_apps[640], dstock[640], dicons[640], dpix[640];
    snprintf(home, sizeof(home), "%s/home", base);
    snprintf(data, sizeof(data), "%s/share", base);
    snprintf(empty, sizeof(empty), "%s/empty", base);
    snprintf(dicons, sizeof(dicons), "%s/icons", data);
    snprintf(dpix, sizeof(dpix), "%s/pixmaps", empty);
    snprintf(hi, sizeof(hi), "%s/hicolor", dicons);
    snprintf(d48, sizeof(d48), "%s/48x48", hi);
    snprintf(d48_apps, sizeof(d48_apps), "%s/48x48/apps", hi);
    snprintf(d48_cat, sizeof(d48_cat), "%s/48x48/categories", hi);
    snprintf(d128_apps, sizeof(d128_apps), "%s/128x128/apps", hi);
    snprintf(dstock, sizeof(dstock), "%s/48x48/stock/code", hi);

    snprintf(p, sizeof(p), "%s/.config/gtk-3.0", home);
    assert(os_lin_mkdir_p_0700(p) && os_lin_mkdir_p_0700(dpix));
    snprintf(p, sizeof(p), "%s/.config/gtk-3.0/settings.ini", home);
    write_file(p, "[Settings]\ngtk-icon-theme-name=hicolor\n");

    assert(os_lin_mkdir_p_0700(d48_apps) && os_lin_mkdir_p_0700(d48_cat));
    snprintf(p, sizeof(p), "%s/index.theme", hi);
    write_file(p,
        "[Icon Theme]\nName=Hicolor\n"
        "Directories=48x48/apps,48x48/categories,48x48/stock/code,64x64/missing\n"
        "[48x48/apps]\nSize=48\nType=Fixed\n"
        "[48x48/categories]\nSize=48\nType=Fixed\n"
        "[48x48/stock/code]\nSize=48\nType=Fixed\n"
        "[64x64/missing]\nSize=64\nType=Fixed\n");

    char svg48[700], png48[700], xpm48[700], png128[700], cat_png[700], stock_png[700];
    char link_png[700], link_tgt[700], pix_png[700];
    snprintf(svg48, sizeof(svg48), "%s/sb-app.svg", d48_apps);
    snprintf(png48, sizeof(png48), "%s/sb-app.png", d48_apps);
    snprintf(xpm48, sizeof(xpm48), "%s/sb-app.xpm", d48_apps);
    snprintf(png128, sizeof(png128), "%s/sb-app.png", d128_apps);
    snprintf(cat_png, sizeof(cat_png), "%s/sb-cat.png", d48_cat);
    snprintf(stock_png, sizeof(stock_png), "%s/sb-stock.png", dstock);
    snprintf(link_png, sizeof(link_png), "%s/sb-link.png", d48_apps);
    snprintf(link_tgt, sizeof(link_tgt), "%s/target.png", base);
    snprintf(pix_png, sizeof(pix_png), "%s/sb-pix.png", dpix);

    write_file(svg48, "<svg/>");
    write_stub_xpm(xpm48);
    assert(symlink(link_tgt, link_png) == 0); // dangling initially

    // Backdate all directories past the 2 s settle window so snapshots are cached.
    backdate_mtime(d48_apps, 60);
    backdate_mtime(d48_cat, 60);
    backdate_mtime(d48, 60);
    backdate_mtime(hi, 60);
    backdate_mtime(dicons, 60);
    backdate_mtime(dpix, 60);

    set_or_unset("HOME", home);
    set_or_unset("XDG_CONFIG_HOME", NULL);
    set_or_unset("XDG_DATA_HOME", data);
    set_or_unset("XDG_DATA_DIRS", empty);

    snprintf(desk, sizeof(desk), "%s/probe.desktop", base);

    // Warm cache with misses and hits (svg beats xpm; dangling symlink misses).
    write_desktop_icon(desk, "sb-cat");
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));
    write_desktop_icon(desk, "sb-stock");
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));
    write_desktop_icon(desk, "sb-pix");
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));
    write_desktop_icon(desk, "sb-app");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, svg48) == 0);
    write_desktop_icon(desk, "sb-link");
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));

    // Dangling symlink target appears without changing d48_apps mtime -> found immediately.
    write_stub_png(link_tgt);
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, link_png) == 0);
    unlink(link_tgt);
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));

    // New file in previously cached-empty subdir (48x48/categories) and pixmaps.
    write_stub_png(cat_png);
    write_desktop_icon(desk, "sb-cat");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, cat_png) == 0);
    write_stub_png(pix_png);
    write_desktop_icon(desk, "sb-pix");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, pix_png) == 0);

    // Higher-precedence .png added to cached-non-empty 48x48/apps beats .svg.
    write_stub_png(png48);
    write_desktop_icon(desk, "sb-app");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, png48) == 0);

    // Brand-new fixed subdir (128x128/apps) beats 48x48/apps immediately.
    assert(os_lin_mkdir_p_0700(d128_apps));
    write_stub_png(png128);
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, png128) == 0);

    // Brand-new 3-segment index.theme subdir (48x48/stock/code) discovered immediately.
    assert(os_lin_mkdir_p_0700(dstock));
    write_stub_png(stock_png);
    write_desktop_icon(desk, "sb-stock");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, stock_png) == 0);

    // Re-settle, then test truncation (0-byte rejected) and deletion fallback chain.
    backdate_mtime(d128_apps, 60);
    backdate_mtime(d48_apps, 60);
    write_desktop_icon(desk, "sb-app");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, png128) == 0);
    write_file(png128, ""); // 0 bytes: must fall back to 48x48/apps/sb-app.png
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, png48) == 0);
    unlink(png48);
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, svg48) == 0);
    unlink(svg48);
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, xpm48) == 0);
    unlink(xpm48);
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));

    // >256 entries in a settled directory exercises the Bloom filter representation.
    for (int i = 0; i < 300; i++) {
        char bf[700];
        snprintf(bf, sizeof(bf), "%s/sb-bulk-%03d.png", d48_apps, i);
        write_stub_png(bf);
    }
    backdate_mtime(d48_apps, 60);
    char want_bulk[700];
    snprintf(want_bulk, sizeof(want_bulk), "%s/sb-bulk-277.png", d48_apps);
    write_desktop_icon(desk, "sb-bulk-277");
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, want_bulk) == 0);
    write_desktop_icon(desk, "sb-bulk-999");
    assert(!gui2_linux_find_desktop_icon(desk, out, sizeof(out)));
    snprintf(want_bulk, sizeof(want_bulk), "%s/sb-bulk-999.png", d48_apps);
    write_stub_png(want_bulk);
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, want_bulk) == 0);

    // Destroying a Gui2LinuxIcon frees the lookup cache; later lookups still succeed.
    Gui2LinuxIcon *ic = gui2_linux_icon_create();
    assert(ic != NULL);
    gui2_linux_icon_destroy(ic);
    assert(gui2_linux_find_desktop_icon(desk, out, sizeof(out)) && strcmp(out, want_bulk) == 0);

    rm_rf(base);
}

static SbIconDirStatus probe_dir_state(const char *path, const SbIconDirSlot **out_slot) {
    size_t len = strlen(path);
    return sb_icon_dir_state(path, len, sb_icon_name_hash(path, len), out_slot);
}

static bool dir_is_cached(const char *path) {
    size_t len = strlen(path);
    return sb_icon_bucket_find(g_icon_lookup, path, len, sb_icon_name_hash(path, len)) >= 0;
}

// Same-generation eviction guard (slot cap and heap cap), later-generation LRU eviction
// with backward-shift bucket removal, and negative pre-epoch st_mtim.tv_sec handling.
static void case_icon_lookup_cache_eviction_and_mtime(void) {
    struct stat st;
    memset(&st, 0, sizeof(st));
    struct timespec now = { .tv_sec = 1700000000, .tv_nsec = 0 };
    st.st_mtim.tv_sec = -1;
    assert(sb_icon_dir_is_settled(&st, &now));
    st.st_mtim.tv_sec = (sizeof(time_t) >= 8u) ? (time_t)INT64_MIN : (time_t)INT32_MIN;
    assert(sb_icon_dir_is_settled(&st, &now));
    now.tv_sec = (sizeof(time_t) >= 8u) ? (time_t)INT64_MAX : (time_t)INT32_MAX;
    st.st_mtim.tv_sec = -1;
    assert(sb_icon_dir_is_settled(&st, &now));
    now.tv_sec = 0;
    assert(!sb_icon_dir_is_settled(&st, &now));

    char base[] = "/tmp/sb-icevict-XXXXXX";
    assert(mkdtemp(base) != NULL);
    const uint32_t overflow = 32u;
    const uint32_t total = SB_ICON_DIR_SLOTS + overflow;
    char p[128], tail_png[160], out[1024];
    for (uint32_t i = 0; i < total; i++) {
        snprintf(p, sizeof(p), "%s/d%04u", base, i);
        assert(mkdir(p, 0700) == 0);
        if (i == SB_ICON_DIR_SLOTS + 16u) {
            snprintf(tail_png, sizeof(tail_png), "%s/tail.png", p);
            write_stub_png(tail_png);
        }
        backdate_mtime(p, 60);
    }
    backdate_mtime(base, 60);

    // Fill all 1024 slots in one batch; the overflow tail must stay uncached without thrashing.
    sb_icon_lookup_batch_begin();
    sb_icon_lookup_begin();
    assert(g_icon_lookup != NULL && g_icon_lookup->gen == 1u);
    const SbIconDirSlot *slot = NULL;
    for (uint32_t i = 0; i < SB_ICON_DIR_SLOTS; i++) {
        snprintf(p, sizeof(p), "%s/d%04u", base, i);
        assert(probe_dir_state(p, &slot) == SB_ICON_DS_CACHED && slot != NULL);
    }
    assert(g_icon_lookup->used == SB_ICON_DIR_SLOTS);
    for (uint32_t i = SB_ICON_DIR_SLOTS; i < total; i++) {
        snprintf(p, sizeof(p), "%s/d%04u", base, i);
        assert(probe_dir_state(p, &slot) == SB_ICON_DS_UNCACHED && slot == NULL);
    }
    for (uint32_t i = 0; i < SB_ICON_DIR_SLOTS; i++) {
        snprintf(p, sizeof(p), "%s/d%04u", base, i);
        assert(dir_is_cached(p));
    }
    for (uint32_t i = SB_ICON_DIR_SLOTS; i < total; i++) {
        snprintf(p, sizeof(p), "%s/d%04u", base, i);
        assert(!dir_is_cached(p));
    }

    // Overflow tail directories still resolve icons via stat() fallback.
    static const char *const exts[] = { ".png", ".svg", ".xpm", NULL };
    SbIconLookupQuery q;
    sb_icon_query_init(&q, "tail", exts);
    snprintf(p, sizeof(p), "%s/d%04u", base, SB_ICON_DIR_SLOTS + 16u);
    assert(sb_icon_lookup_in_dir(p, &q, NULL, out, sizeof(out)) && strcmp(out, tail_png) == 0);
    char sub[16];
    snprintf(sub, sizeof(sub), "d%04u", SB_ICON_DIR_SLOTS + 16u);
    size_t base_len = strlen(base);
    uint64_t base_fnv = sb_icon_fnv_cont(SB_ICON_FNV_OFFSET, base, base_len);
    assert(sb_icon_lookup_in_subdir(base, base_len, base_fnv, sub, &q, out, sizeof(out)) &&
           strcmp(out, tail_png) == 0);

    // Another begin() inside the same batch keeps the same generation and pinned prefix.
    sb_icon_lookup_begin();
    assert(g_icon_lookup->gen == 1u);
    snprintf(p, sizeof(p), "%s/d%04u", base, SB_ICON_DIR_SLOTS);
    assert(probe_dir_state(p, &slot) == SB_ICON_DS_UNCACHED);
    sb_icon_lookup_batch_end();

    // Next generation: promote d0000, then insert the 32 tail dirs to evict stale d0001..d0032.
    sb_icon_lookup_begin();
    assert(g_icon_lookup->gen == 2u);
    snprintf(p, sizeof(p), "%s/d0000", base);
    assert(probe_dir_state(p, &slot) == SB_ICON_DS_CACHED);
    for (uint32_t i = SB_ICON_DIR_SLOTS; i < total; i++) {
        snprintf(p, sizeof(p), "%s/d%04u", base, i);
        assert(probe_dir_state(p, &slot) == SB_ICON_DS_CACHED && slot != NULL);
    }
    assert(g_icon_lookup->used == SB_ICON_DIR_SLOTS);
    snprintf(p, sizeof(p), "%s/d0000", base);
    assert(dir_is_cached(p));
    for (uint32_t i = 1u; i <= overflow; i++) {
        snprintf(p, sizeof(p), "%s/d%04u", base, i);
        assert(!dir_is_cached(p));
    }
    for (uint32_t i = overflow + 1u; i < total; i++) {
        snprintf(p, sizeof(p), "%s/d%04u", base, i);
        assert(dir_is_cached(p));
    }

    // Defensive check: gen == 0 must not block eviction of checked_gen == 0 slots.
    g_icon_lookup->gen = 0u;
    for (uint32_t i = 0; i < SB_ICON_DIR_SLOTS; i++) g_icon_lookup->slots[i].checked_gen = 0u;
    assert(sb_icon_dir_evict_one(g_icon_lookup, -1));
    sb_icon_lookup_free();

    // Heap cap: 2 KiB Bloom entries evict a stale-gen slot, then fail cleanly without
    // evicting any current-generation Bloom slot (and empty dirs hit the pre-scan cap).
    char bsrc[128];
    snprintf(bsrc, sizeof(bsrc), "%s/bloom_src", base);
    assert(mkdir(bsrc, 0700) == 0);
    for (uint32_t i = 0; i < SB_ICON_DIR_HASH_MAX + 4u; i++) {
        snprintf(tail_png, sizeof(tail_png), "%s/f%03u.png", bsrc, i);
        write_stub_png(tail_png);
    }
    backdate_mtime(bsrc, 60);

    sb_icon_lookup_begin();
    char stale_dir[128];
    snprintf(stale_dir, sizeof(stale_dir), "%s/d0000", base);
    assert(probe_dir_state(stale_dir, &slot) == SB_ICON_DS_CACHED);

    sb_icon_lookup_begin();
    uint32_t cached_bloom = 0u;
    const uint32_t bloom_max = 90u;
    for (uint32_t i = 0; i < bloom_max; i++) {
        snprintf(p, sizeof(p), "%s/b%03u", base, i);
        assert(symlink(bsrc, p) == 0);
        SbIconDirStatus ds = probe_dir_state(p, &slot);
        if (ds == SB_ICON_DS_CACHED) {
            assert(slot != NULL && slot->kind == SB_ICON_DIR_BLOOM);
            cached_bloom++;
        } else {
            assert(ds == SB_ICON_DS_UNCACHED && slot == NULL);
            break;
        }
    }
    assert(cached_bloom > 0u && cached_bloom < bloom_max);
    assert(g_icon_lookup->used < SB_ICON_DIR_SLOTS);
    assert(g_icon_lookup->heap_bytes <= SB_ICON_DIR_HEAP_MAX);
    assert(!dir_is_cached(stale_dir));
    for (uint32_t i = 0; i < cached_bloom; i++) {
        snprintf(p, sizeof(p), "%s/b%03u", base, i);
        assert(dir_is_cached(p));
    }
    snprintf(p, sizeof(p), "%s/b%03u", base, cached_bloom);
    assert(!dir_is_cached(p));

    bool hit_prescan_heap_cap = false;
    for (uint32_t i = 1u; i < SB_ICON_DIR_SLOTS; i++) {
        snprintf(p, sizeof(p), "%s/d%04u", base, i);
        if (probe_dir_state(p, &slot) == SB_ICON_DS_UNCACHED) {
            assert(g_icon_lookup->used < SB_ICON_DIR_SLOTS);
            assert(g_icon_lookup->heap_bytes + strlen(p) + 1u > SB_ICON_DIR_HEAP_MAX);
            hit_prescan_heap_cap = true;
            break;
        }
    }
    assert(hit_prescan_heap_cap);
    for (uint32_t i = 0; i < cached_bloom; i++) {
        snprintf(p, sizeof(p), "%s/b%03u", base, i);
        assert(dir_is_cached(p));
    }

    sb_icon_lookup_free();
    rm_rf(base);
}

static void test_desktop_icon_lookup_fixes(void) {
    char parsed[128];
    assert(sb_icon_parse_gsettings_str("'breeze'\n", parsed, sizeof(parsed)) && strcmp(parsed, "breeze") == 0);
    assert(sb_icon_parse_gsettings_str("  \"Papirus-Dark\" \r\n", parsed, sizeof(parsed)) && strcmp(parsed, "Papirus-Dark") == 0);
    assert(!sb_icon_parse_gsettings_str("''\n", parsed, sizeof(parsed)));
    assert(!sb_icon_parse_gsettings_str("breeze\n", parsed, sizeof(parsed)));
    assert(!sb_icon_parse_gsettings_str("'../escape'\n", parsed, sizeof(parsed)));
    assert(!sb_icon_parse_gsettings_str("'..'\n", parsed, sizeof(parsed)));
    assert(!sb_icon_parse_gsettings_str("'a/b'\n", parsed, sizeof(parsed)));
    assert(!sb_icon_parse_gsettings_str("'a'b'\n", parsed, sizeof(parsed)));

    run_icon_case_in_child(case_icon_theme_gsettings);
    run_icon_case_in_child(case_icon_theme_settings_ini_beats_gsettings);
    run_icon_case_in_child(case_icon_theme_inherits);
    run_icon_case_in_child(case_icon_late_user_dir);
    run_icon_case_in_child(case_icon_xpm_lookup);
    run_icon_case_in_child(case_icon_lookup_cache_invalidation);
    run_icon_case_in_child(case_icon_lookup_cache_eviction_and_mtime);
}
