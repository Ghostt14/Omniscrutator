// COSMIC active-toplevel lookup via ext_foreign_toplevel_list_v1 + zcosmic_toplevel_info_v1 (v2).
// Included by os_linux_wm_active.h and os_linux_paste.h (keeps callers under 800 lines).
//
// Uses self-contained sb_-prefixed wl_interface descriptors (matching shell_linux_wayland_proto.h)
// over the already-linked libwayland-client, so zero new link dependencies are introduced.
// Every wait and roundtrip is bounded by a monotonic deadline so a stalled compositor cannot hang.
#pragma once

#include "os_linux_internal.h"
#include <wayland-client.h>

#define SB_COSMIC_TOPLEVEL_STATE_ACTIVATED 2u
#define WM_COSMIC_MAX_TOPLEVELS            128u
// Standalone lookup budget: slightly above cosmic-comp's ~150 ms toplevel state tick (#1567).
#define WM_COSMIC_WL_TIMEOUT_MS            200u

static const struct wl_interface *const sb_cosmic_null_types[5] = { NULL, NULL, NULL, NULL, NULL };

// ---- ext_foreign_toplevel_handle_v1 (v1) ----

static const struct wl_message sb_ext_ft_handle_requests[] = {
    { "destroy", "", (const struct wl_interface **)sb_cosmic_null_types },
};

static const struct wl_message sb_ext_ft_handle_events[] = {
    { "closed",     "",  (const struct wl_interface **)sb_cosmic_null_types },
    { "done",       "",  (const struct wl_interface **)sb_cosmic_null_types },
    { "title",      "s", (const struct wl_interface **)sb_cosmic_null_types },
    { "app_id",     "s", (const struct wl_interface **)sb_cosmic_null_types },
    { "identifier", "s", (const struct wl_interface **)sb_cosmic_null_types },
};

static const struct wl_interface sb_ext_ft_handle_interface = {
    "ext_foreign_toplevel_handle_v1", 1,
    1, sb_ext_ft_handle_requests,
    5, sb_ext_ft_handle_events,
};

// ---- ext_foreign_toplevel_list_v1 (v1) ----

static const struct wl_interface *const sb_ext_ft_list_toplevel_types[] = {
    &sb_ext_ft_handle_interface,
};

static const struct wl_message sb_ext_ft_list_requests[] = {
    { "stop",    "", (const struct wl_interface **)sb_cosmic_null_types },
    { "destroy", "", (const struct wl_interface **)sb_cosmic_null_types },
};

static const struct wl_message sb_ext_ft_list_events[] = {
    { "toplevel", "n", (const struct wl_interface **)sb_ext_ft_list_toplevel_types },
    { "finished", "",  (const struct wl_interface **)sb_cosmic_null_types },
};

static const struct wl_interface sb_ext_ft_list_interface = {
    "ext_foreign_toplevel_list_v1", 1,
    2, sb_ext_ft_list_requests,
    2, sb_ext_ft_list_events,
};

// ---- zcosmic_toplevel_handle_v1 (v2) ----

static const struct wl_message sb_cosmic_tl_handle_requests[] = {
    { "destroy", "", (const struct wl_interface **)sb_cosmic_null_types },
};

static const struct wl_message sb_cosmic_tl_handle_events[] = {
    { "closed",          "",       (const struct wl_interface **)sb_cosmic_null_types },
    { "done",            "",       (const struct wl_interface **)sb_cosmic_null_types },
    { "title",           "s",      (const struct wl_interface **)sb_cosmic_null_types },
    { "app_id",          "s",      (const struct wl_interface **)sb_cosmic_null_types },
    { "output_enter",    "o",      (const struct wl_interface **)sb_cosmic_null_types },
    { "output_leave",    "o",      (const struct wl_interface **)sb_cosmic_null_types },
    { "workspace_enter", "o",      (const struct wl_interface **)sb_cosmic_null_types },
    { "workspace_leave", "o",      (const struct wl_interface **)sb_cosmic_null_types },
    { "state",           "a",      (const struct wl_interface **)sb_cosmic_null_types },
    { "geometry",        "2oiiii", (const struct wl_interface **)sb_cosmic_null_types },
};

static const struct wl_interface sb_cosmic_tl_handle_interface = {
    "zcosmic_toplevel_handle_v1", 2,
    1, sb_cosmic_tl_handle_requests,
    10, sb_cosmic_tl_handle_events,
};

// ---- zcosmic_toplevel_info_v1 (v2) ----

static const struct wl_interface *const sb_cosmic_tl_info_get_types[] = {
    &sb_cosmic_tl_handle_interface,
    &sb_ext_ft_handle_interface,
};

static const struct wl_interface *const sb_cosmic_tl_info_toplevel_types[] = {
    &sb_cosmic_tl_handle_interface,
};

static const struct wl_message sb_cosmic_tl_info_requests[] = {
    { "stop",                "",    (const struct wl_interface **)sb_cosmic_null_types },
    { "get_cosmic_toplevel", "2no", (const struct wl_interface **)sb_cosmic_tl_info_get_types },
};

static const struct wl_message sb_cosmic_tl_info_events[] = {
    { "toplevel", "n", (const struct wl_interface **)sb_cosmic_tl_info_toplevel_types },
    { "finished", "",  (const struct wl_interface **)sb_cosmic_null_types },
    { "done",     "2", (const struct wl_interface **)sb_cosmic_null_types },
};

static const struct wl_interface sb_cosmic_tl_info_interface = {
    "zcosmic_toplevel_info_v1", 2,
    2, sb_cosmic_tl_info_requests,
    3, sb_cosmic_tl_info_events,
};

// ---- Listener state ----

typedef bool (*WmCosmicIgnoreFn)(const char *app_id);

typedef struct {
    struct wl_proxy *ext;
    struct wl_proxy *cosmic;
    char             app_id[128];
    bool             has_state;
    bool             activated;
    bool             closed;
} WmCosmicItem;

typedef struct {
    uint32_t         ext_list_name;
    uint32_t         cosmic_info_name;
    bool             has_ext_list;
    bool             has_cosmic_info;
    struct wl_proxy *ext_list;
    struct wl_proxy *cosmic_info;
    uint32_t         count;
    WmCosmicItem     items[WM_COSMIC_MAX_TOPLEVELS];
} WmCosmicState;

static inline bool wm_cosmic_state_has_activated(const void *data, size_t size) {
    if (!data || size < sizeof(uint32_t)) return false;
    const uint8_t *p = (const uint8_t *)data;
    for (size_t off = 0u; off + sizeof(uint32_t) <= size; off += sizeof(uint32_t)) {
        uint32_t v = 0u;
        memcpy(&v, p + off, sizeof(v));
        if (v == SB_COSMIC_TOPLEVEL_STATE_ACTIVATED) return true;
    }
    return false;
}

static void wm_cosmic_on_tl_noop(void *data, struct wl_proxy *p) { (void)data; (void)p; }
static void wm_cosmic_on_tl_str(void *data, struct wl_proxy *p, const char *s) { (void)data; (void)p; (void)s; }
static void wm_cosmic_on_tl_obj(void *data, struct wl_proxy *p, struct wl_proxy *o) { (void)data; (void)p; (void)o; }
static void wm_cosmic_on_tl_geom(void *data, struct wl_proxy *p, struct wl_proxy *o,
                                 int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)data; (void)p; (void)o; (void)x; (void)y; (void)w; (void)h;
}

static void wm_cosmic_on_closed(void *data, struct wl_proxy *p) {
    (void)p;
    WmCosmicItem *it = (WmCosmicItem *)data;
    it->closed = true;
    it->activated = false;
}

// Apply app_id and state immediately as they arrive; cosmic-comp sends zcosmic_toplevel_info_v1.done
// a full ~150 ms tick after state, and state may arrive either before or after app_id (#1567).
static void wm_cosmic_on_ext_app_id(void *data, struct wl_proxy *p, const char *app_id) {
    (void)p;
    WmCosmicItem *it = (WmCosmicItem *)data;
    snprintf(it->app_id, sizeof(it->app_id), "%s", app_id ? app_id : "");
    os_lin_trim_clean(it->app_id);
}

static const struct {
    void (*closed)(void *, struct wl_proxy *);
    void (*done)(void *, struct wl_proxy *);
    void (*title)(void *, struct wl_proxy *, const char *);
    void (*app_id)(void *, struct wl_proxy *, const char *);
    void (*identifier)(void *, struct wl_proxy *, const char *);
} sb_ext_ft_handle_listener = {
    wm_cosmic_on_closed,
    wm_cosmic_on_tl_noop,
    wm_cosmic_on_tl_str,
    wm_cosmic_on_ext_app_id,
    wm_cosmic_on_tl_str,
};

static void wm_cosmic_on_tl_state(void *data, struct wl_proxy *p, struct wl_array *state) {
    (void)p;
    WmCosmicItem *it = (WmCosmicItem *)data;
    it->activated = state ? wm_cosmic_state_has_activated(state->data, state->size) : false;
    it->has_state = true;
}

static const struct {
    void (*closed)(void *, struct wl_proxy *);
    void (*done)(void *, struct wl_proxy *);
    void (*title)(void *, struct wl_proxy *, const char *);
    void (*app_id)(void *, struct wl_proxy *, const char *);
    void (*output_enter)(void *, struct wl_proxy *, struct wl_proxy *);
    void (*output_leave)(void *, struct wl_proxy *, struct wl_proxy *);
    void (*workspace_enter)(void *, struct wl_proxy *, struct wl_proxy *);
    void (*workspace_leave)(void *, struct wl_proxy *, struct wl_proxy *);
    void (*state)(void *, struct wl_proxy *, struct wl_array *);
    void (*geometry)(void *, struct wl_proxy *, struct wl_proxy *, int32_t, int32_t, int32_t, int32_t);
} sb_cosmic_tl_handle_listener = {
    wm_cosmic_on_closed,
    wm_cosmic_on_tl_noop,
    wm_cosmic_on_tl_str,
    wm_cosmic_on_tl_str,
    wm_cosmic_on_tl_obj,
    wm_cosmic_on_tl_obj,
    wm_cosmic_on_tl_obj,
    wm_cosmic_on_tl_obj,
    wm_cosmic_on_tl_state,
    wm_cosmic_on_tl_geom,
};

static void wm_cosmic_on_ext_toplevel(void *data, struct wl_proxy *list, struct wl_proxy *handle) {
    (void)list;
    WmCosmicState *st = (WmCosmicState *)data;
    if (!handle) return;
    if (st->count >= WM_COSMIC_MAX_TOPLEVELS || !st->cosmic_info) {
        wl_proxy_marshal_flags(handle, 0u, NULL, wl_proxy_get_version(handle), WL_MARSHAL_FLAG_DESTROY);
        return;
    }
    WmCosmicItem *it = &st->items[st->count++];
    memset(it, 0, sizeof(*it));
    it->ext = handle;
    (void)wl_proxy_add_listener(handle, (void (**)(void))&sb_ext_ft_handle_listener, it);
    it->cosmic = wl_proxy_marshal_flags(
        st->cosmic_info, 1u, &sb_cosmic_tl_handle_interface,
        wl_proxy_get_version(st->cosmic_info), 0u, NULL, handle);
    if (it->cosmic) {
        (void)wl_proxy_add_listener(it->cosmic, (void (**)(void))&sb_cosmic_tl_handle_listener, it);
    }
}

static const struct {
    void (*toplevel)(void *, struct wl_proxy *, struct wl_proxy *);
    void (*finished)(void *, struct wl_proxy *);
} sb_ext_ft_list_listener = {
    wm_cosmic_on_ext_toplevel,
    wm_cosmic_on_tl_noop,
};

static void wm_cosmic_on_info_toplevel(void *data, struct wl_proxy *info, struct wl_proxy *handle) {
    (void)data; (void)info;
    // Never emitted for v2 bindings; destroy defensively if a compositor sends one.
    if (handle) wl_proxy_marshal_flags(handle, 0u, NULL, wl_proxy_get_version(handle), WL_MARSHAL_FLAG_DESTROY);
}

static const struct {
    void (*toplevel)(void *, struct wl_proxy *, struct wl_proxy *);
    void (*finished)(void *, struct wl_proxy *);
    void (*done)(void *, struct wl_proxy *);
} sb_cosmic_tl_info_listener = {
    wm_cosmic_on_info_toplevel,
    wm_cosmic_on_tl_noop,
    wm_cosmic_on_tl_noop,
};

static void wm_cosmic_on_global(void *data, struct wl_registry *reg, uint32_t name,
                                const char *iface, uint32_t version) {
    (void)reg;
    WmCosmicState *st = (WmCosmicState *)data;
    if (!iface) return;
    if (strcmp(iface, "ext_foreign_toplevel_list_v1") == 0 && version >= 1u && !st->has_ext_list) {
        st->ext_list_name = name;
        st->has_ext_list = true;
    } else if (strcmp(iface, "zcosmic_toplevel_info_v1") == 0 && version >= 2u && !st->has_cosmic_info) {
        st->cosmic_info_name = name;
        st->has_cosmic_info = true;
    }
}

static void wm_cosmic_on_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener sb_cosmic_registry_listener = {
    wm_cosmic_on_global,
    wm_cosmic_on_global_remove,
};

static void wm_cosmic_on_sync_done(void *data, struct wl_callback *cb, uint32_t serial) {
    (void)cb; (void)serial;
    *(bool *)data = true;
}

static const struct wl_callback_listener sb_cosmic_sync_listener = {
    wm_cosmic_on_sync_done,
};

static inline int wm_cosmic_rem_ms(uint64_t deadline_ns) {
    uint64_t now = os_lin_mono_ns();
    if (now >= deadline_ns) return 0;
    uint64_t ms = (deadline_ns - now + 999999uLL) / 1000000uLL;
    return ms > (uint64_t)INT_MAX ? INT_MAX : (int)ms;
}

// Flush queued requests (including get_cosmic_toplevel for toplevels created mid-wait) and dispatch
// one batch of incoming Wayland events before deadline_ns. Returns false on timeout, hangup, or error.
static inline bool wm_cosmic_dispatch_once(struct wl_display *dpy, uint64_t deadline_ns) {
    int fd = wl_display_get_fd(dpy);
    for (;;) {
        if (wl_display_prepare_read(dpy) != 0) {
            int n = wl_display_dispatch_pending(dpy);
            if (n < 0) return false;
            if (n > 0) return true;
            if (wm_cosmic_rem_ms(deadline_ns) <= 0) return false;
            continue;
        }
        while (wl_display_flush(dpy) < 0) {
            if (errno != EAGAIN) { wl_display_cancel_read(dpy); return false; }
            int rem = wm_cosmic_rem_ms(deadline_ns);
            if (rem <= 0) { wl_display_cancel_read(dpy); return false; }
            struct pollfd wp = { .fd = fd, .events = POLLOUT };
            int wr = poll(&wp, 1, rem);
            if (wr < 0 && errno == EINTR) continue;
            if (wr <= 0 || (wp.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                wl_display_cancel_read(dpy);
                return false;
            }
        }
        int rem = wm_cosmic_rem_ms(deadline_ns);
        if (rem <= 0) { wl_display_cancel_read(dpy); return false; }
        struct pollfd rp = { .fd = fd, .events = POLLIN };
        int rr = poll(&rp, 1, rem);
        if (rr < 0 && errno == EINTR) { wl_display_cancel_read(dpy); continue; }
        if (rr <= 0 || (rp.revents & (POLLERR | POLLNVAL)) || !(rp.revents & POLLIN)) {
            wl_display_cancel_read(dpy);
            return false;
        }
        if (wl_display_read_events(dpy) < 0) return false;
        return wl_display_dispatch_pending(dpy) >= 0;
    }
}

static inline bool wm_cosmic_roundtrip_until(struct wl_display *dpy, uint64_t deadline_ns) {
    struct wl_callback *cb = wl_display_sync(dpy);
    if (!cb) return false;
    bool done = false;
    if (wl_callback_add_listener(cb, &sb_cosmic_sync_listener, &done) < 0) {
        wl_callback_destroy(cb);
        return false;
    }
    while (!done) {
        if (!wm_cosmic_dispatch_once(dpy, deadline_ns)) break;
    }
    wl_callback_destroy(cb);
    return done;
}

static inline bool wm_cosmic_pick_active(const WmCosmicState *st, WmCosmicIgnoreFn ignore_fn,
                                         char *id_out, size_t id_sz,
                                         char *name_out, size_t name_sz) {
    for (uint32_t i = 0u; i < st->count; i++) {
        const WmCosmicItem *it = &st->items[i];
        if (it->closed || !it->app_id[0] || !it->activated) continue;
        if (ignore_fn && ignore_fn(it->app_id)) continue;
        snprintf(id_out, id_sz, "%s", it->app_id);
        snprintf(name_out, name_sz, "%s", it->app_id);
        return true;
    }
    return false;
}

static inline bool wm_cosmic_has_pending_open(const WmCosmicState *st) {
    for (uint32_t i = 0u; i < st->count; i++) {
        const WmCosmicItem *it = &st->items[i];
        if (it->closed || !it->cosmic) continue;
        if (!it->has_state) return true;
        if (it->activated && !it->app_id[0]) return true;
    }
    return false;
}

// Query the activated COSMIC toplevel over a single Wayland connection until deadline_ns.
// Returns false immediately when the compositor does not advertise both required globals.
// When wait_for_activation is true, keeps polling the same connection until a non-ignored toplevel
// activates (or deadline_ns expires); when false, stops once every open toplevel has reported state.
static inline bool wm_cosmic_wait_active_app(uint64_t deadline_ns, WmCosmicIgnoreFn ignore_fn,
                                             bool wait_for_activation,
                                             char *id_out, size_t id_sz,
                                             char *name_out, size_t name_sz) {
    if (!id_out || id_sz == 0u || !name_out || name_sz == 0u) return false;
    id_out[0] = '\0';
    name_out[0] = '\0';
    if (wm_cosmic_rem_ms(deadline_ns) <= 0) return false;

    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) return false;
    WmCosmicState *st = (WmCosmicState *)calloc(1, sizeof(*st));
    if (!st) { wl_display_disconnect(dpy); return false; }

    bool found = false;
    bool rt_ok = true;
    struct wl_registry *reg = wl_display_get_registry(dpy);
    if (!reg || wl_registry_add_listener(reg, &sb_cosmic_registry_listener, st) < 0) goto done;
    if (!wm_cosmic_roundtrip_until(dpy, deadline_ns)) goto done;
    if (!st->has_ext_list || !st->has_cosmic_info) goto done;

    // Bind zcosmic_toplevel_info_v1 first so get_cosmic_toplevel is ready for ext_list.toplevel.
    st->cosmic_info = (struct wl_proxy *)wl_registry_bind(
        reg, st->cosmic_info_name, &sb_cosmic_tl_info_interface, 2u);
    st->ext_list = (struct wl_proxy *)wl_registry_bind(
        reg, st->ext_list_name, &sb_ext_ft_list_interface, 1u);
    if (!st->cosmic_info || !st->ext_list) goto done;
    (void)wl_proxy_add_listener(st->cosmic_info, (void (**)(void))&sb_cosmic_tl_info_listener, st);
    (void)wl_proxy_add_listener(st->ext_list, (void (**)(void))&sb_ext_ft_list_listener, st);

    if (!wm_cosmic_roundtrip_until(dpy, deadline_ns)) goto done;
    if (st->count > 0u) rt_ok = wm_cosmic_roundtrip_until(dpy, deadline_ns);

    // cosmic-comp emits zcosmic_toplevel_handle_v1.state on a ~150 ms tick rather than before
    // wl_display.sync (#1567). Keep this connection open and act on state without waiting for done.
    for (;;) {
        if (wm_cosmic_pick_active(st, ignore_fn, id_out, id_sz, name_out, name_sz)) {
            found = true;
            break;
        }
        if (!rt_ok) break;
        if (!wait_for_activation && !wm_cosmic_has_pending_open(st)) break;
        if (!wm_cosmic_dispatch_once(dpy, deadline_ns)) break;
    }

done:
    // Destroy extension handles before their ext_foreign_toplevel_handle_v1 peers, then disconnect.
    for (uint32_t i = 0u; i < st->count; i++) {
        if (st->items[i].cosmic) wl_proxy_destroy(st->items[i].cosmic);
        if (st->items[i].ext) wl_proxy_destroy(st->items[i].ext);
    }
    if (st->cosmic_info) wl_proxy_destroy(st->cosmic_info);
    if (st->ext_list) wl_proxy_destroy(st->ext_list);
    if (reg) wl_registry_destroy(reg);
    wl_display_disconnect(dpy);
    free(st);
    return found;
}

static inline bool wm_cosmic_active_app(char *id_out, size_t id_sz, char *name_out, size_t name_sz) {
    uint64_t deadline_ns = os_lin_mono_ns() + (uint64_t)WM_COSMIC_WL_TIMEOUT_MS * 1000000uLL;
    return wm_cosmic_wait_active_app(deadline_ns, NULL, false, id_out, id_sz, name_out, name_sz);
}
