// Linux AT-SPI2 accessibility provider tests (#205).
// Covers ABI layout parity, input validation, UTF-8 code-point indexing,
// NO_AT_BRIDGE / missing-bus / missing-libdbus no-ops, and (when dbus-daemon is
// installed) a live private dbus-daemon session with mock org.a11y.Bus and
// org.a11y.atspi.Registry (including re-entrant Properties.Set(Id) during Embed).
//
// Build and run (no display or network required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror -DSB_A11Y_TEST_HOOK -DSB_TEST_HAS_DBUS_H \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     $(pkg-config --cflags dbus-1) \
//     tests/a11y_linux_test.c libs/gui2/linux/window_host_linux.c \
//     $(pkg-config --libs dbus-1) -ldl -lpthread -lm \
//     -o .build/a11y_linux_test && .build/a11y_linux_test
//
// Note: window_host_linux.c itself is never linked against libdbus-1 in the app;
// only this test harness links -ldbus-1 to act as the mock registry and AT client.
#define _GNU_SOURCE
#include "gui2_linux.h"
#include "a11y_linux_dbus.h"
#include "a11y_linux_tree.h"
#ifdef SB_TEST_HAS_DBUS_H
#include <dbus/dbus.h>
_Static_assert(sizeof(SbDBusError) == sizeof(DBusError), "SbDBusError size");
_Static_assert(_Alignof(SbDBusError) == _Alignof(DBusError), "SbDBusError align");
_Static_assert(offsetof(SbDBusError, name) == offsetof(DBusError, name), "SbDBusError.name");
_Static_assert(offsetof(SbDBusError, message) == offsetof(DBusError, message), "SbDBusError.message");
_Static_assert(sizeof(SbDBusMessageIter) == sizeof(DBusMessageIter), "SbDBusMessageIter size");
_Static_assert(_Alignof(SbDBusMessageIter) == _Alignof(DBusMessageIter), "SbDBusMessageIter align");
_Static_assert(sizeof(DBusDispatchStatus) == sizeof(int), "DBusDispatchStatus size");
_Static_assert(SB_DBUS_DISPATCH_DATA_REMAINS == DBUS_DISPATCH_DATA_REMAINS, "DATA_REMAINS");
_Static_assert(SB_DBUS_DISPATCH_COMPLETE == DBUS_DISPATCH_COMPLETE, "COMPLETE");
_Static_assert(SB_DBUS_DISPATCH_NEED_MEMORY == DBUS_DISPATCH_NEED_MEMORY, "NEED_MEMORY");
#endif

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef void (*SbA11yTestPostDispatchFn)(const SbDBusApi *d, SbDBusConnection *atspi,
                                         const char *last_method);
void sb_a11y_test_set_post_dispatch(SbA11yTestPostDispatchFn fn);
void sb_a11y_test_reset(const char *soname_override);
bool sb_a11y_test_is_started(void);

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

// Valid packed UiHostTable handle: gen = 1, slot = 0 (slot + 1 = 1).
#define TEST_HOST ((1uLL << 32) | 1uLL)

static atomic_uint_fast64_t g_last_ev_kind = 0;
static atomic_uint_fast64_t g_last_ev_mods = 0;
static atomic_uint_fast64_t g_last_ev_id = 0;

// Minimal stubs for symbols referenced by window_host_linux.c.
void gui2_linux_shell_set_logical_size(uint64_t h, uint32_t w, uint32_t ht) { (void)h; (void)w; (void)ht; }
uint64_t gui2_linux_shell_set_ime_cursor(uint64_t h, const UiImeCursor *c, uint64_t n) {
    (void)h; (void)c; (void)n; return 0;
}
uint64_t gui2_linux_shell_ime_preedit(uint64_t h, uint8_t *o, uint64_t c) { (void)h; (void)o; (void)c; return 0; }
uint64_t gui2_linux_shell_ime_commit(uint64_t h, uint8_t *o, uint64_t c) { (void)h; (void)o; (void)c; return 0; }
uint64_t gui2_linux_shell_field_offsets(uint64_t h, const uint8_t *t, uint64_t l, float s,
                                        uint64_t f, const uint64_t *b, uint64_t c, float *o, uint64_t cap) {
    (void)h; (void)t; (void)l; (void)s; (void)f; (void)b; (void)c; (void)o; (void)cap;
    return 0;
}
uint64_t switchblade_mac_read_clipboard(uint64_t h, uint8_t *o, uint64_t c) { (void)h; (void)o; (void)c; return 0; }
uint64_t switchblade_mac_write_clipboard(uint64_t h, const uint8_t *t, uint64_t l) { (void)h; (void)t; (void)l; return 0; }
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    if (host != TEST_HOST) return 0;
    uint64_t lo = (uint64_t)(uint32_t)(int32_t)a;
    uint64_t hi = (uint64_t)(uint32_t)(int32_t)b;
    atomic_store(&g_last_ev_kind, kind);
    atomic_store(&g_last_ev_mods, mods);
    atomic_store(&g_last_ev_id, lo | (hi << 32));
    return 1;
}

static void test_validation_and_utf8(void) {
    CHECK((blood_ui_capabilities() & UI_CAP_A11Y) != 0uLL);

    // Host handle validation (0 and bogus handle 42 from window_host_tests.blood).
    CHECK(blood_ui_a11y_update(0, NULL, 0, NULL, 0, NULL, 0, 0, 0) == 0);
    CHECK(blood_ui_a11y_update(42, NULL, 0, NULL, 0, NULL, 0, 0, 0) == 0);
    CHECK(blood_ui_a11y_update((1uLL << 32) | (UI_MAX_WINDOWS + 1u), NULL, 0, NULL, 0, NULL, 0, 0, 0) == 0);
    CHECK(blood_ui_a11y_announce(0, (const uint8_t *)"hi", 2, 1) == 0);
    CHECK(blood_ui_a11y_announce(42, (const uint8_t *)"hi", 2, 1) == 0);

    // NULL pointers with non-zero counts and over-cap counts.
    UiA11yNode n = { .id = 1, .role = UI_A11Y_ROLE_BUTTON };
    CHECK(blood_ui_a11y_update(TEST_HOST, NULL, 1, NULL, 0, NULL, 0, 0, 0) == 0);
    CHECK(blood_ui_a11y_update(TEST_HOST, NULL, 0, NULL, 1, NULL, 0, 0, 0) == 0);
    CHECK(blood_ui_a11y_update(TEST_HOST, &n, 1, NULL, 0, NULL, 4, 0, 0) == 0);
    CHECK(blood_ui_a11y_update(TEST_HOST, &n, SB_A11Y_MAX_NODES + 1u, NULL, 0, NULL, 0, 0, 0) == 0);
    CHECK(blood_ui_a11y_update(TEST_HOST, NULL, 0, NULL, 0, (const uint8_t *)"x",
                               SB_A11Y_MAX_TEXT_BYTES + 1u, 0, 0) == 0);

    // OOB and u32-overflowing offsets/lengths.
    const uint8_t txt[] = "hello";
    n.label_at = 3; n.label_len = 3;
    CHECK(blood_ui_a11y_update(TEST_HOST, &n, 1, NULL, 0, txt, 5, 0, 0) == 0);
    n.label_at = UINT32_MAX; n.label_len = 2;
    CHECK(blood_ui_a11y_update(TEST_HOST, &n, 1, NULL, 0, txt, 5, 0, 0) == 0);
    n.label_at = 6; n.label_len = 0;
    CHECK(blood_ui_a11y_update(TEST_HOST, &n, 1, NULL, 0, txt, 5, 0, 0) == 0);
    n.label_at = 0; n.label_len = 0; n.value_at = 4; n.value_len = 2;
    CHECK(blood_ui_a11y_update(TEST_HOST, &n, 1, NULL, 0, txt, 5, 0, 0) == 0);

    // Invalid UTF-8: overlong, surrogate, truncated, > U+10FFFF, embedded NUL.
    const uint8_t bad_overlong[] = { 0xC0, 0xAF };
    const uint8_t bad_surr[]     = { 0xED, 0xA0, 0x80 };
    const uint8_t bad_trunc[]    = { 0xE2, 0x82 };
    const uint8_t bad_high[]     = { 0xF4, 0x90, 0x80, 0x80 };
    const uint8_t bad_nul[]      = { 'a', 0x00, 'b' };
    const struct { const uint8_t *p; size_t n; } bads[] = {
        { bad_overlong, sizeof(bad_overlong) },
        { bad_surr, sizeof(bad_surr) },
        { bad_trunc, sizeof(bad_trunc) },
        { bad_high, sizeof(bad_high) },
        { bad_nul, sizeof(bad_nul) },
    };
    for (size_t i = 0; i < sizeof(bads) / sizeof(bads[0]); i++) {
        UiA11yNode bn = { .id = 1, .label_at = 0, .label_len = (uint32_t)bads[i].n };
        CHECK(blood_ui_a11y_update(TEST_HOST, &bn, 1, NULL, 0, bads[i].p, bads[i].n, 0, 0) == 0);
        CHECK(blood_ui_a11y_announce(TEST_HOST, bads[i].p, bads[i].n, 1) == 0);
    }
    CHECK(blood_ui_a11y_announce(TEST_HOST, NULL, 1, 1) == 0);
    CHECK(blood_ui_a11y_announce(TEST_HOST, txt, 0, 1) == 0);

    // UTF-8 code-point slicing and GetStringAtOffset: "héllo 🌍\nnext!"
    const char *u = "h\xC3\xA9llo \xF0\x9F\x8C\x8D\nnext!";
    size_t ul = strlen(u);
    CHECK(sb_a11y_utf8_cp_count(u, ul) == 13);
    char *s = sb_a11y_utf8_slice_cp(u, ul, 1, 7);
    CHECK(s && strcmp(s, "\xC3\xA9llo \xF0\x9F\x8C\x8D") == 0);
    free(s);
    s = sb_a11y_utf8_slice_cp(u, ul, 6, -1);
    CHECK(s && strcmp(s, "\xF0\x9F\x8C\x8D\nnext!") == 0);
    free(s);
    int32_t lo = -1, hi = -1;
    s = sb_a11y_utf8_at_offset(u, ul, 6, SB_ATSPI_GRAN_CHAR, &lo, &hi);
    CHECK(s && strcmp(s, "\xF0\x9F\x8C\x8D") == 0 && lo == 6 && hi == 7);
    free(s);
    s = sb_a11y_utf8_at_offset(u, ul, 2, SB_ATSPI_GRAN_WORD, &lo, &hi);
    CHECK(s && strcmp(s, "h\xC3\xA9llo") == 0 && lo == 0 && hi == 5);
    free(s);
    s = sb_a11y_utf8_at_offset(u, ul, 9, SB_ATSPI_GRAN_LINE, &lo, &hi);
    CHECK(s && strcmp(s, "next!") == 0 && lo == 8 && hi == 13);
    free(s);

    // Path parsing (rejects 0, leading zero, non-digits, overflow).
    uint64_t pid = 0;
    CHECK(sb_a11y_parse_node_path("/org/a11y/atspi/accessible/18446744073709551615", &pid) && pid == UINT64_MAX);
    CHECK(!sb_a11y_parse_node_path("/org/a11y/atspi/accessible/18446744073709551616", &pid));
    CHECK(!sb_a11y_parse_node_path("/org/a11y/atspi/accessible/0", &pid));
    CHECK(!sb_a11y_parse_node_path("/org/a11y/atspi/accessible/01", &pid));
    CHECK(!sb_a11y_parse_node_path("/org/a11y/atspi/accessible/12a", &pid));

    // Tree cycles, orphans, and NaN/Inf/negative bounds.
    SbA11yTree t = { 0 };
    UiA11yNode cyc[3] = {
        { .id = 1, .parent = 2, .x = NAN, .y = INFINITY, .w = -5.0f, .h = 20.0f },
        { .id = 2, .parent = 1, .x = 10.0f, .y = 15.0f, .w = 100.0f, .h = 40.0f },
        { .id = 3, .parent = 999, .x = 1.0f, .y = 2.0f, .w = 3.0f, .h = 4.0f },
    };
    CHECK(sb_a11y_tree_apply(&t, cyc, 3, NULL, 0, NULL, 0, 1, true));
    CHECK(t.root_count == 2u); // broken cycle root + orphan
    int32_t ex, ey, ew, eh;
    sb_a11y_tree_extents(&t, sb_a11y_tree_find(&t, 1), SB_ATSPI_COORD_WINDOW, &ex, &ey, &ew, &eh);
    CHECK(ex == 10 && ey == 15 && ew == 0 && eh == 20);
    sb_a11y_tree_free(&t);
}

static void test_disabled_modes(void) {
    UiA11yNode n = { .id = 1, .role = UI_A11Y_ROLE_LABEL };

    // 1. Unset DBUS_SESSION_BUS_ADDRESS.
    unsetenv("DBUS_SESSION_BUS_ADDRESS");
    unsetenv("NO_AT_BRIDGE");
    sb_a11y_test_reset(NULL);
    CHECK(blood_ui_a11y_update(TEST_HOST, &n, 1, NULL, 0, NULL, 0, 0, 0) == 1);
    CHECK(blood_ui_a11y_announce(TEST_HOST, (const uint8_t *)"hi", 2, 1) == 0);
    CHECK(!sb_a11y_test_is_started());

    // 2. NO_AT_BRIDGE=1 even with a bus address set.
    setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/sb-test", 1);
    setenv("NO_AT_BRIDGE", "1", 1);
    sb_a11y_test_reset(NULL);
    CHECK(blood_ui_a11y_update(TEST_HOST, &n, 1, NULL, 0, NULL, 0, 0, 0) == 1);
    CHECK(blood_ui_a11y_announce(TEST_HOST, (const uint8_t *)"hi", 2, 1) == 0);
    CHECK(!sb_a11y_test_is_started());

    // 3. Missing libdbus soname.
    unsetenv("NO_AT_BRIDGE");
    sb_a11y_test_reset("libdbus-does-not-exist-sb.so.999");
    CHECK(blood_ui_a11y_update(TEST_HOST, &n, 1, NULL, 0, NULL, 0, 0, 0) == 1);
    CHECK(blood_ui_a11y_announce(TEST_HOST, (const uint8_t *)"hi", 2, 1) == 0);
    CHECK(!sb_a11y_test_is_started());

    unsetenv("DBUS_SESSION_BUS_ADDRESS");
    sb_a11y_test_reset(NULL);
}

#ifdef SB_TEST_HAS_DBUS_H
static pid_t g_daemon_pid = -1;
static void stop_daemon(void) {
    if (g_daemon_pid > 0) {
        kill(g_daemon_pid, SIGTERM);
        int st = 0;
        (void)waitpid(g_daemon_pid, &st, 0);
        g_daemon_pid = -1;
    }
}

static bool start_private_dbus(char *addr_out, size_t cap) {
    int pfd[2];
    if (pipe(pfd) != 0) return false;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return false; }
    if (pid == 0) {
        close(pfd[0]);
        char fdarg[32];
        snprintf(fdarg, sizeof(fdarg), "--print-address=%d", pfd[1]);
        execlp("dbus-daemon", "dbus-daemon", "--session", "--nofork", fdarg, (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    size_t n = 0;
    while (n + 1 < cap) {
        ssize_t r = read(pfd[0], addr_out + n, 1);
        if (r <= 0) break;
        if (addr_out[n] == '\n') break;
        n++;
    }
    addr_out[n] = '\0';
    close(pfd[0]);
    if (n == 0) {
        int st = 0;
        (void)waitpid(pid, &st, 0);
        return false;
    }
    g_daemon_pid = pid;
    atexit(stop_daemon);
    return true;
}

typedef struct SeenSignals {
    bool cache_add, cache_rem, child_add, child_rem;
    bool focus_on, focus_off, selected_on, checked_on;
    bool name_chg, val_chg, text_del, text_ins;
    bool win_act, win_deact;
    bool ann_polite, ann_assertive;
} SeenSignals;

static void record_signal(DBusMessage *m, SeenSignals *s) {
    const char *iface = dbus_message_get_interface(m);
    const char *mem = dbus_message_get_member(m);
    if (!iface || !mem) return;
    if (strcmp(iface, "org.a11y.atspi.Cache") == 0) {
        if (strcmp(mem, "AddAccessible") == 0) s->cache_add = true;
        if (strcmp(mem, "RemoveAccessible") == 0) s->cache_rem = true;
        return;
    }
    if (strcmp(iface, "org.a11y.atspi.Event.Window") == 0) {
        if (strcmp(mem, "Activate") == 0) s->win_act = true;
        if (strcmp(mem, "Deactivate") == 0) s->win_deact = true;
        return;
    }
    if (strcmp(iface, "org.a11y.atspi.Event.Object") != 0) return;
    DBusMessageIter it;
    if (!dbus_message_iter_init(m, &it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING) return;
    const char *kind = NULL;
    dbus_int32_t d1 = 0, d2 = 0;
    dbus_message_iter_get_basic(&it, &kind);
    if (!dbus_message_iter_next(&it)) return;
    dbus_message_iter_get_basic(&it, &d1);
    if (!dbus_message_iter_next(&it)) return;
    dbus_message_iter_get_basic(&it, &d2);
    if (strcmp(mem, "ChildrenChanged") == 0) {
        if (strcmp(kind, "add") == 0) s->child_add = true;
        if (strcmp(kind, "remove") == 0) s->child_rem = true;
    } else if (strcmp(mem, "StateChanged") == 0) {
        if (strcmp(kind, "focused") == 0 && d1 == 1) s->focus_on = true;
        if (strcmp(kind, "focused") == 0 && d1 == 0) s->focus_off = true;
        if (strcmp(kind, "selected") == 0 && d1 == 1) s->selected_on = true;
        if (strcmp(kind, "checked") == 0 && d1 == 1) s->checked_on = true;
    } else if (strcmp(mem, "PropertyChange") == 0) {
        if (strcmp(kind, "accessible-name") == 0) s->name_chg = true;
        if (strcmp(kind, "accessible-value") == 0) s->val_chg = true;
    } else if (strcmp(mem, "TextChanged") == 0) {
        if (strcmp(kind, "delete") == 0) s->text_del = true;
        if (strcmp(kind, "insert") == 0 && d2 == 3) s->text_ins = true;
    } else if (strcmp(mem, "Announcement") == 0 && dbus_message_iter_next(&it)) {
        DBusMessageIter v;
        dbus_message_iter_recurse(&it, &v);
        const char *txt = NULL;
        if (dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_STRING) {
            dbus_message_iter_get_basic(&v, &txt);
            if (d1 == 1 && txt && strcmp(txt, "3 results") == 0) s->ann_polite = true;
            if (d1 == 2 && txt && strcmp(txt, "Error!") == 0) s->ann_assertive = true;
        }
    }
}

// Regression hook for #337:
//   1 = flush GetRole reply and wait until GetChildren is readable on the bus fd.
//   2 = same as 1, then drain GetChildren into libdbus's internal buffer before poll().
static atomic_int g_post_dispatch_mode = 0;
static atomic_bool g_post_dispatch_triggered = false;
static atomic_bool g_post_dispatch_queued = false;

static void post_dispatch_wait_next(const SbDBusApi *d, SbDBusConnection *atspi,
                                    const char *last_method) {
    if (strcmp(last_method, "GetRole") != 0) return;
    int mode = atomic_exchange(&g_post_dispatch_mode, 0);
    if (mode == 0) return;
    d->connection_flush(atspi);
    int fd = -1;
    if (!d->connection_get_unix_fd(atspi, &fd) || fd < 0) return;
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int pr = 0;
    do {
        pr = poll(&pfd, 1, 1500);
    } while (pr < 0 && errno == EINTR);
    if (pr > 0 && (pfd.revents & POLLIN)) {
        atomic_store(&g_post_dispatch_triggered, true);
        if (mode == 2) {
            (void)d->connection_read_write(atspi, 0);
            if (d->connection_get_dispatch_status(atspi) == SB_DBUS_DISPATCH_DATA_REMAINS) {
                atomic_store(&g_post_dispatch_queued, true);
            }
        }
    }
}

static DBusMessage *call_sync(DBusConnection *c, const char *dest, const char *path,
                              const char *iface, const char *method) {
    DBusMessage *m = dbus_message_new_method_call(dest, path, iface, method);
    CHECK(m != NULL);
    DBusError err;
    dbus_error_init(&err);
    DBusMessage *r = dbus_connection_send_with_reply_and_block(c, m, 2000, &err);
    dbus_message_unref(m);
    if (!r) {
        fprintf(stderr, "D-Bus call %s.%s failed: %s\n", iface, method, err.message ? err.message : "?");
        dbus_error_free(&err);
        exit(1);
    }
    return r;
}

static void pump_mock(DBusConnection *c, const char *addr, bool enabled,
                      int *status_queries, char *app_bus, size_t app_bus_sz,
                      SeenSignals *seen, int timeout_ms) {
    dbus_connection_read_write(c, timeout_ms);
    DBusMessage *m = NULL;
    while ((m = dbus_connection_pop_message(c)) != NULL) {
        int mt = dbus_message_get_type(m);
        if (mt == DBUS_MESSAGE_TYPE_SIGNAL) {
            if (seen) record_signal(m, seen);
            dbus_message_unref(m);
            continue;
        }
        if (mt != DBUS_MESSAGE_TYPE_METHOD_CALL) { dbus_message_unref(m); continue; }
        const char *iface = dbus_message_get_interface(m);
        const char *mem = dbus_message_get_member(m);
        if (iface && mem && strcmp(iface, "org.freedesktop.DBus.Properties") == 0 && strcmp(mem, "Get") == 0) {
            (*status_queries)++;
            DBusMessage *rep = dbus_message_new_method_return(m);
            DBusMessageIter it, v;
            dbus_message_iter_init_append(rep, &it);
            dbus_bool_t b = enabled ? TRUE : FALSE;
            dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "b", &v);
            dbus_message_iter_append_basic(&v, DBUS_TYPE_BOOLEAN, &b);
            dbus_message_iter_close_container(&it, &v);
            dbus_connection_send(c, rep, NULL);
            dbus_message_unref(rep);
        } else if (iface && mem && strcmp(iface, "org.a11y.Bus") == 0 && strcmp(mem, "GetAddress") == 0) {
            DBusMessage *rep = dbus_message_new_method_return(m);
            dbus_message_append_args(rep, DBUS_TYPE_STRING, &addr, DBUS_TYPE_INVALID);
            dbus_connection_send(c, rep, NULL);
            dbus_message_unref(rep);
        } else if (iface && mem && strcmp(iface, "org.a11y.atspi.Socket") == 0 && strcmp(mem, "Embed") == 0) {
            DBusMessageIter it, st;
            CHECK(dbus_message_iter_init(m, &it));
            dbus_message_iter_recurse(&it, &st);
            const char *plug_bus = NULL, *plug_path = NULL;
            dbus_message_iter_get_basic(&st, &plug_bus);
            dbus_message_iter_next(&st);
            dbus_message_iter_get_basic(&st, &plug_path);
            CHECK(plug_bus && plug_path && strcmp(plug_path, SB_A11Y_ROOT_PATH) == 0);
            snprintf(app_bus, app_bus_sz, "%s", plug_bus);

            // Re-entrant Properties.Set(Application, Id, 77) BEFORE replying to Embed!
            DBusMessage *set = dbus_message_new_method_call(
                plug_bus, plug_path, "org.freedesktop.DBus.Properties", "Set");
            DBusMessageIter si, sv;
            const char *ai = "org.a11y.atspi.Application", *pn = "Id";
            dbus_int32_t idv = 77;
            dbus_message_iter_init_append(set, &si);
            dbus_message_iter_append_basic(&si, DBUS_TYPE_STRING, &ai);
            dbus_message_iter_append_basic(&si, DBUS_TYPE_STRING, &pn);
            dbus_message_iter_open_container(&si, DBUS_TYPE_VARIANT, "i", &sv);
            dbus_message_iter_append_basic(&sv, DBUS_TYPE_INT32, &idv);
            dbus_message_iter_close_container(&si, &sv);
            DBusError serr;
            dbus_error_init(&serr);
            DBusMessage *srep = dbus_connection_send_with_reply_and_block(c, set, 2000, &serr);
            dbus_message_unref(set);
            CHECK(srep != NULL);
            dbus_message_unref(srep);

            DBusMessage *rep = dbus_message_new_method_return(m);
            DBusMessageIter ri, rs;
            const char *rb = "org.a11y.atspi.Registry", *rp = SB_A11Y_ROOT_PATH;
            dbus_message_iter_init_append(rep, &ri);
            dbus_message_iter_open_container(&ri, DBUS_TYPE_STRUCT, NULL, &rs);
            dbus_message_iter_append_basic(&rs, DBUS_TYPE_STRING, &rb);
            dbus_message_iter_append_basic(&rs, DBUS_TYPE_OBJECT_PATH, &rp);
            dbus_message_iter_close_container(&ri, &rs);
            dbus_connection_send(c, rep, NULL);
            dbus_message_unref(rep);
        }
        dbus_message_unref(m);
    }
    dbus_connection_flush(c);
}

static void emit_status_enabled(DBusConnection *c, bool enabled) {
    DBusMessage *sig = dbus_message_new_signal(
        "/org/a11y/bus", "org.freedesktop.DBus.Properties", "PropertiesChanged");
    DBusMessageIter it, arr, e, v, inv;
    const char *iface = "org.a11y.Status", *k = "IsEnabled";
    dbus_bool_t b = enabled ? TRUE : FALSE;
    dbus_message_iter_init_append(sig, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &iface);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &arr);
    dbus_message_iter_open_container(&arr, DBUS_TYPE_DICT_ENTRY, NULL, &e);
    dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &k);
    dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "b", &v);
    dbus_message_iter_append_basic(&v, DBUS_TYPE_BOOLEAN, &b);
    dbus_message_iter_close_container(&e, &v);
    dbus_message_iter_close_container(&arr, &e);
    dbus_message_iter_close_container(&it, &arr);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "s", &inv);
    dbus_message_iter_close_container(&it, &inv);
    dbus_connection_send(c, sig, NULL);
    dbus_message_unref(sig);
    dbus_connection_flush(c);
}

static void test_live_dbus(void) {
    char addr[512] = { 0 };
    if (!start_private_dbus(addr, sizeof(addr))) {
        printf("SKIP live dbus-daemon test (dbus-daemon unavailable)\n");
        return;
    }
    dbus_threads_init_default();
    DBusError err;
    dbus_error_init(&err);
    DBusConnection *mock = dbus_connection_open_private(addr, &err);
    CHECK(mock && !dbus_error_is_set(&err));
    dbus_connection_set_exit_on_disconnect(mock, FALSE);
    CHECK(dbus_bus_register(mock, &err));
    CHECK(dbus_bus_request_name(mock, "org.a11y.Bus", 0, &err) == DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER);
    CHECK(dbus_bus_request_name(mock, "org.a11y.atspi.Registry", 0, &err) == DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER);
    dbus_bus_add_match(mock, "type='signal',interface='org.a11y.atspi.Event.Object'", &err);
    dbus_bus_add_match(mock, "type='signal',interface='org.a11y.atspi.Event.Window'", &err);
    dbus_bus_add_match(mock, "type='signal',interface='org.a11y.atspi.Cache'", &err);
    dbus_connection_flush(mock);

    setenv("DBUS_SESSION_BUS_ADDRESS", addr, 1);
    unsetenv("NO_AT_BRIDGE");
    sb_a11y_test_reset("libdbus-1.so.3");

    // Push initial tree while IsEnabled == false:
    //   10: List (10, 20, 400, 200)
    //   11: ListItem "Terminal" (parent 10, 5, 8, 390, 32, 1 of 5)
    //   12: TextField "Search" value "café" (0, 0, 400, 20)
    //   13: Switch "Dark" (parent 10)
    const char *tb = "ResultsTerminalSearchcaf\xC3\xA9" "Dark";
    UiA11yNode init[4] = {
        { .id = 10, .parent = 0, .x = 10, .y = 20, .w = 400, .h = 200,
          .label_at = 0, .label_len = 7, .role = UI_A11Y_ROLE_LIST },
        { .id = 11, .parent = 10, .x = 5, .y = 8, .w = 390, .h = 32,
          .label_at = 7, .label_len = 8, .pos_in_set = 1, .set_size = 5,
          .role = UI_A11Y_ROLE_LIST_ITEM, .flags = UI_A11Y_FLAG_SELECTABLE },
        { .id = 12, .parent = 0, .x = 0, .y = 0, .w = 400, .h = 20,
          .label_at = 15, .label_len = 6, .value_at = 21, .value_len = 5,
          .role = UI_A11Y_ROLE_TEXT_FIELD },
        { .id = 13, .parent = 10, .x = 0, .y = 40, .w = 100, .h = 24,
          .label_at = 26, .label_len = 4, .role = UI_A11Y_ROLE_SWITCH },
    };
    CHECK(blood_ui_a11y_update(TEST_HOST, init, 4, NULL, 0, (const uint8_t *)tb, strlen(tb), 0, 0) == 1);

    int status_q = 0;
    char app_bus[128] = { 0 };
    SeenSignals seen = { 0 };
    for (int i = 0; i < 40 && status_q < 2; i++) {
        pump_mock(mock, addr, false, &status_q, app_bus, sizeof(app_bus), &seen, 25);
    }
    CHECK(status_q == 2);
    CHECK(app_bus[0] == '\0'); // Must NOT embed while a11y is disabled.

    // Flip IsEnabled=true via PropertiesChanged -> must call GetAddress + Embed (and serve Set(Id)).
    emit_status_enabled(mock, true);
    for (int i = 0; i < 80 && app_bus[0] == '\0'; i++) {
        pump_mock(mock, addr, true, &status_q, app_bus, sizeof(app_bus), &seen, 25);
    }
    CHECK(app_bus[0] != '\0');

    // Verify Cache.GetItems returns root + 4 nodes = 5 items.
    DBusMessage *r = call_sync(mock, app_bus, SB_A11Y_CACHE_PATH, "org.a11y.atspi.Cache", "GetItems");
    DBusMessageIter it, arr;
    CHECK(dbus_message_iter_init(r, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY);
    dbus_message_iter_recurse(&it, &arr);
    int items = 0;
    while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRUCT) { items++; dbus_message_iter_next(&arr); }
    CHECK(items == 5);
    dbus_message_unref(r);

    // Verify Application.Id == 77, AtspiVersion == "2.1", and root Parent == Registry.
    {
        DBusMessage *m = dbus_message_new_method_call(app_bus, SB_A11Y_ROOT_PATH,
                                                      "org.freedesktop.DBus.Properties", "Get");
        const char *ai = "org.a11y.atspi.Application", *pn = "Id";
        dbus_message_append_args(m, DBUS_TYPE_STRING, &ai, DBUS_TYPE_STRING, &pn, DBUS_TYPE_INVALID);
        r = dbus_connection_send_with_reply_and_block(mock, m, 2000, &err);
        dbus_message_unref(m);
        CHECK(r != NULL);
        DBusMessageIter v;
        dbus_int32_t idv = 0;
        dbus_message_iter_init(r, &it);
        dbus_message_iter_recurse(&it, &v);
        dbus_message_iter_get_basic(&v, &idv);
        CHECK(idv == 77);
        dbus_message_unref(r);
    }
    {
        // Back-to-back GetRole -> GetChildren while the UI is idle (#337):
        //   mode 1: GetChildren arrives on the socket right after GetRole is dispatched.
        //   mode 2: GetChildren is already drained into libdbus's queue before poll().
        sb_a11y_test_set_post_dispatch(post_dispatch_wait_next);
        for (int mode = 1; mode <= 2; mode++) {
            atomic_store(&g_post_dispatch_triggered, false);
            atomic_store(&g_post_dispatch_queued, false);
            atomic_store(&g_post_dispatch_mode, mode);

            r = call_sync(mock, app_bus, SB_A11Y_ROOT_PATH, "org.a11y.atspi.Accessible", "GetRole");
            dbus_uint32_t role = 0;
            dbus_message_get_args(r, &err, DBUS_TYPE_UINT32, &role, DBUS_TYPE_INVALID);
            CHECK(role == SB_ATSPI_ROLE_APPLICATION);
            dbus_message_unref(r);

            r = call_sync(mock, app_bus, SB_A11Y_ROOT_PATH, "org.a11y.atspi.Accessible", "GetChildren");
            dbus_message_iter_init(r, &it);
            dbus_message_iter_recurse(&it, &arr);
            int kids = 0;
            while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRUCT) { kids++; dbus_message_iter_next(&arr); }
            CHECK(kids == 2); // 10 and 12
            dbus_message_unref(r);

            CHECK(atomic_load(&g_post_dispatch_triggered));
            if (mode == 2) CHECK(atomic_load(&g_post_dispatch_queued));
        }
        sb_a11y_test_set_post_dispatch(NULL);

        r = call_sync(mock, app_bus, "/org/a11y/atspi/accessible/12", "org.a11y.atspi.Accessible", "GetState");
        dbus_message_iter_init(r, &it);
        dbus_message_iter_recurse(&it, &arr);
        dbus_uint32_t w0 = 0;
        dbus_message_iter_get_basic(&arr, &w0);
        CHECK((w0 & (1u << SB_ATSPI_STATE_EDITABLE)) != 0u);
        CHECK((w0 & (1u << SB_ATSPI_STATE_FOCUSABLE)) != 0u);
        dbus_message_unref(r);

        // Component.GetExtents: node 11 is (5,8) relative to parent 10 (10,20) => (15,28) in WINDOW.
        DBusMessage *m = dbus_message_new_method_call(app_bus, "/org/a11y/atspi/accessible/11",
                                                      "org.a11y.atspi.Component", "GetExtents");
        dbus_uint32_t ct = SB_ATSPI_COORD_WINDOW;
        dbus_message_append_args(m, DBUS_TYPE_UINT32, &ct, DBUS_TYPE_INVALID);
        r = dbus_connection_send_with_reply_and_block(mock, m, 2000, &err);
        dbus_message_unref(m);
        CHECK(r != NULL);
        DBusMessageIter st;
        dbus_int32_t ex = 0, ey = 0, ew = 0, eh = 0;
        dbus_message_iter_init(r, &it);
        dbus_message_iter_recurse(&it, &st);
        dbus_message_iter_get_basic(&st, &ex); dbus_message_iter_next(&st);
        dbus_message_iter_get_basic(&st, &ey); dbus_message_iter_next(&st);
        dbus_message_iter_get_basic(&st, &ew); dbus_message_iter_next(&st);
        dbus_message_iter_get_basic(&st, &eh);
        CHECK(ex == 15 && ey == 28 && ew == 390 && eh == 32);
        dbus_message_unref(r);

        // Component.GrabFocus posts UI_EV_A11Y_ACTION / UI_A11Y_ACT_FOCUS with node id 11.
        r = call_sync(mock, app_bus, "/org/a11y/atspi/accessible/11", "org.a11y.atspi.Component", "GrabFocus");
        dbus_bool_t grabbed = FALSE;
        dbus_message_get_args(r, &err, DBUS_TYPE_BOOLEAN, &grabbed, DBUS_TYPE_INVALID);
        CHECK(grabbed == TRUE);
        CHECK(atomic_load(&g_last_ev_kind) == UI_EV_A11Y_ACTION);
        CHECK(atomic_load(&g_last_ev_mods) == UI_A11Y_ACT_FOCUS);
        CHECK(atomic_load(&g_last_ev_id) == 11uLL);
        dbus_message_unref(r);

        // Text.GetText on "café" (4 code points, 5 UTF-8 bytes): [1, 4) == "afé".
        m = dbus_message_new_method_call(app_bus, "/org/a11y/atspi/accessible/12",
                                         "org.a11y.atspi.Text", "GetText");
        dbus_int32_t s0 = 1, s1 = -1;
        dbus_message_append_args(m, DBUS_TYPE_INT32, &s0, DBUS_TYPE_INT32, &s1, DBUS_TYPE_INVALID);
        r = dbus_connection_send_with_reply_and_block(mock, m, 2000, &err);
        dbus_message_unref(m);
        CHECK(r != NULL);
        const char *got = NULL;
        dbus_message_get_args(r, &err, DBUS_TYPE_STRING, &got, DBUS_TYPE_INVALID);
        CHECK(got && strcmp(got, "af\xC3\xA9") == 0);
        dbus_message_unref(r);

        // Introspect returns XML.
        r = call_sync(mock, app_bus, "/org/a11y/atspi/accessible/12",
                      "org.freedesktop.DBus.Introspectable", "Introspect");
        const char *xml = NULL;
        dbus_message_get_args(r, &err, DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID);
        CHECK(xml && strstr(xml, "org.a11y.atspi.Text") != NULL);
        dbus_message_unref(r);
    }

    // Incremental update: select 11 + rename, check 13, change 12 text to "tea" (3 cp),
    // add 14, focus 12, then announce polite + assertive.
    const char *tb2 = "FilesSearchteaDarkNew";
    UiA11yNode upd[4] = {
        { .id = 11, .parent = 10, .label_at = 0, .label_len = 5,
          .role = UI_A11Y_ROLE_LIST_ITEM, .flags = UI_A11Y_FLAG_SELECTABLE | UI_A11Y_FLAG_SELECTED },
        { .id = 12, .parent = 0, .label_at = 5, .label_len = 6, .value_at = 11, .value_len = 3,
          .role = UI_A11Y_ROLE_TEXT_FIELD },
        { .id = 13, .parent = 10, .label_at = 14, .label_len = 4,
          .role = UI_A11Y_ROLE_SWITCH, .flags = UI_A11Y_FLAG_CHECKED },
        { .id = 14, .parent = 10, .label_at = 18, .label_len = 3, .role = UI_A11Y_ROLE_BUTTON },
    };
    CHECK(blood_ui_a11y_update(TEST_HOST, upd, 4, NULL, 0, (const uint8_t *)tb2, strlen(tb2), 12, 1) == 1);
    CHECK(blood_ui_a11y_announce(TEST_HOST, (const uint8_t *)"3 results", 9, 1) == 1);
    CHECK(blood_ui_a11y_announce(TEST_HOST, (const uint8_t *)"Error!", 6, 0) == 1);

    for (int i = 0; i < 80; i++) {
        pump_mock(mock, addr, true, &status_q, app_bus, sizeof(app_bus), &seen, 20);
        if (seen.cache_add && seen.child_add && seen.focus_on && seen.selected_on &&
            seen.checked_on && seen.name_chg && seen.val_chg && seen.text_del &&
            seen.text_ins && seen.win_act && seen.ann_polite && seen.ann_assertive) break;
    }
    CHECK(seen.cache_add && seen.child_add);
    CHECK(seen.focus_on && seen.selected_on && seen.checked_on);
    CHECK(seen.name_chg && seen.val_chg && seen.text_del && seen.text_ins);
    CHECK(seen.win_act && seen.ann_polite && seen.ann_assertive);

    // Remove node 14 and clear focus -> RemoveAccessible, ChildrenChanged(remove), focused=0, Deactivate.
    uint64_t rem = 14;
    CHECK(blood_ui_a11y_update(TEST_HOST, NULL, 0, &rem, 1, NULL, 0, 0, 1) == 1);
    for (int i = 0; i < 80; i++) {
        pump_mock(mock, addr, true, &status_q, app_bus, sizeof(app_bus), &seen, 20);
        if (seen.cache_rem && seen.child_rem && seen.focus_off && seen.win_deact) break;
    }
    CHECK(seen.cache_rem && seen.child_rem && seen.focus_off && seen.win_deact);

    sb_a11y_test_reset(NULL);
    CHECK(!sb_a11y_test_is_started());
    dbus_connection_close(mock);
    dbus_connection_unref(mock);
    stop_daemon();
    printf("PASS live dbus-daemon AT-SPI2 integration\n");
}
#endif

int main(void) {
    test_validation_and_utf8();
    test_disabled_modes();
#ifdef SB_TEST_HAS_DBUS_H
    test_live_dbus();
#endif
    printf("PASS a11y_linux_test\n");
    return 0;
}
