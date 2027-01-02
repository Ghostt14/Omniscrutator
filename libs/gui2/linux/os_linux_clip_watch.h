// Selection-generation tracker for Linux clipboard polling (included only by os_linux_clip.c).
// Detects a fresh copy even when its bytes match the previous clip (e.g. re-copying after deleting
// an entry from history) without ever calling `receive` on an offer or reading clipboard contents.
// Wayland binds ext_data_control_manager_v1 (preferred) or zwlr_data_control_manager_v1 (v1);
// X11 checks the CLIPBOARD selection owner window and its ICCCM TIMESTAMP target via libxcb.
// Returns 0 when no live watcher is available so callers keep hash-based deduplication.
#pragma once

#include "os_linux_internal.h"
#include <wayland-client.h>
#include <xcb/xcb.h>
#include <xcb/xcbext.h>

// Minimal wire descriptors matching wayland-scanner output for ext-data-control-v1 and
// wlr-data-control-unstable-v1 (v1). Keeping them inline avoids requiring wlr-protocols at build time.
static const struct wl_interface os_lin_ext_dc_device_iface;
static const struct wl_interface os_lin_ext_dc_offer_iface;
static const struct wl_interface os_lin_ext_dc_source_iface;
static const struct wl_interface os_lin_zwlr_dc_device_iface;
static const struct wl_interface os_lin_zwlr_dc_offer_iface;
static const struct wl_interface os_lin_zwlr_dc_source_iface;

static const struct wl_interface *os_lin_ext_dc_types[] = {
    NULL,
    NULL,
    &os_lin_ext_dc_source_iface,
    &os_lin_ext_dc_device_iface,
    &wl_seat_interface,
    &os_lin_ext_dc_source_iface,
    &os_lin_ext_dc_source_iface,
    &os_lin_ext_dc_offer_iface,
};

static const struct wl_message os_lin_ext_dc_mgr_reqs[] = {
    { "create_data_source", "n", os_lin_ext_dc_types + 2 },
    { "get_data_device", "no", os_lin_ext_dc_types + 3 },
    { "destroy", "", os_lin_ext_dc_types + 0 },
};
static const struct wl_interface os_lin_ext_dc_mgr_iface = {
    "ext_data_control_manager_v1", 1, 3, os_lin_ext_dc_mgr_reqs, 0, NULL,
};

static const struct wl_message os_lin_ext_dc_dev_reqs[] = {
    { "set_selection", "?o", os_lin_ext_dc_types + 5 },
    { "destroy", "", os_lin_ext_dc_types + 0 },
    { "set_primary_selection", "?o", os_lin_ext_dc_types + 6 },
};
static const struct wl_message os_lin_ext_dc_dev_evs[] = {
    { "data_offer", "n", os_lin_ext_dc_types + 7 },
    { "selection", "?o", os_lin_ext_dc_types + 7 },
    { "finished", "", os_lin_ext_dc_types + 0 },
    { "primary_selection", "?o", os_lin_ext_dc_types + 7 },
};
static const struct wl_interface os_lin_ext_dc_device_iface = {
    "ext_data_control_device_v1", 1, 3, os_lin_ext_dc_dev_reqs, 4, os_lin_ext_dc_dev_evs,
};

static const struct wl_message os_lin_dc_src_reqs[] = {
    { "offer", "s", os_lin_ext_dc_types + 0 },
    { "destroy", "", os_lin_ext_dc_types + 0 },
};
static const struct wl_message os_lin_dc_src_evs[] = {
    { "send", "sh", os_lin_ext_dc_types + 0 },
    { "cancelled", "", os_lin_ext_dc_types + 0 },
};
static const struct wl_interface os_lin_ext_dc_source_iface = {
    "ext_data_control_source_v1", 1, 2, os_lin_dc_src_reqs, 2, os_lin_dc_src_evs,
};

static const struct wl_message os_lin_dc_offer_reqs[] = {
    { "receive", "sh", os_lin_ext_dc_types + 0 },
    { "destroy", "", os_lin_ext_dc_types + 0 },
};
static const struct wl_message os_lin_dc_offer_evs[] = {
    { "offer", "s", os_lin_ext_dc_types + 0 },
};
static const struct wl_interface os_lin_ext_dc_offer_iface = {
    "ext_data_control_offer_v1", 1, 2, os_lin_dc_offer_reqs, 1, os_lin_dc_offer_evs,
};

static const struct wl_interface *os_lin_zwlr_dc_types[] = {
    NULL,
    NULL,
    &os_lin_zwlr_dc_source_iface,
    &os_lin_zwlr_dc_device_iface,
    &wl_seat_interface,
    &os_lin_zwlr_dc_source_iface,
    &os_lin_zwlr_dc_offer_iface,
};
static const struct wl_message os_lin_zwlr_dc_mgr_reqs[] = {
    { "create_data_source", "n", os_lin_zwlr_dc_types + 2 },
    { "get_data_device", "no", os_lin_zwlr_dc_types + 3 },
    { "destroy", "", os_lin_zwlr_dc_types + 0 },
};
static const struct wl_interface os_lin_zwlr_dc_mgr_iface = {
    "zwlr_data_control_manager_v1", 1, 3, os_lin_zwlr_dc_mgr_reqs, 0, NULL,
};
static const struct wl_message os_lin_zwlr_dc_dev_reqs[] = {
    { "set_selection", "?o", os_lin_zwlr_dc_types + 5 },
    { "destroy", "", os_lin_zwlr_dc_types + 0 },
};
static const struct wl_message os_lin_zwlr_dc_dev_evs[] = {
    { "data_offer", "n", os_lin_zwlr_dc_types + 6 },
    { "selection", "?o", os_lin_zwlr_dc_types + 6 },
    { "finished", "", os_lin_zwlr_dc_types + 0 },
};
static const struct wl_interface os_lin_zwlr_dc_device_iface = {
    "zwlr_data_control_device_v1", 1, 2, os_lin_zwlr_dc_dev_reqs, 3, os_lin_zwlr_dc_dev_evs,
};
static const struct wl_interface os_lin_zwlr_dc_source_iface = {
    "zwlr_data_control_source_v1", 1, 2, os_lin_dc_src_reqs, 2, os_lin_dc_src_evs,
};
static const struct wl_interface os_lin_zwlr_dc_offer_iface = {
    "zwlr_data_control_offer_v1", 1, 2, os_lin_dc_offer_reqs, 1, os_lin_dc_offer_evs,
};

typedef struct {
    struct wl_display  *dpy;
    struct wl_registry *reg;
    struct wl_seat     *seat;
    struct wl_proxy    *mgr;
    struct wl_proxy    *dev;
    struct wl_proxy    *pending_offer;
    uint32_t            ext_name;
    uint32_t            zwlr_name;
    uint32_t            seat_name;
    bool                finished;
    bool                no_data_control; // live compositor advertised neither ext nor zwlr data-control
    uint64_t            gen;
    uint64_t            retry_after_ns;
    char                display_name[128];
} OsLinWlClipWatch;

static OsLinWlClipWatch g_wl_clip_watch = { 0 };
// Monotonic across reconnects so a fresh watcher connection never reuses a prior generation.
static uint64_t         g_clip_watch_seq = 0;

static void os_lin_dc_destroy_proxy(struct wl_proxy *p, uint32_t opcode) {
    if (!p) return;
    wl_proxy_marshal_flags(p, opcode, NULL, wl_proxy_get_version(p), WL_MARSHAL_FLAG_DESTROY);
}

static void os_lin_dc_offer_mime(void *data, struct wl_proxy *offer, const char *mime) {
    (void)data; (void)offer; (void)mime;
}

static const struct {
    void (*offer)(void *, struct wl_proxy *, const char *);
} kOsLinDcOfferListener = { os_lin_dc_offer_mime };

static void os_lin_dc_on_data_offer(void *data, struct wl_proxy *dev, struct wl_proxy *id) {
    (void)dev;
    OsLinWlClipWatch *w = (OsLinWlClipWatch *)data;
    if (w->pending_offer && w->pending_offer != id) os_lin_dc_destroy_proxy(w->pending_offer, 1u);
    w->pending_offer = id;
    if (id) (void)wl_proxy_add_listener(id, (void (**)(void))&kOsLinDcOfferListener, w);
}

static void os_lin_dc_on_selection(void *data, struct wl_proxy *dev, struct wl_proxy *id) {
    (void)dev;
    OsLinWlClipWatch *w = (OsLinWlClipWatch *)data;
    if (w->pending_offer && w->pending_offer != id) os_lin_dc_destroy_proxy(w->pending_offer, 1u);
    w->pending_offer = NULL;
    if (id) os_lin_dc_destroy_proxy(id, 1u);
    w->gen = ++g_clip_watch_seq;
}

static void os_lin_dc_on_finished(void *data, struct wl_proxy *dev) {
    (void)dev;
    ((OsLinWlClipWatch *)data)->finished = true;
}

static void os_lin_dc_on_primary(void *data, struct wl_proxy *dev, struct wl_proxy *id) {
    (void)dev;
    OsLinWlClipWatch *w = (OsLinWlClipWatch *)data;
    if (w->pending_offer && w->pending_offer != id) os_lin_dc_destroy_proxy(w->pending_offer, 1u);
    w->pending_offer = NULL;
    if (id) os_lin_dc_destroy_proxy(id, 1u);
}

static const struct {
    void (*data_offer)(void *, struct wl_proxy *, struct wl_proxy *);
    void (*selection)(void *, struct wl_proxy *, struct wl_proxy *);
    void (*finished)(void *, struct wl_proxy *);
    void (*primary_selection)(void *, struct wl_proxy *, struct wl_proxy *);
} kOsLinDcDevListener = {
    os_lin_dc_on_data_offer,
    os_lin_dc_on_selection,
    os_lin_dc_on_finished,
    os_lin_dc_on_primary,
};

static void os_lin_dc_reg_global(void *data, struct wl_registry *reg, uint32_t name,
                                 const char *iface, uint32_t ver) {
    (void)reg;
    if (ver == 0 || !iface) return;
    OsLinWlClipWatch *w = (OsLinWlClipWatch *)data;
    if (strcmp(iface, "ext_data_control_manager_v1") == 0 && !w->ext_name) w->ext_name = name;
    else if (strcmp(iface, "zwlr_data_control_manager_v1") == 0 && !w->zwlr_name) w->zwlr_name = name;
    else if (strcmp(iface, "wl_seat") == 0 && !w->seat_name) w->seat_name = name;
}

static void os_lin_dc_reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener kOsLinDcRegListener = {
    os_lin_dc_reg_global,
    os_lin_dc_reg_remove,
};

static void os_lin_wl_watch_close(OsLinWlClipWatch *w, uint64_t backoff_ns) {
    if (w->pending_offer) { os_lin_dc_destroy_proxy(w->pending_offer, 1u); w->pending_offer = NULL; }
    if (w->dev) { os_lin_dc_destroy_proxy(w->dev, 1u); w->dev = NULL; }
    if (w->mgr) { os_lin_dc_destroy_proxy(w->mgr, 2u); w->mgr = NULL; }
    if (w->seat) { wl_seat_destroy(w->seat); w->seat = NULL; }
    if (w->reg) { wl_registry_destroy(w->reg); w->reg = NULL; }
    if (w->dpy) { wl_display_disconnect(w->dpy); w->dpy = NULL; }
    w->ext_name = w->zwlr_name = w->seat_name = 0;
    w->finished = false;
    w->no_data_control = false;
    w->gen = 0;
    w->retry_after_ns = backoff_ns ? (os_lin_mono_ns() + backoff_ns) : 0;
}

static uint64_t os_lin_clip_wl_gen(void) {
    const char *env = getenv("WAYLAND_DISPLAY");
    if (!env || !env[0]) return 0;
    if (env[0] != '/') {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (!rt || !rt[0]) return 0;
    }
    OsLinWlClipWatch *w = &g_wl_clip_watch;
    if (w->dpy && strcmp(w->display_name, env) != 0) os_lin_wl_watch_close(w, 0);
    if (!w->dpy) {
        if (strcmp(w->display_name, env) == 0 && w->retry_after_ns > os_lin_mono_ns()) return 0;
        snprintf(w->display_name, sizeof(w->display_name), "%s", env);
        w->no_data_control = false;
        w->dpy = wl_display_connect(NULL);
        if (!w->dpy) { w->retry_after_ns = os_lin_mono_ns() + 5000000000uLL; return 0; }
        w->reg = wl_display_get_registry(w->dpy);
        if (!w->reg || wl_registry_add_listener(w->reg, &kOsLinDcRegListener, w) != 0 ||
            wl_display_roundtrip(w->dpy) < 0) {
            os_lin_wl_watch_close(w, 5000000000uLL);
            return 0;
        }
        if (!w->ext_name && !w->zwlr_name) {
            os_lin_wl_watch_close(w, 30000000000uLL);
            w->no_data_control = true;
            return 0;
        }
        if (!w->seat_name) {
            os_lin_wl_watch_close(w, 30000000000uLL);
            return 0;
        }
        bool use_ext = (w->ext_name != 0);
        const struct wl_interface *mgr_if = use_ext ? &os_lin_ext_dc_mgr_iface : &os_lin_zwlr_dc_mgr_iface;
        const struct wl_interface *dev_if = use_ext ? &os_lin_ext_dc_device_iface : &os_lin_zwlr_dc_device_iface;
        uint32_t mgr_name = use_ext ? w->ext_name : w->zwlr_name;
        w->seat = (struct wl_seat *)wl_registry_bind(w->reg, w->seat_name, &wl_seat_interface, 1u);
        w->mgr = (struct wl_proxy *)wl_registry_bind(w->reg, mgr_name, mgr_if, 1u);
        if (!w->seat || !w->mgr) { os_lin_wl_watch_close(w, 5000000000uLL); return 0; }
        w->dev = wl_proxy_marshal_flags(w->mgr, 1u, dev_if, 1u, 0, NULL, w->seat);
        if (!w->dev || wl_proxy_add_listener(w->dev, (void (**)(void))&kOsLinDcDevListener, w) != 0 ||
            wl_display_roundtrip(w->dpy) < 0) {
            os_lin_wl_watch_close(w, 5000000000uLL);
            return 0;
        }
        (void)wl_display_flush(w->dpy);
        w->gen = ++g_clip_watch_seq;
        return w->gen;
    }
    if (w->finished) { os_lin_wl_watch_close(w, 5000000000uLL); return 0; }
    while (wl_display_prepare_read(w->dpy) != 0) {
        if (wl_display_dispatch_pending(w->dpy) < 0) { os_lin_wl_watch_close(w, 5000000000uLL); return 0; }
    }
    (void)wl_display_flush(w->dpy);
    struct pollfd pfd = { .fd = wl_display_get_fd(w->dpy), .events = POLLIN };
    int pr = poll(&pfd, 1, 0);
    if (pr > 0 && (pfd.revents & POLLIN)) {
        if (wl_display_read_events(w->dpy) < 0 || wl_display_dispatch_pending(w->dpy) < 0) {
            os_lin_wl_watch_close(w, 5000000000uLL);
            return 0;
        }
        (void)wl_display_flush(w->dpy);
    } else {
        wl_display_cancel_read(w->dpy);
        if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP))) {
            os_lin_wl_watch_close(w, 5000000000uLL);
            return 0;
        }
    }
    return w->gen;
}

#define OS_LIN_XFIXES_QUERY_VERSION          0u
#define OS_LIN_XFIXES_SELECT_SELECTION_INPUT 2u
#define OS_LIN_XFIXES_SEL_MASK               0x7u // SetSelectionOwner | WindowDestroy | ClientClose

static xcb_extension_t g_os_lin_xfixes_ext = { "XFIXES", 0 };

typedef struct {
    xcb_connection_t *conn;
    xcb_window_t      win;
    xcb_atom_t        a_clipboard;
    xcb_atom_t        a_timestamp;
    xcb_atom_t        a_prop;
    xcb_window_t      last_owner;
    xcb_timestamp_t   last_ts;
    uint8_t           xfixes_ev_base;
    uint64_t          gen;
    uint64_t          retry_after_ns;
    char              display_name[128];
} OsLinX11ClipWatch;

static OsLinX11ClipWatch g_x11_clip_watch = { 0 };

static void os_lin_x11_watch_close(OsLinX11ClipWatch *w, uint64_t backoff_ns) {
    if (w->conn) {
        if (w->win != XCB_WINDOW_NONE) xcb_destroy_window(w->conn, w->win);
        xcb_disconnect(w->conn);
        w->conn = NULL;
    }
    w->win = XCB_WINDOW_NONE;
    w->last_owner = XCB_WINDOW_NONE;
    w->last_ts = 0;
    w->xfixes_ev_base = 0;
    w->gen = 0;
    w->retry_after_ns = backoff_ns ? (os_lin_mono_ns() + backoff_ns) : 0;
}

// Subscribe to XFIXES 2.0 SelectionNotify on CLIPBOARD via <xcb/xcbext.h> (matching os_linux_wm.c)
// so only libxcb is required and the hidden panel sleeps with zero polling wakeups until a copy.
static void os_lin_x11_xfixes_init(OsLinX11ClipWatch *w) {
    w->xfixes_ev_base = 0;
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(w->conn, &g_os_lin_xfixes_ext);
    if (!ext || !ext->present || ext->first_event == 0) return;

    struct { uint8_t major; uint8_t minor; uint16_t length; uint32_t want_maj; uint32_t want_min; } vreq;
    memset(&vreq, 0, sizeof(vreq));
    vreq.want_maj = 2u;
    vreq.want_min = 0u;
    struct iovec vp[4];
    vp[2].iov_base = &vreq;
    vp[2].iov_len = sizeof(vreq);
    vp[3].iov_base = NULL;
    vp[3].iov_len = 0;
    xcb_protocol_request_t vpr = {
        .count = 2, .ext = &g_os_lin_xfixes_ext, .opcode = OS_LIN_XFIXES_QUERY_VERSION, .isvoid = 0,
    };
    unsigned int vseq = xcb_send_request(w->conn, XCB_REQUEST_CHECKED, vp + 2, &vpr);
    xcb_generic_error_t *verr = NULL;
    uint8_t *vrep = (uint8_t *)xcb_wait_for_reply(w->conn, vseq, &verr);
    free(verr);
    if (!vrep) return;
    uint32_t maj = 0;
    memcpy(&maj, vrep + 8, sizeof(maj));
    free(vrep);
    if (maj < 2u) return;

    struct {
        uint8_t major; uint8_t minor; uint16_t length;
        uint32_t window; uint32_t selection; uint32_t mask;
    } sreq;
    memset(&sreq, 0, sizeof(sreq));
    sreq.window = w->win;
    sreq.selection = w->a_clipboard;
    sreq.mask = OS_LIN_XFIXES_SEL_MASK;
    struct iovec sp[4];
    sp[2].iov_base = &sreq;
    sp[2].iov_len = sizeof(sreq);
    sp[3].iov_base = NULL;
    sp[3].iov_len = 0;
    xcb_protocol_request_t spr = {
        .count = 2, .ext = &g_os_lin_xfixes_ext, .opcode = OS_LIN_XFIXES_SELECT_SELECTION_INPUT, .isvoid = 1,
    };
    xcb_void_cookie_t ck = { .sequence = xcb_send_request(w->conn, XCB_REQUEST_CHECKED, sp + 2, &spr) };
    xcb_generic_error_t *serr = xcb_request_check(w->conn, ck);
    if (serr) { free(serr); return; }
    w->xfixes_ev_base = ext->first_event;
}

static bool os_lin_x11_handle_xfixes_ev(OsLinX11ClipWatch *w, const xcb_generic_event_t *ev) {
    if (!w || !ev || w->xfixes_ev_base == 0) return false;
    if ((ev->response_type & 0x7Fu) != w->xfixes_ev_base) return false;
    const uint8_t *raw = (const uint8_t *)ev;
    uint32_t owner = 0, sel = 0, sel_ts = 0;
    memcpy(&owner, raw + 8, sizeof(owner));
    memcpy(&sel, raw + 12, sizeof(sel));
    memcpy(&sel_ts, raw + 20, sizeof(sel_ts));
    if (sel != w->a_clipboard) return false;
    w->last_owner = (xcb_window_t)owner;
    w->last_ts = (xcb_timestamp_t)sel_ts;
    w->gen = ++g_clip_watch_seq;
    return true;
}

static void os_lin_x11_drain_events(OsLinX11ClipWatch *w) {
    if (!w || !w->conn) return;
    xcb_generic_event_t *ev;
    while ((ev = xcb_poll_for_event(w->conn)) != NULL) {
        (void)os_lin_x11_handle_xfixes_ev(w, ev);
        free(ev);
    }
}

static xcb_timestamp_t os_lin_x11_query_ts(OsLinX11ClipWatch *w) {
    if (!w->conn || w->win == XCB_WINDOW_NONE || w->a_timestamp == XCB_ATOM_NONE || w->a_prop == XCB_ATOM_NONE) {
        return 0;
    }
    xcb_delete_property(w->conn, w->win, w->a_prop);
    xcb_convert_selection(w->conn, w->win, w->a_clipboard, w->a_timestamp, w->a_prop, XCB_CURRENT_TIME);
    xcb_flush(w->conn);
    int fd = xcb_get_file_descriptor(w->conn);
    uint64_t deadline = os_lin_mono_ns() + 30000000uLL;
    for (;;) {
        xcb_generic_event_t *ev = xcb_poll_for_event(w->conn);
        if (ev) {
            uint8_t rt = ev->response_type & 0x7Fu;
            if (rt == XCB_SELECTION_NOTIFY) {
                xcb_selection_notify_event_t *sn = (xcb_selection_notify_event_t *)ev;
                xcb_atom_t prop = (sn->selection == w->a_clipboard && sn->target == w->a_timestamp)
                                  ? sn->property : XCB_ATOM_NONE;
                free(ev);
                if (prop != w->a_prop) return 0;
                xcb_get_property_reply_t *pr = xcb_get_property_reply(
                    w->conn, xcb_get_property(w->conn, 1, w->win, w->a_prop, XCB_GET_PROPERTY_TYPE_ANY, 0, 1), NULL);
                xcb_timestamp_t ts = 0;
                if (pr && pr->format == 32 && xcb_get_property_value_length(pr) >= 4) {
                    memcpy(&ts, xcb_get_property_value(pr), sizeof(ts));
                }
                free(pr);
                return ts;
            }
            (void)os_lin_x11_handle_xfixes_ev(w, ev);
            free(ev);
            continue;
        }
        if (xcb_connection_has_error(w->conn)) return 0;
        uint64_t now = os_lin_mono_ns();
        if (now >= deadline) return 0;
        int rem_ms = (int)((deadline - now + 999999uLL) / 1000000uLL);
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int r = poll(&pfd, 1, rem_ms);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return 0;
    }
}

static uint64_t os_lin_clip_x11_gen(bool *out_exact) {
    if (out_exact) *out_exact = false;
    const char *env = getenv("DISPLAY");
    if (!env || !env[0]) return 0;
    OsLinX11ClipWatch *w = &g_x11_clip_watch;
    if (w->conn && (strcmp(w->display_name, env) != 0 || xcb_connection_has_error(w->conn))) {
        os_lin_x11_watch_close(w, 0);
    }
    if (!w->conn) {
        if (strcmp(w->display_name, env) == 0 && w->retry_after_ns > os_lin_mono_ns()) return 0;
        snprintf(w->display_name, sizeof(w->display_name), "%s", env);
        w->conn = xcb_connect(NULL, NULL);
        if (!w->conn || xcb_connection_has_error(w->conn)) {
            os_lin_x11_watch_close(w, 5000000000uLL);
            return 0;
        }
        (void)fcntl(xcb_get_file_descriptor(w->conn), F_SETFD, FD_CLOEXEC);
        const xcb_setup_t *setup = xcb_get_setup(w->conn);
        xcb_screen_t *scr = setup ? xcb_setup_roots_iterator(setup).data : NULL;
        w->a_clipboard = os_lin_secret_atom(w->conn, "CLIPBOARD");
        w->a_timestamp = os_lin_secret_atom(w->conn, "TIMESTAMP");
        w->a_prop = os_lin_secret_atom(w->conn, "_SWITCHBLADE_CLIP_TS");
        if (!scr || w->a_clipboard == XCB_ATOM_NONE) {
            os_lin_x11_watch_close(w, 5000000000uLL);
            return 0;
        }
        w->win = xcb_generate_id(w->conn);
        xcb_create_window(w->conn, 0, w->win, scr->root, 0, 0, 1, 1, 0,
                          XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, NULL);
        os_lin_x11_xfixes_init(w);
        xcb_flush(w->conn);
    }
    os_lin_x11_drain_events(w);
    xcb_get_selection_owner_reply_t *rep = xcb_get_selection_owner_reply(
        w->conn, xcb_get_selection_owner(w->conn, w->a_clipboard), NULL);
    if (!rep) {
        if (xcb_connection_has_error(w->conn)) os_lin_x11_watch_close(w, 5000000000uLL);
        return w->gen;
    }
    xcb_window_t owner = rep->owner;
    free(rep);
    if (w->gen == 0) {
        w->last_owner = owner;
        w->last_ts = (owner != XCB_WINDOW_NONE) ? os_lin_x11_query_ts(w) : 0;
        w->gen = ++g_clip_watch_seq;
    } else if (owner != w->last_owner) {
        w->last_owner = owner;
        w->last_ts = (owner != XCB_WINDOW_NONE) ? os_lin_x11_query_ts(w) : 0;
        w->gen = ++g_clip_watch_seq;
    } else if (owner != XCB_WINDOW_NONE) {
        xcb_timestamp_t ts = os_lin_x11_query_ts(w);
        if (ts != 0 && w->last_ts != 0 && ts != w->last_ts) w->gen = ++g_clip_watch_seq;
        if (ts != 0) w->last_ts = ts;
    }
    // An X11 owner that ignores ICCCM TIMESTAMP can replace contents on the same window without
    // changing owner or ts; only mark exact when empty or TIMESTAMP-capable.
    if (out_exact) *out_exact = (w->last_owner == XCB_WINDOW_NONE || w->last_ts != 0);
    return w->gen;
}

#ifdef SB_CLIP_WATCH_TEST_HOOK
uint64_t sb_test_clip_sel_gen(bool is_wl, bool is_x11, bool *out_exact);
bool     sb_test_clip_wl_no_data_control(void);
#endif

static inline bool os_lin_clip_wl_lacks_data_control(void) {
#ifdef SB_CLIP_WATCH_TEST_HOOK
    return sb_test_clip_wl_no_data_control();
#else
    const char *env = getenv("WAYLAND_DISPLAY");
    if (!env || !env[0]) return false;
    if (env[0] != '/') {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (!rt || !rt[0]) return false;
    }
    return g_wl_clip_watch.no_data_control &&
           strcmp(g_wl_clip_watch.display_name, env) == 0;
#endif
}

static inline bool os_lin_clip_wl_paste_poll_forced(void) {
    const char *v = getenv("SWITCHBLADE_WL_PASTE_POLL");
    return v && strcmp(v, "1") == 0;
}

static uint64_t os_lin_clip_selection_gen(bool is_wl, bool is_x11, bool *out_exact) {
    if (out_exact) *out_exact = false;
#ifdef SB_CLIP_WATCH_TEST_HOOK
    (void)os_lin_clip_wl_gen;
    (void)os_lin_clip_x11_gen;
    return sb_test_clip_sel_gen(is_wl, is_x11, out_exact);
#else
    if (is_wl) {
        uint64_t g = os_lin_clip_wl_gen();
        if (out_exact) *out_exact = (g != 0);
        return g;
    }
    if (is_x11) return os_lin_clip_x11_gen(out_exact);
    return 0;
#endif
}

typedef struct {
    uint64_t last_gen;
    uint64_t text_done_gen;
    uint64_t img_done_gen;
} OsLinClipGenGate;

// Returns true when an authoritative watcher is active and the current selection generation has
// already been inspected for `is_image`, letting callers skip spawning wl-paste/xclip on idle ticks.
static inline bool os_lin_clip_gate_begin(OsLinClipGenGate *g, bool is_wl, bool is_x11,
                                          bool is_image, bool *out_changed, uint64_t *out_gen) {
    *out_changed = false;
    *out_gen = 0;
    bool exact = false;
    uint64_t gen = os_lin_clip_selection_gen(is_wl, is_x11, &exact);
    if (gen == 0) {
        g->last_gen = g->text_done_gen = g->img_done_gen = 0;
        // On a live Wayland compositor without ext/zwlr data-control (e.g. GNOME/Mutter),
        // wl-paste maps a transient surface that steals keyboard focus; skip periodic polls
        // unless SWITCHBLADE_WL_PASTE_POLL=1. Explicit reads bypass this gate.
        return is_wl && os_lin_clip_wl_lacks_data_control() && !os_lin_clip_wl_paste_poll_forced();
    }
    if (g->last_gen == 0) {
        g->last_gen = gen;
    } else if (gen != g->last_gen) {
        g->last_gen = gen;
        g->text_done_gen = g->img_done_gen = 0;
        *out_changed = true;
    }
    if (!exact) return false;
    *out_gen = gen;
    return (is_image ? g->img_done_gen : g->text_done_gen) == gen;
}

static inline void os_lin_clip_gate_done(OsLinClipGenGate *g, uint64_t gen, bool text, bool img) {
    if (gen == 0 || gen != g->last_gen) return;
    if (text) g->text_done_gen = gen;
    if (img) g->img_done_gen = gen;
}

// Hidden-panel clipboard wakeup: multiplexed onto blood_ui_poll on the main thread so Wayland
// (ext/zwlr data-control) and X11 (XFIXES 2.0 SelectionNotify) wake immediately on a copy with
// zero idle polling and never spawn wl-paste on compositors without data-control (e.g. GNOME).
// X11 servers lacking XFIXES fall back to a 500 ms owner/TIMESTAMP check (matching macOS).
#define OS_LIN_CLIP_WATCH_FALLBACK_NS 500000000uLL
#define OS_LIN_CLIP_WATCH_BE_RETRY_NS 5000000000uLL

static bool     g_clip_watch_enabled      = false;
static int      g_clip_watch_be           = 0; // 0 = none, 1 = wl, 2 = x11
static uint64_t g_clip_watch_be_retry_ns  = 0;
static uint64_t g_clip_watch_notified_gen = 0;
static uint64_t g_clip_watch_next_ns      = 0;

static int os_lin_clip_watch_pick_be(bool force) {
    if (!force && g_clip_watch_be != 0) return g_clip_watch_be;
    uint64_t now = os_lin_mono_ns();
    if (!force && now < g_clip_watch_be_retry_ns) return 0;
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *x11 = getenv("DISPLAY");
    if (wl && wl[0] && os_lin_has_cmd("wl-paste")) g_clip_watch_be = 1;
    else if (x11 && x11[0] && os_lin_has_cmd("xclip")) g_clip_watch_be = 2;
    else {
        g_clip_watch_be = 0;
        g_clip_watch_be_retry_ns = now + OS_LIN_CLIP_WATCH_BE_RETRY_NS;
    }
    return g_clip_watch_be;
}

static bool os_lin_clip_watch_pending(const OsLinClipGenGate *gate, uint64_t gen) {
    if (gen == 0 || gate->last_gen == 0 || gen == gate->last_gen) return false;
    return gen != g_clip_watch_notified_gen;
}

static bool os_lin_clip_watch_consume(const OsLinClipGenGate *gate, uint64_t gen) {
    if (gen == 0 || gen == gate->last_gen) {
        g_clip_watch_notified_gen = 0;
        return false;
    }
    if (gate->last_gen == 0 || gen == g_clip_watch_notified_gen) return false;
    g_clip_watch_notified_gen = gen;
    return true;
}

static uint64_t os_lin_clip_watch_set(uint64_t host, bool enabled) {
    g_clip_watch_notified_gen = 0;
    g_clip_watch_next_ns = 0;
    if (host == 0uLL || gui2_linux_shell_is_headless(host)) {
        g_clip_watch_enabled = false;
        g_clip_watch_be = 0;
        return 0;
    }
    g_clip_watch_enabled = enabled;
    g_clip_watch_be = 0;
    g_clip_watch_be_retry_ns = 0;
    if (enabled) (void)os_lin_clip_watch_pick_be(true);
    return 1;
}

static int os_lin_clip_watch_prepare_for(const OsLinClipGenGate *gate, int *io_timeout_ms) {
    if (!g_clip_watch_enabled) return -1;
    int be = os_lin_clip_watch_pick_be(false);
    if (be == 0) return -1;
#ifdef SB_CLIP_WATCH_TEST_HOOK
    bool exact = false;
    uint64_t gen = os_lin_clip_selection_gen(be == 1, be == 2, &exact);
    if (gen == 0 && be == 1 && os_lin_clip_wl_lacks_data_control() &&
        !os_lin_clip_wl_paste_poll_forced()) {
        return -1;
    }
    if (os_lin_clip_watch_pending(gate, gen) && io_timeout_ms) *io_timeout_ms = 0;
    return -1;
#else
    if (be == 1) {
        if (g_wl_clip_watch.dpy && g_wl_clip_watch.finished) {
            os_lin_wl_watch_close(&g_wl_clip_watch, 5000000000uLL);
            return -1;
        }
        if (!g_wl_clip_watch.dpy) (void)os_lin_clip_wl_gen();
        if (!g_wl_clip_watch.dpy) return -1;
        if (wl_display_dispatch_pending(g_wl_clip_watch.dpy) < 0) {
            os_lin_wl_watch_close(&g_wl_clip_watch, 5000000000uLL);
            return -1;
        }
        (void)wl_display_flush(g_wl_clip_watch.dpy);
        if (os_lin_clip_watch_pending(gate, g_wl_clip_watch.gen) && io_timeout_ms) *io_timeout_ms = 0;
        return wl_display_get_fd(g_wl_clip_watch.dpy);
    }
    if (!g_x11_clip_watch.conn) (void)os_lin_clip_x11_gen(NULL);
    if (!g_x11_clip_watch.conn) return -1;
    if (g_x11_clip_watch.xfixes_ev_base != 0) {
        os_lin_x11_drain_events(&g_x11_clip_watch);
        if (xcb_connection_has_error(g_x11_clip_watch.conn)) {
            os_lin_x11_watch_close(&g_x11_clip_watch, 5000000000uLL);
            return -1;
        }
        if (os_lin_clip_watch_pending(gate, g_x11_clip_watch.gen) && io_timeout_ms) *io_timeout_ms = 0;
        return xcb_get_file_descriptor(g_x11_clip_watch.conn);
    }
    if (io_timeout_ms) {
        uint64_t now = os_lin_mono_ns();
        if (g_clip_watch_next_ns == 0) g_clip_watch_next_ns = now + OS_LIN_CLIP_WATCH_FALLBACK_NS;
        int rem = (g_clip_watch_next_ns > now)
            ? (int)((g_clip_watch_next_ns - now + 999999uLL) / 1000000uLL)
            : 0;
        if (rem < *io_timeout_ms) *io_timeout_ms = rem;
    }
    return -1;
#endif
}

static bool os_lin_clip_watch_finish_for(const OsLinClipGenGate *gate, short revents) {
    if (!g_clip_watch_enabled) return false;
    int be = os_lin_clip_watch_pick_be(false);
    if (be == 0) return false;
#ifdef SB_CLIP_WATCH_TEST_HOOK
    (void)revents;
    bool exact = false;
    uint64_t gen = os_lin_clip_selection_gen(be == 1, be == 2, &exact);
    return os_lin_clip_watch_consume(gate, gen);
#else
    if (be == 1) {
        if (!g_wl_clip_watch.dpy) return false;
        if (revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) (void)os_lin_clip_wl_gen();
        return os_lin_clip_watch_consume(gate, g_wl_clip_watch.gen);
    }
    if (!g_x11_clip_watch.conn) return false;
    if (g_x11_clip_watch.xfixes_ev_base != 0) {
        if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
            os_lin_x11_watch_close(&g_x11_clip_watch, 5000000000uLL);
            return false;
        }
        if (revents & POLLIN) os_lin_x11_drain_events(&g_x11_clip_watch);
        if (xcb_connection_has_error(g_x11_clip_watch.conn)) {
            os_lin_x11_watch_close(&g_x11_clip_watch, 5000000000uLL);
            return false;
        }
        return os_lin_clip_watch_consume(gate, g_x11_clip_watch.gen);
    }
    uint64_t now = os_lin_mono_ns();
    if (now < g_clip_watch_next_ns) return false;
    g_clip_watch_next_ns = now + OS_LIN_CLIP_WATCH_FALLBACK_NS;
    return os_lin_clip_watch_consume(gate, os_lin_clip_x11_gen(NULL));
#endif
}

#ifdef SB_CLIP_WATCH_TEST_HOOK
bool sb_test_xfixes_decode(uint8_t ev_base, uint32_t clip_atom, const uint8_t raw[32],
                           uint32_t *out_owner, uint32_t *out_ts) {
    OsLinX11ClipWatch w = { 0 };
    w.xfixes_ev_base = ev_base;
    w.a_clipboard = clip_atom;
    bool ok = os_lin_x11_handle_xfixes_ev(&w, (const xcb_generic_event_t *)raw);
    if (out_owner) *out_owner = w.last_owner;
    if (out_ts) *out_ts = w.last_ts;
    return ok && w.gen != 0;
}
#endif
