// Optional runtime-loaded libdbus-1 (libdbus-1.so.3) bindings for Linux AT-SPI2.
// Loaded via dlopen(..., RTLD_LAZY | RTLD_LOCAL) so Switchblade carries zero
// build-time or DT_NEEDED dependency on libdbus-1.
#pragma once

#include <dlfcn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef uint32_t sb_dbus_bool_t;
typedef struct SbDBusConnection SbDBusConnection;
typedef struct SbDBusMessage SbDBusMessage;

// Matches struct DBusError in <dbus/dbus-errors.h> (verified by _Static_assert in tests).
typedef struct SbDBusError {
    const char  *name;
    const char  *message;
    unsigned int dummy1 : 1;
    unsigned int dummy2 : 1;
    unsigned int dummy3 : 1;
    unsigned int dummy4 : 1;
    unsigned int dummy5 : 1;
    void        *padding1;
} SbDBusError;

// Matches struct DBusMessageIter in <dbus/dbus-message.h> (verified by _Static_assert in tests).
typedef struct SbDBusMessageIter {
    void    *dummy1;
    void    *dummy2;
    uint32_t dummy3;
    int      dummy4;
    int      dummy5;
    int      dummy6;
    int      dummy7;
    int      dummy8;
    int      dummy9;
    int      dummy10;
    int      dummy11;
    int      pad1;
    void    *pad2;
    void    *pad3;
} SbDBusMessageIter;

#define SB_DBUS_MESSAGE_TYPE_METHOD_CALL   1
#define SB_DBUS_MESSAGE_TYPE_METHOD_RETURN 2
#define SB_DBUS_MESSAGE_TYPE_ERROR         3
#define SB_DBUS_MESSAGE_TYPE_SIGNAL        4

// Matches enum DBusDispatchStatus in <dbus/dbus-connection.h> (verified in tests).
#define SB_DBUS_DISPATCH_DATA_REMAINS 0
#define SB_DBUS_DISPATCH_COMPLETE     1
#define SB_DBUS_DISPATCH_NEED_MEMORY  2

#define SB_DBUS_TYPE_INVALID     ((int)'\0')
#define SB_DBUS_TYPE_BOOLEAN     ((int)'b')
#define SB_DBUS_TYPE_INT32       ((int)'i')
#define SB_DBUS_TYPE_UINT32      ((int)'u')
#define SB_DBUS_TYPE_STRING      ((int)'s')
#define SB_DBUS_TYPE_OBJECT_PATH ((int)'o')
#define SB_DBUS_TYPE_ARRAY       ((int)'a')
#define SB_DBUS_TYPE_VARIANT     ((int)'v')
#define SB_DBUS_TYPE_STRUCT      ((int)'r')
#define SB_DBUS_TYPE_DICT_ENTRY  ((int)'e')

#define SB_DBUS_ERR_UNKNOWN_OBJECT   "org.freedesktop.DBus.Error.UnknownObject"
#define SB_DBUS_ERR_UNKNOWN_IFACE    "org.freedesktop.DBus.Error.UnknownInterface"
#define SB_DBUS_ERR_UNKNOWN_METHOD   "org.freedesktop.DBus.Error.UnknownMethod"
#define SB_DBUS_ERR_UNKNOWN_PROP     "org.freedesktop.DBus.Error.UnknownProperty"
#define SB_DBUS_ERR_PROP_READ_ONLY   "org.freedesktop.DBus.Error.PropertyReadOnly"
#define SB_DBUS_ERR_INVALID_ARGS     "org.freedesktop.DBus.Error.InvalidArgs"

typedef struct SbDBusApi {
    bool ready;
    sb_dbus_bool_t    (*threads_init_default)(void);
    void              (*error_init)(SbDBusError *err);
    void              (*error_free)(SbDBusError *err);
    sb_dbus_bool_t    (*error_is_set)(const SbDBusError *err);
    SbDBusConnection *(*connection_open_private)(const char *addr, SbDBusError *err);
    void              (*connection_close)(SbDBusConnection *conn);
    void              (*connection_unref)(SbDBusConnection *conn);
    void              (*connection_set_exit_on_disconnect)(SbDBusConnection *conn, sb_dbus_bool_t exit_on);
    sb_dbus_bool_t    (*connection_get_is_connected)(SbDBusConnection *conn);
    sb_dbus_bool_t    (*connection_get_unix_fd)(SbDBusConnection *conn, int *fd);
    sb_dbus_bool_t    (*connection_read_write)(SbDBusConnection *conn, int timeout_ms);
    int               (*connection_get_dispatch_status)(SbDBusConnection *conn);
    sb_dbus_bool_t    (*connection_has_messages_to_send)(SbDBusConnection *conn);
    SbDBusMessage    *(*connection_pop_message)(SbDBusConnection *conn);
    sb_dbus_bool_t    (*connection_send)(SbDBusConnection *conn, SbDBusMessage *msg, uint32_t *serial);
    SbDBusMessage    *(*connection_send_with_reply_and_block)(SbDBusConnection *conn, SbDBusMessage *msg,
                                                              int timeout_ms, SbDBusError *err);
    void              (*connection_flush)(SbDBusConnection *conn);
    sb_dbus_bool_t    (*bus_register)(SbDBusConnection *conn, SbDBusError *err);
    const char       *(*bus_get_unique_name)(SbDBusConnection *conn);
    void              (*bus_add_match)(SbDBusConnection *conn, const char *rule, SbDBusError *err);
    SbDBusMessage    *(*message_new_method_call)(const char *bus, const char *path,
                                                 const char *iface, const char *method);
    SbDBusMessage    *(*message_new_method_return)(SbDBusMessage *call);
    SbDBusMessage    *(*message_new_error)(SbDBusMessage *reply_to, const char *err_name, const char *err_msg);
    SbDBusMessage    *(*message_new_signal)(const char *path, const char *iface, const char *name);
    void              (*message_unref)(SbDBusMessage *msg);
    int               (*message_get_type)(SbDBusMessage *msg);
    const char       *(*message_get_path)(SbDBusMessage *msg);
    const char       *(*message_get_interface)(SbDBusMessage *msg);
    const char       *(*message_get_member)(SbDBusMessage *msg);
    sb_dbus_bool_t    (*message_get_no_reply)(SbDBusMessage *msg);
    uint32_t          (*message_get_reply_serial)(SbDBusMessage *msg);
    sb_dbus_bool_t    (*message_iter_init)(SbDBusMessage *msg, SbDBusMessageIter *iter);
    void              (*message_iter_init_append)(SbDBusMessage *msg, SbDBusMessageIter *iter);
    int               (*message_iter_get_arg_type)(SbDBusMessageIter *iter);
    sb_dbus_bool_t    (*message_iter_next)(SbDBusMessageIter *iter);
    void              (*message_iter_recurse)(SbDBusMessageIter *iter, SbDBusMessageIter *sub);
    void              (*message_iter_get_basic)(SbDBusMessageIter *iter, void *val);
    sb_dbus_bool_t    (*message_iter_append_basic)(SbDBusMessageIter *iter, int type, const void *val);
    sb_dbus_bool_t    (*message_iter_open_container)(SbDBusMessageIter *iter, int type,
                                                     const char *sig, SbDBusMessageIter *sub);
    sb_dbus_bool_t    (*message_iter_close_container)(SbDBusMessageIter *iter, SbDBusMessageIter *sub);
    void              (*message_iter_abandon_container)(SbDBusMessageIter *iter, SbDBusMessageIter *sub);
} SbDBusApi;

static inline bool sb_dbus_bind(void *dl, const char *sym, void *dst, size_t sz) {
    void *p = dlsym(dl, sym);
    if (!p) return false;
    memcpy(dst, &p, sz);
    return true;
}

// Loads libdbus-1 once; the handle is intentionally never dlclose'd because
// libdbus registers process-global locks and shutdown hooks.
static inline bool sb_dbus_load(SbDBusApi *api, const char *soname) {
    if (!api) return false;
    memset(api, 0, sizeof(*api));
    if (!soname || !soname[0]) return false;
    void *dl = dlopen(soname, RTLD_LAZY | RTLD_LOCAL);
    if (!dl) return false;

#define SB_BIND(field, name) \
    if (!sb_dbus_bind(dl, name, &api->field, sizeof(api->field))) return false

    SB_BIND(threads_init_default, "dbus_threads_init_default");
    SB_BIND(error_init, "dbus_error_init");
    SB_BIND(error_free, "dbus_error_free");
    SB_BIND(error_is_set, "dbus_error_is_set");
    SB_BIND(connection_open_private, "dbus_connection_open_private");
    SB_BIND(connection_close, "dbus_connection_close");
    SB_BIND(connection_unref, "dbus_connection_unref");
    SB_BIND(connection_set_exit_on_disconnect, "dbus_connection_set_exit_on_disconnect");
    SB_BIND(connection_get_is_connected, "dbus_connection_get_is_connected");
    SB_BIND(connection_get_unix_fd, "dbus_connection_get_unix_fd");
    SB_BIND(connection_read_write, "dbus_connection_read_write");
    SB_BIND(connection_get_dispatch_status, "dbus_connection_get_dispatch_status");
    SB_BIND(connection_has_messages_to_send, "dbus_connection_has_messages_to_send");
    SB_BIND(connection_pop_message, "dbus_connection_pop_message");
    SB_BIND(connection_send, "dbus_connection_send");
    SB_BIND(connection_send_with_reply_and_block, "dbus_connection_send_with_reply_and_block");
    SB_BIND(connection_flush, "dbus_connection_flush");
    SB_BIND(bus_register, "dbus_bus_register");
    SB_BIND(bus_get_unique_name, "dbus_bus_get_unique_name");
    SB_BIND(bus_add_match, "dbus_bus_add_match");
    SB_BIND(message_new_method_call, "dbus_message_new_method_call");
    SB_BIND(message_new_method_return, "dbus_message_new_method_return");
    SB_BIND(message_new_error, "dbus_message_new_error");
    SB_BIND(message_new_signal, "dbus_message_new_signal");
    SB_BIND(message_unref, "dbus_message_unref");
    SB_BIND(message_get_type, "dbus_message_get_type");
    SB_BIND(message_get_path, "dbus_message_get_path");
    SB_BIND(message_get_interface, "dbus_message_get_interface");
    SB_BIND(message_get_member, "dbus_message_get_member");
    SB_BIND(message_get_no_reply, "dbus_message_get_no_reply");
    SB_BIND(message_get_reply_serial, "dbus_message_get_reply_serial");
    SB_BIND(message_iter_init, "dbus_message_iter_init");
    SB_BIND(message_iter_init_append, "dbus_message_iter_init_append");
    SB_BIND(message_iter_get_arg_type, "dbus_message_iter_get_arg_type");
    SB_BIND(message_iter_next, "dbus_message_iter_next");
    SB_BIND(message_iter_recurse, "dbus_message_iter_recurse");
    SB_BIND(message_iter_get_basic, "dbus_message_iter_get_basic");
    SB_BIND(message_iter_append_basic, "dbus_message_iter_append_basic");
    SB_BIND(message_iter_open_container, "dbus_message_iter_open_container");
    SB_BIND(message_iter_close_container, "dbus_message_iter_close_container");
    SB_BIND(message_iter_abandon_container, "dbus_message_iter_abandon_container");
#undef SB_BIND

    if (!api->threads_init_default()) return false;
    api->ready = true;
    return true;
}

static inline bool sb_dbus_append_str(const SbDBusApi *d, SbDBusMessageIter *it, const char *s) {
    const char *v = s ? s : "";
    return d->message_iter_append_basic(it, SB_DBUS_TYPE_STRING, &v) != 0;
}

static inline bool sb_dbus_append_ref(const SbDBusApi *d, SbDBusMessageIter *it,
                                      const char *bus, const char *path) {
    SbDBusMessageIter st;
    if (!d->message_iter_open_container(it, SB_DBUS_TYPE_STRUCT, NULL, &st)) return false;
    const char *b = bus ? bus : "";
    const char *p = (path && path[0]) ? path : "/org/a11y/atspi/null";
    bool ok = d->message_iter_append_basic(&st, SB_DBUS_TYPE_STRING, &b) != 0 &&
              d->message_iter_append_basic(&st, SB_DBUS_TYPE_OBJECT_PATH, &p) != 0;
    if (!ok) { d->message_iter_abandon_container(it, &st); return false; }
    return d->message_iter_close_container(it, &st) != 0;
}

static inline bool sb_dbus_append_var_str(const SbDBusApi *d, SbDBusMessageIter *it, const char *s) {
    SbDBusMessageIter v;
    if (!d->message_iter_open_container(it, SB_DBUS_TYPE_VARIANT, "s", &v)) return false;
    if (!sb_dbus_append_str(d, &v, s)) { d->message_iter_abandon_container(it, &v); return false; }
    return d->message_iter_close_container(it, &v) != 0;
}

static inline bool sb_dbus_append_var_i32(const SbDBusApi *d, SbDBusMessageIter *it, int32_t val) {
    SbDBusMessageIter v;
    if (!d->message_iter_open_container(it, SB_DBUS_TYPE_VARIANT, "i", &v)) return false;
    if (!d->message_iter_append_basic(&v, SB_DBUS_TYPE_INT32, &val)) {
        d->message_iter_abandon_container(it, &v);
        return false;
    }
    return d->message_iter_close_container(it, &v) != 0;
}

static inline bool sb_dbus_append_var_u32(const SbDBusApi *d, SbDBusMessageIter *it, uint32_t val) {
    SbDBusMessageIter v;
    if (!d->message_iter_open_container(it, SB_DBUS_TYPE_VARIANT, "u", &v)) return false;
    if (!d->message_iter_append_basic(&v, SB_DBUS_TYPE_UINT32, &val)) {
        d->message_iter_abandon_container(it, &v);
        return false;
    }
    return d->message_iter_close_container(it, &v) != 0;
}

static inline bool sb_dbus_append_var_ref(const SbDBusApi *d, SbDBusMessageIter *it,
                                          const char *bus, const char *path) {
    SbDBusMessageIter v;
    if (!d->message_iter_open_container(it, SB_DBUS_TYPE_VARIANT, "(so)", &v)) return false;
    if (!sb_dbus_append_ref(d, &v, bus, path)) { d->message_iter_abandon_container(it, &v); return false; }
    return d->message_iter_close_container(it, &v) != 0;
}

static inline bool sb_dbus_append_dict_ss(const SbDBusApi *d, SbDBusMessageIter *arr,
                                          const char *k, const char *val) {
    SbDBusMessageIter e;
    if (!d->message_iter_open_container(arr, SB_DBUS_TYPE_DICT_ENTRY, NULL, &e)) return false;
    bool ok = sb_dbus_append_str(d, &e, k) && sb_dbus_append_str(d, &e, val);
    if (!ok) { d->message_iter_abandon_container(arr, &e); return false; }
    return d->message_iter_close_container(arr, &e) != 0;
}

static inline bool sb_dbus_append_empty_sv(const SbDBusApi *d, SbDBusMessageIter *it) {
    SbDBusMessageIter arr;
    if (!d->message_iter_open_container(it, SB_DBUS_TYPE_ARRAY, "{sv}", &arr)) return false;
    return d->message_iter_close_container(it, &arr) != 0;
}

static inline bool sb_dbus_append_dict_sv_str(const SbDBusApi *d, SbDBusMessageIter *arr,
                                              const char *k, const char *val) {
    SbDBusMessageIter e;
    if (!d->message_iter_open_container(arr, SB_DBUS_TYPE_DICT_ENTRY, NULL, &e)) return false;
    bool ok = sb_dbus_append_str(d, &e, k) && sb_dbus_append_var_str(d, &e, val);
    if (!ok) { d->message_iter_abandon_container(arr, &e); return false; }
    return d->message_iter_close_container(arr, &e) != 0;
}

static inline bool sb_dbus_append_dict_sv_i32(const SbDBusApi *d, SbDBusMessageIter *arr,
                                              const char *k, int32_t val) {
    SbDBusMessageIter e;
    if (!d->message_iter_open_container(arr, SB_DBUS_TYPE_DICT_ENTRY, NULL, &e)) return false;
    bool ok = sb_dbus_append_str(d, &e, k) && sb_dbus_append_var_i32(d, &e, val);
    if (!ok) { d->message_iter_abandon_container(arr, &e); return false; }
    return d->message_iter_close_container(arr, &e) != 0;
}

static inline bool sb_dbus_append_dict_sv_u32(const SbDBusApi *d, SbDBusMessageIter *arr,
                                              const char *k, uint32_t val) {
    SbDBusMessageIter e;
    if (!d->message_iter_open_container(arr, SB_DBUS_TYPE_DICT_ENTRY, NULL, &e)) return false;
    bool ok = sb_dbus_append_str(d, &e, k) && sb_dbus_append_var_u32(d, &e, val);
    if (!ok) { d->message_iter_abandon_container(arr, &e); return false; }
    return d->message_iter_close_container(arr, &e) != 0;
}

static inline bool sb_dbus_append_dict_sv_ref(const SbDBusApi *d, SbDBusMessageIter *arr,
                                              const char *k, const char *bus, const char *path) {
    SbDBusMessageIter e;
    if (!d->message_iter_open_container(arr, SB_DBUS_TYPE_DICT_ENTRY, NULL, &e)) return false;
    bool ok = sb_dbus_append_str(d, &e, k) && sb_dbus_append_var_ref(d, &e, bus, path);
    if (!ok) { d->message_iter_abandon_container(arr, &e); return false; }
    return d->message_iter_close_container(arr, &e) != 0;
}

static inline void sb_dbus_send_error(const SbDBusApi *d, SbDBusConnection *conn,
                                      SbDBusMessage *call, const char *err_name, const char *msg) {
    if (!conn || !call || d->message_get_no_reply(call)) return;
    SbDBusMessage *rep = d->message_new_error(call, err_name, msg);
    if (!rep) return;
    (void)d->connection_send(conn, rep, NULL);
    d->message_unref(rep);
}

static inline void sb_dbus_send_and_unref(const SbDBusApi *d, SbDBusConnection *conn,
                                          SbDBusMessage *msg) {
    if (!msg) return;
    if (conn) (void)d->connection_send(conn, msg, NULL);
    d->message_unref(msg);
}

static inline bool sb_dbus_read_ref(const SbDBusApi *d, SbDBusMessageIter *it,
                                    const char **out_bus, const char **out_path) {
    if (d->message_iter_get_arg_type(it) != SB_DBUS_TYPE_STRUCT) return false;
    SbDBusMessageIter st;
    d->message_iter_recurse(it, &st);
    if (d->message_iter_get_arg_type(&st) != SB_DBUS_TYPE_STRING) return false;
    const char *b = NULL, *p = NULL;
    d->message_iter_get_basic(&st, &b);
    if (!d->message_iter_next(&st)) return false;
    if (d->message_iter_get_arg_type(&st) != SB_DBUS_TYPE_OBJECT_PATH) return false;
    d->message_iter_get_basic(&st, &p);
    if (!b || !p) return false;
    *out_bus = b;
    *out_path = p;
    return true;
}

static inline void sb_dbus_close_private(const SbDBusApi *d, SbDBusConnection **conn) {
    if (!conn || !*conn) return;
    d->connection_close(*conn);
    d->connection_unref(*conn);
    *conn = NULL;
}
