// Lazy, non-blocking Linux AT-SPI2 D-Bus provider (libs/gui2/linux/a11y_linux_atspi.h).
// Included solely by window_host_linux.c so build.sh and DT_NEEDED stay unchanged.
// Runs all D-Bus I/O on a dedicated background thread; no-ops cleanly when
// NO_AT_BRIDGE=1, DBUS_SESSION_BUS_ADDRESS is unset, or libdbus-1.so.3 is absent.
#pragma once

#include "a11y_linux_proto.h"
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/eventfd.h>
#include <unistd.h>

#define SB_A11Y_BUS_NAME       "org.a11y.Bus"
#define SB_A11Y_BUS_PATH       "/org/a11y/bus"
#define SB_A11Y_STATUS_IFACE   "org.a11y.Status"
#define SB_A11Y_REGISTRY_NAME  "org.a11y.atspi.Registry"
#define SB_A11Y_ANNOUNCE_CAP   32u
#define SB_A11Y_CALL_TIMEOUT   500

typedef struct SbA11yAnnounce {
    char *text;
    bool  polite;
} SbA11yAnnounce;

typedef struct SbA11yRuntime {
    pthread_mutex_t mu;
    bool            started;
    bool            stop;
    bool            atexit_registered;
    atomic_bool     disabled;
    atomic_bool     active;
    int             wake_fd;
    pthread_t       thread;
    SbDBusApi       dbus;
    char           *session_addr;
    const char     *soname_override;

    uint64_t        host;
    SbA11yTree      staged;
    uint64_t        staged_gen;

    SbA11yAnnounce  ann[SB_A11Y_ANNOUNCE_CAP];
    uint32_t        ann_head;
    uint32_t        ann_count;
} SbA11yRuntime;

static SbA11yRuntime g_sb_a11y = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .wake_fd = -1,
};

#ifdef SB_A11Y_TEST_HOOK
typedef void (*SbA11yTestPostDispatchFn)(const SbDBusApi *d, SbDBusConnection *atspi,
                                         const char *last_method);
static _Atomic(SbA11yTestPostDispatchFn) g_sb_a11y_test_post_dispatch = NULL;
#endif

static inline bool sb_a11y_env_disabled(void) {
    const char *no_at = getenv("NO_AT_BRIDGE");
    if (no_at && strcmp(no_at, "1") == 0) return true;
    const char *addr = getenv("DBUS_SESSION_BUS_ADDRESS");
    return !addr || !addr[0];
}

static inline void sb_a11y_wake(int fd) {
    if (fd < 0) return;
    uint64_t one = 1uLL;
    ssize_t r = write(fd, &one, sizeof(one));
    (void)r;
}

static inline void sb_a11y_drain_wake(int fd) {
    if (fd < 0) return;
    uint64_t v = 0;
    while (read(fd, &v, sizeof(v)) > 0) {}
}

static inline void sb_a11y_clear_ann_locked(SbA11yRuntime *rt) {
    for (uint32_t i = 0; i < rt->ann_count; i++) {
        uint32_t s = (rt->ann_head + i) % SB_A11Y_ANNOUNCE_CAP;
        free(rt->ann[s].text);
        rt->ann[s].text = NULL;
    }
    rt->ann_head = 0u;
    rt->ann_count = 0u;
}

static inline SbDBusConnection *sb_a11y_open_bus(const SbDBusApi *d, const char *addr) {
    if (!addr || !addr[0]) return NULL;
    SbDBusError err;
    d->error_init(&err);
    SbDBusConnection *conn = d->connection_open_private(addr, &err);
    if (!conn || d->error_is_set(&err)) {
        d->error_free(&err);
        if (conn) sb_dbus_close_private(d, &conn);
        return NULL;
    }
    d->connection_set_exit_on_disconnect(conn, 0u);
    if (!d->bus_register(conn, &err) || d->error_is_set(&err)) {
        d->error_free(&err);
        sb_dbus_close_private(d, &conn);
        return NULL;
    }
    return conn;
}

static inline bool sb_a11y_query_status_bool(const SbDBusApi *d, SbDBusConnection *sess,
                                             const char *prop, bool *out) {
    SbDBusMessage *call = d->message_new_method_call(
        SB_A11Y_BUS_NAME, SB_A11Y_BUS_PATH, SB_IFACE_PROPS, "Get");
    if (!call) return false;
    SbDBusMessageIter it;
    d->message_iter_init_append(call, &it);
    if (!sb_dbus_append_str(d, &it, SB_A11Y_STATUS_IFACE) || !sb_dbus_append_str(d, &it, prop)) {
        d->message_unref(call);
        return false;
    }
    SbDBusError err;
    d->error_init(&err);
    SbDBusMessage *rep = d->connection_send_with_reply_and_block(sess, call, SB_A11Y_CALL_TIMEOUT, &err);
    d->message_unref(call);
    if (!rep || d->error_is_set(&err)) {
        d->error_free(&err);
        if (rep) d->message_unref(rep);
        return false;
    }
    bool ok = false;
    SbDBusMessageIter rit;
    if (d->message_iter_init(rep, &rit) && d->message_iter_get_arg_type(&rit) == SB_DBUS_TYPE_VARIANT) {
        SbDBusMessageIter v;
        d->message_iter_recurse(&rit, &v);
        if (d->message_iter_get_arg_type(&v) == SB_DBUS_TYPE_BOOLEAN) {
            sb_dbus_bool_t b = 0;
            d->message_iter_get_basic(&v, &b);
            *out = (b != 0u);
            ok = true;
        }
    }
    d->message_unref(rep);
    return ok;
}

static inline char *sb_a11y_get_atspi_address(const SbDBusApi *d, SbDBusConnection *sess) {
    SbDBusMessage *call = d->message_new_method_call(
        SB_A11Y_BUS_NAME, SB_A11Y_BUS_PATH, SB_A11Y_BUS_NAME, "GetAddress");
    if (!call) return NULL;
    SbDBusError err;
    d->error_init(&err);
    SbDBusMessage *rep = d->connection_send_with_reply_and_block(sess, call, SB_A11Y_CALL_TIMEOUT, &err);
    d->message_unref(call);
    if (!rep || d->error_is_set(&err)) {
        d->error_free(&err);
        if (rep) d->message_unref(rep);
        return NULL;
    }
    char *addr = NULL;
    SbDBusMessageIter rit;
    if (d->message_iter_init(rep, &rit) && d->message_iter_get_arg_type(&rit) == SB_DBUS_TYPE_STRING) {
        const char *s = NULL;
        d->message_iter_get_basic(&rit, &s);
        if (s && s[0]) addr = sb_a11y_dup_bytes((const uint8_t *)s, strlen(s));
    }
    d->message_unref(rep);
    return addr;
}

// Sends Socket.Embed asynchronously so the worker keeps serving incoming
// Properties.Set(Application, Id) calls from the registry before Embed replies.
static inline uint32_t sb_a11y_send_embed(const SbDBusApi *d, SbDBusConnection *atspi) {
    const char *uname = d->bus_get_unique_name(atspi);
    if (!uname || !uname[0]) return 0u;
    SbDBusMessage *call = d->message_new_method_call(
        SB_A11Y_REGISTRY_NAME, SB_A11Y_ROOT_PATH, SB_IFACE_SOCKET, "Embed");
    if (!call) return 0u;
    SbDBusMessageIter it;
    d->message_iter_init_append(call, &it);
    uint32_t serial = 0u;
    if (sb_dbus_append_ref(d, &it, uname, SB_A11Y_ROOT_PATH)) {
        (void)d->connection_send(atspi, call, &serial);
    }
    d->message_unref(call);
    return serial;
}

static inline void sb_a11y_parse_status_changed(const SbDBusApi *d, SbDBusMessage *msg,
                                                bool *is_enabled, bool *sr_enabled) {
    SbDBusMessageIter it;
    if (!d->message_iter_init(msg, &it) || d->message_iter_get_arg_type(&it) != SB_DBUS_TYPE_STRING) return;
    const char *iface = NULL;
    d->message_iter_get_basic(&it, &iface);
    if (!iface || strcmp(iface, SB_A11Y_STATUS_IFACE) != 0) return;
    if (!d->message_iter_next(&it) || d->message_iter_get_arg_type(&it) != SB_DBUS_TYPE_ARRAY) return;
    SbDBusMessageIter arr;
    d->message_iter_recurse(&it, &arr);
    while (d->message_iter_get_arg_type(&arr) == SB_DBUS_TYPE_DICT_ENTRY) {
        SbDBusMessageIter e, v;
        d->message_iter_recurse(&arr, &e);
        if (d->message_iter_get_arg_type(&e) == SB_DBUS_TYPE_STRING) {
            const char *k = NULL;
            d->message_iter_get_basic(&e, &k);
            if (k && d->message_iter_next(&e) && d->message_iter_get_arg_type(&e) == SB_DBUS_TYPE_VARIANT) {
                d->message_iter_recurse(&e, &v);
                if (d->message_iter_get_arg_type(&v) == SB_DBUS_TYPE_BOOLEAN) {
                    sb_dbus_bool_t b = 0;
                    d->message_iter_get_basic(&v, &b);
                    if (strcmp(k, "IsEnabled") == 0) *is_enabled = (b != 0u);
                    else if (strcmp(k, "ScreenReaderEnabled") == 0) *sr_enabled = (b != 0u);
                }
            }
        }
        (void)d->message_iter_next(&arr);
    }
}

static void *sb_a11y_worker_main(void *arg) {
    SbA11yRuntime *rt = (SbA11yRuntime *)arg;
    const SbDBusApi *d = &rt->dbus;

    SbDBusConnection *sess = sb_a11y_open_bus(d, rt->session_addr);
    if (!sess) {
        atomic_store(&rt->disabled, true);
        pthread_mutex_lock(&rt->mu);
        sb_a11y_clear_ann_locked(rt);
        pthread_mutex_unlock(&rt->mu);
        return NULL;
    }

    SbDBusError merr;
    d->error_init(&merr);
    d->bus_add_match(sess,
                     "type='signal',interface='org.freedesktop.DBus.Properties',"
                     "member='PropertiesChanged',path='/org/a11y/bus'",
                     &merr);
    d->error_free(&merr);

    bool is_enabled = false, sr_enabled = false;
    (void)sb_a11y_query_status_bool(d, sess, "IsEnabled", &is_enabled);
    (void)sb_a11y_query_status_bool(d, sess, "ScreenReaderEnabled", &sr_enabled);

    SbDBusConnection *atspi = NULL;
    char *desktop_bus = NULL, *desktop_path = NULL;
    uint32_t embed_serial = 0u;
    bool embedded = false;
    int32_t app_id = 0;
    SbA11yTree live;
    memset(&live, 0, sizeof(live));
    uint64_t live_gen = 0uLL;
    uint64_t cur_host = 0uLL;

    for (;;) {
        bool want = is_enabled || sr_enabled;
        if (want && !atspi) {
            char *addr = sb_a11y_get_atspi_address(d, sess);
            if (addr) {
                atspi = sb_a11y_open_bus(d, addr);
                free(addr);
            }
            if (atspi) {
                // Snapshot current tree before Embed so immediate GetItems sees it.
                pthread_mutex_lock(&rt->mu);
                SbA11yTree snap;
                if (sb_a11y_tree_clone(&rt->staged, &snap)) {
                    sb_a11y_tree_free(&live);
                    live = snap;
                    live_gen = rt->staged_gen;
                }
                cur_host = rt->host;
                pthread_mutex_unlock(&rt->mu);
                embed_serial = sb_a11y_send_embed(d, atspi);
                embedded = false;
                atomic_store(&rt->active, true);
            } else {
                // Avoid spinning if the AT-SPI2 bus is unreachable until status changes.
                is_enabled = false;
                sr_enabled = false;
            }
        } else if (!want && atspi) {
            atomic_store(&rt->active, false);
            sb_dbus_close_private(d, &atspi);
            free(desktop_bus); desktop_bus = NULL;
            free(desktop_path); desktop_path = NULL;
            embed_serial = 0u;
            embedded = false;
            sb_a11y_tree_free(&live);
            live_gen = 0uLL;
        }

        // Pull stop flag, latest staged tree, and queued announcements.
        bool stopping = false, have_next = false;
        SbA11yTree next;
        memset(&next, 0, sizeof(next));
        uint64_t next_gen = live_gen;
        SbA11yAnnounce local_ann[SB_A11Y_ANNOUNCE_CAP];
        uint32_t local_ann_n = 0u;

        pthread_mutex_lock(&rt->mu);
        stopping = rt->stop;
        cur_host = rt->host;
        if (!stopping && atspi && rt->staged_gen != live_gen) {
            if (sb_a11y_tree_clone(&rt->staged, &next)) {
                have_next = true;
                next_gen = rt->staged_gen;
            }
        }
        if (!atspi) {
            sb_a11y_clear_ann_locked(rt);
        } else if (embedded && rt->ann_count > 0u) {
            for (uint32_t i = 0; i < rt->ann_count; i++) {
                uint32_t s = (rt->ann_head + i) % SB_A11Y_ANNOUNCE_CAP;
                local_ann[local_ann_n++] = rt->ann[s];
                rt->ann[s].text = NULL;
            }
            rt->ann_head = 0u;
            rt->ann_count = 0u;
        }
        pthread_mutex_unlock(&rt->mu);

        if (stopping) {
            if (have_next) sb_a11y_tree_free(&next);
            for (uint32_t i = 0; i < local_ann_n; i++) free(local_ann[i].text);
            break;
        }

        if (atspi) {
            const char *uname = d->bus_get_unique_name(atspi);
            if (have_next) {
                SbA11yTree prev = live;
                live = next;
                live_gen = next_gen;
                if (embedded && uname) {
                    SbA11yCtx ctx = { d, atspi, uname, desktop_bus, desktop_path, &live, &app_id, cur_host };
                    sb_a11y_emit_diff(&ctx, &prev);
                }
                sb_a11y_tree_free(&prev);
            }
            if (embedded && uname && local_ann_n > 0u) {
                SbA11yCtx ctx = { d, atspi, uname, desktop_bus, desktop_path, &live, &app_id, cur_host };
                for (uint32_t i = 0; i < local_ann_n; i++) {
                    sb_a11y_emit_announcement(&ctx, local_ann[i].text, local_ann[i].polite);
                    free(local_ann[i].text);
                }
                local_ann_n = 0u;
            }
        }
        for (uint32_t i = 0; i < local_ann_n; i++) free(local_ann[i].text);

        // Pump session bus messages.
        if (!d->connection_read_write(sess, 0) || !d->connection_get_is_connected(sess)) break;
        bool status_dirty = false;
        SbDBusMessage *m = NULL;
        while ((m = d->connection_pop_message(sess)) != NULL) {
            if (d->message_get_type(m) == SB_DBUS_MESSAGE_TYPE_SIGNAL) {
                const char *mem = d->message_get_member(m);
                const char *ifn = d->message_get_interface(m);
                if (mem && ifn && strcmp(ifn, SB_IFACE_PROPS) == 0 && strcmp(mem, "PropertiesChanged") == 0) {
                    bool prev_want = is_enabled || sr_enabled;
                    sb_a11y_parse_status_changed(d, m, &is_enabled, &sr_enabled);
                    if ((is_enabled || sr_enabled) != prev_want) status_dirty = true;
                }
            }
            d->message_unref(m);
        }
        if (status_dirty) continue;

        // Pump AT-SPI2 bus messages.
        bool just_embedded = false;
        if (atspi) {
            if (!d->connection_read_write(atspi, 0) || !d->connection_get_is_connected(atspi)) {
                atomic_store(&rt->active, false);
                sb_dbus_close_private(d, &atspi);
                free(desktop_bus); desktop_bus = NULL;
                free(desktop_path); desktop_path = NULL;
                embed_serial = 0u;
                embedded = false;
                is_enabled = false;
                sr_enabled = false;
                continue;
            }
            const char *uname = d->bus_get_unique_name(atspi);
#ifdef SB_A11Y_TEST_HOOK
            char last_method[64] = { 0 };
#endif
            while ((m = d->connection_pop_message(atspi)) != NULL) {
                int mt = d->message_get_type(m);
                if (mt == SB_DBUS_MESSAGE_TYPE_METHOD_CALL && uname) {
#ifdef SB_A11Y_TEST_HOOK
                    const char *mem = d->message_get_member(m);
                    if (mem) {
                        size_t ml = strlen(mem);
                        if (ml >= sizeof(last_method)) ml = sizeof(last_method) - 1u;
                        memcpy(last_method, mem, ml);
                        last_method[ml] = '\0';
                    }
#endif
                    SbA11yCtx ctx = { d, atspi, uname, desktop_bus, desktop_path, &live, &app_id, cur_host };
                    sb_a11y_dispatch_call(&ctx, m);
                } else if (embed_serial != 0u && d->message_get_reply_serial(m) == embed_serial) {
                    if (mt == SB_DBUS_MESSAGE_TYPE_METHOD_RETURN) {
                        SbDBusMessageIter rit;
                        const char *db = NULL, *dp = NULL;
                        if (d->message_iter_init(m, &rit) && sb_dbus_read_ref(d, &rit, &db, &dp)) {
                            free(desktop_bus);
                            free(desktop_path);
                            desktop_bus = sb_a11y_dup_bytes((const uint8_t *)db, strlen(db));
                            desktop_path = sb_a11y_dup_bytes((const uint8_t *)dp, strlen(dp));
                        }
                        embedded = true;
                        just_embedded = true;
                    }
                    embed_serial = 0u;
                }
                d->message_unref(m);
            }
#ifdef SB_A11Y_TEST_HOOK
            if (last_method[0]) {
                SbA11yTestPostDispatchFn hook = atomic_load(&g_sb_a11y_test_post_dispatch);
                if (hook) hook(d, atspi, last_method);
            }
#endif
            // Keep connection_read_write paired with the pop loop above; calling it
            // here could drain the next request into libdbus right before poll().
            // Pending replies are flushed on the next iteration via POLLOUT below.
        }
        if (just_embedded) continue;

        // Never sleep in poll() while libdbus still holds buffered incoming data
        // on either connection (e.g. queued in the transport loader or drained
        // during an earlier I/O call).
        if (d->connection_get_dispatch_status(sess) == SB_DBUS_DISPATCH_DATA_REMAINS ||
            (atspi && d->connection_get_dispatch_status(atspi) == SB_DBUS_DISPATCH_DATA_REMAINS)) {
            continue;
        }

        // Wait on wake eventfd + active D-Bus socket fds.
        struct pollfd pfds[3];
        nfds_t nfds = 0;
        pfds[nfds++] = (struct pollfd){ .fd = rt->wake_fd, .events = POLLIN };
        int sfd = -1, afd = -1;
        if (d->connection_get_unix_fd(sess, &sfd) && sfd >= 0) {
            short ev = POLLIN | (d->connection_has_messages_to_send(sess) ? POLLOUT : 0);
            pfds[nfds++] = (struct pollfd){ .fd = sfd, .events = ev };
        }
        if (atspi && d->connection_get_unix_fd(atspi, &afd) && afd >= 0) {
            short ev = POLLIN | (d->connection_has_messages_to_send(atspi) ? POLLOUT : 0);
            pfds[nfds++] = (struct pollfd){ .fd = afd, .events = ev };
        }
        int pr = poll(pfds, nfds, -1);
        if (pr > 0 && (pfds[0].revents & POLLIN)) sb_a11y_drain_wake(rt->wake_fd);
    }

    atomic_store(&rt->active, false);
    sb_dbus_close_private(d, &atspi);
    sb_dbus_close_private(d, &sess);
    free(desktop_bus);
    free(desktop_path);
    sb_a11y_tree_free(&live);
    return NULL;
}

static void sb_a11y_linux_shutdown(void) {
    SbA11yRuntime *rt = &g_sb_a11y;
    pthread_mutex_lock(&rt->mu);
    if (!rt->started) {
        sb_a11y_tree_free(&rt->staged);
        sb_a11y_clear_ann_locked(rt);
        free(rt->session_addr);
        rt->session_addr = NULL;
        pthread_mutex_unlock(&rt->mu);
        return;
    }
    rt->stop = true;
    int wfd = rt->wake_fd;
    pthread_t th = rt->thread;
    pthread_mutex_unlock(&rt->mu);

    sb_a11y_wake(wfd);
    (void)pthread_join(th, NULL);

    pthread_mutex_lock(&rt->mu);
    if (rt->wake_fd >= 0) { close(rt->wake_fd); rt->wake_fd = -1; }
    rt->started = false;
    rt->stop = false;
    atomic_store(&rt->active, false);
    sb_a11y_tree_free(&rt->staged);
    rt->staged_gen = 0uLL;
    sb_a11y_clear_ann_locked(rt);
    free(rt->session_addr);
    rt->session_addr = NULL;
    pthread_mutex_unlock(&rt->mu);
}

static inline bool sb_a11y_ensure_started_locked(SbA11yRuntime *rt) {
    if (rt->started) return true;
    if (atomic_load(&rt->disabled)) return false;
    if (sb_a11y_env_disabled()) return false;

    const char *soname = rt->soname_override ? rt->soname_override : "libdbus-1.so.3";
    if (!rt->dbus.ready && !sb_dbus_load(&rt->dbus, soname)) {
        atomic_store(&rt->disabled, true);
        return false;
    }
    const char *addr = getenv("DBUS_SESSION_BUS_ADDRESS");
    rt->session_addr = sb_a11y_dup_bytes((const uint8_t *)addr, strlen(addr));
    if (!rt->session_addr) return false;

    rt->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (rt->wake_fd < 0) {
        free(rt->session_addr);
        rt->session_addr = NULL;
        atomic_store(&rt->disabled, true);
        return false;
    }
    rt->stop = false;
    if (pthread_create(&rt->thread, NULL, sb_a11y_worker_main, rt) != 0) {
        close(rt->wake_fd);
        rt->wake_fd = -1;
        free(rt->session_addr);
        rt->session_addr = NULL;
        atomic_store(&rt->disabled, true);
        return false;
    }
    rt->started = true;
    if (!rt->atexit_registered) {
        if (atexit(sb_a11y_linux_shutdown) == 0) rt->atexit_registered = true;
    }
    return true;
}

static inline uint64_t sb_a11y_linux_update(
    uint64_t host,
    const UiA11yNode *nodes, uint64_t node_count,
    const uint64_t *removed, uint64_t removed_count,
    const uint8_t *text_bytes, uint64_t text_len,
    uint64_t focus_id, uint64_t has_focus
) {
    if (!sb_a11y_valid_host_handle(host)) return 0uLL;
    if (!sb_a11y_validate_update(nodes, node_count, removed, removed_count, text_bytes, text_len)) {
        return 0uLL;
    }
    SbA11yRuntime *rt = &g_sb_a11y;
    if (atomic_load(&rt->disabled) || sb_a11y_env_disabled()) return 1uLL;

    pthread_mutex_lock(&rt->mu);
    if (!sb_a11y_ensure_started_locked(rt)) {
        pthread_mutex_unlock(&rt->mu);
        return 1uLL;
    }
    bool ok = sb_a11y_tree_apply(&rt->staged, nodes, node_count, removed, removed_count,
                                 text_bytes, text_len, focus_id, has_focus != 0uLL);
    int wfd = -1;
    if (ok) {
        rt->host = host;
        rt->staged_gen++;
        if (atomic_load(&rt->active)) wfd = rt->wake_fd;
    }
    pthread_mutex_unlock(&rt->mu);
    if (wfd >= 0) sb_a11y_wake(wfd);
    return ok ? 1uLL : 0uLL;
}

static inline uint64_t sb_a11y_linux_announce(
    uint64_t host, const uint8_t *text, uint64_t text_len, uint64_t polite
) {
    if (!sb_a11y_valid_host_handle(host)) return 0uLL;
    if (!text || text_len == 0uLL || text_len > SB_A11Y_MAX_ANNOUNCE_BYTES) return 0uLL;
    if (!sb_a11y_utf8_valid_no_nul(text, (size_t)text_len)) return 0uLL;

    SbA11yRuntime *rt = &g_sb_a11y;
    if (atomic_load(&rt->disabled) || sb_a11y_env_disabled()) return 0uLL;

    char *copy = sb_a11y_dup_bytes(text, (size_t)text_len);
    if (!copy) return 0uLL;

    pthread_mutex_lock(&rt->mu);
    if (!sb_a11y_ensure_started_locked(rt)) {
        pthread_mutex_unlock(&rt->mu);
        free(copy);
        return 0uLL;
    }
    if (rt->ann_count == SB_A11Y_ANNOUNCE_CAP) {
        free(rt->ann[rt->ann_head].text);
        rt->ann_head = (rt->ann_head + 1u) % SB_A11Y_ANNOUNCE_CAP;
        rt->ann_count--;
    }
    uint32_t slot = (rt->ann_head + rt->ann_count) % SB_A11Y_ANNOUNCE_CAP;
    rt->ann[slot] = (SbA11yAnnounce){ .text = copy, .polite = (polite != 0uLL) };
    rt->ann_count++;
    rt->host = host;
    int wfd = rt->wake_fd;
    pthread_mutex_unlock(&rt->mu);

    sb_a11y_wake(wfd);
    return 1uLL;
}

#ifdef SB_A11Y_TEST_HOOK
void sb_a11y_test_set_post_dispatch(SbA11yTestPostDispatchFn fn) {
    atomic_store(&g_sb_a11y_test_post_dispatch, fn);
}
void sb_a11y_test_reset(const char *soname_override) {
    atomic_store(&g_sb_a11y_test_post_dispatch, NULL);
    sb_a11y_linux_shutdown();
    pthread_mutex_lock(&g_sb_a11y.mu);
    atomic_store(&g_sb_a11y.disabled, false);
    g_sb_a11y.soname_override = soname_override;
    if (soname_override) memset(&g_sb_a11y.dbus, 0, sizeof(g_sb_a11y.dbus));
    g_sb_a11y.host = 0uLL;
    pthread_mutex_unlock(&g_sb_a11y.mu);
}
bool sb_a11y_test_is_started(void) {
    pthread_mutex_lock(&g_sb_a11y.mu);
    bool s = g_sb_a11y.started;
    pthread_mutex_unlock(&g_sb_a11y.mu);
    return s;
}
#endif
