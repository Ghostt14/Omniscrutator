// Focused regression tests for Linux symlinked applications/ watching (#805),
// System Monitor bridge/VLAN deduplication (#816), Google Chrome and LibreOffice
// running-app detection (#817), and Chromium web-app lifecycle isolation (#818).
// No display required:
//   clang-23 -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/procs_net_linux_test.c \
//     libs/gui2/linux/os_linux_apps.c \
//     libs/gui2/linux/os_linux_procs.c \
//     libs/gui2/linux/os_linux_sysmon.c \
//     libs/gui2/linux/watch_linux_scan.c \
//     -lpthread -o .build/procs_net_linux_test && .build/procs_net_linux_test
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "os_linux_procs.h"
#include "watch_linux_internal.h"
#include <assert.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/inotify.h>

static _Atomic bool g_allow_launch = false;
static _Atomic bool g_has_notify_send = false;
static _Atomic int  g_launches = 0;
static _Atomic int  g_notify_calls = 0;
static char         g_last_notify_title[128];
static char         g_last_notify_body[256];

// Minimal link stubs for unrelated host modules.
bool gui2_linux_has_cmd(const char *cmd) {
    if (!cmd) return false;
    if (strcmp(cmd, "notify-send") == 0) return atomic_load(&g_has_notify_send);
    return atomic_load(&g_allow_launch);
}
bool gui2_linux_spawn_detached(char *const argv[]) {
    if (argv && argv[0] && strcmp(argv[0], "notify-send") == 0) {
        if (argv[1] && argv[2] && argv[3] && argv[4]) {
            snprintf(g_last_notify_title, sizeof(g_last_notify_title), "%s", argv[3]);
            snprintf(g_last_notify_body, sizeof(g_last_notify_body), "%s", argv[4]);
        }
        atomic_fetch_add(&g_notify_calls, 1);
        return true;
    }
    if (!atomic_load(&g_allow_launch)) return false;
    atomic_fetch_add(&g_launches, 1);
    return true;
}
bool gui2_linux_find_desktop_icon(const char *p, char *o, uint64_t sz) {
    (void)p; (void)o; (void)sz; return false;
}
void os_lin_detach_stdio(void) {}
void os_lin_write_all_fd(int fd, const void *buf, size_t len) { (void)fd; (void)buf; (void)len; }
int  os_lin_move_fd_above_stdio_cloexec(int fd) { return fd; }
bool os_lin_has_terminal(void) { return false; }
bool os_lin_spawn_detached_exec(const char *p, char *const argv[], const char *wd,
                                bool term, size_t argc) {
    (void)p; (void)argv; (void)wd; (void)term; (void)argc;
    if (!atomic_load(&g_allow_launch)) return false;
    atomic_fetch_add(&g_launches, 1);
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

static void write_file_mode(const char *path, const char *text, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    assert(fd >= 0);
    size_t len = strlen(text);
    assert(write(fd, text, len) == (ssize_t)len);
    assert(close(fd) == 0);
}

static void write_file(const char *path, const char *text) {
    write_file_mode(path, text, 0600);
}

static void mkdir_p(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0700) != 0) assert(errno == EEXIST);
            *p = '/';
        }
    }
    if (mkdir(tmp, 0700) != 0) assert(errno == EEXIST);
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

static int count_substr(const char *hay, const char *needle) {
    int n = 0;
    size_t nl = strlen(needle);
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += nl) n++;
    return n;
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
    sb_watch_free_ents(w);
    sb_watch_clear_evict(w);
    free(w->wd_map);
    free(w->pending);
    pthread_mutex_destroy(&w->mu);
    free(w);
}

static void make_fake_proc(const char *proc_root, int pid, const char *exe_target,
                           const char *comm, const char *cgroup) {
    char dir[512], p[640];
    snprintf(dir, sizeof(dir), "%s/%d", proc_root, pid);
    mkdir_p(dir);
    if (exe_target) {
        snprintf(p, sizeof(p), "%s/exe", dir);
        assert(symlink(exe_target, p) == 0);
    }
    if (comm) {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s\n", comm);
        snprintf(p, sizeof(p), "%s/comm", dir);
        write_file(p, buf);
    }
    if (cgroup) {
        snprintf(p, sizeof(p), "%s/cgroup", dir);
        write_file(p, cgroup);
    }
}

// ---- #805: symlinked applications/ root directory ----
static void test_watch_symlinked_app_root(void) {
    char base[] = "/tmp/sb-watch-sym-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char dot_apps[512], share[512], link_apps[512], sub[640], ext[512], ext_link[640], p[768];
    snprintf(dot_apps, sizeof(dot_apps), "%s/dotfiles/applications", base);
    snprintf(share, sizeof(share), "%s/.local/share", base);
    snprintf(link_apps, sizeof(link_apps), "%s/applications", share);
    snprintf(sub, sizeof(sub), "%s/wine", dot_apps);
    snprintf(ext, sizeof(ext), "%s/outside", base);
    snprintf(ext_link, sizeof(ext_link), "%s/linked-sub", dot_apps);
    mkdir_p(sub);
    mkdir_p(share);
    mkdir_p(ext);
    assert(symlink(dot_apps, link_apps) == 0);
    assert(symlink(ext, ext_link) == 0);

    snprintf(p, sizeof(p), "%s/Firstzebra.desktop", link_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Firstzebra\nExec=/bin/true\n");

    // Case 1: app attach first, then home walk over the same target inode.
    LinuxWatch *w = make_test_watch(base);
    snprintf(w->app_dir[0], WL_PATH_CAP, "%s", link_apps);
    w->app_dir_count = 1;
    sb_watch_app_attach(w, 0);
    assert(w->app_wd[0] >= 0 && w->app_anchor_wd[0] < 0);
    assert(w->live_app_sub_watches == 1); // real subdir watched; symlinked subdir skipped
    sb_watch_walk_root(w);
    int eix = sb_watch_wd_find(w, w->app_wd[0]);
    assert(eix >= 0);
    WatchEnt *e = &w->ents[eix];
    assert(e->kind == WATCH_APP_DIR);
    assert(strcmp(e->path, link_apps) == 0);
    assert((e->mask & IN_CLOSE_WRITE) != 0u);

    // Add and remove .desktop files through the symlinked root.
    snprintf(p, sizeof(p), "%s/Secondzebra.desktop", link_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Secondzebra\nExec=/bin/true\n");
    sb_watch_read_events(w);
    assert(w->apps_dirty && w->evict_count >= 1);
    assert(strcmp(w->evict[0], p) == 0);

    w->apps_dirty = false;
    snprintf(p, sizeof(p), "%s/Firstzebra.desktop", dot_apps);
    assert(unlink(p) == 0);
    sb_watch_read_events(w);
    assert(w->apps_dirty);

    // In-place write (IN_CLOSE_WRITE) on an existing .desktop file still fires after mask merge.
    w->apps_dirty = false;
    snprintf(p, sizeof(p), "%s/Secondzebra.desktop", dot_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Secondzebra2\nExec=/bin/true\n");
    sb_watch_read_events(w);
    assert(w->apps_dirty);

    // Real subdir inside symlinked root fires; symlinked subdir does not.
    w->apps_dirty = false;
    snprintf(p, sizeof(p), "%s/nested.desktop", sub);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Nested\nExec=/bin/true\n");
    sb_watch_read_events(w);
    assert(w->apps_dirty);

    w->apps_dirty = false;
    snprintf(p, sizeof(p), "%s/ignored.desktop", ext);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Ignored\nExec=/bin/true\n");
    sb_watch_read_events(w);
    assert(!w->apps_dirty);
    free_test_watch(w);

    // Case 2: home walk first (target already watched as WATCH_FILE_DIR with IN_DONT_FOLLOW),
    // then app attach through the symlink must upgrade and merge without ENOTDIR.
    LinuxWatch *w2 = make_test_watch(base);
    sb_watch_walk_root(w2);
    snprintf(w2->app_dir[0], WL_PATH_CAP, "%s", link_apps);
    w2->app_dir_count = 1;
    sb_watch_app_attach(w2, 0);
    assert(w2->app_wd[0] >= 0 && w2->app_anchor_wd[0] < 0);
    int e2ix = sb_watch_wd_find(w2, w2->app_wd[0]);
    assert(e2ix >= 0);
    WatchEnt *e2 = &w2->ents[e2ix];
    assert(e2->kind == WATCH_APP_DIR);
    assert(strcmp(e2->path, link_apps) == 0);
    assert((e2->mask & IN_CLOSE_WRITE) != 0u);
    w2->apps_dirty = false;
    snprintf(p, sizeof(p), "%s/Thirdzebra.desktop", dot_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Thirdzebra\nExec=/bin/true\n");
    sb_watch_read_events(w2);
    assert(w2->apps_dirty);
    free_test_watch(w2);

    // Case 3: dangling symlink and symlink-to-file fall back to watching the parent ancestor.
    char dang[640], reg[640], reg_link[640];
    snprintf(dang, sizeof(dang), "%s/dangling", share);
    snprintf(reg, sizeof(reg), "%s/plain-file", base);
    snprintf(reg_link, sizeof(reg_link), "%s/file-link", share);
    write_file(reg, "not a dir\n");
    assert(symlink("/nonexistent/sb-missing-apps", dang) == 0);
    assert(symlink(reg, reg_link) == 0);
    LinuxWatch *w3 = make_test_watch(NULL);
    snprintf(w3->app_dir[0], WL_PATH_CAP, "%s", dang);
    snprintf(w3->app_dir[1], WL_PATH_CAP, "%s", reg_link);
    w3->app_dir_count = 2;
    sb_watch_app_attach(w3, 0);
    sb_watch_app_attach(w3, 1);
    assert(w3->app_wd[0] < 0 && w3->app_anchor_wd[0] >= 0);
    assert(w3->app_wd[1] < 0 && w3->app_anchor_wd[1] >= 0);
    free_test_watch(w3);

    rm_rf(base);
}

// ---- #816: System Monitor skips bridges, VLANs, and bond masters ----
static void test_sysmon_net_skips_bridges_and_vlans(void) {
    char base[] = "/tmp/sb-sysmon-net-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char proc_net[512], proc_dev[640], proc_vlan[640], sys_net[512], p[768], out[4096];
    snprintf(proc_net, sizeof(proc_net), "%s/proc_net", base);
    snprintf(proc_dev, sizeof(proc_dev), "%s/dev", proc_net);
    snprintf(proc_vlan, sizeof(proc_vlan), "%s/vlan", proc_net);
    snprintf(sys_net, sizeof(sys_net), "%s/sys_net", base);
    mkdir_p(proc_vlan);
    mkdir_p(sys_net);

    const char *dirs[] = {
        "eth0", "eth0/brport",
        "eth1",
        "wlan0",
        "br0", "br0/bridge",
        "lxdbr0", "lxdbr0/bridge",
        "lanbr",
        "eth0.10",
        "bond0", "bond0/bonding",
        "agg0",
        "office",
        "nordlynx",
        "tailscale0",
        "zt0",
        "xfrm0",
        "wwan0", "wwan0/device",
        "ppp0", "ppp1", "ppp1/device",
        "config",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(p, sizeof(p), "%s/%s", sys_net, dirs[i]);
        mkdir_p(p);
    }
    snprintf(p, sizeof(p), "%s/eth0/uevent", sys_net);
    write_file(p, "INTERFACE=eth0\nIFINDEX=2\n");
    snprintf(p, sizeof(p), "%s/wlan0/uevent", sys_net);
    write_file(p, "DEVTYPE=wlan\nINTERFACE=wlan0\nIFINDEX=3\n");
    snprintf(p, sizeof(p), "%s/lanbr/uevent", sys_net);
    write_file(p, "DEVTYPE=bridge\nINTERFACE=lanbr\nIFINDEX=4\n");
    snprintf(p, sizeof(p), "%s/eth0.10/uevent", sys_net);
    write_file(p, "DEVTYPE=vlan\nINTERFACE=eth0.10\nIFINDEX=5\n");
    snprintf(p, sizeof(p), "%s/agg0/uevent", sys_net);
    write_file(p, "DEVTYPE=bond\nINTERFACE=agg0\nIFINDEX=6\n");
    snprintf(p, sizeof(p), "%s/eth0/type", sys_net);
    write_file(p, "1\n");
    snprintf(p, sizeof(p), "%s/eth1/type", sys_net);
    write_file(p, "1\n");
    // #1069: WireGuard (arbitrary name), TUN/TAP (tailscale0, zt0), and virtual ARPHRD_NONE (xfrm0).
    snprintf(p, sizeof(p), "%s/office/uevent", sys_net);
    write_file(p, "DEVTYPE=wireguard\nINTERFACE=office\nIFINDEX=7\n");
    snprintf(p, sizeof(p), "%s/nordlynx/uevent", sys_net);
    write_file(p, "DEVTYPE=wireguard\nINTERFACE=nordlynx\nIFINDEX=8\n");
    snprintf(p, sizeof(p), "%s/tailscale0/uevent", sys_net);
    write_file(p, "INTERFACE=tailscale0\nIFINDEX=9\n");
    snprintf(p, sizeof(p), "%s/tailscale0/tun_flags", sys_net);
    write_file(p, "0x1001\n");
    snprintf(p, sizeof(p), "%s/tailscale0/type", sys_net);
    write_file(p, "65534\n");
    snprintf(p, sizeof(p), "%s/zt0/tun_flags", sys_net);
    write_file(p, "0x1002\n");
    snprintf(p, sizeof(p), "%s/zt0/type", sys_net);
    write_file(p, "1\n");
    snprintf(p, sizeof(p), "%s/xfrm0/type", sys_net);
    write_file(p, "65534\n");
    // Physical raw-IP WWAN modem exposes a parent device/ and must stay counted.
    snprintf(p, sizeof(p), "%s/wwan0/type", sys_net);
    write_file(p, "65534\n");
    // #1861: virtual ARPHRD_PPP (512) over active Ethernet is skipped; device-backed ppp1 stays.
    snprintf(p, sizeof(p), "%s/ppp0/type", sys_net);
    write_file(p, "512\n");
    snprintf(p, sizeof(p), "%s/ppp1/type", sys_net);
    write_file(p, "512\n");

    // /proc/net/vlan/vlan20 (absent from sysfs, e.g. netns without remounted /sys) + config summary.
    snprintf(p, sizeof(p), "%s/config", proc_vlan);
    write_file_mode(p, "VLAN Dev name | VLAN ID\n", 0600);
    snprintf(p, sizeof(p), "%s/vlan20", proc_vlan);
    write_file_mode(p, "vlan20  VID: 20\n", 0600);

    write_file(proc_dev,
        "Inter-|   Receive |  Transmit\n"
        " face |bytes packets|bytes packets\n"
        "    lo: 5 1 0 0 0 0 0 0 5 1 0 0 0 0 0 0\n"
        "  eth0: 1000 1 0 0 0 0 0 0 500 1 0 0 0 0 0 0\n"
        "  eth1: 2000 2 0 0 0 0 0 0 600 2 0 0 0 0 0 0\n"
        " wlan0: 300 1 0 0 0 0 0 0 100 1 0 0 0 0 0 0\n"
        "   br0: 1000 1 0 0 0 0 0 0 500 1 0 0 0 0 0 0\n"
        "lxdbr0: 400 1 0 0 0 0 0 0 200 1 0 0 0 0 0 0\n"
        " lanbr: 400 1 0 0 0 0 0 0 200 1 0 0 0 0 0 0\n"
        "eth0.10: 1000 1 0 0 0 0 0 0 500 1 0 0 0 0 0 0\n"
        "vlan20: 1000 1 0 0 0 0 0 0 500 1 0 0 0 0 0 0\n"
        " bond0: 1000 1 0 0 0 0 0 0 500 1 0 0 0 0 0 0\n"
        "  agg0: 1000 1 0 0 0 0 0 0 500 1 0 0 0 0 0 0\n"
        "office: 900 1 0 0 0 0 0 0 400 1 0 0 0 0 0 0\n"
        "nordlynx: 900 1 0 0 0 0 0 0 400 1 0 0 0 0 0 0\n"
        "tailscale0: 900 1 0 0 0 0 0 0 400 1 0 0 0 0 0 0\n"
        "   zt0: 900 1 0 0 0 0 0 0 400 1 0 0 0 0 0 0\n"
        " xfrm0: 900 1 0 0 0 0 0 0 400 1 0 0 0 0 0 0\n"
        " wwan0: 700 1 0 0 0 0 0 0 250 1 0 0 0 0 0 0\n"
        "  ppp0: 950 1 0 0 0 0 0 0 450 1 0 0 0 0 0 0\n"
        "  ppp1: 800 1 0 0 0 0 0 0 300 1 0 0 0 0 0 0\n"
        "config: 10 1 0 0 0 0 0 0 10 1 0 0 0 0 0 0\n");

    size_t n = os_lin_sysmon_net_from(proc_dev, sys_net, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "br0:") == NULL);
    assert(strstr(out, "lxdbr0:") == NULL);
    assert(strstr(out, "lanbr:") == NULL);
    assert(strstr(out, "eth0.10:") == NULL);
    assert(strstr(out, "vlan20:") == NULL);
    assert(strstr(out, "bond0:") == NULL);
    assert(strstr(out, "agg0:") == NULL);
    assert(strstr(out, "office:") == NULL);
    assert(strstr(out, "nordlynx:") == NULL);
    assert(strstr(out, "tailscale0:") == NULL);
    assert(strstr(out, "zt0:") == NULL);
    assert(strstr(out, "xfrm0:") == NULL);
    assert(strstr(out, "NETDEV\t    lo: 5 ") != NULL);
    assert(strstr(out, "NETDEV\t  eth0: 1000 ") != NULL);
    assert(strstr(out, "NETDEV\t  eth1: 2000 ") != NULL);
    assert(strstr(out, "NETDEV\t wlan0: 300 ") != NULL);
    assert(strstr(out, "ppp0:") == NULL);
    assert(strstr(out, "NETDEV\t  ppp1: 800 ") != NULL);
    assert(strstr(out, "NETDEV\t wwan0: 700 ") != NULL);
    assert(strstr(out, "NETDEV\tconfig: 10 ") != NULL);
    assert(count_substr(out, "NETDEV\t") == 7);

    // #1861: standalone PPP (no active underlay, or eth0 down / zero traffic) stays counted.
    write_file(proc_dev,
        "Inter-|   Receive |  Transmit\n face |bytes packets|bytes packets\n"
        "    lo: 5 1 0 0 0 0 0 0 5 1 0 0 0 0 0 0\n"
        "  ppp0: 950 1 0 0 0 0 0 0 450 1 0 0 0 0 0 0\n");
    n = os_lin_sysmon_net_from(proc_dev, sys_net, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "NETDEV\t  ppp0: 950 ") != NULL);

    snprintf(p, sizeof(p), "%s/eth0/operstate", sys_net);
    write_file(p, "down\n");
    write_file(proc_dev,
        "Inter-|   Receive |  Transmit\n face |bytes packets|bytes packets\n"
        "    lo: 5 1 0 0 0 0 0 0 5 1 0 0 0 0 0 0\n"
        "  eth0: 100 1 0 0 0 0 0 0 50 1 0 0 0 0 0 0\n"
        "  eth1: 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n"
        "  ppp0: 950 1 0 0 0 0 0 0 450 1 0 0 0 0 0 0\n");
    n = os_lin_sysmon_net_from(proc_dev, sys_net, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "NETDEV\t  ppp0: 950 ") != NULL);

    rm_rf(base);
}

static void test_sysmon_net_live_netns(void) {
    char out[8192];
    size_t n = os_lin_sysmon_net_from("/proc/net/dev", "/sys/class/net", out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "eth0:") != NULL);
    assert(strstr(out, "br0:") == NULL);
    assert(strstr(out, "eth0.10:") == NULL);
    printf("procs_net_linux_test --live-netns: ok\n");
}

static bool matches_exec(const OsLinProcName *procs, size_t n,
                         const char *exec_line, const char *wm_class) {
    OsLinAppTarget t;
    os_lin_parse_exec_target(exec_line, wm_class, &t);
    return os_lin_any_proc_matches_target(procs, n, &t);
}

// ---- #817: Google Chrome and LibreOffice running detection ----
static void test_chrome_and_libreoffice_matching(void) {
    char base[] = "/tmp/sb-proc-alias-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char proc_other[512], proc_both[512], apps[512], p[640];
    snprintf(proc_other, sizeof(proc_other), "%s/proc_other", base);
    snprintf(proc_both, sizeof(proc_both), "%s/proc_both", base);
    snprintf(apps, sizeof(apps), "%s/applications", base);
    mkdir_p(proc_other);
    mkdir_p(proc_both);
    mkdir_p(apps);

    // Control: only other Chromium-based browsers, Chrome Beta, crashpad, OpenOffice,
    // and sandboxed LibreOffice are running.
    make_fake_proc(proc_other, 101, "/usr/lib/chromium/chromium", "chromium", NULL);
    make_fake_proc(proc_other, 102, "/usr/lib/chromium/chrome", "chrome", NULL);
    make_fake_proc(proc_other, 103, "/opt/brave.com/brave/brave", "brave", NULL);
    make_fake_proc(proc_other, 104, "/opt/google/chrome-beta/chrome", "chrome", NULL);
    make_fake_proc(proc_other, 105, "/opt/google/chrome/chrome_crashpad_handler", "chrome_crashpad", NULL);
    make_fake_proc(proc_other, 106, NULL, "chrome", NULL); // unreadable exe fails closed
    make_fake_proc(proc_other, 107, "/opt/openoffice4/program/soffice.bin", "soffice.bin", NULL);
    make_fake_proc(proc_other, 108, "/app/libreoffice/program/soffice.bin", "soffice.bin",
                   "0::/user.slice/app-flatpak-org.libreoffice.LibreOffice-123.scope\n");

    OsLinProcName procs[32];
    size_t np = os_lin_collect_running_procs(proc_other, geteuid(), getpid(), procs, 32u);
    assert(np == 8u);
    assert(!matches_exec(procs, np, "/usr/bin/google-chrome-stable %U", "google-chrome"));
    assert(!matches_exec(procs, np, "google-chrome %U", "Google-chrome"));
    assert(matches_exec(procs, np, "/usr/bin/google-chrome-beta %U", "google-chrome-beta"));
    assert(!matches_exec(procs, np, "/usr/bin/google-chrome-unstable %U", "google-chrome-unstable"));
    assert(!matches_exec(procs, np, "libreoffice --writer %U", "libreoffice-writer"));
    assert(matches_exec(procs, np, "/usr/bin/chromium %U", "chromium"));

    // Dedup must keep /opt/google/chrome/chrome distinct from /usr/lib/chromium/chrome.
    make_fake_proc(proc_both, 201, "/usr/lib/chromium/chrome", "chrome", NULL);
    make_fake_proc(proc_both, 202, "/opt/google/chrome/chrome", "chrome", NULL);
    make_fake_proc(proc_both, 203, "/usr/lib/libreoffice/program/soffice.bin", "soffice.bin", NULL);
    make_fake_proc(proc_both, 204, "/usr/lib/libreoffice/program/oosplash", "oosplash", NULL);
    np = os_lin_collect_running_procs(proc_both, geteuid(), getpid(), procs, 32u);
    assert(np == 4u);
    assert(matches_exec(procs, np, "/usr/bin/google-chrome-stable %U", "google-chrome"));
    assert(matches_exec(procs, np, "/usr/bin/google-chrome %U", "google-chrome"));
    assert(!matches_exec(procs, np, "/usr/bin/google-chrome-beta %U", "google-chrome-beta"));
    assert(matches_exec(procs, np, "libreoffice --writer %U", "libreoffice-writer"));
    assert(matches_exec(procs, np, "libreoffice %U", "libreoffice-startcenter"));
    assert(matches_exec(procs, np, "lowriter %U", "libreoffice-writer"));
    assert(matches_exec(procs, np, "soffice %U", NULL));

    // Versioned TDF LibreOffice and lib64 paths, plus >256-byte exe path tail.
    OsLinProcName lo_tdf = { 0 };
    snprintf(lo_tdf.exe_base, sizeof(lo_tdf.exe_base), "soffice.bin");
    os_lin_copy_exe_tail("/opt/libreoffice26.8/program/soffice.bin", lo_tdf.exe_path, sizeof(lo_tdf.exe_path));
    assert(matches_exec(&lo_tdf, 1u, "libreoffice26.8 --writer %U", "libreoffice-writer"));
    os_lin_copy_exe_tail("/usr/lib64/libreoffice/program/soffice.bin", lo_tdf.exe_path, sizeof(lo_tdf.exe_path));
    assert(matches_exec(&lo_tdf, 1u, "libreoffice --calc %U", "libreoffice-calc"));

    char long_exe[512];
    memset(long_exe, 'a', 320u);
    long_exe[0] = '/';
    memcpy(long_exe + 320u, "/share/google/chrome/chrome", 28u);
    OsLinProcName long_chrome = { 0 };
    snprintf(long_chrome.exe_base, sizeof(long_chrome.exe_base), "chrome");
    os_lin_copy_exe_tail(long_exe, long_chrome.exe_path, sizeof(long_chrome.exe_path));
    assert(matches_exec(&long_chrome, 1u, "/usr/bin/google-chrome-stable %U", "google-chrome"));

    // End-to-end os_lin_running_apps_from with .desktop entries.
    snprintf(p, sizeof(p), "%s/google-chrome.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Google Chrome\n"
                  "Exec=/usr/bin/google-chrome-stable %U\nStartupWMClass=google-chrome\n");
    snprintf(p, sizeof(p), "%s/libreoffice-writer.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=LibreOffice Writer\n"
                  "Exec=libreoffice --writer %U\nStartupWMClass=libreoffice-writer\n");
    snprintf(p, sizeof(p), "%s/google-chrome-beta.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Google Chrome (beta)\n"
                  "Exec=/usr/bin/google-chrome-beta %U\nStartupWMClass=google-chrome-beta\n");

    Gui2LinuxAppDir dir = { 0 };
    snprintf(dir.dir, sizeof(dir.dir), "%s", apps);
    dir.prio = 3;
    uint8_t buf[4096] = { 0 };
    uint64_t rn = os_lin_running_apps_from(proc_both, &dir, 1, geteuid(), getpid(), buf, sizeof(buf) - 1u);
    buf[rn] = '\0';
    assert(strstr((const char *)buf, "\tgoogle-chrome\n") != NULL);
    assert(strstr((const char *)buf, "\tlibreoffice-writer\n") != NULL);
    assert(strstr((const char *)buf, "\tgoogle-chrome-beta\n") == NULL);

    rm_rf(base);
}

// ---- #818: Chromium web apps (PWAs) must not match or kill the browser ----
static void test_chromium_webapp_isolation(void) {
    static const struct { const char *exec; const char *wm; } k_pwas[] = {
        { "/usr/bin/chromium --profile-directory=Default --app-id=fkjkjjjmlkjnchecijdkfolgdhilkejl",
          "crx_fkjkjjjmlkjnchecijdkfolgdhilkejl" },
        { "/usr/bin/chromium --profile-directory=Default --app-id=fkjkjjjmlkjnchecijdkfolgdhilkejl",
          "chromium" },
        { "/usr/bin/chromium --app=https://example.com", "chromium" },
        { "/usr/bin/chromium-browser --app=http://localhost:8000/", NULL },
        { "env FOO=1 /usr/bin/google-chrome-stable --profile-directory=Default --app-id=fkjkjjjmlkjnchecijdkfolgdhilkejl",
          "google-chrome" },
        { "/usr/bin/brave-browser --app-id=abcdef", "brave-browser" },
        { "/usr/bin/microsoft-edge-stable --app=https://example.com", "msedge" },
        { "/usr/bin/vivaldi-stable --app-id=abcdef", "vivaldi-stable" },
        { "/usr/bin/ungoogled-chromium --app=https://example.com", NULL },
        { "flatpak run --branch=stable org.chromium.Chromium --app-id=fkjkjjjmlkjnchecijdkfolgdhilkejl",
          "chromium" },
        { "flatpak run com.brave.Browser --app=https://example.com", "brave" },
        { "snap run chromium --profile-directory=Default --app-id=fkjkjjjmlkjnchecijdkfolgdhilkejl",
          "chromium" },
        { "/snap/bin/chromium --app=https://example.com", "chromium" },
        { "/usr/bin/custom-fork --app-id=fkjkjjjmlkjnchecijdkfolgdhilkejl", NULL },
        { "/usr/bin/custom-fork --app=https://example.com", NULL },
    };

    OsLinProcName running[4] = { 0 };
    snprintf(running[0].exe_base, sizeof(running[0].exe_base), "chromium");
    snprintf(running[0].exe_path, sizeof(running[0].exe_path), "/usr/lib/chromium/chromium");
    snprintf(running[0].comm, sizeof(running[0].comm), "chromium");
    snprintf(running[1].exe_base, sizeof(running[1].exe_base), "chrome");
    snprintf(running[1].exe_path, sizeof(running[1].exe_path), "/opt/google/chrome/chrome");
    snprintf(running[1].comm, sizeof(running[1].comm), "chrome");
    snprintf(running[2].flatpak_id, sizeof(running[2].flatpak_id), "org.chromium.Chromium");
    snprintf(running[3].snap_pkg, sizeof(running[3].snap_pkg), "chromium");

    for (size_t i = 0; i < sizeof(k_pwas) / sizeof(k_pwas[0]); i++) {
        OsLinAppTarget t;
        os_lin_parse_exec_target(k_pwas[i].exec, k_pwas[i].wm, &t);
        assert(t.kind == OS_LIN_TARGET_NONE);
        assert(t.value[0] == '\0');
        assert(t.wm_class[0] == '\0');
        assert(!os_lin_any_proc_matches_target(running, 4u, &t));
    }

    // Controls: regular browsers, flags after --, and non-browser --app= values still match.
    OsLinAppTarget t;
    os_lin_parse_exec_target("/usr/bin/chromium %U", "chromium", &t);
    assert(t.kind == OS_LIN_TARGET_BIN && strcmp(t.value, "chromium") == 0);
    assert(os_lin_any_proc_matches_target(running, 4u, &t));

    os_lin_parse_exec_target("/usr/bin/chromium --new-window %U", "chromium", &t);
    assert(t.kind == OS_LIN_TARGET_BIN && strcmp(t.value, "chromium") == 0);

    os_lin_parse_exec_target("/usr/bin/chromium -- --app-id=fkjkjjjmlkjnchecijdkfolgdhilkejl", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_BIN && strcmp(t.value, "chromium") == 0);

    os_lin_parse_exec_target("flatpak run org.chromium.Chromium %U", "chromium", &t);
    assert(t.kind == OS_LIN_TARGET_FLATPAK && strcmp(t.value, "org.chromium.Chromium") == 0);

    os_lin_parse_exec_target("/snap/bin/chromium %U", "chromium", &t);
    assert(t.kind == OS_LIN_TARGET_SNAP && strcmp(t.value, "chromium") == 0);

    os_lin_parse_exec_target("/usr/bin/myapp --app=desktop", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_BIN && strcmp(t.value, "myapp") == 0);

    // End-to-end running_apps_from + switchblade_mac_app_lifecycle fail-closed check.
    char base[] = "/tmp/sb-pwa-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char proc_dir[512], apps[512], pwa[640], browser[640];
    snprintf(proc_dir, sizeof(proc_dir), "%s/proc", base);
    snprintf(apps, sizeof(apps), "%s/applications", base);
    mkdir_p(proc_dir);
    mkdir_p(apps);
    make_fake_proc(proc_dir, 301, "/usr/lib/chromium/chromium", "chromium", NULL);

    snprintf(browser, sizeof(browser), "%s/chromium.desktop", apps);
    write_file(browser, "[Desktop Entry]\nType=Application\nName=Chromium\n"
                        "Exec=/usr/bin/chromium %U\nStartupWMClass=chromium\n");
    snprintf(pwa, sizeof(pwa), "%s/chrome-fkjkjjjmlkjnchecijdkfolgdhilkejl-Default.desktop", apps);
    write_file(pwa, "[Desktop Entry]\nType=Application\nName=Example Notes\n"
                    "Exec=/usr/bin/chromium --profile-directory=Default "
                    "--app-id=fkjkjjjmlkjnchecijdkfolgdhilkejl\n"
                    "StartupWMClass=crx_fkjkjjjmlkjnchecijdkfolgdhilkejl\n");

    Gui2LinuxAppDir dir = { 0 };
    snprintf(dir.dir, sizeof(dir.dir), "%s", apps);
    dir.prio = 3;
    uint8_t buf[4096] = { 0 };
    uint64_t rn = os_lin_running_apps_from(proc_dir, &dir, 1, geteuid(), getpid(), buf, sizeof(buf) - 1u);
    buf[rn] = '\0';
    assert(strstr((const char *)buf, "\tchromium\n") != NULL);
    assert(strstr((const char *)buf, "fkjkjjjmlkjnchecijdkfolgdhilkejl") == NULL);

    // Spawn a real dummy child and verify lifecycle ops on a PWA .desktop pointing at it
    // return 0 without signaling it.
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        execl("/bin/sleep", "sleep", "30", (char *)NULL);
        _exit(127);
    }
    char sleep_pwa[640];
    snprintf(sleep_pwa, sizeof(sleep_pwa), "%s/sleep-pwa.desktop", apps);
    write_file(sleep_pwa, "[Desktop Entry]\nType=Application\nName=Dummy PWA\n"
                          "Exec=/bin/sleep --app-id=fkjkjjjmlkjnchecijdkfolgdhilkejl\n"
                          "StartupWMClass=sleep\n");
    const uint64_t ops[] = {
        SWITCHBLADE_APP_OP_QUIT,
        SWITCHBLADE_APP_OP_FORCE_QUIT,
        SWITCHBLADE_APP_OP_RESTART,
        SWITCHBLADE_APP_OP_TRACK_QUIT,
        SWITCHBLADE_APP_OP_TRACK_FORCE_QUIT,
    };
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        assert(switchblade_mac_app_lifecycle((const uint8_t *)pwa, strlen(pwa), ops[i]) == 0);
        assert(switchblade_mac_app_lifecycle((const uint8_t *)sleep_pwa, strlen(sleep_pwa), ops[i]) == 0);
    }
    int status = 0;
    assert(waitpid(child, &status, WNOHANG) == 0);
    assert(kill(child, SIGTERM) == 0);
    (void)waitpid(child, &status, 0);

    rm_rf(base);
}

static volatile sig_atomic_t g_got_term = 0;
static void on_slow_term(int sig) { (void)sig; g_got_term = 1; }

static int run_slow_exit_child(const char *ready_path, int delay_ms) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_slow_term;
    if (sigaction(SIGTERM, &sa, NULL) != 0) return 2;
    int fd = open(ready_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return 3;
    (void)close(fd);
    while (!g_got_term) pause();
    if (delay_ms > 0) {
        struct timespec ts = { .tv_sec = delay_ms / 1000, .tv_nsec = (long)(delay_ms % 1000) * 1000000L };
        while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
    }
    return 0;
}

static void copy_file_exec(const char *src, const char *dst) {
    int in = open(src, O_RDONLY);
    assert(in >= 0);
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0700);
    assert(out >= 0);
    char buf[16384];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            assert(w > 0);
            off += w;
        }
    }
    assert(n == 0);
    assert(close(in) == 0);
    assert(close(out) == 0);
}

static pid_t spawn_slow_app(const char *exe, const char *ready_path, const char *delay_ms) {
    (void)unlink(ready_path);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        execl(exe, "sbdemoapp", "--slow-exit", ready_path, delay_ms, (char *)NULL);
        _exit(127);
    }
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 20000000L };
    for (int i = 0; i < 150; i++) {
        if (access(ready_path, F_OK) == 0) return pid;
        nanosleep(&ts, NULL);
    }
    (void)kill(pid, SIGKILL);
    (void)waitpid(pid, NULL, 0);
    assert(!"slow-exit child did not become ready");
    return -1;
}

static void test_restart_slow_quit_and_hide(void) {
    assert(OS_LIN_RESTART_WAIT_MS == 60000u);
    char base[] = "/tmp/sb-restart-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char exe[512], desk[512], ready[512], content[1024];
    snprintf(exe, sizeof(exe), "%s/sbdemoapp", base);
    snprintf(desk, sizeof(desk), "%s/sbdemoapp.desktop", base);
    snprintf(ready, sizeof(ready), "%s/ready", base);
    copy_file_exec("/proc/self/exe", exe);
    snprintf(content, sizeof(content),
             "[Desktop Entry]\nType=Application\nName=Demo App\nExec=%s\n", exe);
    write_file(desk, content);

    // Hide is unsupported on Linux and returns 0 for a running app (#1021).
    pid_t pid = spawn_slow_app(exe, ready, "0");
    assert(switchblade_mac_app_lifecycle((const uint8_t *)desk, strlen(desk), SWITCHBLADE_APP_OP_HIDE) == 0);
    assert(kill(pid, SIGKILL) == 0);
    (void)waitpid(pid, NULL, 0);

    // Restart still relaunches an app that takes longer than 4 seconds to exit (#1020).
    atomic_store(&g_launches, 0);
    atomic_store(&g_notify_calls, 0);
    atomic_store(&g_allow_launch, true);
    atomic_store(&g_has_notify_send, true);
    pid = spawn_slow_app(exe, ready, "5000");
    assert(switchblade_mac_app_lifecycle((const uint8_t *)desk, strlen(desk), SWITCHBLADE_APP_OP_RESTART) == 1);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000L };
    for (int i = 0; i < 60 && atomic_load(&g_launches) == 0; i++) nanosleep(&ts, NULL);
    assert(atomic_load(&g_launches) == 1);
    assert(atomic_load(&g_notify_calls) == 0);

    // Timeout notice strips .desktop, folds control bytes, and invokes notify-send.
    g_last_notify_title[0] = '\0';
    g_last_notify_body[0] = '\0';
    os_lin_restart_notify_timeout("/tmp/my\teditor.desktop");
    assert(atomic_load(&g_notify_calls) == 1);
    assert(strcmp(g_last_notify_title, "Restart timed out") == 0);
    assert(strcmp(g_last_notify_body, "my editor is still running") == 0);

    atomic_store(&g_allow_launch, false);
    atomic_store(&g_has_notify_send, false);
    rm_rf(base);
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "--slow-exit") == 0) {
        return run_slow_exit_child(argv[2], atoi(argv[3]));
    }
    if (argc == 2 && strcmp(argv[1], "--live-netns") == 0) {
        test_sysmon_net_live_netns();
        return 0;
    }
    test_watch_symlinked_app_root();
    test_sysmon_net_skips_bridges_and_vlans();
    test_chrome_and_libreoffice_matching();
    test_chromium_webapp_isolation();
    test_restart_slow_quit_and_hide();
    printf("procs_net_linux_test: ok\n");
    return 0;
}
