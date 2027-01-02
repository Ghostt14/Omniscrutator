// Internal shared definitions for Switchblade Linux OS services (libs/gui2/linux/os_linux*.c).
// Non-inline internal symbols use the os_lin_* prefix to keep the public ABI namespace clean.
#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "gui2_linux.h"
#include "os_linux_env.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    pthread_mutex_t mu;
    char          **items;
    int             cap;
    int             head;
    int             tail;
    int             count;
} OsLinStrRing;

void     os_lin_detach_stdio(void);
void     os_lin_ring_push(OsLinStrRing *r, char *rec, bool drop_oldest);
uint64_t os_lin_ring_drain(OsLinStrRing *r, uint8_t *buf, uint64_t cap, bool reject_trunc);
bool     os_lin_mkdir_p_0700(const char *dir);
bool     os_lin_mkdir_parent_0700(const char *file_path);
void     os_lin_write_all_fd(int fd, const void *buf, size_t len);
int      os_lin_move_fd_above_stdio_cloexec(int fd);
bool     os_lin_has_terminal(void);
bool     os_lin_spawn_detached_exec(const char *exact_path, char *const argv[], const char *work_dir, bool in_terminal, size_t argc);
bool     os_lin_spawn_detached_exec_scoped(const char *exact_path, char *const argv[], const char *work_dir, bool in_terminal, size_t argc, const char *scope_hint);
bool     os_lin_spawn_detached_exec_env(const char *exact_path, char *const argv[], const char *work_dir, bool in_terminal, size_t argc, bool scrub_env, const char *env_arg, const char *env_sel);
size_t   os_lin_sysmon_stat_from(const char *path, char *buf, size_t cap);
size_t   os_lin_sysmon_battery_from(const char *root, char *buf, size_t cap);
size_t   os_lin_sysmon_net_from(const char *proc_net_dev, const char *sys_net_root, char *buf, size_t cap);
uint32_t os_lin_proc_cpu_x10_from(const char *proc_root, uint64_t pid, uint64_t now_ns);
uint32_t os_lin_proc_cpu_x10(uint64_t pid, uint64_t now_ns);
typedef struct {
    char     app_id[128];
    char     app_name[128];
    uint64_t pid;       // > 0 when reported (X11 _NET_WM_PID, Hyprland, sway)
    uint64_t window_id; // != 0 when reported (X11 Window, Hyprland address, sway node id)
} OsLinActiveTarget;

bool     os_lin_active_app(char *id_out, size_t id_sz, char *name_out, size_t name_sz);
bool     os_lin_active_target(OsLinActiveTarget *out);

static inline bool os_lin_desktop_has_cosmic(const char *list) {
    if (!list || !list[0]) return false;
    const char *p = list;
    for (;;) {
        const char *colon = strchr(p, ':');
        const char *s = p;
        const char *e = colon ? colon : p + strlen(p);
        while (s < e && (*s == ' ' || *s == '\t')) s++;
        while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
        if ((size_t)(e - s) == 6u && strncasecmp(s, "cosmic", 6u) == 0) return true;
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

// Match COSMIC from XDG_CURRENT_DESKTOP, falling back to XDG_SESSION_DESKTOP only when
// XDG_CURRENT_DESKTOP is unset or empty so a nested compositor keeps its own identity.
static inline bool os_lin_is_cosmic_desktop(void) {
    const char *cur = getenv("XDG_CURRENT_DESKTOP");
    if (cur && cur[0] != '\0') return os_lin_desktop_has_cosmic(cur);
    return os_lin_desktop_has_cosmic(getenv("XDG_SESSION_DESKTOP"));
}
int      os_lin_clip_watch_prepare(int *io_timeout_ms);
bool     os_lin_clip_watch_finish(short revents);
void     switchblade_http_shutdown(uint64_t host);

// Shared .desktop Exec= parsing and /proc running-app + listening-port helpers (os_linux_apps.c / os_linux_procs.c).
typedef enum {
    OS_LIN_TARGET_NONE = 0,
    OS_LIN_TARGET_BIN,
    OS_LIN_TARGET_FLATPAK,
    OS_LIN_TARGET_SNAP,
} OsLinTargetKind;

typedef struct {
    OsLinTargetKind kind;
    bool            is_sandbox_wrapper; // true when Exec= invoked flatpak/snap (never fall back to wm_class)
    bool            is_self;
    char            value[128];         // bin basename, flatpak app-id, or snap package name
    char            wm_class[128];      // optional StartupWMClass (ignored if generic or sandbox wrapper)
} OsLinAppTarget;

typedef struct {
    char exe_base[128];
    char exe_path[256]; // /proc/<pid>/exe (trailing bytes if longer) for launcher alias matching
    char comm[32];
    char cmd_base[128]; // full basename resolved from /proc/<pid>/cmdline when comm is 15 bytes
    char flatpak_id[128];
    char snap_pkg[64];
} OsLinProcName;

typedef struct {
    uint64_t inode;
    uint16_t port;
} OsLinListenSock;

#define OS_LIN_APP_SCAN_MAX_DEPTH 8
#define OS_LIN_APP_SCAN_MAX_DIRS  256
typedef bool (*OsLinDesktopVisitFn)(const char *full_path, const char *file_id, size_t file_id_len,
                                    const struct stat *st, void *ctx);

size_t   os_lin_unescape_desktop_string(const char *src, char *dst, size_t dst_sz);
size_t   os_lin_parse_desktop_exec_argv_ex(const char *exec_line, const char *name, const char *icon,
                                           const char *desktop_path, char *pool, size_t pool_sz,
                                           char **argv, size_t max_args);
size_t   os_lin_parse_desktop_exec_argv(const char *exec_line, char *pool, size_t pool_sz, char **argv, size_t max_args);
bool     os_lin_walk_desktop_dir(const char *root_dir, OsLinDesktopVisitFn fn, void *ctx);
void     os_lin_parse_exec_target(const char *exec_line, const char *wm_class, OsLinAppTarget *out);
void     os_lin_exec_line_basename(const char *exec_line, char *out, size_t out_sz);
bool     os_lin_is_generic_bin(const char *name);
bool     os_lin_proc_matches_app(const OsLinProcName *proc, const OsLinAppTarget *target);
size_t   os_lin_collect_running_procs(const char *proc_root, uid_t uid, pid_t self_pid, OsLinProcName *out, size_t cap);
bool     os_lin_any_proc_matches_target(const OsLinProcName *procs, size_t nprocs, const OsLinAppTarget *target);
uint64_t os_lin_running_apps_from(const char *proc_root, const Gui2LinuxAppDir *dirs, int ndirs,
                                  uid_t uid, pid_t self_pid, uint8_t *buf, uint64_t cap);
size_t   os_lin_parse_proc_net_tcp(const char *path, OsLinListenSock *out, size_t count, size_t cap);
void     os_lin_sort_listen_socks(OsLinListenSock *socks, size_t count);
size_t   os_lin_find_pid_listen_ports(const char *proc_root, uint64_t pid, const char *comm,
                                      const OsLinListenSock *socks, size_t nsocks,
                                      uint16_t *out, size_t out_cap);
uint16_t os_lin_find_pid_listen_port(const char *proc_root, uint64_t pid, const char *comm,
                                     const OsLinListenSock *socks, size_t nsocks);

// Shared X11 RandR 1.5 monitor query and panel placement (os_linux_wm.c, uses <xcb/xcbext.h> only).
struct xcb_connection_t;
typedef struct {
    int32_t  x, y, w, h;
    uint32_t w_mm, h_mm;
    bool     primary;
} OsLinMonitor;

uint32_t os_lin_x11_monitors(struct xcb_connection_t *c, uint32_t root, OsLinMonitor *out, uint32_t max);
uint8_t  os_lin_x11_randr_select_screen_change(struct xcb_connection_t *c, uint32_t root);
void     os_lin_x11_pick_panel_pos(const OsLinMonitor *mons, uint32_t nmon,
                                   int32_t root_w, int32_t root_h,
                                   bool has_ptr, int32_t ptr_x, int32_t ptr_y,
                                   bool has_act, int32_t act_x, int32_t act_y,
                                   uint16_t pw, uint16_t ph,
                                   int16_t *out_x, int16_t *out_y);

static inline uint64_t os_lin_mono_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000uLL + (uint64_t)ts.tv_nsec;
}

static inline void os_lin_cstr_from_slice(char *dst, size_t dst_sz, const uint8_t *p, uint64_t len) {
    if (!dst || dst_sz == 0) return;
    size_t n = gui2_linux_utf8_floor(p, (size_t)len, dst_sz - 1u);
    if (p && n > 0) memcpy(dst, p, n);
    dst[n] = 0;
}

static inline bool os_lin_file_is_regular_exec(const char *path) {
    if (!path || !path[0]) return false;
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111) != 0 && access(path, X_OK) == 0;
}

static inline bool os_lin_has_cmd(const char *cmd) {
    return gui2_linux_has_cmd(cmd);
}

static inline bool os_lin_debug_on(void) {
    const char *v = getenv("SWITCHBLADE_DEBUG");
    return v && v[0] && v[0] != '0';
}

static inline pid_t os_lin_waitpid_nointr(pid_t pid, int *status_out, int flags) {
    pid_t wr;
    do {
        wr = waitpid(pid, status_out, flags);
    } while (wr < 0 && errno == EINTR);
    return wr;
}

static inline uint64_t os_lin_fnv1a_bytes(const uint8_t *p, size_t n) {
    uint64_t h = 14695981039346656037uLL;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211uLL; }
    return h ? h : 1uLL;
}

static inline double os_lin_parse_f64_simple(const char *s, const char **end_out) {
    while (*s == ' ' || *s == '\t') s++;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') { s++; }
    double v = 0.0;
    while (*s >= '0' && *s <= '9') { v = v * 10.0 + (double)(*s - '0'); s++; }
    if (*s == '.') {
        s++;
        double f = 0.1;
        while (*s >= '0' && *s <= '9') { v += (double)(*s - '0') * f; f *= 0.1; s++; }
    }
    if (end_out) *end_out = s;
    return neg ? -v : v;
}

static inline void os_lin_trim_nl(char *s) {
    size_t l = strlen(s);
    while (l > 0 && (s[l - 1] == '\n' || s[l - 1] == '\r' || s[l - 1] == ' ')) s[--l] = 0;
}

static inline void os_lin_trim_clean(char *s) {
    if (!s) return;
    size_t len = strlen(s);
    size_t i = 0, o = 0;
    bool prev_sp = true;
    while (i < len) {
        unsigned char c = (unsigned char)s[i++];
        if (c == '\t' || c == '\r' || c == '\n' || c < 0x20u || c == 0x7Fu) c = ' ';
        if (c == ' ') {
            if (!prev_sp) { s[o++] = ' '; prev_sp = true; }
        } else {
            s[o++] = (char)c;
            prev_sp = false;
        }
    }
    while (o > 0 && s[o - 1] == ' ') o--;
    s[o] = 0;
}

static inline int os_lin_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
