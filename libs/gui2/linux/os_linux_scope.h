// Optional transient systemd --user scope placement for detached Linux desktop app launches.
// Uses the existing runtime-loaded libdbus-1 bindings (a11y_linux_dbus.h) over the direct
// peer-to-peer socket $XDG_RUNTIME_DIR/systemd/private, so there is zero new build-time or
// DT_NEEDED dependency. All D-Bus I/O runs in the parent before releasing a CLOEXEC pipe gate;
// the forked grandchild only calls async-signal-safe poll/read/close before exec, and always
// falls back to launching directly if systemd --user is absent, fails, or times out.
#pragma once

#include "a11y_linux_dbus.h"
#include "os_linux_desktop.h"
#include "os_linux_internal.h"

#define OS_LIN_SCOPE_APP_MAX       64u
#define OS_LIN_SCOPE_UNIT_MAX      128u
#define OS_LIN_SCOPE_ADDR_MAX      1280u
#define OS_LIN_SCOPE_TIMEOUT_MS    200
#define OS_LIN_SCOPE_CHILD_WAIT_MS 250

#define OS_LIN_SD_DEST  "org.freedesktop.systemd1"
#define OS_LIN_SD_PATH  "/org/freedesktop/systemd1"
#define OS_LIN_SD_IFACE "org.freedesktop.systemd1.Manager"

static _Atomic uint64_t g_os_lin_scope_seq = 1uLL;
static pthread_once_t   g_os_lin_scope_dbus_once = PTHREAD_ONCE_INIT;
static SbDBusApi        g_os_lin_scope_dbus_api;

static void os_lin_scope_dbus_init(void) {
    (void)sb_dbus_load(&g_os_lin_scope_dbus_api, "libdbus-1.so.3");
}

static inline const SbDBusApi *os_lin_scope_dbus(void) {
    (void)pthread_once(&g_os_lin_scope_dbus_once, os_lin_scope_dbus_init);
    return g_os_lin_scope_dbus_api.ready ? &g_os_lin_scope_dbus_api : NULL;
}

static inline bool os_lin_scope_char_ok(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '.';
}

// Format "app-switchblade-<app>-<pid>-<seq>.scope" per the systemd XDG app-unit convention.
// <app> is the basename of `hint` (with a trailing ".desktop" stripped), sanitized strictly to
// [A-Za-z0-9_.] (replacing other bytes including '-' with '_', collapsing runs, and trimming
// leading/trailing '_' and '.'), capped at 64 bytes so the full unit name is always <= 118 bytes.
static inline bool os_lin_scope_format_unit(const char *hint, pid_t pid, uint64_t seq,
                                            char *out, size_t cap) {
    if (!out || cap < OS_LIN_SCOPE_UNIT_MAX || pid <= 0) return false;
    char app[OS_LIN_SCOPE_APP_MAX + 1u];
    size_t o = 0u;
    if (hint && hint[0]) {
        size_t len = strlen(hint);
        while (len > 0u && hint[len - 1u] == '/') len--;
        const char *base = hint;
        for (size_t i = 0u; i < len; i++) {
            if (hint[i] == '/') base = hint + i + 1u;
        }
        size_t blen = (size_t)((hint + len) - base);
        if (blen >= 8u && memcmp(base + blen - 8u, ".desktop", 8u) == 0) {
            blen -= 8u;
        }
        for (size_t i = 0u; i < blen && o < OS_LIN_SCOPE_APP_MAX; i++) {
            unsigned char c = (unsigned char)base[i];
            char ch = os_lin_scope_char_ok(c) ? (char)c : '_';
            if (ch == '_' && (o == 0u || app[o - 1u] == '_')) continue;
            if (ch == '.' && o == 0u) continue;
            app[o++] = ch;
        }
        while (o > 0u && (app[o - 1u] == '_' || app[o - 1u] == '.')) o--;
    }
    if (o == 0u) {
        memcpy(app, "app", 3u);
        o = 3u;
    }
    app[o] = '\0';
    int w = snprintf(out, cap, "app-switchblade-%s-%u-%llu.scope",
                     app, (unsigned int)pid, (unsigned long long)seq);
    return w > 0 && (size_t)w < cap && (size_t)w < OS_LIN_SCOPE_UNIT_MAX;
}

// Skip wrapping commands that already place themselves into a systemd scope/unit.
static inline bool os_lin_scope_is_wrapped(char *const argv[], size_t argc) {
    if (!argv || !argv[0] || !argv[0][0]) return false;
    if (argc == 0u) {
        while (argv[argc] != NULL) argc++;
    }
    size_t i = 0u;
    while (i < argc && argv[i] && argv[i][0]) {
        const char *sl = strrchr(argv[i], '/');
        const char *base = sl ? sl + 1 : argv[i];
        if (strcmp(base, "env") == 0) {
            if (!os_lin_skip_env_args(argv, argc, &i)) return false;
            continue;
        }
        return strcmp(base, "systemd-run") == 0 ||
               strcmp(base, "uwsm") == 0 ||
               strcmp(base, "uwsm-app") == 0;
    }
    return false;
}

// Build a D-Bus "unix:path=..." address for $XDG_RUNTIME_DIR/systemd/private if it is a socket.
static inline bool os_lin_scope_socket_addr(char *addr, size_t cap) {
    if (!addr || cap < 32u) return false;
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || rt[0] != '/') return false;
    size_t rlen = strlen(rt);
    while (rlen > 1u && rt[rlen - 1u] == '/') rlen--;
    char sock[512];
    int w = (rlen == 1u)
        ? snprintf(sock, sizeof(sock), "/systemd/private")
        : snprintf(sock, sizeof(sock), "%.*s/systemd/private", (int)rlen, rt);
    if (w <= 0 || (size_t)w >= sizeof(sock)) return false;
    struct stat st;
    if (stat(sock, &st) != 0 || !S_ISSOCK(st.st_mode)) return false;

    static const char prefix[] = "unix:path=";
    static const char hex[] = "0123456789abcdef";
    size_t o = sizeof(prefix) - 1u;
    memcpy(addr, prefix, o);
    for (size_t i = 0u; sock[i]; i++) {
        unsigned char c = (unsigned char)sock[i];
        bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '/' || c == '.';
        if (safe) {
            if (o + 1u >= cap) return false;
            addr[o++] = (char)c;
        } else {
            if (o + 3u >= cap) return false;
            addr[o++] = '%';
            addr[o++] = hex[(c >> 4) & 0x0fu];
            addr[o++] = hex[c & 0x0fu];
        }
    }
    addr[o] = '\0';
    return true;
}

static inline bool os_lin_scope_append_prop_str(const SbDBusApi *d, SbDBusMessageIter *props,
                                                const char *key, const char *val) {
    SbDBusMessageIter st;
    if (!d->message_iter_open_container(props, SB_DBUS_TYPE_STRUCT, NULL, &st)) return false;
    if (!sb_dbus_append_str(d, &st, key) || !sb_dbus_append_var_str(d, &st, val)) {
        d->message_iter_abandon_container(props, &st);
        return false;
    }
    return d->message_iter_close_container(props, &st) != 0;
}

static inline bool os_lin_scope_append_prop_pid(const SbDBusApi *d, SbDBusMessageIter *props,
                                                uint32_t pid) {
    SbDBusMessageIter st, var, arr;
    if (!d->message_iter_open_container(props, SB_DBUS_TYPE_STRUCT, NULL, &st)) return false;
    if (!sb_dbus_append_str(d, &st, "PIDs") ||
        !d->message_iter_open_container(&st, SB_DBUS_TYPE_VARIANT, "au", &var)) {
        d->message_iter_abandon_container(props, &st);
        return false;
    }
    if (!d->message_iter_open_container(&var, SB_DBUS_TYPE_ARRAY, "u", &arr)) {
        d->message_iter_abandon_container(&st, &var);
        d->message_iter_abandon_container(props, &st);
        return false;
    }
    if (!d->message_iter_append_basic(&arr, SB_DBUS_TYPE_UINT32, &pid)) {
        d->message_iter_abandon_container(&var, &arr);
        d->message_iter_abandon_container(&st, &var);
        d->message_iter_abandon_container(props, &st);
        return false;
    }
    if (!d->message_iter_close_container(&var, &arr)) {
        d->message_iter_abandon_container(&st, &var);
        d->message_iter_abandon_container(props, &st);
        return false;
    }
    if (!d->message_iter_close_container(&st, &var)) {
        d->message_iter_abandon_container(props, &st);
        return false;
    }
    return d->message_iter_close_container(props, &st) != 0;
}

static inline SbDBusMessage *os_lin_scope_build_start(const SbDBusApi *d, const char *unit,
                                                      uint32_t pid) {
    SbDBusMessage *msg = d->message_new_method_call(
        OS_LIN_SD_DEST, OS_LIN_SD_PATH, OS_LIN_SD_IFACE, "StartTransientUnit");
    if (!msg) return NULL;
    SbDBusMessageIter it, props, aux;
    d->message_iter_init_append(msg, &it);
    if (!sb_dbus_append_str(d, &it, unit) || !sb_dbus_append_str(d, &it, "fail") ||
        !d->message_iter_open_container(&it, SB_DBUS_TYPE_ARRAY, "(sv)", &props)) {
        d->message_unref(msg);
        return NULL;
    }
    bool ok = os_lin_scope_append_prop_str(d, &props, "Slice", "app.slice") &&
              os_lin_scope_append_prop_str(d, &props, "CollectMode", "inactive-or-failed") &&
              os_lin_scope_append_prop_pid(d, &props, pid);
    if (!ok) {
        d->message_iter_abandon_container(&it, &props);
        d->message_unref(msg);
        return NULL;
    }
    if (!d->message_iter_close_container(&it, &props) ||
        !d->message_iter_open_container(&it, SB_DBUS_TYPE_ARRAY, "(sa(sv))", &aux)) {
        d->message_unref(msg);
        return NULL;
    }
    if (!d->message_iter_close_container(&it, &aux)) {
        d->message_unref(msg);
        return NULL;
    }
    return msg;
}

static inline bool os_lin_scope_parse_job_removed(const SbDBusApi *d, SbDBusMessage *msg,
                                                  const char **out_job, const char **out_unit,
                                                  const char **out_result) {
    SbDBusMessageIter it;
    if (!d->message_iter_init(msg, &it)) return false;
    if (d->message_iter_get_arg_type(&it) != SB_DBUS_TYPE_UINT32) return false;
    if (!d->message_iter_next(&it) ||
        d->message_iter_get_arg_type(&it) != SB_DBUS_TYPE_OBJECT_PATH) return false;
    d->message_iter_get_basic(&it, out_job);
    if (!d->message_iter_next(&it) ||
        d->message_iter_get_arg_type(&it) != SB_DBUS_TYPE_STRING) return false;
    d->message_iter_get_basic(&it, out_unit);
    if (!d->message_iter_next(&it) ||
        d->message_iter_get_arg_type(&it) != SB_DBUS_TYPE_STRING) return false;
    d->message_iter_get_basic(&it, out_result);
    return true;
}

// Move `pid` into transient scope `unit` via StartTransientUnit and wait for JobRemoved so the
// child is inside the new cgroup before exec spawns any subprocesses (e.g. Electron zygotes).
// Pipelines Subscribe ahead of StartTransientUnit on one private connection under a single budget.
static inline bool os_lin_scope_place_pid_with_api(const SbDBusApi *d, const char *addr,
                                                   const char *unit, pid_t pid, int timeout_ms) {
    if (!d || !d->ready || !addr || !addr[0] || !unit || !unit[0] || pid <= 0) return false;
    uint64_t deadline_ns = os_lin_mono_ns() +
                           (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000000uLL;
    SbDBusError err;
    d->error_init(&err);
    SbDBusConnection *conn = d->connection_open_private(addr, &err);
    if (!conn) {
        d->error_free(&err);
        return false;
    }
    d->connection_set_exit_on_disconnect(conn, 0);

    SbDBusMessage *sub = d->message_new_method_call(
        OS_LIN_SD_DEST, OS_LIN_SD_PATH, OS_LIN_SD_IFACE, "Subscribe");
    if (sub) {
        (void)d->connection_send(conn, sub, NULL);
        d->message_unref(sub);
    }
    SbDBusMessage *call = os_lin_scope_build_start(d, unit, (uint32_t)pid);
    uint32_t start_serial = 0u;
    if (!call || !d->connection_send(conn, call, &start_serial) || start_serial == 0u) {
        if (call) d->message_unref(call);
        sb_dbus_close_private(d, &conn);
        return false;
    }
    d->message_unref(call);

    char job_path[256] = { 0 };
    bool got_reply = false, disconnected = false, ok = false;
    for (;;) {
        SbDBusMessage *msg;
        while ((msg = d->connection_pop_message(conn)) != NULL) {
            int mtype = d->message_get_type(msg);
            if ((mtype == SB_DBUS_MESSAGE_TYPE_METHOD_RETURN ||
                 mtype == SB_DBUS_MESSAGE_TYPE_ERROR) &&
                d->message_get_reply_serial(msg) == start_serial) {
                if (mtype == SB_DBUS_MESSAGE_TYPE_ERROR) {
                    d->message_unref(msg);
                    goto done;
                }
                SbDBusMessageIter it;
                const char *jp = NULL;
                if (!d->message_iter_init(msg, &it) ||
                    d->message_iter_get_arg_type(&it) != SB_DBUS_TYPE_OBJECT_PATH) {
                    d->message_unref(msg);
                    goto done;
                }
                d->message_iter_get_basic(&it, &jp);
                if (!jp || !jp[0] || strlen(jp) >= sizeof(job_path)) {
                    d->message_unref(msg);
                    goto done;
                }
                snprintf(job_path, sizeof(job_path), "%s", jp);
                got_reply = true;
            } else if (mtype == SB_DBUS_MESSAGE_TYPE_SIGNAL) {
                const char *iface = d->message_get_interface(msg);
                const char *member = d->message_get_member(msg);
                if (iface && member && strcmp(iface, OS_LIN_SD_IFACE) == 0 &&
                    strcmp(member, "JobRemoved") == 0) {
                    const char *jp = NULL, *ju = NULL, *jr = NULL;
                    if (os_lin_scope_parse_job_removed(d, msg, &jp, &ju, &jr)) {
                        bool match = (got_reply && jp && strcmp(jp, job_path) == 0) ||
                                     (ju && strcmp(ju, unit) == 0);
                        if (match) {
                            ok = (jr && strcmp(jr, "done") == 0);
                            d->message_unref(msg);
                            goto done;
                        }
                    }
                }
            }
            d->message_unref(msg);
        }
        if (disconnected || !d->connection_get_is_connected(conn)) break;
        uint64_t now = os_lin_mono_ns();
        if (now >= deadline_ns) break;
        int rem_ms = (int)((deadline_ns - now + 999999uLL) / 1000000uLL);
        if (!d->connection_read_write(conn, rem_ms)) disconnected = true;
    }
done:
    sb_dbus_close_private(d, &conn);
    return ok;
}

typedef struct {
    bool             active;
    const SbDBusApi *api;
    const char      *hint;
    int              pid_pipe[2];
    int              gate_pipe[2];
    char             addr[OS_LIN_SCOPE_ADDR_MAX];
} OsLinScopeGate;

static inline void os_lin_scope_close_fd(int *fd) {
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

static inline void os_lin_scope_gate_close_all(OsLinScopeGate *g) {
    if (!g) return;
    os_lin_scope_close_fd(&g->pid_pipe[0]);
    os_lin_scope_close_fd(&g->pid_pipe[1]);
    os_lin_scope_close_fd(&g->gate_pipe[0]);
    os_lin_scope_close_fd(&g->gate_pipe[1]);
    g->active = false;
}

static inline void os_lin_scope_gate_open_with_api(OsLinScopeGate *g, const SbDBusApi *api,
                                                   const char *hint, char *const argv[],
                                                   size_t argc, bool in_terminal) {
    g->active = false;
    g->api = NULL;
    g->hint = hint;
    g->pid_pipe[0] = g->pid_pipe[1] = -1;
    g->gate_pipe[0] = g->gate_pipe[1] = -1;
    g->addr[0] = '\0';
    if (!hint || !hint[0]) return;
    if (!in_terminal && os_lin_scope_is_wrapped(argv, argc)) return;
    if (!os_lin_scope_socket_addr(g->addr, sizeof(g->addr))) return;
    if (!api) api = os_lin_scope_dbus();
    if (!api || !api->ready) return;
    if (pipe2(g->pid_pipe, O_CLOEXEC) != 0) return;
    if (pipe2(g->gate_pipe, O_CLOEXEC) != 0) {
        os_lin_scope_gate_close_all(g);
        return;
    }
    g->api = api;
    g->active = true;
}

static inline void os_lin_scope_gate_open(OsLinScopeGate *g, const char *hint,
                                          char *const argv[], size_t argc, bool in_terminal) {
    os_lin_scope_gate_open_with_api(g, NULL, hint, argv, argc, in_terminal);
}

static inline void os_lin_scope_gate_mid_enter(OsLinScopeGate *g) {
    if (!g->active) return;
    os_lin_scope_close_fd(&g->pid_pipe[0]);
    os_lin_scope_close_fd(&g->gate_pipe[1]);
}

static inline void os_lin_scope_gate_mid_report(OsLinScopeGate *g, pid_t grand) {
    if (!g->active) return;
    if (grand > 0) os_lin_write_all_fd(g->pid_pipe[1], &grand, sizeof(grand));
    os_lin_scope_close_fd(&g->pid_pipe[1]);
    os_lin_scope_close_fd(&g->gate_pipe[0]);
}

static inline int os_lin_scope_gate_child_take(OsLinScopeGate *g) {
    if (!g->active) return -1;
    os_lin_scope_close_fd(&g->pid_pipe[1]);
    int gfd = os_lin_move_fd_above_stdio_cloexec(g->gate_pipe[0]);
    g->gate_pipe[0] = -1;
    return gfd;
}

static inline void os_lin_scope_gate_child_wait(int gfd) {
    if (gfd < 0) return;
    uint64_t deadline_ns = os_lin_mono_ns() +
                           (uint64_t)OS_LIN_SCOPE_CHILD_WAIT_MS * 1000000uLL;
    for (;;) {
        uint64_t now = os_lin_mono_ns();
        int rem_ms = (now < deadline_ns)
            ? (int)((deadline_ns - now + 999999uLL) / 1000000uLL) : 0;
        struct pollfd pfd = { .fd = gfd, .events = POLLIN };
        int pr = poll(&pfd, 1, rem_ms);
        if (pr < 0 && errno == EINTR) continue;
        if (pr > 0 && (pfd.revents & POLLIN)) {
            uint8_t b = 0;
            ssize_t r = read(gfd, &b, 1);
            if (r < 0 && errno == EINTR) continue;
        }
        break;
    }
    close(gfd);
}

static inline void os_lin_scope_gate_parent_enter(OsLinScopeGate *g) {
    if (!g->active) return;
    os_lin_scope_close_fd(&g->pid_pipe[1]);
    os_lin_scope_close_fd(&g->gate_pipe[0]);
}

static inline bool os_lin_scope_gate_parent_finish(OsLinScopeGate *g, bool mid_ok) {
    if (!g->active) return false;
    pid_t grand = -1;
    size_t got = 0u;
    uint8_t *dst = (uint8_t *)&grand;
    while (got < sizeof(grand)) {
        ssize_t r = read(g->pid_pipe[0], dst + got, sizeof(grand) - got);
        if (r > 0) { got += (size_t)r; continue; }
        if (r < 0 && errno == EINTR) continue;
        break;
    }
    os_lin_scope_close_fd(&g->pid_pipe[0]);
    bool placed = false;
    if (mid_ok && got == sizeof(grand) && grand > 0) {
        char unit[OS_LIN_SCOPE_UNIT_MAX];
        uint64_t seq = atomic_fetch_add(&g_os_lin_scope_seq, 1uLL);
        if (os_lin_scope_format_unit(g->hint, grand, seq, unit, sizeof(unit))) {
            placed = os_lin_scope_place_pid_with_api(
                g->api, g->addr, unit, grand, OS_LIN_SCOPE_TIMEOUT_MS);
            if (os_lin_debug_on()) {
                fprintf(stderr, "[switchblade] scope: unit=%s pid=%d placed=%d\n",
                        unit, (int)grand, placed ? 1 : 0);
            }
        }
    }
    os_lin_scope_close_fd(&g->gate_pipe[1]);
    g->active = false;
    return placed;
}
