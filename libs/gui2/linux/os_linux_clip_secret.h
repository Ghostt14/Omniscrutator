// Concealed clipboard write helpers for Linux (included only by os_linux_clip.c).
// Wayland uses `wl-copy --sensitive` (wl-clipboard 2.3+); X11 serves CLIPBOARD in-process via
// libxcb with `x-kde-passwordManagerHint=secret` and NSPasteboard concealment markers so external
// clipboard managers skip copied passwords. Fails closed when concealment cannot be advertised.
#pragma once

#include "os_linux_internal.h"
#include <xcb/xcb.h>

#define OS_LIN_SECRET_MAX_BYTES (256u * 1024u)

typedef struct {
    xcb_connection_t *conn;
    xcb_window_t      win;
    xcb_timestamp_t   ts;
    xcb_atom_t        a_clipboard;
    xcb_atom_t        a_targets;
    xcb_atom_t        a_timestamp;
    xcb_atom_t        a_utf8;
    xcb_atom_t        a_text_utf8;
    xcb_atom_t        a_text_plain;
    xcb_atom_t        a_text;
    xcb_atom_t        a_kde_hint;
    xcb_atom_t        a_concealed;
    xcb_atom_t        a_transient;
    xcb_atom_t        a_autogen;
    uint8_t          *data;
    size_t            len;
} OsLinX11SecretJob;

static xcb_atom_t os_lin_secret_atom(xcb_connection_t *c, const char *name) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(
        c, xcb_intern_atom(c, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t a = r ? r->atom : XCB_ATOM_NONE;
    free(r);
    return a;
}

static void os_lin_secret_job_free(OsLinX11SecretJob *j) {
    if (!j) return;
    if (j->data) {
        explicit_bzero(j->data, j->len);
        free(j->data);
    }
    if (j->conn) {
        if (j->win != XCB_WINDOW_NONE) {
            xcb_destroy_window(j->conn, j->win);
            xcb_flush(j->conn);
        }
        xcb_disconnect(j->conn);
    }
    free(j);
}

// Obtain a fresh X server timestamp per ICCCM by touching a zero-length property on our window.
static xcb_timestamp_t os_lin_secret_server_time(xcb_connection_t *c, xcb_window_t win, xcb_atom_t prop) {
    xcb_change_property(c, XCB_PROP_MODE_APPEND, win, prop, XCB_ATOM_STRING, 8, 0, NULL);
    xcb_flush(c);
    int fd = xcb_get_file_descriptor(c);
    uint64_t deadline = os_lin_mono_ns() + 250000000uLL;
    for (;;) {
        xcb_generic_event_t *ev = xcb_poll_for_event(c);
        if (ev) {
            uint8_t type = ev->response_type & ~0x80u;
            if (type == XCB_PROPERTY_NOTIFY) {
                xcb_property_notify_event_t *pn = (xcb_property_notify_event_t *)ev;
                if (pn->window == win && pn->atom == prop) {
                    xcb_timestamp_t ts = pn->time;
                    free(ev);
                    return ts;
                }
            }
            free(ev);
            continue;
        }
        if (xcb_connection_has_error(c)) break;
        uint64_t now = os_lin_mono_ns();
        if (now >= deadline) break;
        int rem_ms = (int)((deadline - now + 999999uLL) / 1000000uLL);
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, rem_ms);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) break;
    }
    return XCB_CURRENT_TIME;
}

static void os_lin_secret_handle_req(const OsLinX11SecretJob *j, const xcb_selection_request_event_t *req) {
    xcb_atom_t prop = (req->property != XCB_ATOM_NONE) ? req->property : req->target;
    xcb_atom_t reply_prop = XCB_ATOM_NONE;

    if (req->selection == j->a_clipboard && prop != XCB_ATOM_NONE) {
        if (req->target == j->a_targets) {
            xcb_atom_t list[11];
            uint32_t n = 0;
            xcb_atom_t cands[11] = {
                j->a_targets, j->a_timestamp, j->a_utf8, j->a_text_utf8,
                j->a_text_plain, XCB_ATOM_STRING, j->a_text, j->a_kde_hint,
                j->a_concealed, j->a_transient, j->a_autogen,
            };
            for (size_t i = 0; i < 11u; i++) {
                if (cands[i] != XCB_ATOM_NONE) list[n++] = cands[i];
            }
            xcb_change_property(j->conn, XCB_PROP_MODE_REPLACE, req->requestor, prop,
                                XCB_ATOM_ATOM, 32, n, list);
            reply_prop = prop;
        } else if (req->target == j->a_timestamp) {
            uint32_t ts = (uint32_t)j->ts;
            xcb_change_property(j->conn, XCB_PROP_MODE_REPLACE, req->requestor, prop,
                                XCB_ATOM_INTEGER, 32, 1, &ts);
            reply_prop = prop;
        } else if (req->target == j->a_kde_hint) {
            static const char kHint[] = "secret";
            xcb_change_property(j->conn, XCB_PROP_MODE_REPLACE, req->requestor, prop,
                                j->a_kde_hint, 8, (uint32_t)(sizeof(kHint) - 1u), kHint);
            reply_prop = prop;
        } else if (req->target == j->a_concealed || req->target == j->a_transient ||
                   req->target == j->a_autogen) {
            xcb_change_property(j->conn, XCB_PROP_MODE_REPLACE, req->requestor, prop,
                                req->target, 8, 0, NULL);
            reply_prop = prop;
        } else if (req->target == j->a_utf8 || req->target == j->a_text_utf8 ||
                   req->target == j->a_text_plain || req->target == XCB_ATOM_STRING ||
                   req->target == j->a_text) {
            xcb_atom_t type = (req->target == j->a_text && j->a_utf8 != XCB_ATOM_NONE)
                                  ? j->a_utf8
                                  : req->target;
            xcb_change_property(j->conn, XCB_PROP_MODE_REPLACE, req->requestor, prop,
                                type, 8, (uint32_t)j->len, j->data);
            reply_prop = prop;
        }
    }

    xcb_selection_notify_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.response_type = XCB_SELECTION_NOTIFY;
    ev.time = req->time;
    ev.requestor = req->requestor;
    ev.selection = req->selection;
    ev.target = req->target;
    ev.property = reply_prop;
    xcb_send_event(j->conn, 0, req->requestor, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
    xcb_flush(j->conn);
}

static void *os_lin_x11_secret_thread(void *arg) {
    OsLinX11SecretJob *j = (OsLinX11SecretJob *)arg;
    for (;;) {
        xcb_generic_event_t *ev = xcb_wait_for_event(j->conn);
        if (!ev) break;
        uint8_t type = ev->response_type & ~0x80u;
        if (type == XCB_SELECTION_REQUEST) {
            os_lin_secret_handle_req(j, (const xcb_selection_request_event_t *)ev);
        } else if (type == XCB_SELECTION_CLEAR) {
            const xcb_selection_clear_event_t *sc = (const xcb_selection_clear_event_t *)ev;
            if (sc->selection == j->a_clipboard && sc->owner == j->win) {
                free(ev);
                break;
            }
        }
        free(ev);
    }
    os_lin_secret_job_free(j);
    return NULL;
}

static bool os_lin_x11_set_secret(const uint8_t *text, size_t len) {
    if (!text || len == 0 || len > OS_LIN_SECRET_MAX_BYTES) return false;
    int scr_num = 0;
    xcb_connection_t *c = xcb_connect(NULL, &scr_num);
    if (!c || xcb_connection_has_error(c)) {
        if (c) xcb_disconnect(c);
        return false;
    }
    uint32_t max_words = xcb_get_maximum_request_length(c);
    if (max_words <= 16u || len > ((size_t)max_words - 16u) * 4u) {
        xcb_disconnect(c);
        return false;
    }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    for (int i = 0; i < scr_num && it.rem; i++) xcb_screen_next(&it);
    if (!it.rem) {
        xcb_disconnect(c);
        return false;
    }

    OsLinX11SecretJob *j = (OsLinX11SecretJob *)calloc(1, sizeof(*j));
    if (!j) { xcb_disconnect(c); return false; }
    j->conn = c;
    j->data = (uint8_t *)malloc(len);
    if (!j->data) { os_lin_secret_job_free(j); return false; }
    memcpy(j->data, text, len);
    j->len = len;

    j->a_clipboard  = os_lin_secret_atom(c, "CLIPBOARD");
    j->a_targets    = os_lin_secret_atom(c, "TARGETS");
    j->a_timestamp  = os_lin_secret_atom(c, "TIMESTAMP");
    j->a_utf8       = os_lin_secret_atom(c, "UTF8_STRING");
    j->a_text_utf8  = os_lin_secret_atom(c, "text/plain;charset=utf-8");
    j->a_text_plain = os_lin_secret_atom(c, "text/plain");
    j->a_text       = os_lin_secret_atom(c, "TEXT");
    j->a_kde_hint   = os_lin_secret_atom(c, "x-kde-passwordManagerHint");
    j->a_concealed  = os_lin_secret_atom(c, "org.nspasteboard.ConcealedType");
    j->a_transient  = os_lin_secret_atom(c, "org.nspasteboard.TransientType");
    j->a_autogen    = os_lin_secret_atom(c, "org.nspasteboard.AutoGeneratedType");
    if (j->a_clipboard == XCB_ATOM_NONE || j->a_targets == XCB_ATOM_NONE ||
        j->a_utf8 == XCB_ATOM_NONE || j->a_kde_hint == XCB_ATOM_NONE) {
        os_lin_secret_job_free(j);
        return false;
    }

    j->win = xcb_generate_id(c);
    uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(c, 0, j->win, it.data->root, 0, 0, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
                      XCB_CW_EVENT_MASK, &mask);
    j->ts = os_lin_secret_server_time(c, j->win, j->a_kde_hint);

    xcb_set_selection_owner(c, j->win, j->a_clipboard, j->ts);
    xcb_get_selection_owner_reply_t *own = xcb_get_selection_owner_reply(
        c, xcb_get_selection_owner(c, j->a_clipboard), NULL);
    bool owned = own && own->owner == j->win;
    free(own);
    if (!owned) {
        os_lin_secret_job_free(j);
        return false;
    }

    pthread_t th;
    if (pthread_create(&th, NULL, os_lin_x11_secret_thread, j) != 0) {
        os_lin_secret_job_free(j);
        return false;
    }
    pthread_detach(th);
    return true;
}

static bool os_lin_wl_copy_supports_sensitive(void) {
    char *argv[] = { (char *)"wl-copy", (char *)"--help", NULL };
    char out[4096];
    Gui2LinuxChildOpts opts = { .timeout_ms = 200, .merge_stderr = true, .drain_to_eof = true };
    int code = 127;
    size_t n = gui2_linux_run_child(argv, &opts, out, sizeof(out), &code);
    return n > 0 && strstr(out, "--sensitive") != NULL;
}
