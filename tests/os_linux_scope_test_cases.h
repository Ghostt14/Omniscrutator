// Focused tests for transient systemd --user scope placement on Linux (#1634).
// Included from tests/os_linux_test.c so it runs inside the existing os_linux_test suite.
#include "os_linux_scope.h"

static int scope_count_open_fds(void) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) return -1;
    int dfd = dirfd(d);
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (atoi(de->d_name) == dfd) continue;
        n++;
    }
    closedir(d);
    return n;
}

static void scope_write_file(const char *path, const char *body, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    size_t len = strlen(body);
    os_lin_write_all_fd(fd, body, len);
    CHECK(fchmod(fd, mode) == 0);
    CHECK(close(fd) == 0);
}

static void scope_restore_env(const char *name, const char *val) {
    if (val) CHECK(setenv(name, val, 1) == 0);
    else CHECK(unsetenv(name) == 0);
}

static void test_scope_unit_sanitization(void) {
    char u[OS_LIN_SCOPE_UNIT_MAX];
    CHECK(os_lin_scope_format_unit("/usr/share/applications/org.mozilla.firefox.desktop",
                                   1234, 7uLL, u, sizeof(u)));
    CHECK(strcmp(u, "app-switchblade-org.mozilla.firefox-1234-7.scope") == 0);

    CHECK(os_lin_scope_format_unit("/opt/my-cool app\\v2.desktop", 42, 1uLL, u, sizeof(u)));
    CHECK(strcmp(u, "app-switchblade-my_cool_app_v2-42-1.scope") == 0);

    // Multi-byte UTF-8 collapses to a single '_', leading/trailing '_' and '.' are trimmed.
    CHECK(os_lin_scope_format_unit("/tmp/--.caf\xc3\xa9-app.--.desktop", 9, 2uLL, u, sizeof(u)));
    CHECK(strcmp(u, "app-switchblade-caf_app-9-2.scope") == 0);

    // Trailing slash, bare ".desktop", empty, NULL, and all-punctuation fall back to "app".
    CHECK(os_lin_scope_format_unit("/usr/bin/foo-bar///", 5, 3uLL, u, sizeof(u)));
    CHECK(strcmp(u, "app-switchblade-foo_bar-5-3.scope") == 0);
    const char *empties[] = { NULL, "", "/", "///", ".desktop", "/a/.desktop", "---", "...", "   " };
    for (size_t i = 0u; i < sizeof(empties) / sizeof(empties[0]); i++) {
        CHECK(os_lin_scope_format_unit(empties[i], 11, 4uLL, u, sizeof(u)));
        CHECK(strcmp(u, "app-switchblade-app-11-4.scope") == 0);
    }

    // Long name truncated to 64 chars; full unit always fits strictly inside 128 bytes.
    char long_hint[256];
    memset(long_hint, 'a', 200);
    memcpy(long_hint + 200, ".desktop", 9);
    CHECK(os_lin_scope_format_unit(long_hint, INT_MAX, UINT64_MAX, u, sizeof(u)));
    CHECK(strlen(u) < OS_LIN_SCOPE_UNIT_MAX);
    const char *pfx = "app-switchblade-";
    CHECK(strncmp(u, pfx, strlen(pfx)) == 0);
    const char *app = u + strlen(pfx);
    const char *dash = strchr(app, '-');
    CHECK(dash != NULL && (size_t)(dash - app) == OS_LIN_SCOPE_APP_MAX);
    for (const char *p = app; p < dash; p++) {
        CHECK(os_lin_scope_char_ok((unsigned char)*p));
    }

    // Invalid pid and undersized buffer rejected.
    CHECK(!os_lin_scope_format_unit("foo", 0, 1uLL, u, sizeof(u)));
    CHECK(!os_lin_scope_format_unit("foo", -5, 1uLL, u, sizeof(u)));
    CHECK(!os_lin_scope_format_unit("foo", 1, 1uLL, u, 64u));
}

static void test_scope_is_wrapped(void) {
    char *w1[] = { (char *)"systemd-run", (char *)"--user", NULL };
    char *w2[] = { (char *)"/usr/bin/systemd-run", (char *)"--scope", NULL };
    char *w3[] = { (char *)"uwsm", (char *)"app", (char *)"--", (char *)"foot", NULL };
    char *w4[] = { (char *)"/usr/bin/uwsm-app", (char *)"--", (char *)"foot", NULL };
    char *w5[] = { (char *)"env", (char *)"FOO=1", (char *)"systemd-run", (char *)"x", NULL };
    char *w6[] = { (char *)"/usr/bin/env", (char *)"-u", (char *)"BAR", (char *)"/bin/uwsm", NULL };
    CHECK(os_lin_scope_is_wrapped(w1, 2u));
    CHECK(os_lin_scope_is_wrapped(w2, 0u));
    CHECK(os_lin_scope_is_wrapped(w3, 4u));
    CHECK(os_lin_scope_is_wrapped(w4, 3u));
    CHECK(os_lin_scope_is_wrapped(w5, 4u));
    CHECK(os_lin_scope_is_wrapped(w6, 4u));

    char *n1[] = { (char *)"firefox", NULL };
    char *n2[] = { (char *)"env", (char *)"FOO=1", (char *)"firefox", NULL };
    char *n3[] = { (char *)"systemd-run-helper", NULL };
    char *n4[] = { (char *)"uwsm2", NULL };
    char *n5[] = { NULL };
    CHECK(!os_lin_scope_is_wrapped(n1, 1u));
    CHECK(!os_lin_scope_is_wrapped(n2, 3u));
    CHECK(!os_lin_scope_is_wrapped(n3, 1u));
    CHECK(!os_lin_scope_is_wrapped(n4, 1u));
    CHECK(!os_lin_scope_is_wrapped(n5, 0u));
    CHECK(!os_lin_scope_is_wrapped(NULL, 0u));
}

static int scope_bind_unix(const char *sock_path) {
    unlink(sock_path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(fd >= 0);
    struct sockaddr_un su;
    memset(&su, 0, sizeof(su));
    su.sun_family = AF_UNIX;
    CHECK(strlen(sock_path) < sizeof(su.sun_path));
    snprintf(su.sun_path, sizeof(su.sun_path), "%s", sock_path);
    CHECK(bind(fd, (struct sockaddr *)&su, sizeof(su)) == 0);
    CHECK(listen(fd, 4) == 0);
    return fd;
}

typedef struct {
    int lfd;
    int stop_r;
} ScopeHangCtx;

static void *scope_hang_server(void *arg) {
    ScopeHangCtx *c = (ScopeHangCtx *)arg;
    int cfd = -1;
    for (;;) {
        struct pollfd pfds[2] = {
            { .fd = c->stop_r, .events = POLLIN },
            { .fd = c->lfd, .events = POLLIN },
        };
        int pr = poll(pfds, 2, 2000);
        if (pr <= 0 || (pfds[0].revents & (POLLIN | POLLHUP))) break;
        if (pfds[1].revents & POLLIN) {
            int nfd = accept4(c->lfd, NULL, NULL, SOCK_CLOEXEC);
            if (nfd >= 0) {
                if (cfd >= 0) close(cfd);
                cfd = nfd;
            }
        }
    }
    if (cfd >= 0) close(cfd);
    return NULL;
}

// Minimal runtime-loaded DBusServer bindings to run a real peer-to-peer mock systemd --user
// without adding -ldbus-1 or <dbus/dbus.h> to os_linux_test.
typedef struct SbDBusServer SbDBusServer;
typedef struct SbDBusWatch SbDBusWatch;
typedef void (*SbNewConnFn)(SbDBusServer *, SbDBusConnection *, void *);
typedef sb_dbus_bool_t (*SbAddWatchFn)(SbDBusWatch *, void *);
typedef void (*SbWatchFn)(SbDBusWatch *, void *);
typedef void (*SbFreeFn)(void *);

typedef struct {
    SbDBusApi     d;
    SbDBusServer *(*server_listen)(const char *addr, SbDBusError *err);
    void          (*server_disconnect)(SbDBusServer *s);
    void          (*server_unref)(SbDBusServer *s);
    void          (*server_set_new_conn)(SbDBusServer *s, SbNewConnFn fn, void *data, SbFreeFn free_fn);
    sb_dbus_bool_t (*server_set_watch_fns)(SbDBusServer *s, SbAddWatchFn add, SbWatchFn rem,
                                           SbWatchFn tog, void *data, SbFreeFn free_fn);
    int           (*watch_get_unix_fd)(SbDBusWatch *w);
    sb_dbus_bool_t (*watch_handle)(SbDBusWatch *w, unsigned int flags);
    SbDBusConnection *(*conn_ref)(SbDBusConnection *c);
} ScopeSrvApi;

static bool scope_srv_api_load(ScopeSrvApi *a) {
    memset(a, 0, sizeof(*a));
    if (!sb_dbus_load(&a->d, "libdbus-1.so.3")) return false;
    void *dl = dlopen("libdbus-1.so.3", RTLD_LAZY | RTLD_LOCAL);
    if (!dl) return false;
    return sb_dbus_bind(dl, "dbus_server_listen", &a->server_listen, sizeof(a->server_listen)) &&
           sb_dbus_bind(dl, "dbus_server_disconnect", &a->server_disconnect, sizeof(a->server_disconnect)) &&
           sb_dbus_bind(dl, "dbus_server_unref", &a->server_unref, sizeof(a->server_unref)) &&
           sb_dbus_bind(dl, "dbus_server_set_new_connection_function", &a->server_set_new_conn, sizeof(a->server_set_new_conn)) &&
           sb_dbus_bind(dl, "dbus_server_set_watch_functions", &a->server_set_watch_fns, sizeof(a->server_set_watch_fns)) &&
           sb_dbus_bind(dl, "dbus_watch_get_unix_fd", &a->watch_get_unix_fd, sizeof(a->watch_get_unix_fd)) &&
           sb_dbus_bind(dl, "dbus_watch_handle", &a->watch_handle, sizeof(a->watch_handle)) &&
           sb_dbus_bind(dl, "dbus_connection_ref", &a->conn_ref, sizeof(a->conn_ref));
}

typedef enum {
    SCOPE_MOCK_OK_DELAYED = 0,
    SCOPE_MOCK_OK_FAST,
    SCOPE_MOCK_ERROR,
    SCOPE_MOCK_NO_JOB_REMOVED,
} ScopeMockMode;

typedef struct {
    ScopeSrvApi      *api;
    SbDBusServer     *srv;
    SbDBusWatch      *watch;
    int               listen_fd;
    SbDBusConnection *conn;
    int               stop_pipe[2];
    pthread_t         th;
    ScopeMockMode     mode;
    char              marker_path[512];
    int               conns;
    int               sub_calls;
    int               start_calls;
    bool              marker_absent_before_job_removed;
    bool              props_valid;
    bool              aux_empty;
    char              unit[256];
    char              start_mode[64];
    char              slice[64];
    char              collect_mode[64];
    uint32_t          pid;
    int               pid_count;
} ScopeMock;

static sb_dbus_bool_t scope_mock_add_watch(SbDBusWatch *w, void *data) {
    ScopeMock *m = (ScopeMock *)data;
    m->watch = w;
    m->listen_fd = m->api->watch_get_unix_fd(w);
    return 1;
}
static void scope_mock_rem_watch(SbDBusWatch *w, void *data) {
    ScopeMock *m = (ScopeMock *)data;
    if (m->watch == w) { m->watch = NULL; m->listen_fd = -1; }
}
static void scope_mock_new_conn(SbDBusServer *s, SbDBusConnection *c, void *data) {
    (void)s;
    ScopeMock *m = (ScopeMock *)data;
    m->conns++;
    if (m->conn) sb_dbus_close_private(&m->api->d, &m->conn);
    m->conn = m->api->conn_ref(c);
    m->api->d.connection_set_exit_on_disconnect(m->conn, 0);
}

static void scope_mock_parse_start(ScopeMock *m, SbDBusMessage *msg) {
    const SbDBusApi *d = &m->api->d;
    SbDBusMessageIter it, props, aux;
    if (!d->message_iter_init(msg, &it)) return;
    if (d->message_iter_get_arg_type(&it) != SB_DBUS_TYPE_STRING) return;
    const char *u = NULL, *md = NULL;
    d->message_iter_get_basic(&it, &u);
    if (u) snprintf(m->unit, sizeof(m->unit), "%s", u);
    if (!d->message_iter_next(&it) || d->message_iter_get_arg_type(&it) != SB_DBUS_TYPE_STRING) return;
    d->message_iter_get_basic(&it, &md);
    if (md) snprintf(m->start_mode, sizeof(m->start_mode), "%s", md);
    if (!d->message_iter_next(&it) || d->message_iter_get_arg_type(&it) != SB_DBUS_TYPE_ARRAY) return;
    d->message_iter_recurse(&it, &props);
    int seen = 0;
    while (d->message_iter_get_arg_type(&props) == SB_DBUS_TYPE_STRUCT) {
        SbDBusMessageIter st, var;
        d->message_iter_recurse(&props, &st);
        if (d->message_iter_get_arg_type(&st) != SB_DBUS_TYPE_STRING) return;
        const char *k = NULL;
        d->message_iter_get_basic(&st, &k);
        if (!d->message_iter_next(&st) || d->message_iter_get_arg_type(&st) != SB_DBUS_TYPE_VARIANT) return;
        d->message_iter_recurse(&st, &var);
        if (k && strcmp(k, "Slice") == 0 && d->message_iter_get_arg_type(&var) == SB_DBUS_TYPE_STRING) {
            const char *v = NULL;
            d->message_iter_get_basic(&var, &v);
            if (v) snprintf(m->slice, sizeof(m->slice), "%s", v);
            seen |= 1;
        } else if (k && strcmp(k, "CollectMode") == 0 && d->message_iter_get_arg_type(&var) == SB_DBUS_TYPE_STRING) {
            const char *v = NULL;
            d->message_iter_get_basic(&var, &v);
            if (v) snprintf(m->collect_mode, sizeof(m->collect_mode), "%s", v);
            seen |= 2;
        } else if (k && strcmp(k, "PIDs") == 0 && d->message_iter_get_arg_type(&var) == SB_DBUS_TYPE_ARRAY) {
            SbDBusMessageIter arr;
            d->message_iter_recurse(&var, &arr);
            while (d->message_iter_get_arg_type(&arr) == SB_DBUS_TYPE_UINT32) {
                uint32_t p = 0;
                d->message_iter_get_basic(&arr, &p);
                if (m->pid_count == 0) m->pid = p;
                m->pid_count++;
                d->message_iter_next(&arr);
            }
            seen |= 4;
        }
        d->message_iter_next(&props);
    }
    m->props_valid = (seen == 7);
    if (!d->message_iter_next(&it) || d->message_iter_get_arg_type(&it) != SB_DBUS_TYPE_ARRAY) return;
    d->message_iter_recurse(&it, &aux);
    m->aux_empty = (d->message_iter_get_arg_type(&aux) == SB_DBUS_TYPE_INVALID);
}

static void scope_mock_handle_msg(ScopeMock *m, SbDBusMessage *msg) {
    const SbDBusApi *d = &m->api->d;
    if (d->message_get_type(msg) != SB_DBUS_MESSAGE_TYPE_METHOD_CALL) return;
    const char *member = d->message_get_member(msg);
    if (!member) return;
    if (strcmp(member, "Subscribe") == 0) {
        m->sub_calls++;
        sb_dbus_send_and_unref(d, m->conn, d->message_new_method_return(msg));
        d->connection_flush(m->conn);
        return;
    }
    if (strcmp(member, "StartTransientUnit") != 0) return;
    m->start_calls++;
    scope_mock_parse_start(m, msg);
    if (m->mode == SCOPE_MOCK_ERROR) {
        sb_dbus_send_error(d, m->conn, msg, "org.freedesktop.systemd1.UnitExists", "mock error");
        d->connection_flush(m->conn);
        return;
    }
    const char *job = "/org/freedesktop/systemd1/job/42";
    SbDBusMessage *rep = d->message_new_method_return(msg);
    SbDBusMessageIter it;
    d->message_iter_init_append(rep, &it);
    (void)d->message_iter_append_basic(&it, SB_DBUS_TYPE_OBJECT_PATH, &job);
    sb_dbus_send_and_unref(d, m->conn, rep);
    d->connection_flush(m->conn);
    if (m->mode == SCOPE_MOCK_NO_JOB_REMOVED) return;
    if (m->mode == SCOPE_MOCK_OK_DELAYED) {
        sleep_ms(60);
        if (m->marker_path[0]) {
            m->marker_absent_before_job_removed = (access(m->marker_path, F_OK) != 0);
        }
    }
    SbDBusMessage *sig = d->message_new_signal(OS_LIN_SD_PATH, OS_LIN_SD_IFACE, "JobRemoved");
    uint32_t jid = 42u;
    const char *up = m->unit;
    const char *res = "done";
    d->message_iter_init_append(sig, &it);
    (void)d->message_iter_append_basic(&it, SB_DBUS_TYPE_UINT32, &jid);
    (void)d->message_iter_append_basic(&it, SB_DBUS_TYPE_OBJECT_PATH, &job);
    (void)d->message_iter_append_basic(&it, SB_DBUS_TYPE_STRING, &up);
    (void)d->message_iter_append_basic(&it, SB_DBUS_TYPE_STRING, &res);
    sb_dbus_send_and_unref(d, m->conn, sig);
    d->connection_flush(m->conn);
}

static void *scope_mock_main(void *arg) {
    ScopeMock *m = (ScopeMock *)arg;
    const SbDBusApi *d = &m->api->d;
    for (;;) {
        struct pollfd pfds[2];
        nfds_t nfds = 0;
        pfds[nfds++] = (struct pollfd){ .fd = m->stop_pipe[0], .events = POLLIN };
        int lidx = -1;
        if (m->listen_fd >= 0) {
            lidx = (int)nfds;
            pfds[nfds++] = (struct pollfd){ .fd = m->listen_fd, .events = POLLIN };
        }
        int pr = poll(pfds, nfds, m->conn ? 0 : 20);
        if (pr < 0 && errno == EINTR) continue;
        if (pfds[0].revents & (POLLIN | POLLHUP)) break;
        if (lidx >= 0 && (pfds[lidx].revents & POLLIN) && m->watch) {
            (void)m->api->watch_handle(m->watch, 1u); // DBUS_WATCH_READABLE
        }
        if (m->conn) {
            // Let libdbus drive both SASL auth and message framing (including outgoing auth bytes).
            (void)d->connection_read_write(m->conn, 5);
            SbDBusMessage *msg;
            while ((msg = d->connection_pop_message(m->conn)) != NULL) {
                scope_mock_handle_msg(m, msg);
                d->message_unref(msg);
            }
            if (!d->connection_get_is_connected(m->conn)) {
                sb_dbus_close_private(d, &m->conn);
            }
        }
    }
    if (m->conn) sb_dbus_close_private(d, &m->conn);
    return NULL;
}

static void scope_mock_start(ScopeMock *m, ScopeSrvApi *api, const char *sock_path,
                             ScopeMockMode mode, const char *marker) {
    memset(m, 0, sizeof(*m));
    m->api = api;
    m->listen_fd = -1;
    m->mode = mode;
    if (marker) snprintf(m->marker_path, sizeof(m->marker_path), "%s", marker);
    unlink(sock_path);
    char addr[640];
    snprintf(addr, sizeof(addr), "unix:path=%s", sock_path);
    SbDBusError err;
    api->d.error_init(&err);
    m->srv = api->server_listen(addr, &err);
    if (!m->srv) {
        fprintf(stderr, "dbus_server_listen failed: %s\n", err.message ? err.message : "?");
        api->d.error_free(&err);
        CHECK(m->srv != NULL);
    }
    CHECK(api->server_set_watch_fns(m->srv, scope_mock_add_watch, scope_mock_rem_watch, NULL, m, NULL));
    api->server_set_new_conn(m->srv, scope_mock_new_conn, m, NULL);
    CHECK(pipe2(m->stop_pipe, O_CLOEXEC) == 0);
    CHECK(pthread_create(&m->th, NULL, scope_mock_main, m) == 0);
}

static void scope_mock_stop(ScopeMock *m, const char *sock_path) {
    close(m->stop_pipe[1]);
    CHECK(pthread_join(m->th, NULL) == 0);
    close(m->stop_pipe[0]);
    m->api->server_disconnect(m->srv);
    m->api->server_unref(m->srv);
    m->srv = NULL;
    unlink(sock_path);
}

static void test_systemd_scope(const char *root) {
    test_scope_unit_sanitization();
    test_scope_is_wrapped();

    char *saved_rt = getenv("XDG_RUNTIME_DIR") ? strdup(getenv("XDG_RUNTIME_DIR")) : NULL;
    char *saved_path = getenv("PATH") ? strdup(getenv("PATH")) : NULL;

    char base[256], rt[300], sddir[340], sock[384], bin[300], wd[300], outp[300];
    snprintf(base, sizeof(base), "%s/sc", root);
    snprintf(rt, sizeof(rt), "%s/rt", base);
    snprintf(sddir, sizeof(sddir), "%s/systemd", rt);
    snprintf(sock, sizeof(sock), "%s/private", sddir);
    snprintf(bin, sizeof(bin), "%s/bin", base);
    snprintf(wd, sizeof(wd), "%s/wd", base);
    snprintf(outp, sizeof(outp), "%s/out.txt", base);
    CHECK(mkdir(base, 0700) == 0 && mkdir(rt, 0700) == 0 && mkdir(sddir, 0700) == 0);
    CHECK(mkdir(bin, 0700) == 0 && mkdir(wd, 0700) == 0);

    // Socket address probing: unset, relative, missing, regular file, and percent-encoded path.
    char addr[OS_LIN_SCOPE_ADDR_MAX];
    unsetenv("XDG_RUNTIME_DIR");
    CHECK(!os_lin_scope_socket_addr(addr, sizeof(addr)));
    setenv("XDG_RUNTIME_DIR", "relative/dir", 1);
    CHECK(!os_lin_scope_socket_addr(addr, sizeof(addr)));
    setenv("XDG_RUNTIME_DIR", rt, 1);
    CHECK(!os_lin_scope_socket_addr(addr, sizeof(addr)));
    scope_write_file(sock, "not-a-socket", 0600);
    CHECK(!os_lin_scope_socket_addr(addr, sizeof(addr)));
    unlink(sock);

    char sp_rt[300], sp_sd[340], sp_sock[384];
    snprintf(sp_rt, sizeof(sp_rt), "%s/r t,1", base);
    snprintf(sp_sd, sizeof(sp_sd), "%s/systemd", sp_rt);
    snprintf(sp_sock, sizeof(sp_sock), "%s/private", sp_sd);
    CHECK(mkdir(sp_rt, 0700) == 0 && mkdir(sp_sd, 0700) == 0);
    int sp_fd = scope_bind_unix(sp_sock);
    setenv("XDG_RUNTIME_DIR", sp_rt, 1);
    CHECK(os_lin_scope_socket_addr(addr, sizeof(addr)));
    CHECK(strstr(addr, "r%20t%2c1/systemd/private") != NULL);

    // Missing libdbus-1: fails open with zero extra fds opened.
    SbDBusApi bad_api;
    CHECK(!sb_dbus_load(&bad_api, "libdbus-1-does-not-exist.so.999"));
    CHECK(!os_lin_scope_place_pid_with_api(&bad_api, addr, "app-switchblade-x-1-1.scope", 1, 50));
    OsLinScopeGate bad_gate;
    char *dummy_argv[] = { (char *)"demo-app", NULL };
    int fds0 = scope_count_open_fds();
    os_lin_scope_gate_open_with_api(&bad_gate, &bad_api, "demo.desktop", dummy_argv, 1u, false);
    CHECK(!bad_gate.active && scope_count_open_fds() == fds0);
    close(sp_fd);
    unlink(sp_sock);

    // Helper script records PID, cwd, env, and argv atomically via rename.
    char app_script[768], desk[340], desk_body[768], buf[1024];
    snprintf(app_script, sizeof(app_script),
             "#!/bin/sh\n"
             "printf 'pid=%%s|cwd=%%s|env=%%s|a1=%%s|a2=%%s' \"$$\" \"$(pwd)\" "
             "\"${SB_SCOPE_ENV-}\" \"${1-}\" \"${2-}\" > '%s.tmp'\n"
             "/bin/mv '%s.tmp' '%s'\n", outp, outp, outp);
    write_script(bin, "demo-app", app_script);
    snprintf(desk, sizeof(desk), "%s/my-cool-app.desktop", base);
    snprintf(desk_body, sizeof(desk_body),
             "[Desktop Entry]\nType=Application\nName=My Cool App\n"
             "Path=%s\nExec=demo-app --flag \"hello world\"\n", wd);
    scope_write_file(desk, desk_body, 0600);
    setenv("PATH", bin, 1);
    setenv("SB_SCOPE_ENV", "keep-me", 1);

    // 1. Missing systemd --user (unset XDG_RUNTIME_DIR and missing socket): direct launch succeeds.
    char want_tail[512];
    snprintf(want_tail, sizeof(want_tail), "|cwd=%s|env=keep-me|a1=--flag|a2=hello world", wd);
    unsetenv("XDG_RUNTIME_DIR");
    unlink(outp);
    CHECK(switchblade_mac_open_app_url((const uint8_t *)desk, strlen(desk)) == 1u);
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0 && strstr(buf, want_tail) != NULL);

    setenv("XDG_RUNTIME_DIR", rt, 1);
    unlink(outp);
    CHECK(switchblade_mac_open_app_url((const uint8_t *)desk, strlen(desk)) == 1u);
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0 && strstr(buf, want_tail) != NULL);

    // 2. Hung AF_UNIX socket (never completes D-Bus auth): bounded timeout, app still launches.
    int hang_lfd = scope_bind_unix(sock);
    int hang_stop[2];
    CHECK(pipe2(hang_stop, O_CLOEXEC) == 0);
    ScopeHangCtx hctx = { .lfd = hang_lfd, .stop_r = hang_stop[0] };
    pthread_t hth;
    CHECK(pthread_create(&hth, NULL, scope_hang_server, &hctx) == 0);
    unlink(outp);
    uint64_t t0 = os_lin_mono_ns();
    CHECK(switchblade_mac_open_app_url((const uint8_t *)desk, strlen(desk)) == 1u);
    uint64_t elapsed_ms = (os_lin_mono_ns() - t0) / 1000000uLL;
    CHECK(elapsed_ms < 1500uLL);
    CHECK(wait_for_file(outp, 2000));
    CHECK(read_file_str(outp, buf, sizeof(buf)) > 0 && strstr(buf, want_tail) != NULL);
    close(hang_stop[1]);
    CHECK(pthread_join(hth, NULL) == 0);
    close(hang_stop[0]);
    close(hang_lfd);
    unlink(sock);

    // 3. Real peer-to-peer DBusServer mock of systemd --user (when libdbus-1.so.3 is present).
    ScopeSrvApi sapi;
    if (scope_srv_api_load(&sapi)) {
        int fds_before = scope_count_open_fds();
        ScopeMock mock;

        // 3a. Happy path: exact StartTransientUnit args, child waits for JobRemoved before exec.
        unlink(outp);
        scope_mock_start(&mock, &sapi, sock, SCOPE_MOCK_OK_DELAYED, outp);
        CHECK(switchblade_mac_open_app_url((const uint8_t *)desk, strlen(desk)) == 1u);
        CHECK(wait_for_file(outp, 2000));
        scope_mock_stop(&mock, sock);
        CHECK(read_file_str(outp, buf, sizeof(buf)) > 0 && strstr(buf, want_tail) != NULL);
        unsigned int child_pid = 0u;
        CHECK(sscanf(buf, "pid=%u|", &child_pid) == 1 && child_pid > 0u);
        CHECK(mock.conns == 1 && mock.sub_calls == 1 && mock.start_calls == 1);
        CHECK(mock.props_valid && mock.aux_empty);
        CHECK(strcmp(mock.start_mode, "fail") == 0);
        CHECK(strcmp(mock.slice, "app.slice") == 0);
        CHECK(strcmp(mock.collect_mode, "inactive-or-failed") == 0);
        CHECK(mock.pid_count == 1 && mock.pid == child_pid);
        char want_pfx[128];
        snprintf(want_pfx, sizeof(want_pfx), "app-switchblade-my_cool_app-%u-", child_pid);
        CHECK(strncmp(mock.unit, want_pfx, strlen(want_pfx)) == 0);
        CHECK(strlen(mock.unit) > 6u && strcmp(mock.unit + strlen(mock.unit) - 6u, ".scope") == 0);
        CHECK(mock.marker_absent_before_job_removed);

        // 3b. Error reply: fails open immediately and still launches app.
        unlink(outp);
        scope_mock_start(&mock, &sapi, sock, SCOPE_MOCK_ERROR, NULL);
        t0 = os_lin_mono_ns();
        CHECK(switchblade_mac_open_app_url((const uint8_t *)desk, strlen(desk)) == 1u);
        CHECK((os_lin_mono_ns() - t0) / 1000000uLL < 1000uLL);
        CHECK(wait_for_file(outp, 2000));
        scope_mock_stop(&mock, sock);
        CHECK(mock.start_calls == 1);
        CHECK(read_file_str(outp, buf, sizeof(buf)) > 0 && strstr(buf, want_tail) != NULL);

        // 3c. Missing JobRemoved: bounded 200 ms timeout, fails open and still launches app.
        unlink(outp);
        scope_mock_start(&mock, &sapi, sock, SCOPE_MOCK_NO_JOB_REMOVED, NULL);
        t0 = os_lin_mono_ns();
        CHECK(switchblade_mac_open_app_url((const uint8_t *)desk, strlen(desk)) == 1u);
        CHECK((os_lin_mono_ns() - t0) / 1000000uLL < 1500uLL);
        CHECK(wait_for_file(outp, 2000));
        scope_mock_stop(&mock, sock);
        CHECK(mock.start_calls == 1);
        CHECK(read_file_str(outp, buf, sizeof(buf)) > 0 && strstr(buf, want_tail) != NULL);

        // 3d. Already-wrapped systemd-run / uwsm: skipped with zero D-Bus connections.
        write_script(bin, "systemd-run", app_script);
        write_script(bin, "uwsm", app_script);
        char wdesk[340];
        snprintf(wdesk, sizeof(wdesk), "%s/wrapped.desktop", base);
        scope_write_file(wdesk, "[Desktop Entry]\nType=Application\nName=W\nExec=systemd-run --user ok\n", 0600);
        unlink(outp);
        scope_mock_start(&mock, &sapi, sock, SCOPE_MOCK_OK_FAST, NULL);
        CHECK(switchblade_mac_open_app_url((const uint8_t *)wdesk, strlen(wdesk)) == 1u);
        CHECK(wait_for_file(outp, 2000));
        scope_write_file(wdesk, "[Desktop Entry]\nType=Application\nName=W\nExec=uwsm app ok\n", 0600);
        unlink(outp);
        CHECK(switchblade_mac_open_app_url((const uint8_t *)wdesk, strlen(wdesk)) == 1u);
        CHECK(wait_for_file(outp, 2000));
        scope_mock_stop(&mock, sock);
        CHECK(mock.conns == 0 && mock.start_calls == 0);

        // 3e. Direct executable shebang script is placed in its own scope.
        char run_me[340];
        snprintf(run_me, sizeof(run_me), "%s/run-me", base);
        scope_write_file(run_me, app_script, 0700);
        unlink(outp);
        scope_mock_start(&mock, &sapi, sock, SCOPE_MOCK_OK_FAST, NULL);
        CHECK(switchblade_mac_open_app_url((const uint8_t *)run_me, strlen(run_me)) == 1u);
        CHECK(wait_for_file(outp, 2000));
        scope_mock_stop(&mock, sock);
        CHECK(read_file_str(outp, buf, sizeof(buf)) > 0);
        CHECK(sscanf(buf, "pid=%u|", &child_pid) == 1 && mock.pid == child_pid);
        CHECK(strncmp(mock.unit, "app-switchblade-run_me-", 23u) == 0);

        // 3f. open_url (linux_spawn_detached_watched) is scoped without leaking the URL in the unit.
        write_script(bin, "xdg-open", app_script);
        unlink(outp);
        scope_mock_start(&mock, &sapi, sock, SCOPE_MOCK_OK_FAST, NULL);
        const char *u = "https://example.com/secret-token";
        CHECK(switchblade_mac_open_url((const uint8_t *)u, strlen(u)) == 1u);
        CHECK(wait_for_file(outp, 2000));
        scope_mock_stop(&mock, sock);
        CHECK(mock.start_calls == 1 && mock.props_valid);
        CHECK(strncmp(mock.unit, "app-switchblade-xdg_open-", 25u) == 0);
        CHECK(strstr(mock.unit, "secret") == NULL);
        CHECK(read_file_str(outp, buf, sizeof(buf)) > 0 && strstr(buf, u) != NULL);

        CHECK(scope_count_open_fds() == fds_before);
    }

    unsetenv("SB_SCOPE_ENV");
    scope_restore_env("PATH", saved_path);
    scope_restore_env("XDG_RUNTIME_DIR", saved_rt);
    free(saved_path);
    free(saved_rt);
    printf("PASS test_systemd_scope\n");
}
