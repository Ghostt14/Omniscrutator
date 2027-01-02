// Unit tests for Linux system/display helpers (no display required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/sys_linux_test.c \
//     libs/gui2/linux/os_linux_apps.c libs/gui2/linux/os_linux_procs.c \
//     libs/gui2/linux/os_linux_sysmon.c libs/gui2/linux/os_linux_wm.c \
//     libs/gui2/linux/watch_linux_scan.c \
//     $(pkg-config --cflags --libs xcb) -lpthread -lm \
//     -o .build/sys_linux_test && .build/sys_linux_test
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "shell_linux_display_util.h"
#include "watch_linux_internal.h"
#include "shaders_wgsl.h"
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <sys/inotify.h>
#include <sys/socket.h>

// Minimal link stubs for unrelated host modules.
bool     gui2_linux_shell_is_headless(uint64_t host) { (void)host; return true; }
bool     gui2_linux_has_cmd(const char *cmd) { (void)cmd; return false; }
bool     gui2_linux_spawn_detached(char *const argv[]) { (void)argv; return false; }
bool     gui2_linux_find_desktop_icon(const char *p, char *o, uint64_t sz) { (void)p; (void)o; (void)sz; return false; }
void     os_lin_detach_stdio(void) {}
void     os_lin_write_all_fd(int fd, const void *buf, size_t len) { (void)fd; (void)buf; (void)len; }
int      os_lin_move_fd_above_stdio_cloexec(int fd) { return fd; }
bool     os_lin_has_terminal(void) { return false; }
bool     os_lin_spawn_detached_exec(const char *p, char *const argv[], const char *wd, bool term, size_t argc) {
    (void)p; (void)argv; (void)wd; (void)term; (void)argc; return false;
}
bool     os_lin_spawn_detached_exec_scoped(const char *p, char *const argv[], const char *wd, bool term, size_t argc, const char *hint) {
    (void)hint; return os_lin_spawn_detached_exec(p, argv, wd, term, argc);
}
size_t   gui2_linux_run_child(char *const argv[], const Gui2LinuxChildOpts *opts,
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

static void test_shader_bevel_present(void) {
    assert(gui2_shaders_wgsl[sizeof(gui2_shaders_wgsl) - 1u] == '\0');
    assert(strstr(gui2_shaders_wgsl, "fn sdf_continuous(") != NULL);
    assert(strstr(gui2_shaders_wgsl, "if (q.kind == 6u)") != NULL);
}

static void test_x11_panel_placement(void) {
    // Two 1920x1080 monitors side by side; right monitor is vertically offset by +200 and primary.
    OsLinMonitor mons[2] = {
        { .x = 0,    .y = 0,   .w = 1920, .h = 1080, .primary = false },
        { .x = 1920, .y = 200, .w = 1920, .h = 1080, .primary = true  },
    };
    int16_t x = 0, y = 0;

    // Pointer on left monitor -> centered on left, never straddling x=1920.
    os_lin_x11_pick_panel_pos(mons, 2, 3840, 1280, true, 100, 100, true, 2500, 500, 750, 460, &x, &y);
    assert(x == (1920 - 750) / 2);
    assert(y == (1080 - 460) / 3);

    // Pointer on right monitor -> centered on right with +200 vertical offset.
    os_lin_x11_pick_panel_pos(mons, 2, 3840, 1280, true, 2200, 400, false, 0, 0, 750, 460, &x, &y);
    assert(x == 1920 + (1920 - 750) / 2);
    assert(y == 200 + (1080 - 460) / 3);

    // Pointer in dead corner outside both monitors -> falls back to active window's monitor.
    os_lin_x11_pick_panel_pos(mons, 2, 3840, 1280, true, 2200, 50, true, 400, 400, 750, 460, &x, &y);
    assert(x == (1920 - 750) / 2);
    assert(y == (1080 - 460) / 3);

    // Neither pointer nor active window -> falls back to primary (index 1).
    os_lin_x11_pick_panel_pos(mons, 2, 3840, 1280, false, 0, 0, false, 0, 0, 750, 460, &x, &y);
    assert(x == 1920 + (1920 - 750) / 2);
    assert(y == 200 + (1080 - 460) / 3);

    // No primary -> falls back to mons[0].
    mons[1].primary = false;
    os_lin_x11_pick_panel_pos(mons, 2, 3840, 1280, false, 0, 0, false, 0, 0, 750, 460, &x, &y);
    assert(x == (1920 - 750) / 2);
    assert(y == (1080 - 460) / 3);

    // No RandR monitors -> falls back to root dimensions.
    os_lin_x11_pick_panel_pos(NULL, 0, 1920, 1080, false, 0, 0, false, 0, 0, 750, 460, &x, &y);
    assert(x == (1920 - 750) / 2);
    assert(y == (1080 - 460) / 3);

    // Panel larger than monitor -> anchored at monitor origin.
    OsLinMonitor small = { .x = 300, .y = 100, .w = 640, .h = 400, .primary = true };
    os_lin_x11_pick_panel_pos(&small, 1, 940, 500, false, 0, 0, false, 0, 0, 750, 460, &x, &y);
    assert(x == 300 && y == 100);
}

static void test_exec_basename_and_guards(void) {
    char out[128];
    os_lin_exec_line_basename("/usr/bin/kitty %u", out, sizeof(out));
    assert(strcmp(out, "kitty") == 0);

    os_lin_exec_line_basename("env -i -u FOO MOZ_ENABLE_WAYLAND=1 /usr/lib/firefox/firefox %u", out, sizeof(out));
    assert(strcmp(out, "firefox") == 0);

    os_lin_exec_line_basename("/usr/bin/env --unset=BAR -- /opt/app/my-app", out, sizeof(out));
    assert(strcmp(out, "my-app") == 0);

    os_lin_exec_line_basename("env -S 'FOO=1 bar'", out, sizeof(out));
    assert(out[0] == '\0');

    assert(os_lin_is_generic_bin(""));
    assert(os_lin_is_generic_bin("bash"));
    assert(os_lin_is_generic_bin("sh"));
    assert(os_lin_is_generic_bin("python3"));
    assert(os_lin_is_generic_bin("python3.12"));
    assert(os_lin_is_generic_bin("flatpak"));
    assert(os_lin_is_generic_bin("snap"));
    assert(os_lin_is_generic_bin("switchblade"));
    assert(os_lin_is_generic_bin("switchblade-dev"));
    assert(!os_lin_is_generic_bin("kitty"));
    assert(!os_lin_is_generic_bin("firefox"));

    // Lifecycle & kill guards never touch PID 0, PID 1, self, or generic shells/interpreters.
    assert(switchblade_mac_kill_process(0, 0, 0) == 0u);
    assert(switchblade_mac_kill_process(0, 1, 1) == 0u);
    assert(switchblade_mac_kill_process(0, (uint64_t)getpid(), 1) == 0u);
    assert(switchblade_mac_app_lifecycle((const uint8_t *)"switchblade", 11, SWITCHBLADE_APP_OP_QUIT) == 0);
    assert(switchblade_mac_app_lifecycle((const uint8_t *)"bash", 4, SWITCHBLADE_APP_OP_FORCE_QUIT) == 0);
    assert(switchblade_mac_app_lifecycle((const uint8_t *)"python3", 7, SWITCHBLADE_APP_OP_QUIT) == 0);

    // #116: Transparent wrapper unwrapping, Flatpak/Snap target extraction, and fail-closed wrappers.
    OsLinAppTarget t;
    os_lin_parse_exec_target("env BAMF_DESKTOP_FILE_HINT=/a.desktop /usr/bin/foo %U", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_BIN && strcmp(t.value, "foo") == 0);

    os_lin_parse_exec_target("nohup nice -n 5 setsid -f /usr/bin/bar", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_BIN && strcmp(t.value, "bar") == 0);

    os_lin_parse_exec_target("systemd-run --user --scope --unit=app-x -- /usr/bin/baz", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_BIN && strcmp(t.value, "baz") == 0);

    os_lin_parse_exec_target("dbus-launch --exit-with-session /usr/bin/qux", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_BIN && strcmp(t.value, "qux") == 0);

    os_lin_parse_exec_target(
        "/usr/bin/flatpak run --branch=stable --arch=x86_64 --command=firefox --file-forwarding org.mozilla.firefox @@u %u @@",
        "firefox", &t);
    assert(t.kind == OS_LIN_TARGET_FLATPAK && strcmp(t.value, "org.mozilla.firefox") == 0);
    assert(t.is_sandbox_wrapper && t.wm_class[0] == '\0');

    os_lin_parse_exec_target("flatpak run --unknown-flag org.mozilla.firefox", "firefox", &t);
    assert(t.kind == OS_LIN_TARGET_NONE && t.is_sandbox_wrapper && t.wm_class[0] == '\0');

    os_lin_parse_exec_target("flatpak list", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_NONE && t.is_sandbox_wrapper);

    os_lin_parse_exec_target("snap run --debug-log code.url-handler %U", "Code", &t);
    assert(t.kind == OS_LIN_TARGET_SNAP && strcmp(t.value, "code") == 0 && t.wm_class[0] == '\0');

    os_lin_parse_exec_target("env BAMF_DESKTOP_FILE_HINT=/x.desktop /snap/bin/firefox %u", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_SNAP && strcmp(t.value, "firefox") == 0);

    os_lin_parse_exec_target("snap run --shell firefox", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_NONE && t.is_sandbox_wrapper);

    const char *const bad_execs[] = {
        "sh -c \"echo hi\"", "bash /opt/x.sh", "zsh -c true", "dash /opt/x",
        "python3 /opt/x.py", "node app.js", "electron /opt/app", "electron32 /opt/app",
        "bwrap --ro-bind / / /bin/true", "gtk-launch foo", "flatpak", "snap",
        "nohup", "nice", "setsid", "systemd-run", "dbus-launch",
        "flatpak run --unknown org.mozilla.firefox", "snap run --shell firefox",
    };
    for (size_t i = 0; i < sizeof(bad_execs) / sizeof(bad_execs[0]); i++) {
        os_lin_parse_exec_target(bad_execs[i], NULL, &t);
        assert(t.kind == OS_LIN_TARGET_NONE);
        assert(switchblade_mac_app_lifecycle((const uint8_t *)bad_execs[i], strlen(bad_execs[i]),
                                             SWITCHBLADE_APP_OP_QUIT) == 0);
    }
}

static void write_bytes(const char *path, const void *data, size_t len) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(data, 1, len, f) == len);
    assert(fclose(f) == 0);
}

static void test_flatpak_and_snap_isolation(void) {
    char base[] = "/tmp/sb-sys-sbx-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char proc_root[512], apps[512], p[1024];
    snprintf(proc_root, sizeof(proc_root), "%s/proc", base);
    snprintf(apps, sizeof(apps), "%s/apps", base);
    assert(mkdir(proc_root, 0700) == 0);
    assert(mkdir(apps, 0700) == 0);

    // 201: Flatpak via systemd cgroup.
    snprintf(p, sizeof(p), "%s/201", proc_root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/201/exe", proc_root); assert(symlink("/usr/bin/bwrap", p) == 0);
    snprintf(p, sizeof(p), "%s/201/comm", proc_root); write_file(p, "bwrap\n");
    snprintf(p, sizeof(p), "%s/201/cgroup", proc_root);
    write_file(p, "0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-flatpak-org.mozilla.firefox-12345.scope\n");

    // 202: Flatpak via root/.flatpak-info.
    snprintf(p, sizeof(p), "%s/202", proc_root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/202/exe", proc_root); assert(symlink("/app/bin/gnome-text-editor", p) == 0);
    snprintf(p, sizeof(p), "%s/202/root", proc_root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/202/root/.flatpak-info", proc_root);
    write_file(p, "[Application]\nname=org.gnome.TextEditor\nruntime=org.gnome.Platform\n");

    // 203: Flatpak via /proc/<pid>/cmdline.
    snprintf(p, sizeof(p), "%s/203", proc_root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/203/exe", proc_root); assert(symlink("/usr/bin/flatpak", p) == 0);
    snprintf(p, sizeof(p), "%s/203/comm", proc_root); write_file(p, "flatpak\n");
    static const char fp_cmd[] = "/usr/bin/flatpak\0run\0--branch=stable\0io.github.FooApp\0";
    snprintf(p, sizeof(p), "%s/203/cmdline", proc_root); write_bytes(p, fp_cmd, sizeof(fp_cmd) - 1u);

    // 204: Snap via /snap/<pkg>/... exe path.
    snprintf(p, sizeof(p), "%s/204", proc_root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/204/exe", proc_root); assert(symlink("/snap/firefox/4321/usr/lib/firefox/firefox", p) == 0);

    // 205: Snap via systemd cgroup.
    snprintf(p, sizeof(p), "%s/205", proc_root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/205/comm", proc_root); write_file(p, "slack\n");
    snprintf(p, sizeof(p), "%s/205/cgroup", proc_root);
    write_file(p, "0::/user.slice/user-1000.slice/user@1000.service/app.slice/snap.slack.slack-uuid.scope\n");

    // 206: Snap via /proc/<pid>/cmdline.
    snprintf(p, sizeof(p), "%s/206", proc_root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/206/exe", proc_root); assert(symlink("/usr/bin/snap", p) == 0);
    static const char sn_cmd[] = "/usr/bin/snap\0run\0vlc\0";
    snprintf(p, sizeof(p), "%s/206/cmdline", proc_root); write_bytes(p, sn_cmd, sizeof(sn_cmd) - 1u);

    // Verify exact per-app isolation: each target matches only its own process.
    OsLinProcName procs[16];
    size_t np = os_lin_collect_running_procs(proc_root, geteuid(), 9999, procs, 16);
    assert(np == 6u);

    OsLinAppTarget t_ff, t_kate, t_snap_ff, t_snap_gimp;
    os_lin_parse_exec_target("flatpak run org.mozilla.firefox", "firefox", &t_ff);
    os_lin_parse_exec_target("flatpak run org.kde.kate", "kate", &t_kate);
    os_lin_parse_exec_target("/snap/bin/firefox", "firefox", &t_snap_ff);
    os_lin_parse_exec_target("snap run gimp", "gimp", &t_snap_gimp);

    int ff_hits = 0, kate_hits = 0, sff_hits = 0, gimp_hits = 0;
    for (size_t i = 0; i < np; i++) {
        if (os_lin_proc_matches_app(&procs[i], &t_ff)) ff_hits++;
        if (os_lin_proc_matches_app(&procs[i], &t_kate)) kate_hits++;
        if (os_lin_proc_matches_app(&procs[i], &t_snap_ff)) sff_hits++;
        if (os_lin_proc_matches_app(&procs[i], &t_snap_gimp)) gimp_hits++;
    }
    assert(ff_hits == 1 && kate_hits == 0 && sff_hits == 1 && gimp_hits == 0);

    // Also verify os_lin_running_apps_from reports the 6 running sandboxed apps and not kate/gimp.
    snprintf(p, sizeof(p), "%s/org.mozilla.firefox.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=FF\nExec=flatpak run org.mozilla.firefox %U\n");
    snprintf(p, sizeof(p), "%s/org.gnome.TextEditor.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=TE\nExec=flatpak run org.gnome.TextEditor\n");
    snprintf(p, sizeof(p), "%s/io.github.FooApp.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Foo\nExec=flatpak run io.github.FooApp\n");
    snprintf(p, sizeof(p), "%s/org.kde.kate.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Kate\nExec=flatpak run org.kde.kate\n");
    snprintf(p, sizeof(p), "%s/firefox_firefox.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=SnapFF\nExec=/snap/bin/firefox %u\n");
    snprintf(p, sizeof(p), "%s/slack_slack.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Slack\nExec=snap run slack\n");
    snprintf(p, sizeof(p), "%s/vlc_vlc.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=VLC\nExec=snap run vlc\n");
    snprintf(p, sizeof(p), "%s/gimp_gimp.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=GIMP\nExec=snap run gimp\n");

    Gui2LinuxAppDir dir;
    snprintf(dir.dir, sizeof(dir.dir), "%s", apps); dir.prio = 1;
    uint8_t buf[8192] = { 0 };
    uint64_t n = os_lin_running_apps_from(proc_root, &dir, 1, geteuid(), 9999, buf, sizeof(buf));
    buf[n] = 0;
    const char *s = (const char *)buf;
    assert(strstr(s, "\torg.mozilla.firefox\n") != NULL);
    assert(strstr(s, "\torg.gnome.TextEditor\n") != NULL);
    assert(strstr(s, "\tio.github.FooApp\n") != NULL);
    assert(strstr(s, "\torg.kde.kate\n") == NULL);
    assert(strstr(s, "\tfirefox_firefox\n") != NULL);
    assert(strstr(s, "\tslack_slack\n") != NULL);
    assert(strstr(s, "\tvlc_vlc\n") != NULL);
    assert(strstr(s, "\tgimp_gimp\n") == NULL);

    rm_rf(base);
}

static void make_fake_proc(const char *proc_root, const char *pid, const char *exe_target, const char *comm) {
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s", proc_root, pid);
    assert(mkdir(p, 0700) == 0);
    if (exe_target) {
        char ep[1024];
        snprintf(ep, sizeof(ep), "%s/exe", p);
        assert(symlink(exe_target, ep) == 0);
    }
    if (comm) {
        char cp[1024];
        snprintf(cp, sizeof(cp), "%s/comm", p);
        write_file(cp, comm);
    }
}

static void test_running_apps_detection(void) {
    char base[] = "/tmp/sb-sys-run-XXXXXX";
    assert(mkdtemp(base) != NULL);

    char proc_root[512], user_apps[512], sys_apps[512], p[1024];
    snprintf(proc_root, sizeof(proc_root), "%s/proc", base);
    snprintf(user_apps, sizeof(user_apps), "%s/user", base);
    snprintf(sys_apps, sizeof(sys_apps), "%s/sys", base);
    assert(mkdir(proc_root, 0700) == 0);
    assert(mkdir(user_apps, 0700) == 0);
    assert(mkdir(sys_apps, 0700) == 0);

    // PID 1 and self_pid (999) must be ignored.
    make_fake_proc(proc_root, "1", "/usr/bin/initapp", "initapp\n");
    make_fake_proc(proc_root, "999", "/usr/bin/selfapp", "selfapp\n");
    // Updated-while-running binary with " (deleted)" suffix.
    make_fake_proc(proc_root, "101", "/usr/bin/kitty (deleted)", "kitty\n");
    // Long binary with 15-byte truncated comm confirmed via /proc/<pid>/cmdline.
    make_fake_proc(proc_root, "102", NULL, "very-long-app-n\n");
    static const char long_cmd[] = "/usr/bin/very-long-app-name\0";
    snprintf(p, sizeof(p), "%s/102/cmdline", proc_root);
    write_bytes(p, long_cmd, sizeof(long_cmd) - 1u);
    // Long binary with 15-byte truncated comm and NO cmdline must fail closed.
    make_fake_proc(proc_root, "107", NULL, "unconfirmed-15-\n");
    // Wrapper-launched app matched via StartupWMClass (case-insensitive).
    make_fake_proc(proc_root, "103", "/opt/foo/myeditor", "myeditor\n");
    // Generic shell running; must not match a bash-only .desktop entry.
    make_fake_proc(proc_root, "104", "/usr/bin/bash", "bash\n");
    // Switchblade itself must never be reported.
    make_fake_proc(proc_root, "105", "/usr/bin/switchblade", "switchblade\n");
    // Masked app in sys_apps overridden by Hidden=true in user_apps.
    make_fake_proc(proc_root, "106", "/usr/bin/maskedapp", "maskedapp\n");

    snprintf(p, sizeof(p), "%s/kitty.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Kitty\nExec=env FOO=1 /usr/bin/kitty\n");
    snprintf(p, sizeof(p), "%s/long.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Long\nExec=/usr/bin/very-long-app-name\n");
    snprintf(p, sizeof(p), "%s/editor.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Editor\nExec=/bin/sh -c run\nStartupWMClass=MyEditor\n");
    snprintf(p, sizeof(p), "%s/shelltool.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=ShellTool\nExec=/usr/bin/bash -c true\n");
    snprintf(p, sizeof(p), "%s/initapp.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Init\nExec=/usr/bin/initapp\n");
    snprintf(p, sizeof(p), "%s/selfapp.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Self\nExec=/usr/bin/selfapp\n");
    snprintf(p, sizeof(p), "%s/switchblade.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Switchblade\nExec=/usr/bin/switchblade\n");
    snprintf(p, sizeof(p), "%s/masked.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Masked\nExec=/usr/bin/maskedapp\n");
    snprintf(p, sizeof(p), "%s/masked.desktop", user_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Masked\nExec=/usr/bin/maskedapp\nHidden=true\n");
    snprintf(p, sizeof(p), "%s/unconfirmed.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Unconfirmed\nExec=/usr/bin/unconfirmed-15-app\n");
    snprintf(p, sizeof(p), "%s/stopped.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Stopped\nExec=/usr/bin/notrunning\n");

    Gui2LinuxAppDir dirs[2];
    snprintf(dirs[0].dir, sizeof(dirs[0].dir), "%s", user_apps); dirs[0].prio = 3;
    snprintf(dirs[1].dir, sizeof(dirs[1].dir), "%s", sys_apps);  dirs[1].prio = 1;

    uint8_t buf[8192] = { 0 };
    uint64_t n = os_lin_running_apps_from(proc_root, dirs, 2, geteuid(), 999, buf, sizeof(buf));
    assert(n > 0 && n < sizeof(buf));
    buf[n] = 0;
    const char *s = (const char *)buf;

    assert(strstr(s, "\tkitty\n") != NULL);
    assert(strstr(s, "\tlong\n") != NULL);
    assert(strstr(s, "\teditor\n") != NULL);
    assert(strstr(s, "\tshelltool\n") == NULL);
    assert(strstr(s, "\tinitapp\n") == NULL);
    assert(strstr(s, "\tselfapp\n") == NULL);
    assert(strstr(s, "\tswitchblade\n") == NULL);
    assert(strstr(s, "\tmasked\n") == NULL);
    assert(strstr(s, "\tunconfirmed\n") == NULL);
    assert(strstr(s, "\tstopped\n") == NULL);

    // Non-matching UID yields no running apps.
    assert(os_lin_running_apps_from(proc_root, dirs, 2, geteuid() + 1u, 999, buf, sizeof(buf)) == 0);

    rm_rf(base);
}

static void make_fake_proc_cmd(const char *proc_root, const char *pid, const char *exe_target,
                               const char *comm, const void *cmdline, size_t cmdline_len) {
    make_fake_proc(proc_root, pid, exe_target, comm);
    if (cmdline) {
        char cp[1024];
        snprintf(cp, sizeof(cp), "%s/%s/cmdline", proc_root, pid);
        write_bytes(cp, cmdline, cmdline_len);
    }
}

static bool procs_match_exec(const OsLinProcName *procs, size_t np, const char *exec_line, const char *wm_class) {
    OsLinAppTarget t;
    os_lin_parse_exec_target(exec_line, wm_class, &t);
    return os_lin_any_proc_matches_target(procs, np, &t);
}

static void test_comm_truncation_fails_closed(void) {
    char base[] = "/tmp/sb-sys-comm-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char proc_root[512], p[1024];
    snprintf(proc_root, sizeof(proc_root), "%s/proc", base);
    assert(mkdir(proc_root, 0700) == 0);

    // 301: omarchy-launch-shell running under /bin/bash; omarchy-launch-webapp is NOT running.
    static const char c301[] = "/bin/bash\0/usr/bin/omarchy-launch-shell\0";
    make_fake_proc_cmd(proc_root, "301", "/usr/bin/bash", "omarchy-launch-\n", c301, sizeof(c301) - 1u);

    // 302: direct argv[0] with >15-byte basename (no readable exe).
    static const char c302[] = "/usr/bin/sb-direct-exec-alpha\0--flag\0";
    make_fake_proc_cmd(proc_root, "302", NULL, "sb-direct-exec-\n", c302, sizeof(c302) - 1u);

    // 303: #!/bin/sh script with >15-byte basename.
    static const char c303[] = "/bin/sh\0/usr/bin/sb-shebang-sh-alpha\0arg1\0";
    make_fake_proc_cmd(proc_root, "303", "/usr/bin/dash", "sb-shebang-sh-a\n", c303, sizeof(c303) - 1u);

    // 304 & 305: shell flags (-e, -euo pipefail) before script; also tests dedup keeps both
    // processes when exe_base and 15-byte comm are identical but cmd_base differs.
    static const char c304[] = "/bin/bash\0-e\0/usr/bin/sb-sh-flag-run-alpha\0";
    static const char c305[] = "/bin/bash\0-euo\0pipefail\0/usr/bin/sb-sh-flag-run-beta\0";
    make_fake_proc_cmd(proc_root, "304", "/usr/bin/bash", "sb-sh-flag-run-\n", c304, sizeof(c304) - 1u);
    make_fake_proc_cmd(proc_root, "305", "/usr/bin/bash", "sb-sh-flag-run-\n", c305, sizeof(c305) - 1u);

    // 306: /usr/bin/env with KEY=VAL and -u before bash script.
    static const char c306[] = "/usr/bin/env\0FOO=1\0-u\0BAR\0bash\0/usr/local/bin/sb-env-bash-01-alpha\0";
    make_fake_proc_cmd(proc_root, "306", "/usr/bin/env", "sb-env-bash-01-\n", c306, sizeof(c306) - 1u);

    // 307: python3 -u running a script with >15-byte basename.
    static const char c307[] = "python3\0-u\0/usr/bin/sb-py-script-0-alpha\0";
    make_fake_proc_cmd(proc_root, "307", "/usr/bin/python3.12", "sb-py-script-0-\n", c307, sizeof(c307) - 1u);

    // 308-312: inline-code / module flags must NEVER treat the code string as a script filename.
    static const char c308[] = "bash\0-c\0sb-inline-code-bash\0";
    static const char c309[] = "bash\0-ec\0sb-inline-code-bashec\0";
    static const char c310[] = "node\0-e\0sb-inline-code-node\0";
    static const char c311[] = "perl\0-e\0sb-inline-code-perl\0";
    static const char c312[] = "python3\0-c\0sb-inline-code-pyc\0";
    static const char c313[] = "python3\0-m\0sb-inline-code-pym\0";
    make_fake_proc_cmd(proc_root, "308", "/usr/bin/bash", "sb-inline-code-\n", c308, sizeof(c308) - 1u);
    make_fake_proc_cmd(proc_root, "309", "/usr/bin/bash", "sb-inline-code-\n", c309, sizeof(c309) - 1u);
    make_fake_proc_cmd(proc_root, "310", "/usr/bin/node", "sb-inline-code-\n", c310, sizeof(c310) - 1u);
    make_fake_proc_cmd(proc_root, "311", "/usr/bin/perl", "sb-inline-code-\n", c311, sizeof(c311) - 1u);
    make_fake_proc_cmd(proc_root, "312", "/usr/bin/python3", "sb-inline-code-\n", c312, sizeof(c312) - 1u);
    make_fake_proc_cmd(proc_root, "313", "/usr/bin/python3", "sb-inline-code-\n", c313, sizeof(c313) - 1u);

    // 314: only the first non-option operand is inspected; later args/URLs are ignored.
    static const char c314[] = "/bin/bash\0/usr/bin/other-helper\0https://example.com/sb-second-arg0-app\0";
    make_fake_proc_cmd(proc_root, "314", "/usr/bin/bash", "sb-second-arg0-\n", c314, sizeof(c314) - 1u);

    // 315: exact 15-byte comm backed by 20-byte cmdline (must not match 15-byte name).
    static const char c315[] = "/usr/bin/sb-exact-15char-long\0";
    make_fake_proc_cmd(proc_root, "315", NULL, "sb-exact-15char\n", c315, sizeof(c315) - 1u);

    // 316: exact 15-byte comm backed by exact 15-byte cmdline (must match 15-byte name).
    static const char c316[] = "/usr/bin/sb-exact-15only\0";
    make_fake_proc_cmd(proc_root, "316", NULL, "sb-exact-15only\n", c316, sizeof(c316) - 1u);

    // 317-321: missing, empty, unreadable, mismatched, and case-mismatched cmdline fail closed.
    make_fake_proc_cmd(proc_root, "317", NULL, "sb-missing-cmd-\n", NULL, 0u);
    make_fake_proc_cmd(proc_root, "318", NULL, "sb-empty-cmd-0-\n", "", 0u);
    static const char c319[] = "/usr/bin/sb-unrd-cmd-00-app\0";
    make_fake_proc_cmd(proc_root, "319", NULL, "sb-unrd-cmd-00-\n", c319, sizeof(c319) - 1u);
    snprintf(p, sizeof(p), "%s/319/cmdline", proc_root);
    assert(chmod(p, 0000) == 0);
    static const char c320[] = "/usr/bin/totally-different\0";
    make_fake_proc_cmd(proc_root, "320", NULL, "sb-mism-cmd-00-\n", c320, sizeof(c320) - 1u);
    static const char c321[] = "/usr/bin/SB-CASE-CMD-00-app\0";
    make_fake_proc_cmd(proc_root, "321", NULL, "sb-case-cmd-00-\n", c321, sizeof(c321) - 1u);

    // 322: buffer-truncated argv[0] (4096+ bytes with no NUL inside the first 4096 bytes).
    char big[4200];
    memset(big, 'a', sizeof(big));
    big[0] = '/';
    static const char t1[] = "/sb-trunc-buf-1-app";
    size_t t1_len = sizeof(t1) - 1u;
    memcpy(big + 4096u - t1_len, t1, t1_len);
    memcpy(big + 4096u, "-extra\0", 7u);
    make_fake_proc_cmd(proc_root, "322", NULL, "sb-trunc-buf-1-\n", big, 4096u + 7u);

    // 323: buffer-truncated script operand argv[1] (no NUL inside first 4096 bytes).
    memset(big, 'b', sizeof(big));
    static const char sh0[] = "/bin/sh\0/";
    memcpy(big, sh0, sizeof(sh0) - 1u);
    static const char t2[] = "/sb-trunc-buf-2-app";
    size_t t2_len = sizeof(t2) - 1u;
    memcpy(big + 4096u - t2_len, t2, t2_len);
    make_fake_proc_cmd(proc_root, "323", "/usr/bin/dash", "sb-trunc-buf-2-\n", big, 4096u);

    // 324: complete NUL-terminated argv[0] followed by a huge truncated trailing user arg.
    memset(big, 'x', sizeof(big));
    static const char t3[] = "/usr/bin/sb-trunc-arg-3-app\0";
    memcpy(big, t3, sizeof(t3) - 1u);
    make_fake_proc_cmd(proc_root, "324", NULL, "sb-trunc-arg-3-\n", big, sizeof(big));

    // 325: <15-byte comm (14 bytes) matches exactly without cmdline or exe.
    make_fake_proc_cmd(proc_root, "325", NULL, "sb-short-14chr\n", NULL, 0u);

    // 326: >15-byte native binary matches via exe_base even without cmdline.
    make_fake_proc_cmd(proc_root, "326", "/usr/bin/sb-native-long-alpha", "sb-native-long-\n", NULL, 0u);

    OsLinProcName procs[64];
    size_t np = os_lin_collect_running_procs(proc_root, geteuid(), 9999, procs, 64u);
    assert(np > 0u);

    // Shared 15-byte prefix: shell matches (including case-insensitive WMClass), webapp does not.
    assert(procs_match_exec(procs, np, "/usr/bin/omarchy-launch-shell", NULL));
    assert(!procs_match_exec(procs, np, "/usr/bin/omarchy-launch-webapp", NULL));
    assert(!procs_match_exec(procs, np, "/usr/bin/omarchy-launch-", NULL));
    assert(procs_match_exec(procs, np, "/bin/sh -c run", "Omarchy-Launch-Shell"));
    assert(!procs_match_exec(procs, np, "/bin/sh -c run", "Omarchy-Launch-Webapp"));

    assert(procs_match_exec(procs, np, "/usr/bin/sb-direct-exec-alpha", NULL));
    assert(!procs_match_exec(procs, np, "/usr/bin/sb-direct-exec-beta", NULL));

    assert(procs_match_exec(procs, np, "/usr/bin/sb-shebang-sh-alpha", NULL));
    assert(!procs_match_exec(procs, np, "/usr/bin/sb-shebang-sh-apple", NULL));

    assert(procs_match_exec(procs, np, "/usr/bin/sb-sh-flag-run-alpha", NULL));
    assert(procs_match_exec(procs, np, "/usr/bin/sb-sh-flag-run-beta", NULL));
    assert(!procs_match_exec(procs, np, "/usr/bin/sb-sh-flag-run-gamma", NULL));

    assert(procs_match_exec(procs, np, "/usr/local/bin/sb-env-bash-01-alpha", NULL));
    assert(!procs_match_exec(procs, np, "/usr/local/bin/sb-env-bash-01-beta", NULL));

    assert(procs_match_exec(procs, np, "/usr/bin/sb-py-script-0-alpha", NULL));
    assert(!procs_match_exec(procs, np, "/usr/bin/sb-py-script-0-beta", NULL));

    assert(!procs_match_exec(procs, np, "sb-inline-code-bash", NULL));
    assert(!procs_match_exec(procs, np, "sb-inline-code-bashec", NULL));
    assert(!procs_match_exec(procs, np, "sb-inline-code-node", NULL));
    assert(!procs_match_exec(procs, np, "sb-inline-code-perl", NULL));
    assert(!procs_match_exec(procs, np, "sb-inline-code-pyc", NULL));
    assert(!procs_match_exec(procs, np, "sb-inline-code-pym", NULL));
    assert(!procs_match_exec(procs, np, "sb-second-arg0-app", NULL));

    assert(!procs_match_exec(procs, np, "/usr/bin/sb-exact-15char", NULL));
    assert(procs_match_exec(procs, np, "/usr/bin/sb-exact-15char-long", NULL));
    assert(procs_match_exec(procs, np, "/usr/bin/sb-exact-15only", NULL));
    assert(!procs_match_exec(procs, np, "/usr/bin/sb-exact-15only-x", NULL));

    assert(!procs_match_exec(procs, np, "/usr/bin/sb-missing-cmd-app", NULL));
    assert(!procs_match_exec(procs, np, "/usr/bin/sb-missing-cmd-", NULL));
    assert(!procs_match_exec(procs, np, "/usr/bin/sb-empty-cmd-0-app", NULL));
    if (geteuid() != 0) {
        assert(!procs_match_exec(procs, np, "/usr/bin/sb-unrd-cmd-00-app", NULL));
    }
    assert(!procs_match_exec(procs, np, "/usr/bin/sb-mism-cmd-00-app", NULL));
    assert(!procs_match_exec(procs, np, "/usr/bin/sb-case-cmd-00-app", NULL));

    assert(!procs_match_exec(procs, np, "/usr/bin/sb-trunc-buf-1-app", NULL));
    assert(!procs_match_exec(procs, np, "/usr/bin/sb-trunc-buf-2-app", NULL));
    assert(procs_match_exec(procs, np, "/usr/bin/sb-trunc-arg-3-app", NULL));

    assert(procs_match_exec(procs, np, "/usr/bin/sb-short-14chr", NULL));
    assert(!procs_match_exec(procs, np, "/usr/bin/sb-short-14chr-x", NULL));

    assert(procs_match_exec(procs, np, "/usr/bin/sb-native-long-alpha", NULL));
    assert(!procs_match_exec(procs, np, "/usr/bin/sb-native-long-beta", NULL));

    snprintf(p, sizeof(p), "%s/319/cmdline", proc_root);
    (void)chmod(p, 0600);
    rm_rf(base);
}

static void test_live_quit_shared_comm_prefix(void) {
    char base[] = "/tmp/sb-sys-live-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char alpha[512], beta[512], alpha_desk[512], beta_desk[512], exact_desk[512], body[1024];
    snprintf(alpha, sizeof(alpha), "%s/sb-test-prefix-alpha", base);
    snprintf(beta, sizeof(beta), "%s/sb-test-prefix-beta", base);
    write_file(alpha, "#!/bin/sh\nread _line\n");
    write_file(beta, "#!/bin/sh\nread _line\n");
    assert(chmod(alpha, 0700) == 0);
    assert(chmod(beta, 0700) == 0);

    snprintf(alpha_desk, sizeof(alpha_desk), "%s/alpha.desktop", base);
    snprintf(body, sizeof(body), "[Desktop Entry]\nType=Application\nName=Alpha\nExec=%s\n", alpha);
    write_file(alpha_desk, body);
    snprintf(beta_desk, sizeof(beta_desk), "%s/beta.desktop", base);
    snprintf(body, sizeof(body), "[Desktop Entry]\nType=Application\nName=Beta\nExec=%s\n", beta);
    write_file(beta_desk, body);
    snprintf(exact_desk, sizeof(exact_desk), "%s/exact.desktop", base);
    snprintf(body, sizeof(body), "[Desktop Entry]\nType=Application\nName=Exact\nExec=%s/sb-test-prefix-\n", base);
    write_file(exact_desk, body);

    int pfd[2];
    assert(pipe(pfd) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(pfd[1]);
        if (dup2(pfd[0], STDIN_FILENO) < 0) _exit(127);
        if (pfd[0] != STDIN_FILENO) close(pfd[0]);
        char *argv[] = { alpha, NULL };
        execv(alpha, argv);
        _exit(127);
    }
    close(pfd[0]);

    // Wait until the child has exec'd and Linux has set its 15-byte truncated comm.
    char cpath[128], comm[32];
    snprintf(cpath, sizeof(cpath), "/proc/%d/comm", (int)pid);
    bool ready = false;
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 10000000L };
    for (int step = 0; step < 200; step++) {
        FILE *f = fopen(cpath, "r");
        if (f) {
            comm[0] = 0;
            if (fgets(comm, sizeof(comm), f) && strncmp(comm, "sb-test-prefix-\n", 16) == 0) ready = true;
            fclose(f);
            if (ready) break;
        }
        nanosleep(&ts, NULL);
    }

    int64_t q_beta = -99, fq_beta = -99, q_exact = -99, q_alpha = -99;
    bool alive_after_beta = false, exited_after_alpha = false;
    int st = 0;
    if (ready) {
        q_beta = switchblade_mac_app_lifecycle((const uint8_t *)beta_desk, strlen(beta_desk), SWITCHBLADE_APP_OP_QUIT);
        fq_beta = switchblade_mac_app_lifecycle((const uint8_t *)beta_desk, strlen(beta_desk), SWITCHBLADE_APP_OP_FORCE_QUIT);
        q_exact = switchblade_mac_app_lifecycle((const uint8_t *)exact_desk, strlen(exact_desk), SWITCHBLADE_APP_OP_QUIT);
        alive_after_beta = (waitpid(pid, &st, WNOHANG) == 0 && kill(pid, 0) == 0);
        if (alive_after_beta) {
            q_alpha = switchblade_mac_app_lifecycle((const uint8_t *)alpha_desk, strlen(alpha_desk), SWITCHBLADE_APP_OP_QUIT);
            for (int step = 0; step < 200; step++) {
                pid_t wr = waitpid(pid, &st, WNOHANG);
                if (wr == pid) { exited_after_alpha = true; break; }
                nanosleep(&ts, NULL);
            }
        }
    }

    // Always reap the child before asserting.
    close(pfd[1]);
    if (!exited_after_alpha) {
        (void)kill(pid, SIGKILL);
        (void)os_lin_waitpid_nointr(pid, &st, 0);
    }
    rm_rf(base);

    assert(ready);
    assert(q_beta == 0);
    assert(fq_beta == 0);
    assert(q_exact == 0);
    assert(alive_after_beta);
    assert(q_alpha == 1);
    assert(exited_after_alpha);
}

static void test_proc_net_tcp_and_live_port(void) {
    char base[] = "/tmp/sb-sys-tcp-XXXXXX";
    assert(mkdtemp(base) != NULL);

    char tcp4[512], tcp6[512], fd_dir[512], p[1024];
    snprintf(tcp4, sizeof(tcp4), "%s/tcp", base);
    snprintf(tcp6, sizeof(tcp6), "%s/tcp6", base);
    write_file(tcp4,
        "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n"
        "   0: 0100007F:1F90 00000000:0000 0A 00000000:00000000 00:00000000 00000000  1000        0 5001 1 0\n"
        "   1: 0100007F:0BB8 0100007F:9999 01 00000000:00000000 00:00000000 00000000  1000        0 5002 1 0\n"
        "   2: 00000000:0050 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 0 1 0\n"
        "   3: 0100007F:1000 00000000:0000 0a 00000000:00000000 00:00000000 00000000  1000        0 5003 1 0\n"
        "   4: 0100007F:0050 00000000:0000 0A 00000000:00000000 00:00000000 00000000  1000        0 5004 1 0\n");
    write_file(tcp6,
        "  sl  local_address                         remote_address                        st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n"
        "   0: 00000000000000000000000001000000:C0DE 00000000000000000000000000000000:0000 0A 00000000:00000000 00:00000000 00000000  1000        0 6001 1 0\n"
        "   1: 00000000000000000000000001000000:01BB 00000000000000000000000000000000:0000 06 00000000:00000000 00:00000000 00000000  1000        0 6002 1 0\n");

    OsLinListenSock socks[16];
    size_t n = os_lin_parse_proc_net_tcp(tcp4, socks, 0, 16);
    n = os_lin_parse_proc_net_tcp(tcp6, socks, n, 16);
    assert(n == 4u);
    os_lin_sort_listen_socks(socks, n);

    snprintf(p, sizeof(p), "%s/42", base);
    assert(mkdir(p, 0700) == 0);
    snprintf(fd_dir, sizeof(fd_dir), "%s/42/fd", base);
    assert(mkdir(fd_dir, 0700) == 0);
    snprintf(p, sizeof(p), "%s/3", fd_dir); assert(symlink("socket:[5001]", p) == 0); // 8080
    snprintf(p, sizeof(p), "%s/4", fd_dir); assert(symlink("socket:[5002]", p) == 0); // ESTABLISHED (ignored)
    snprintf(p, sizeof(p), "%s/5", fd_dir); assert(symlink("socket:[6001]", p) == 0); // 49374
    snprintf(p, sizeof(p), "%s/6", fd_dir); assert(symlink("pipe:[9999]", p) == 0);

    // Normal process picks lowest listening port (8080); opencode* prefers 49374.
    assert(os_lin_find_pid_listen_port(base, 42, "node", socks, n) == 8080u);
    assert(os_lin_find_pid_listen_port(base, 42, "opencode-cli", socks, n) == 49374u);

    // Adding port 80 and 4096: node picks 80, opencode picks 4096.
    snprintf(p, sizeof(p), "%s/7", fd_dir); assert(symlink("socket:[5004]", p) == 0); // 80
    snprintf(p, sizeof(p), "%s/8", fd_dir); assert(symlink("socket:[5003]", p) == 0); // 4096
    assert(os_lin_find_pid_listen_port(base, 42, "node", socks, n) == 80u);
    assert(os_lin_find_pid_listen_port(base, 42, "opencode", socks, n) == 4096u);

    // Duplicate fd to an already-seen socket is deduplicated; all unique ports are returned.
    snprintf(p, sizeof(p), "%s/9", fd_dir); assert(symlink("socket:[5004]", p) == 0); // 80 dup
    uint16_t got[8] = { 0 };
    assert(os_lin_find_pid_listen_ports(base, 42, "node", socks, n, got, 8) == 4u);
    assert(got[0] == 80u && got[1] == 4096u && got[2] == 8080u && got[3] == 49374u);
    assert(os_lin_find_pid_listen_ports(base, 42, "opencode", socks, n, got, 8) == 4u);
    assert(got[0] == 4096u && got[1] == 49374u && got[2] == 80u && got[3] == 8080u);

    // Live end-to-end check against /proc/net/tcp with two ephemeral loopback listeners.
    int sfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int sfd2 = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(sfd >= 0 && sfd2 >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(sfd, 1) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(sfd, (struct sockaddr *)&addr, &alen) == 0);
    uint16_t live_port = ntohs(addr.sin_port);
    assert(live_port > 0);

    struct sockaddr_in addr2;
    memset(&addr2, 0, sizeof(addr2));
    addr2.sin_family = AF_INET;
    addr2.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr2.sin_port = 0;
    assert(bind(sfd2, (struct sockaddr *)&addr2, sizeof(addr2)) == 0);
    assert(listen(sfd2, 1) == 0);
    socklen_t alen2 = sizeof(addr2);
    assert(getsockname(sfd2, (struct sockaddr *)&addr2, &alen2) == 0);
    uint16_t live_port2 = ntohs(addr2.sin_port);
    assert(live_port2 > 0 && live_port2 != live_port);
    uint16_t lo = live_port < live_port2 ? live_port : live_port2;
    uint16_t hi = live_port < live_port2 ? live_port2 : live_port;
    char want_ports[32];
    snprintf(want_ports, sizeof(want_ports), "%u,%u", (unsigned)lo, (unsigned)hi);

    size_t cap = 512u * 1024u;
    uint8_t *buf = (uint8_t *)malloc(cap);
    assert(buf != NULL);
    uint64_t wn = switchblade_mac_list_processes(0, buf, cap);
    assert(wn > 0 && wn < cap);
    buf[wn] = 0;

    char prefix[64];
    int plen = snprintf(prefix, sizeof(prefix), "%llu\t", (unsigned long long)getpid());
    bool found_self = false;
    for (char *line = (char *)buf; *line; ) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (strncmp(line, prefix, (size_t)plen) == 0) {
            // pid \t cpu \t mem \t ports \t comm \t exe
            char *t1 = strchr(line, '\t');
            char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
            char *t3 = t2 ? strchr(t2 + 1, '\t') : NULL;
            char *t4 = t3 ? strchr(t3 + 1, '\t') : NULL;
            assert(t3 != NULL && t4 != NULL);
            size_t flen = (size_t)(t4 - (t3 + 1));
            assert(flen == strlen(want_ports) && memcmp(t3 + 1, want_ports, flen) == 0);
            found_self = true;
            break;
        }
        if (!nl) break;
        line = nl + 1;
    }
    assert(found_self);
    free(buf);
    close(sfd);
    close(sfd2);
    rm_rf(base);
}

static bool watch_has_dir(const LinuxWatch *w, const char *dir) {
    for (int i = 0; i < w->app_dir_count; i++) {
        if (strcmp(w->app_dir[i], dir) == 0) return true;
    }
    return false;
}

static void test_app_dirs_and_watcher_parity(void) {
    const char *old_xh = getenv("XDG_DATA_HOME");
    const char *old_xd = getenv("XDG_DATA_DIRS");
    char *save_xh = old_xh ? strdup(old_xh) : NULL;
    char *save_xd = old_xd ? strdup(old_xd) : NULL;

    setenv("XDG_DATA_HOME", "/tmp/sb-xdg-home/", 1);
    setenv("XDG_DATA_DIRS", "/opt/custom/share/:relative/ignored:/usr/share:/opt/custom/share", 1);

    LinuxWatch *w = (LinuxWatch *)calloc(1, sizeof(LinuxWatch));
    assert(w != NULL);
    snprintf(w->home, sizeof(w->home), "%s", "/tmp/sb-fake-home");
    sb_watch_app_dirs_init(w);

    assert(watch_has_dir(w, "/tmp/sb-xdg-home/applications"));
    assert(watch_has_dir(w, "/tmp/sb-xdg-home/flatpak/exports/share/applications"));
    assert(!watch_has_dir(w, "/tmp/sb-fake-home/.local/share/applications"));
    assert(watch_has_dir(w, "/opt/custom/share/applications"));
    assert(!watch_has_dir(w, "relative/ignored/applications"));
    assert(watch_has_dir(w, "/var/lib/flatpak/exports/share/applications"));
    assert(watch_has_dir(w, "/usr/local/share/applications"));
    assert(watch_has_dir(w, "/usr/share/applications"));
    assert(watch_has_dir(w, "/var/lib/snapd/desktop/applications"));

    // No duplicates, and all watch descriptors initialized to -1.
    for (int i = 0; i < w->app_dir_count; i++) {
        for (int j = i + 1; j < w->app_dir_count; j++) {
            assert(strcmp(w->app_dir[i], w->app_dir[j]) != 0);
        }
    }
    for (int k = 0; k < WL_APP_DIRS; k++) {
        assert(w->app_wd[k] == -1 && w->app_anchor_wd[k] == -1);
    }

    // Relative XDG_DATA_HOME is ignored per XDG Base Directory spec.
    setenv("XDG_DATA_HOME", "relative/xdg", 1);
    unsetenv("XDG_DATA_DIRS");
    sb_watch_app_dirs_init(w);
    assert(watch_has_dir(w, "/tmp/sb-fake-home/.local/share/applications"));
    assert(watch_has_dir(w, "/tmp/sb-fake-home/.local/share/flatpak/exports/share/applications"));
    assert(watch_has_dir(w, "/var/lib/snapd/desktop/applications"));

    free(w);
    if (save_xh) { setenv("XDG_DATA_HOME", save_xh, 1); free(save_xh); } else unsetenv("XDG_DATA_HOME");
    if (save_xd) { setenv("XDG_DATA_DIRS", save_xd, 1); free(save_xd); } else unsetenv("XDG_DATA_DIRS");
}

static void test_panel_height_and_wayland_dims(void) {
    assert(sb_sh_clamp_panel_height(0u) == 56u);
    assert(sb_sh_clamp_panel_height(55u) == 56u);
    assert(sb_sh_clamp_panel_height(56u) == 56u);
    assert(sb_sh_clamp_panel_height(240u) == 240u);
    assert(sb_sh_clamp_panel_height(460u) == 460u);
    assert(sb_sh_clamp_panel_height(9999u) == 460u);

    const float ui_scales[] = { 0.75f, 1.0f, 1.15f, 1.25f, 1.33f, 1.5f, 1.6f };
    const uint32_t heights[] = { 56u, 57u, 123u, 460u };
    for (uint32_t bs = 1u; bs <= 4u; bs++) {
        for (size_t ui = 0; ui < sizeof(ui_scales) / sizeof(ui_scales[0]); ui++) {
            float sc = (float)bs * ui_scales[ui];
            for (size_t hi = 0; hi < sizeof(heights) / sizeof(heights[0]); hi++) {
                int32_t lw = 0, lh = 0;
                uint32_t pw = 0, ph = 0;
                sb_sh_wayland_surface_dims(750u, heights[hi], ui_scales[ui], sc, bs, &lw, &lh, &pw, &ph);
                assert(lw >= 16 && lh >= 16);
                assert(pw % bs == 0u && ph % bs == 0u);
                assert(pw == (uint32_t)lw * bs && ph == (uint32_t)lh * bs);
                // Matches sb_wgpu_configure_targets identically.
                float log_sc = sc / (float)bs;
                assert(pw == (uint32_t)fmaxf(1.0f, roundf(750.0f * log_sc)) * bs);
                assert(ph == (uint32_t)fmaxf(1.0f, roundf((float)heights[hi] * log_sc)) * bs);
            }
        }
    }
}

static void test_wayland_scroll_frame(void) {
    SbWlScrollFrame f;
    sb_sh_wl_scroll_reset(&f);
    int32_t dx = 0, dy = 0;
    assert(!sb_sh_wl_scroll_take(&f, &dx, &dy));

    // v8 axis_value120 wins over accompanying axis event (no double-scroll).
    sb_sh_wl_scroll_source(&f, SB_WL_AXIS_SRC_WHEEL);
    sb_sh_wl_scroll_value120(&f, SB_WL_AXIS_VERTICAL, 120);
    sb_sh_wl_scroll_axis(&f, SB_WL_AXIS_VERTICAL, 10.0);
    assert(sb_sh_wl_scroll_take(&f, &dx, &dy));
    assert(dx == 0 && dy == -48 * 16);
    assert(!sb_sh_wl_scroll_take(&f, &dx, &dy));

    // High-res wheel (quarter notch up) + horizontal wheel notch right.
    sb_sh_wl_scroll_source(&f, SB_WL_AXIS_SRC_WHEEL);
    sb_sh_wl_scroll_value120(&f, SB_WL_AXIS_VERTICAL, -30);
    sb_sh_wl_scroll_value120(&f, SB_WL_AXIS_HORIZONTAL, 120);
    assert(sb_sh_wl_scroll_take(&f, &dx, &dy));
    assert(dx == -48 * 16 && dy == 12 * 16);

    // v5-v7 axis_discrete wins over raw axis.
    sb_sh_wl_scroll_source(&f, SB_WL_AXIS_SRC_WHEEL);
    sb_sh_wl_scroll_discrete(&f, SB_WL_AXIS_VERTICAL, -1);
    sb_sh_wl_scroll_axis(&f, SB_WL_AXIS_VERTICAL, -15.0);
    sb_sh_wl_scroll_discrete(&f, SB_WL_AXIS_HORIZONTAL, 2);
    assert(sb_sh_wl_scroll_take(&f, &dx, &dy));
    assert(dx == -96 * 16 && dy == 48 * 16);

    // Wheel source without discrete/value120 scales 10 units -> 48 pt.
    sb_sh_wl_scroll_source(&f, SB_WL_AXIS_SRC_WHEEL);
    sb_sh_wl_scroll_axis(&f, SB_WL_AXIS_VERTICAL, 10.0);
    assert(sb_sh_wl_scroll_take(&f, &dx, &dy));
    assert(dx == 0 && dy == -48 * 16);

    sb_sh_wl_scroll_source(&f, SB_WL_AXIS_SRC_WHEEL_TILT);
    sb_sh_wl_scroll_axis(&f, SB_WL_AXIS_HORIZONTAL, -5.0);
    assert(sb_sh_wl_scroll_take(&f, &dx, &dy));
    assert(dx == 24 * 16 && dy == 0);

    // Smooth touchpad (FINGER) and CONTINUOUS stay 1:1 and coalesce diagonal deltas into one event.
    sb_sh_wl_scroll_source(&f, SB_WL_AXIS_SRC_FINGER);
    sb_sh_wl_scroll_axis(&f, SB_WL_AXIS_VERTICAL, 3.5);
    sb_sh_wl_scroll_axis(&f, SB_WL_AXIS_HORIZONTAL, -12.0);
    assert(sb_sh_wl_scroll_take(&f, &dx, &dy));
    assert(dx == 192 && dy == -56);

    sb_sh_wl_scroll_source(&f, SB_WL_AXIS_SRC_CONTINUOUS);
    sb_sh_wl_scroll_axis(&f, SB_WL_AXIS_VERTICAL, 2.0);
    assert(sb_sh_wl_scroll_take(&f, &dx, &dy));
    assert(dx == 0 && dy == -32);
}

static void test_x11_hidpi_scale(void) {
    // Non-NUL-terminated RESOURCE_MANAGER slice (trailing "Xft.dpi: 384" lies past len).
    const char raw[] =
        "! Xft.dpi: 300\n"
        "# Xft.dpi: 300\n"
        "Xft.dpi2: 300\n"
        "foo.Xft.dpi: 300\n"
        "Xft.dpi:\t144\r\n"
        "  Xft.dpi : 192  \n"
        "Xft.dpi: 9999\n"
        "Xft.dpi: bogus\n"
        "Xft.dpi: 384\n";
    size_t cut = (size_t)(strstr(raw, "Xft.dpi: 384") - raw);
    assert(fabs(sb_sh_x11_parse_xft_dpi(raw, cut) - 192.0) < 0.001);
    assert(sb_sh_x11_parse_xft_dpi("Xft.dpi: 10\n", 12u) == 0.0);
    assert(sb_sh_x11_parse_xft_dpi(NULL, 0u) == 0.0);

    // Physical monitor DPI sanity checks.
    assert(sb_sh_x11_monitor_dpi(3840, 2160, 0, 0) == 0.0);
    assert(sb_sh_x11_monitor_dpi(3840, 2160, 160, 90) == 0.0);
    assert(sb_sh_x11_monitor_dpi(3840, 2160, 1600, 900) == 0.0);
    assert(sb_sh_x11_monitor_dpi(1920, 1080, 500, 100) == 0.0);
    assert(fabs(sb_sh_x11_monitor_dpi(3840, 2160, 597, 336) - 163.3) < 0.5);
    assert(fabs(sb_sh_x11_monitor_dpi(2560, 1440, 597, 336) - 108.9) < 0.5);

    OsLinMonitor mons[3] = {
        { .x = 0, .y = 0, .w = 2560, .h = 1440, .w_mm = 597, .h_mm = 336, .primary = false },
        { .x = 2560, .y = 0, .w = 3840, .h = 2160, .w_mm = 160, .h_mm = 90, .primary = true },
        { .x = 6400, .y = 0, .w = 3840, .h = 2160, .w_mm = 597, .h_mm = 336, .primary = false },
    };
    // SWITCHBLADE_SCALE always wins when numeric; blank/invalid falls through.
    assert(sb_sh_x11_pick_scale("1.5", raw, cut, mons, 3u) == 1.5f);
    assert(sb_sh_x11_pick_scale("9", raw, cut, mons, 3u) == 4.0f);
    assert(sb_sh_x11_pick_scale("0", raw, cut, mons, 3u) == 1.0f);
    assert(sb_sh_x11_pick_scale("   ", raw, cut, mons, 3u) == 2.0f);
    assert(sb_sh_x11_pick_scale("auto", raw, cut, mons, 3u) == 2.0f);

    // Xft.dpi quarter-step scaling and clamping.
    assert(sb_sh_x11_pick_scale(NULL, "Xft.dpi: 96\n", 12u, NULL, 0u) == 1.0f);
    assert(sb_sh_x11_pick_scale(NULL, "Xft.dpi: 120\n", 13u, NULL, 0u) == 1.25f);
    assert(sb_sh_x11_pick_scale(NULL, "Xft.dpi: 144\n", 13u, NULL, 0u) == 1.5f);
    assert(sb_sh_x11_pick_scale(NULL, "Xft.dpi: 500\n", 13u, NULL, 0u) == 4.0f);

    // RandR fallback skips bogus 160x90 primary and uses first sane monitor (109 DPI -> 1x).
    assert(sb_sh_x11_pick_scale(NULL, NULL, 0u, mons, 3u) == 1.0f);
    // When the 27" 4K monitor is primary, pick 2x.
    mons[2].primary = true;
    assert(sb_sh_x11_pick_scale(NULL, NULL, 0u, mons, 3u) == 2.0f);
    assert(sb_sh_x11_pick_scale(NULL, NULL, 0u, NULL, 0u) == 1.0f);
}

static void test_desktop_exec_unescaping_and_fields(void) {
    char pool[1024];
    char *argv[32];

    // #140 minimal repro: Exec=show-args "cost \\$5" "a\\\\b"
    size_t n = os_lin_parse_desktop_exec_argv("show-args \"cost \\\\$5\" \"a\\\\\\\\b\"", pool, sizeof(pool), argv, 32u);
    assert(n == 3u);
    assert(strcmp(argv[0], "show-args") == 0);
    assert(strcmp(argv[1], "cost $5") == 0);
    assert(strcmp(argv[2], "a\\b") == 0);

    // GNU Emacs emacsclient.desktop Exec= line (string-level \\ before Exec-level \" and \$).
    const char *emacs_exec =
        "sh -c \"if [ -n \\\\\"\\\\$*\\\\\" ]; then exec emacsclient --alternate-editor= "
        "--display=\\\\\"\\\\$DISPLAY\\\\\" \\\\\"\\\\$@\\\\\"; else exec emacsclient "
        "--alternate-editor= --create-frame; fi\" placeholder %F";
    n = os_lin_parse_desktop_exec_argv(emacs_exec, pool, sizeof(pool), argv, 32u);
    assert(n == 4u);
    assert(strcmp(argv[0], "sh") == 0);
    assert(strcmp(argv[1], "-c") == 0);
    assert(strcmp(argv[2],
                  "if [ -n \"$*\" ]; then exec emacsclient --alternate-editor= "
                  "--display=\"$DISPLAY\" \"$@\"; else exec emacsclient "
                  "--alternate-editor= --create-frame; fi") == 0);
    assert(strcmp(argv[3], "placeholder") == 0);

    // General string escapes (\s, \n, \t) and escaped backtick, plus explicit empty arg.
    n = os_lin_parse_desktop_exec_argv("\"/opt/My\\sApp/run\" \"l1\\nl2\\t\\\\`x\\\\`\" \"\"", pool, sizeof(pool), argv, 32u);
    assert(n == 3u);
    assert(strcmp(argv[0], "/opt/My App/run") == 0);
    assert(strcmp(argv[1], "l1\nl2\t`x`") == 0);
    assert(strcmp(argv[2], "") == 0);

    // Field codes: %%, %i, %c, %k, dropped %f/%F/%u/%U, and unknown %s preserved.
    n = os_lin_parse_desktop_exec_argv_ex(
        "app %i --title=%c %k 100%% %u %F \"printf '%s'\"",
        "My App", "my-icon", "/usr/share/applications/app.desktop",
        pool, sizeof(pool), argv, 32u);
    assert(n == 7u);
    assert(strcmp(argv[0], "app") == 0);
    assert(strcmp(argv[1], "--icon") == 0);
    assert(strcmp(argv[2], "my-icon") == 0);
    assert(strcmp(argv[3], "--title=My App") == 0);
    assert(strcmp(argv[4], "/usr/share/applications/app.desktop") == 0);
    assert(strcmp(argv[5], "100%") == 0);
    assert(strcmp(argv[6], "printf '%s'") == 0);

    // %i without an Icon key is dropped.
    n = os_lin_parse_desktop_exec_argv_ex("app %i %f", "My App", "", NULL, pool, sizeof(pool), argv, 32u);
    assert(n == 1u && strcmp(argv[0], "app") == 0);
}

static LinuxWatch *make_test_watch(const char *root) {
    LinuxWatch *w = (LinuxWatch *)calloc(1, sizeof(LinuxWatch));
    assert(w != NULL);
    pthread_mutex_init(&w->mu, NULL);
    w->ino_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    assert(w->ino_fd >= 0);
    w->ent_cap = WL_ENT_CAP;
    w->ents = (WatchEnt *)calloc((size_t)w->ent_cap, sizeof(WatchEnt));
    w->wd_map = (int *)malloc((size_t)WL_WD_MAP_CAP * sizeof(int));
    w->pending = (uint8_t *)malloc(WL_PENDING_CAP);
    assert(w->ents && w->wd_map && w->pending);
    for (int i = 0; i < WL_WD_MAP_CAP; i++) w->wd_map[i] = -1;
    for (int i = 0; i < w->ent_cap; i++) { w->ents[i].wd = -1; w->ents[i].app_index = -1; }
    for (int i = 0; i < WL_APP_DIRS; i++) { w->app_wd[i] = -1; w->app_anchor_wd[i] = -1; }
    if (root) assert(sb_watch_set_roots(w, (const uint8_t *)root, (uint64_t)strlen(root)));
    return w;
}

static void free_test_watch(LinuxWatch *w) {
    close(w->ino_fd);
    sb_watch_free_roots(w);
    free(w->ents);
    free(w->wd_map);
    free(w->pending);
    pthread_mutex_destroy(&w->mu);
    free(w);
}

static bool pending_has(const LinuxWatch *w, const char *path) {
    size_t plen = strlen(path);
    size_t off = 0u;
    while (off < w->pending_len) {
        const uint8_t *nl = (const uint8_t *)memchr(w->pending + off, '\n', w->pending_len - off);
        if (!nl) break;
        size_t l = (size_t)(nl - (w->pending + off));
        if (l == plen && memcmp(w->pending + off, path, plen) == 0) return true;
        off += l + 1u;
    }
    return false;
}

static void test_watch_nested_and_renamed_dirs(void) {
    char base[] = "/tmp/sb-watch-test-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char root[512], outside[512], p[1024], p2[1024];
    snprintf(root, sizeof(root), "%s/home", base);
    snprintf(outside, sizeof(outside), "%s/outside", base);
    assert(mkdir(root, 0700) == 0 && mkdir(outside, 0700) == 0);
    snprintf(p, sizeof(p), "%s/oldproj", root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/oldproj/keep.txt", root); write_file(p, "k");
    snprintf(p, sizeof(p), "%s/oldproj/sub", root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/oldproj/sub/deep.txt", root); write_file(p, "d");

    LinuxWatch *w = make_test_watch(root);
    sb_watch_walk_root(w);

    // #141a: mkdir -p tree + file created before events are drained (also skip excluded dir).
    snprintf(p, sizeof(p), "%s/docs", root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/docs/2026", root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/docs/2026/notes", root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/docs/2026/notes/initial.txt", root); write_file(p, "i");
    snprintf(p, sizeof(p), "%s/docs/node_modules", root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/docs/node_modules/skip.js", root); write_file(p, "s");
    sb_watch_read_events(w);
    snprintf(p, sizeof(p), "%s/docs/2026/notes/initial.txt", root); assert(pending_has(w, p));
    snprintf(p, sizeof(p), "%s/docs/node_modules/skip.js", root); assert(!pending_has(w, p));

    // Later create and delete inside the newly arrived nested folder are both observed.
    w->pending_len = 0;
    snprintf(p, sizeof(p), "%s/docs/2026/notes/invoicelater.txt", root);
    write_file(p, "x");
    sb_watch_read_events(w);
    assert(pending_has(w, p));
    w->pending_len = 0;
    assert(unlink(p) == 0);
    sb_watch_read_events(w);
    assert(pending_has(w, p));

    // #141b: rename folder with nested subdir; old path is queued for removal, new tree stays watched.
    w->pending_len = 0;
    snprintf(p, sizeof(p), "%s/oldproj", root);
    snprintf(p2, sizeof(p2), "%s/newproj", root);
    assert(rename(p, p2) == 0);
    sb_watch_read_events(w);
    assert(pending_has(w, p));
    assert(pending_has(w, p2));
    snprintf(p, sizeof(p), "%s/newproj/keep.txt", root); assert(pending_has(w, p));
    snprintf(p, sizeof(p), "%s/newproj/sub/deep.txt", root); assert(pending_has(w, p));

    w->pending_len = 0;
    snprintf(p, sizeof(p), "%s/newproj/afterrename.txt", root); write_file(p, "a");
    snprintf(p2, sizeof(p2), "%s/newproj/sub/afterdeep.txt", root); write_file(p2, "b");
    sb_watch_read_events(w);
    assert(pending_has(w, p));
    assert(pending_has(w, p2));

    // Moving a folder outside the watched root drops its subtree watches cleanly.
    w->pending_len = 0;
    snprintf(p, sizeof(p), "%s/newproj", root);
    snprintf(p2, sizeof(p2), "%s/moved", outside);
    assert(rename(p, p2) == 0);
    sb_watch_read_events(w);
    assert(pending_has(w, p));
    w->pending_len = 0;
    snprintf(p, sizeof(p), "%s/moved/ignored.txt", outside); write_file(p, "z");
    sb_watch_read_events(w);
    assert(w->pending_len == 0u);

    free_test_watch(w);
    rm_rf(base);
}

static void test_desktop_subfolder_scan_and_watch(void) {
    char base[] = "/tmp/sb-apps-sub-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char xh[512], xd[512], ext[512], p[1024], p2[1024];
    snprintf(xh, sizeof(xh), "%s/xh", base);
    snprintf(xd, sizeof(xd), "%s/xd", base);
    snprintf(ext, sizeof(ext), "%s/ext", base);
    assert(mkdir(xh, 0700) == 0 && mkdir(xd, 0700) == 0 && mkdir(ext, 0700) == 0);

    snprintf(p, sizeof(p), "%s/applications", xh); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/applications/wine", xh); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/applications/wine/Programs", xh); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/applications/wine/Programs/subdir.desktop", xh);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Subdirapp\nExec=/bin/true\n");

    // Symlink loop back to applications/ root must be skipped without hanging.
    snprintf(p, sizeof(p), "%s/applications/wine/loop", xh);
    snprintf(p2, sizeof(p2), "%s/applications", xh);
    assert(symlink(p2, p) == 0);

    // Valid symlinked subdirectory is followed.
    snprintf(p, sizeof(p), "%s/linked.desktop", ext);
    write_file(p, "[Desktop Entry]\nType=Application\nName=LinkedSubApp\nExec=/bin/true\n");
    snprintf(p, sizeof(p), "%s/applications/extlink", xh);
    assert(symlink(ext, p) == 0);

    // User-level foo-bar.desktop (Hidden=true) masks system foo/bar.desktop (same desktop-file ID).
    snprintf(p, sizeof(p), "%s/applications/foo-bar.desktop", xh);
    write_file(p, "[Desktop Entry]\nType=Application\nName=MaskedApp\nExec=/bin/true\nHidden=true\n");
    snprintf(p, sizeof(p), "%s/applications", xd); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/applications/foo", xd); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/applications/foo/bar.desktop", xd);
    write_file(p, "[Desktop Entry]\nType=Application\nName=MaskedApp\nExec=/bin/true\n");

    // Depth > OS_LIN_APP_SCAN_MAX_DEPTH (8) is ignored.
    snprintf(p, sizeof(p), "%s/applications", xh);
    for (int d = 1; d <= OS_LIN_APP_SCAN_MAX_DEPTH + 1; d++) {
        size_t l = strlen(p);
        snprintf(p + l, sizeof(p) - l, "/d%d", d);
        assert(mkdir(p, 0700) == 0);
    }
    snprintf(p2, sizeof(p2), "%s/toodeep.desktop", p);
    write_file(p2, "[Desktop Entry]\nType=Application\nName=TooDeepApp\nExec=/bin/true\n");

    const char *old_xh = getenv("XDG_DATA_HOME");
    const char *old_xd = getenv("XDG_DATA_DIRS");
    char *save_xh = old_xh ? strdup(old_xh) : NULL;
    char *save_xd = old_xd ? strdup(old_xd) : NULL;
    setenv("XDG_DATA_HOME", xh, 1);
    setenv("XDG_DATA_DIRS", xd, 1);

    uint8_t *buf = (uint8_t *)calloc(1, 262144u);
    assert(buf != NULL);
    uint64_t n = gui2_linux_scan_apps_buf(buf, 262144u);
    assert(n > 0u && n < 262144u);
    const char *tsv = (const char *)buf;
    assert(strstr(tsv, "\twine-Programs-subdir\tSubdirapp\t") != NULL);
    assert(strstr(tsv, "\textlink-linked\tLinkedSubApp\t") != NULL);
    assert(strstr(tsv, "MaskedApp") == NULL);
    assert(strstr(tsv, "TooDeepApp") == NULL);
    free(buf);

    // Watcher tracks existing and newly created .desktop subdirectories.
    LinuxWatch *w = make_test_watch(NULL);
    snprintf(w->app_dir[0], WL_PATH_CAP, "%s/applications", xh);
    w->app_dir_count = 1;
    sb_watch_app_attach(w, 0);
    assert(w->app_wd[0] >= 0 && w->live_app_sub_watches >= 2);

    snprintf(p, sizeof(p), "%s/applications/wine/Programs/added.desktop", xh);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Added\nExec=/bin/true\n");
    sb_watch_read_events(w);
    assert(w->apps_dirty && w->evict_count >= 1);

    w->apps_dirty = false;
    snprintf(p, sizeof(p), "%s/applications/kde", xh); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/applications/kde/utils", xh); assert(mkdir(p, 0700) == 0);
    sb_watch_read_events(w);
    assert(w->apps_dirty);

    w->apps_dirty = false;
    snprintf(p, sizeof(p), "%s/applications/kde/utils/later.desktop", xh);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Later\nExec=/bin/true\n");
    sb_watch_read_events(w);
    assert(w->apps_dirty);

    free_test_watch(w);
    if (save_xh) { setenv("XDG_DATA_HOME", save_xh, 1); free(save_xh); } else unsetenv("XDG_DATA_HOME");
    if (save_xd) { setenv("XDG_DATA_DIRS", save_xd, 1); free(save_xd); } else unsetenv("XDG_DATA_DIRS");
    rm_rf(base);
}

static void test_watch_multiple_roots(void) {
    char base[] = "/tmp/sb_watch_multi_XXXXXX";
    assert(mkdtemp(base) != NULL);
    char docs[WL_PATH_CAP], pics[WL_PATH_CAP], other[WL_PATH_CAP], missing[WL_PATH_CAP], sub[WL_PATH_CAP];
    snprintf(docs, sizeof(docs), "%s/Documents", base);
    snprintf(pics, sizeof(pics), "%s/Pictures", base);
    snprintf(other, sizeof(other), "%s/Other", base);
    snprintf(missing, sizeof(missing), "%s/Missing", base);
    snprintf(sub, sizeof(sub), "%s/Documents/sub", base);
    assert(mkdir(docs, 0700) == 0);
    assert(mkdir(pics, 0700) == 0);
    assert(mkdir(other, 0700) == 0);
    assert(mkdir(sub, 0700) == 0);

    // NUL-separated roots including an excluded-by-default name (Pictures) and a missing folder.
    uint8_t packed[WL_PATH_CAP * 3];
    size_t plen = 0u;
    const char *list[3] = { docs, missing, pics };
    for (int i = 0; i < 3; i++) {
        if (i > 0) packed[plen++] = 0;
        size_t l = strlen(list[i]);
        memcpy(packed + plen, list[i], l);
        plen += l;
    }

    LinuxWatch *w = make_test_watch(NULL);
    snprintf(w->home, sizeof(w->home), "%s", base);
    assert(sb_watch_set_roots(w, packed, (uint64_t)plen));
    assert(w->root_count == 3);
    sb_watch_walk_root(w);

    char f_doc[WL_PATH_CAP], f_pic[WL_PATH_CAP], f_other[WL_PATH_CAP];
    snprintf(f_doc, sizeof(f_doc), "%s/a.txt", docs);
    snprintf(f_pic, sizeof(f_pic), "%s/b.png", pics);
    snprintf(f_other, sizeof(f_other), "%s/c.txt", other);
    write_file(f_doc, "a");
    write_file(f_pic, "b");
    write_file(f_other, "c");
    sb_watch_read_events(w);
    assert(pending_has(w, f_doc));
    assert(pending_has(w, f_pic));
    assert(!pending_has(w, f_other));
    free_test_watch(w);

    // Top-level roots are reserved before descending into subdirectories when budget is tight.
    LinuxWatch *tight = make_test_watch(NULL);
    assert(sb_watch_set_roots(tight, packed, (uint64_t)plen));
    tight->live_file_watches = WL_MAX_FILE_WATCHES - 2;
    sb_watch_walk_root(tight);
    assert(tight->live_file_watches == WL_MAX_FILE_WATCHES);
    char f_pic2[WL_PATH_CAP], f_sub[WL_PATH_CAP];
    snprintf(f_pic2, sizeof(f_pic2), "%s/d.png", pics);
    snprintf(f_sub, sizeof(f_sub), "%s/e.txt", sub);
    write_file(f_pic2, "d");
    write_file(f_sub, "e");
    sb_watch_read_events(tight);
    assert(pending_has(tight, f_pic2));
    assert(!pending_has(tight, f_sub));
    free_test_watch(tight);

    // Empty custom_root falls back to home.
    LinuxWatch *def = make_test_watch(NULL);
    snprintf(def->home, sizeof(def->home), "%s", base);
    assert(sb_watch_set_roots(def, NULL, 0u));
    assert(def->root_count == 1 && strcmp(def->roots[0], base) == 0);
    free_test_watch(def);

    rm_rf(base);
}

static void test_watch_regular_package_suffix_files(void) {
    char base[] = "/tmp/sb_watch_pkg_XXXXXX";
    assert(mkdtemp(base) != NULL);
    char root[WL_PATH_CAP], stage[WL_PATH_CAP];
    snprintf(root, sizeof(root), "%s/root", base);
    snprintf(stage, sizeof(stage), "%s/stage", base);
    assert(mkdir(root, 0700) == 0);

    LinuxWatch *w = make_test_watch(root);
    sb_watch_walk_root(w);

    static const char *const keep_names[] = {
        "backup.bundle", "backup.BUNDLE", "installer.pkg", "main.framework", "notes.txt",
    };
    char keep_paths[5][WL_PATH_CAP];
    for (size_t i = 0; i < 5u; i++) {
        snprintf(keep_paths[i], sizeof(keep_paths[i]), "%s/%s", root, keep_names[i]);
        write_file(keep_paths[i], "x");
    }

    char app_file[WL_PATH_CAP], fw_dir[WL_PATH_CAP], fw_inner[WL_PATH_CAP];
    char b_dir[WL_PATH_CAP], p_dir[WL_PATH_CAP];
    snprintf(app_file, sizeof(app_file), "%s/Foo.app", root);
    snprintf(fw_dir, sizeof(fw_dir), "%s/Kit.framework", root);
    snprintf(fw_inner, sizeof(fw_inner), "%s/Kit.framework/inside.txt", root);
    snprintf(b_dir, sizeof(b_dir), "%s/dir.bundle", root);
    snprintf(p_dir, sizeof(p_dir), "%s/dir.pkg", root);
    write_file(app_file, "x");
    assert(mkdir(fw_dir, 0700) == 0);
    write_file(fw_inner, "x");
    assert(mkdir(b_dir, 0700) == 0);
    assert(mkdir(p_dir, 0700) == 0);

    sb_watch_read_events(w);
    for (size_t i = 0; i < 5u; i++) assert(pending_has(w, keep_paths[i]));
    assert(!pending_has(w, app_file));
    assert(pending_has(w, fw_dir));
    assert(!pending_has(w, fw_inner));
    assert(pending_has(w, b_dir));
    assert(pending_has(w, p_dir));

    // Deletions of those regular files and package directories are queued too, while files inside
    // a package directory are never watched or queued.
    w->pending_len = 0;
    w->files_dirty = false;
    for (size_t i = 0; i < 5u; i++) assert(unlink(keep_paths[i]) == 0);
    assert(unlink(fw_inner) == 0);
    assert(rmdir(fw_dir) == 0);
    assert(rmdir(b_dir) == 0);
    assert(rmdir(p_dir) == 0);
    sb_watch_read_events(w);
    for (size_t i = 0; i < 5u; i++) assert(pending_has(w, keep_paths[i]));
    assert(pending_has(w, fw_dir));
    assert(!pending_has(w, fw_inner));
    assert(pending_has(w, b_dir));
    assert(pending_has(w, p_dir));

    // Moved-in directory (watch_and_queue_tree) queues package directories as leaves without
    // descending into them, and still skips .app entries.
    w->pending_len = 0;
    w->files_dirty = false;
    assert(mkdir(stage, 0700) == 0);
    char s_b[WL_PATH_CAP], s_p[WL_PATH_CAP], s_app[WL_PATH_CAP], s_fw[WL_PATH_CAP], s_fwi[WL_PATH_CAP];
    snprintf(s_b, sizeof(s_b), "%s/nested.bundle", stage);
    snprintf(s_p, sizeof(s_p), "%s/nested.pkg", stage);
    snprintf(s_app, sizeof(s_app), "%s/Nested.app", stage);
    snprintf(s_fw, sizeof(s_fw), "%s/Sub.framework", stage);
    snprintf(s_fwi, sizeof(s_fwi), "%s/Sub.framework/secret.txt", stage);
    write_file(s_b, "x");
    write_file(s_p, "x");
    write_file(s_app, "x");
    assert(mkdir(s_fw, 0700) == 0);
    write_file(s_fwi, "x");

    char moved[WL_PATH_CAP], m_b[WL_PATH_CAP], m_p[WL_PATH_CAP], m_app[WL_PATH_CAP], m_fw[WL_PATH_CAP], m_fwi[WL_PATH_CAP];
    snprintf(moved, sizeof(moved), "%s/moved", root);
    snprintf(m_b, sizeof(m_b), "%s/nested.bundle", moved);
    snprintf(m_p, sizeof(m_p), "%s/nested.pkg", moved);
    snprintf(m_app, sizeof(m_app), "%s/Nested.app", moved);
    snprintf(m_fw, sizeof(m_fw), "%s/Sub.framework", moved);
    snprintf(m_fwi, sizeof(m_fwi), "%s/Sub.framework/secret.txt", moved);
    assert(rename(stage, moved) == 0);
    sb_watch_read_events(w);
    assert(pending_has(w, m_b));
    assert(pending_has(w, m_p));
    assert(!pending_has(w, m_app));
    assert(pending_has(w, m_fw));
    assert(!pending_has(w, m_fwi));

    free_test_watch(w);
    rm_rf(base);
}

int main(void) {
    test_shader_bevel_present();
    test_x11_panel_placement();
    test_exec_basename_and_guards();
    test_flatpak_and_snap_isolation();
    test_running_apps_detection();
    test_comm_truncation_fails_closed();
    test_live_quit_shared_comm_prefix();
    test_proc_net_tcp_and_live_port();
    test_app_dirs_and_watcher_parity();
    test_panel_height_and_wayland_dims();
    test_wayland_scroll_frame();
    test_x11_hidpi_scale();
    test_desktop_exec_unescaping_and_fields();
    test_watch_nested_and_renamed_dirs();
    test_watch_multiple_roots();
    test_watch_regular_package_suffix_files();
    test_desktop_subfolder_scan_and_watch();
    printf("sys_linux_test: ok\n");
    return 0;
}
