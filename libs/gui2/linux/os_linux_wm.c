// Window management for Linux (libs/gui2/linux/os_linux_wm.c). window_metrics_read streams the raw
// facts the commands plan against as WINFRAME_LINUX_V1: X11 EWMH/RandR facts as TSV, and the
// Hyprland or sway IPC replies as length-prefixed JSON; src/window_frames_linux.blood parses them and
// the shared frame math in src/window_frames.blood picks the rect. window_set_frame then applies it
// with _NET_MOVERESIZE_WINDOW on X11, or a Hyprland/sway IPC command. Other Wayland sessions report
// an unsupported backend so Switchblade can say so instead of failing silently.
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "os_linux_wm_extents.h"
#include "os_linux_wm_strut.h"
#include <inttypes.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <xcb/xcb.h>
#include <xcb/xcbext.h>

#define WM_OP_SET_FRAME  0u
#define WM_OP_EXIT_FS    1u
#define WM_OP_ENTER_FS   2u
#define WM_MAX_MONITORS  16u
#define WM_MAX_WINDOWS   64u
#define WM_MAX_CLIENTS   1024u
#define WM_COORD_MAX     32767.0f

typedef enum { WM_NONE, WM_X11, WM_HYPRLAND, WM_SWAY } WmBackend;

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    bool   full;
} WmOut;

static void wm_put(WmOut *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void wm_put(WmOut *o, const char *fmt, ...) {
    if (o->full) return;
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= sizeof(line) || o->len + (size_t)n > o->cap) {
        o->full = true;
        return;
    }
    memcpy(o->buf + o->len, line, (size_t)n);
    o->len += (size_t)n;
}

static void wm_put_bytes(WmOut *o, const char *p, size_t n) {
    if (o->full) return;
    if (o->len + n > o->cap) {
        o->full = true;
        return;
    }
    memcpy(o->buf + o->len, p, n);
    o->len += n;
}

static bool wm_env_set(const char *k) {
    const char *v = getenv(k);
    return v && v[0];
}

// Hyprland and sway each export their IPC socket; any other Wayland session can't move another
// client's window, and XWayland's DISPLAY there only sees X clients, so it counts as unsupported.
static WmBackend wm_backend(void) {
    if (wm_env_set("HYPRLAND_INSTANCE_SIGNATURE")) return WM_HYPRLAND;
    if (wm_env_set("SWAYSOCK")) return WM_SWAY;
    if (wm_env_set("WAYLAND_DISPLAY")) return WM_NONE;
    const char *st = getenv("XDG_SESSION_TYPE");
    if (st && strcmp(st, "wayland") == 0) return WM_NONE;
    return wm_env_set("DISPLAY") ? WM_X11 : WM_NONE;
}

static int32_t wm_round(float v) {
    return (int32_t)(v < 0.0f ? v - 0.5f : v + 0.5f);
}

static bool wm_rect_ok(float x, float y, float w, float h) {
    return x >= -WM_COORD_MAX && x <= WM_COORD_MAX && y >= -WM_COORD_MAX && y <= WM_COORD_MAX &&
           w >= 1.0f && w <= WM_COORD_MAX && h >= 1.0f && h <= WM_COORD_MAX;
}

// ---- Unix-socket IPC (Hyprland, sway) ----

static int wm_unix_connect(const char *path) {
    if (!path || !path[0]) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    size_t n = strlen(path);
    if (n >= sizeof(sa.sun_path)) return -1;
    memcpy(sa.sun_path, path, n + 1u);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool wm_write_all(int fd, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    while (n > 0) {
        ssize_t w = send(fd, b, n, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        b += (size_t)w;
        n -= (size_t)w;
    }
    return true;
}

static bool wm_read_exact(int fd, void *p, size_t n) {
    uint8_t *b = (uint8_t *)p;
    while (n > 0) {
        ssize_t r = read(fd, b, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        b += (size_t)r;
        n -= (size_t)r;
    }
    return true;
}

// Read until EOF; 0 when nothing came back or the reply would not fit.
static size_t wm_read_all(int fd, char *out, size_t cap) {
    size_t len = 0;
    for (;;) {
        if (len == cap) {
            char probe;
            ssize_t r = read(fd, &probe, 1);
            return r == 0 ? len : 0;
        }
        ssize_t r = read(fd, out + len, cap - len);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return 0;
        if (r == 0) return len;
        len += (size_t)r;
    }
}

static int wm_hypr_connect(void) {
    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!sig || !sig[0] || strchr(sig, '/')) return -1;
    char path[512];
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt && rt[0]) {
        int n = snprintf(path, sizeof(path), "%s/hypr/%s/.socket.sock", rt, sig);
        if (n > 0 && (size_t)n < sizeof(path)) {
            int fd = wm_unix_connect(path);
            if (fd >= 0) return fd;
        }
    }
    int n = snprintf(path, sizeof(path), "/tmp/hypr/%s/.socket.sock", sig);
    if (n <= 0 || (size_t)n >= sizeof(path)) return -1;
    return wm_unix_connect(path);
}

static size_t wm_hypr_request(const char *req, char *out, size_t cap) {
    int fd = wm_hypr_connect();
    if (fd < 0) return 0;
    size_t n = wm_write_all(fd, req, strlen(req)) ? wm_read_all(fd, out, cap) : 0;
    close(fd);
    return n;
}

#define WM_SWAY_RUN_COMMAND 0u
#define WM_SWAY_GET_TREE    4u

// One i3-ipc round trip over $SWAYSOCK: "i3-ipc", payload length, type, payload; same framing back.
static size_t wm_sway_request(uint32_t type, const char *payload, char *out, size_t cap) {
    int fd = wm_unix_connect(getenv("SWAYSOCK"));
    if (fd < 0) return 0;
    uint32_t plen = (uint32_t)strlen(payload);
    uint8_t hdr[14];
    memcpy(hdr, "i3-ipc", 6);
    memcpy(hdr + 6, &plen, 4);
    memcpy(hdr + 10, &type, 4);
    size_t got = 0;
    uint8_t rhdr[14];
    if (wm_write_all(fd, hdr, sizeof(hdr)) && wm_write_all(fd, payload, plen) &&
        wm_read_exact(fd, rhdr, sizeof(rhdr)) && memcmp(rhdr, "i3-ipc", 6) == 0) {
        uint32_t rlen = 0, rtype = 0;
        memcpy(&rlen, rhdr + 6, 4);
        memcpy(&rtype, rhdr + 10, 4);
        if (rtype == type && (size_t)rlen <= cap && wm_read_exact(fd, out, rlen)) got = rlen;
    }
    close(fd);
    return got;
}

static void wm_put_json(WmOut *o, const char *name, const char *body, size_t n) {
    if (n == 0) return;
    wm_put(o, "JSON\t%s\t%zu\n", name, n);
    wm_put_bytes(o, body, n);
    wm_put(o, "\n");
}

// ---- X11 (EWMH + RandR) ----

static xcb_extension_t wm_randr_ext = { "RANDR", 0 };

static xcb_atom_t wm_atom(xcb_connection_t *c, const char *name) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t a = r ? r->atom : XCB_ATOM_NONE;
    free(r);
    return a;
}

// Up to max 32-bit items of a property; returns how many were read.
static uint32_t wm_prop32(xcb_connection_t *c, xcb_window_t w, xcb_atom_t prop, uint32_t *out, uint32_t max) {
    if (prop == XCB_ATOM_NONE || max == 0) return 0;
    xcb_get_property_reply_t *r = xcb_get_property_reply(c, xcb_get_property(c, 0, w, prop, XCB_GET_PROPERTY_TYPE_ANY, 0, max), NULL);
    uint32_t n = 0;
    if (r && r->format == 32) {
        n = (uint32_t)xcb_get_property_value_length(r) / 4u;
        if (n > max) n = max;
        memcpy(out, xcb_get_property_value(r), (size_t)n * 4u);
    }
    free(r);
    return n;
}

static void wm_copy_ascii(const char *src, size_t n, char *out, size_t cap) {
    if (!out || cap == 0) return;
    size_t k = 0;
    for (size_t i = 0; i < n && k + 1u < cap; i++) {
        unsigned char ch = (unsigned char)src[i];
        out[k++] = (ch >= 0x20u && ch < 0x7Fu) ? (char)ch : '?';
    }
    out[k] = '\0';
}

// Read WM_CLASS's (instance, class) pair folded to printable ASCII.
static void wm_x11_class_pair(xcb_connection_t *c, xcb_window_t w, char *inst, size_t inst_cap, char *cls, size_t cls_cap) {
    if (inst && inst_cap) inst[0] = '\0';
    if (cls && cls_cap) cls[0] = '\0';
    if (w == XCB_WINDOW_NONE) return;
    xcb_get_property_reply_t *r = xcb_get_property_reply(c, xcb_get_property(c, 0, w, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 0, 64), NULL);
    if (r && r->format == 8) {
        const char *v = (const char *)xcb_get_property_value(r);
        size_t len = (size_t)xcb_get_property_value_length(r);
        size_t first = strnlen(v, len);
        wm_copy_ascii(v, first, inst, inst_cap);
        if (first + 1u < len && v[first + 1u]) {
            const char *second = v + first + 1u;
            wm_copy_ascii(second, strnlen(second, len - first - 1u), cls, cls_cap);
        }
    }
    free(r);
}

// WM_CLASS's class name (falling back to its instance), folded to printable ASCII so it stays one
// valid UTF-8 TSV field.
static void wm_x11_class(xcb_connection_t *c, xcb_window_t w, char *out, size_t cap) {
    char inst[128];
    wm_x11_class_pair(c, w, inst, sizeof(inst), out, cap);
    if (out[0] == '\0' && inst[0] != '\0') snprintf(out, cap, "%s", inst);
}

static bool wm_randr_query_version(xcb_connection_t *c, uint32_t *maj_out, uint32_t *min_out) {
    struct { uint8_t major; uint8_t minor; uint16_t length; uint32_t want_major; uint32_t want_minor; } req;
    memset(&req, 0, sizeof(req));
    req.want_major = 1u;
    req.want_minor = 6u;
    struct iovec parts[4];
    parts[2].iov_base = &req;
    parts[2].iov_len = sizeof(req);
    parts[3].iov_base = NULL;
    parts[3].iov_len = 0;
    xcb_protocol_request_t pr = { .count = 2, .ext = &wm_randr_ext, .opcode = 0, .isvoid = 0 };
    unsigned int seq = xcb_send_request(c, XCB_REQUEST_CHECKED, parts + 2, &pr);
    xcb_generic_error_t *err = NULL;
    uint8_t *rep = (uint8_t *)xcb_wait_for_reply(c, seq, &err);
    free(err);
    if (!rep) return false;
    uint32_t maj = 0, min = 0;
    memcpy(&maj, rep + 8, 4);
    memcpy(&min, rep + 12, 4);
    free(rep);
    if (maj_out) *maj_out = maj;
    if (min_out) *min_out = min;
    return true;
}

// RandR 1.5 GetMonitors, spoken through xcbext so only libxcb is needed.
uint32_t os_lin_x11_monitors(xcb_connection_t *c, uint32_t root, OsLinMonitor *out, uint32_t max) {
    if (!c || !out || max == 0) return 0;
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(c, &wm_randr_ext);
    if (!ext || !ext->present) return 0;
    uint32_t maj = 0, min = 0;
    if (!wm_randr_query_version(c, &maj, &min) || (maj == 0u) || (maj == 1u && min < 5u)) return 0;
    struct { uint8_t major; uint8_t minor; uint16_t length; uint32_t window; uint8_t get_active; uint8_t pad[3]; } req;
    memset(&req, 0, sizeof(req));
    req.window = root;
    req.get_active = 1u;
    struct iovec parts[4];
    parts[2].iov_base = &req;
    parts[2].iov_len = sizeof(req);
    parts[3].iov_base = NULL;
    parts[3].iov_len = 0;
    xcb_protocol_request_t pr = { .count = 2, .ext = &wm_randr_ext, .opcode = 42, .isvoid = 0 };
    unsigned int seq = xcb_send_request(c, XCB_REQUEST_CHECKED, parts + 2, &pr);
    xcb_generic_error_t *err = NULL;
    uint8_t *rep = (uint8_t *)xcb_wait_for_reply(c, seq, &err);
    free(err);
    if (!rep) return 0;
    uint32_t words = 0, nmon = 0;
    memcpy(&words, rep + 4, 4);
    memcpy(&nmon, rep + 12, 4);
    size_t total = 32u + (size_t)words * 4u;
    size_t off = 32u;
    uint32_t n = 0;
    for (uint32_t i = 0; i < nmon && n < max; i++) {
        if (off + 24u > total) break;
        uint8_t primary = rep[off + 4];
        uint16_t nout = 0, w = 0, h = 0;
        int16_t x = 0, y = 0;
        uint32_t w_mm = 0, h_mm = 0;
        memcpy(&nout, rep + off + 6, 2);
        memcpy(&x, rep + off + 8, 2);
        memcpy(&y, rep + off + 10, 2);
        memcpy(&w, rep + off + 12, 2);
        memcpy(&h, rep + off + 14, 2);
        memcpy(&w_mm, rep + off + 16, 4);
        memcpy(&h_mm, rep + off + 20, 4);
        if (w > 0 && h > 0) {
            out[n++] = (OsLinMonitor){ .x = x, .y = y, .w = w, .h = h, .w_mm = w_mm, .h_mm = h_mm, .primary = (primary != 0u) };
        }
        off += 24u + (size_t)nout * 4u;
    }
    free(rep);
    return n;
}

// Subscribe to RRScreenChangeNotify (opcode 4, mask 1) on root; returns RandR's event base or 0.
uint8_t os_lin_x11_randr_select_screen_change(xcb_connection_t *c, uint32_t root) {
    if (!c || !root) return 0u;
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(c, &wm_randr_ext);
    if (!ext || !ext->present || ext->first_event == 0u) return 0u;
    struct { uint8_t major; uint8_t minor; uint16_t length; uint32_t window; uint16_t enable; uint16_t pad; } req;
    memset(&req, 0, sizeof(req));
    req.window = root;
    req.enable = 1u; // RRScreenChangeNotifyMask
    struct iovec parts[4];
    parts[2].iov_base = &req;
    parts[2].iov_len = sizeof(req);
    parts[3].iov_base = NULL;
    parts[3].iov_len = 0;
    xcb_protocol_request_t pr = { .count = 2, .ext = &wm_randr_ext, .opcode = 4, .isvoid = 1 };
    (void)xcb_send_request(c, 0, parts + 2, &pr);
    return ext->first_event;
}

static int32_t wm_find_monitor_at(const OsLinMonitor *mons, uint32_t nmon, int32_t x, int32_t y) {
    for (uint32_t i = 0; i < nmon; i++) {
        if (x >= mons[i].x && x < mons[i].x + mons[i].w &&
            y >= mons[i].y && y < mons[i].y + mons[i].h) {
            return (int32_t)i;
        }
    }
    return -1;
}

static int16_t wm_clamp_i16(int32_t v) {
    if (v < INT16_MIN) return INT16_MIN;
    if (v > INT16_MAX) return INT16_MAX;
    return (int16_t)v;
}

void os_lin_x11_pick_panel_pos(const OsLinMonitor *mons, uint32_t nmon,
                               int32_t root_w, int32_t root_h,
                               bool has_ptr, int32_t ptr_x, int32_t ptr_y,
                               bool has_act, int32_t act_x, int32_t act_y,
                               uint16_t pw, uint16_t ph,
                               int16_t *out_x, int16_t *out_y) {
    OsLinMonitor m = { .x = 0, .y = 0, .w = root_w > 0 ? root_w : 0, .h = root_h > 0 ? root_h : 0, .primary = false };
    if (mons && nmon > 0u) {
        int32_t pick = -1;
        if (has_ptr) pick = wm_find_monitor_at(mons, nmon, ptr_x, ptr_y);
        if (pick < 0 && has_act) pick = wm_find_monitor_at(mons, nmon, act_x, act_y);
        if (pick < 0) {
            for (uint32_t i = 0; i < nmon; i++) {
                if (mons[i].primary) { pick = (int32_t)i; break; }
            }
        }
        if (pick < 0) pick = 0;
        m = mons[pick];
    }
    int32_t cx = m.x + ((m.w > (int32_t)pw) ? (m.w - (int32_t)pw) / 2 : 0);
    int32_t cy = m.y + ((m.h > (int32_t)ph) ? (m.h - (int32_t)ph) / 3 : 0);
    if (out_x) *out_x = wm_clamp_i16(cx);
    if (out_y) *out_y = wm_clamp_i16(cy);
}

static uint32_t wm_x11_monitors(xcb_connection_t *c, xcb_window_t root, int32_t *rects, uint32_t max) {
    OsLinMonitor mons[WM_MAX_MONITORS];
    uint32_t cap = max < WM_MAX_MONITORS ? max : WM_MAX_MONITORS;
    uint32_t n = os_lin_x11_monitors(c, root, mons, cap);
    for (uint32_t i = 0; i < n; i++) {
        rects[i * 4u] = mons[i].x;
        rects[i * 4u + 1u] = mons[i].y;
        rects[i * 4u + 2u] = mons[i].w;
        rects[i * 4u + 3u] = mons[i].h;
    }
    return n;
}

static bool wm_has_atom(const uint32_t *list, uint32_t n, xcb_atom_t a) {
    if (a == XCB_ATOM_NONE) return false;
    for (uint32_t i = 0; i < n; i++) if (list[i] == a) return true;
    return false;
}

static void wm_x11_metrics(WmOut *o) {
    int scr_num = 0;
    xcb_connection_t *c = xcb_connect(NULL, &scr_num);
    if (!c || xcb_connection_has_error(c)) {
        if (c) xcb_disconnect(c);
        return;
    }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    for (int i = 0; i < scr_num && it.rem; i++) xcb_screen_next(&it);
    if (!it.rem) {
        xcb_disconnect(c);
        return;
    }
    xcb_window_t root = it.data->root;

    int32_t mons[WM_MAX_MONITORS * 4u];
    uint32_t nmon = wm_x11_monitors(c, root, mons, WM_MAX_MONITORS);
    if (nmon == 0) {
        mons[0] = 0;
        mons[1] = 0;
        mons[2] = it.data->width_in_pixels;
        mons[3] = it.data->height_in_pixels;
        nmon = 1;
    }
    uint32_t cur_desk = 0xFFFFFFFFu;
    bool has_desk = wm_prop32(c, root, wm_atom(c, "_NET_CURRENT_DESKTOP"), &cur_desk, 1) == 1;
    xcb_atom_t a_desk = wm_atom(c, "_NET_WM_DESKTOP");
    xcb_atom_t a_state = wm_atom(c, "_NET_WM_STATE");
    xcb_atom_t a_fs = wm_atom(c, "_NET_WM_STATE_FULLSCREEN");
    xcb_atom_t a_hidden = wm_atom(c, "_NET_WM_STATE_HIDDEN");
    xcb_atom_t a_type = wm_atom(c, "_NET_WM_WINDOW_TYPE");
    xcb_atom_t a_dock = wm_atom(c, "_NET_WM_WINDOW_TYPE_DOCK");
    xcb_atom_t a_desktop = wm_atom(c, "_NET_WM_WINDOW_TYPE_DESKTOP");
    xcb_atom_t a_pid = wm_atom(c, "_NET_WM_PID");
    xcb_atom_t a_ext = wm_atom(c, "_NET_FRAME_EXTENTS");
    xcb_atom_t a_gtk = wm_atom(c, "_GTK_FRAME_EXTENTS");

    static uint32_t clients[WM_MAX_CLIENTS];
    uint32_t ncl = wm_prop32(c, root, wm_atom(c, "_NET_CLIENT_LIST_STACKING"), clients, WM_MAX_CLIENTS);

    // On multi-monitor X11, _NET_WORKAREA is one rectangle for the whole root, so a panel on a
    // shorter or single monitor shrinks every other monitor. Prefer per-monitor EWMH struts.
    int32_t root_w = it.data->width_in_pixels, root_h = it.data->height_in_pixels;
    for (uint32_t i = 0; i < nmon; i++) {
        int32_t rx = mons[i * 4u] + mons[i * 4u + 2u], ry = mons[i * 4u + 1u] + mons[i * 4u + 3u];
        if (rx > root_w) root_w = rx;
        if (ry > root_h) root_h = ry;
    }
    OsLinX11Strut struts[64];
    uint32_t nstruts = 0;
    if (nmon > 1u) {
        static uint32_t clist[WM_MAX_CLIENTS];
        uint32_t nlist = wm_prop32(c, root, wm_atom(c, "_NET_CLIENT_LIST"), clist, WM_MAX_CLIENTS);
        const uint32_t *src = nlist > 0u ? clist : clients;
        uint32_t nsrc = nlist > 0u ? nlist : ncl;
        xcb_atom_t a_sp = wm_atom(c, "_NET_WM_STRUT_PARTIAL");
        xcb_atom_t a_s = wm_atom(c, "_NET_WM_STRUT");
        for (uint32_t i = 0; i < nsrc && nstruts < 64u; i++) {
            xcb_window_t w = src[i];
            uint32_t wdesk = 0xFFFFFFFFu;
            if (has_desk && wm_prop32(c, w, a_desk, &wdesk, 1) == 1 && wdesk != 0xFFFFFFFFu && wdesk != cur_desk) continue;
            OsLinX11Strut st = { 0 };
            uint32_t s4[4] = { 0 };
            bool got = (wm_prop32(c, w, a_sp, st.v, 12) == 12u) ? os_lin_x11_strut_nonzero(&st)
                     : (wm_prop32(c, w, a_s, s4, 4) == 4u && os_lin_x11_strut_from_legacy(s4, root_w, root_h, &st));
            if (!got) continue;
            uint32_t states[16];
            uint32_t ns = wm_prop32(c, w, a_state, states, 16);
            if (wm_has_atom(states, ns, a_hidden)) continue;
            struts[nstruts++] = st;
        }
    }
    for (uint32_t i = 0; i < nmon; i++) {
        const int32_t *m = &mons[i * 4u];
        if (nstruts > 0u) {
            int32_t v[4];
            os_lin_x11_apply_struts(m, root_w, root_h, struts, nstruts, v);
            wm_put(o, "SCR\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\n", m[0], m[1], m[2], m[3], v[0], v[1], v[2], v[3]);
        } else {
            wm_put(o, "SCR\t%d\t%d\t%d\t%d\n", m[0], m[1], m[2], m[3]);
        }
    }
    if (nstruts == 0u) {
        uint32_t wa[4 * 32];
        uint32_t nwa = wm_prop32(c, root, wm_atom(c, "_NET_WORKAREA"), wa, 4 * 32);
        uint32_t wa_ix = (has_desk && cur_desk < 32u) ? cur_desk : 0u;
        if (nwa >= (wa_ix + 1u) * 4u) {
            wm_put(o, "WORKAREA\t%d\t%d\t%u\t%u\n", (int32_t)wa[wa_ix * 4u], (int32_t)wa[wa_ix * 4u + 1u], wa[wa_ix * 4u + 2u], wa[wa_ix * 4u + 3u]);
        }
    }

    uint32_t active = 0;
    if (wm_prop32(c, root, wm_atom(c, "_NET_ACTIVE_WINDOW"), &active, 1) == 1 && active != 0) {
        wm_put(o, "ACTIVE\t%u\n", active);
    }
    uint32_t emitted = 0;
    // Stacking order is bottom to top; walk it top down so the window under Switchblade comes first.
    for (uint32_t k = ncl; k > 0 && emitted < WM_MAX_WINDOWS; k--) {
        xcb_window_t w = clients[k - 1u];
        uint32_t wdesk = 0xFFFFFFFFu;
        if (has_desk && wm_prop32(c, w, a_desk, &wdesk, 1) == 1 && wdesk != 0xFFFFFFFFu && wdesk != cur_desk) continue;
        uint32_t types[8];
        uint32_t nt = wm_prop32(c, w, a_type, types, 8);
        if (wm_has_atom(types, nt, a_dock) || wm_has_atom(types, nt, a_desktop)) continue;
        xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(c, xcb_get_geometry(c, w), NULL);
        xcb_translate_coordinates_reply_t *tr = xcb_translate_coordinates_reply(c, xcb_translate_coordinates(c, w, root, 0, 0), NULL);
        if (g && tr) {
            uint32_t states[16];
            uint32_t ns = wm_prop32(c, w, a_state, states, 16);
            uint32_t pid = 0;
            (void)wm_prop32(c, w, a_pid, &pid, 1);
            uint32_t ext[4] = { 0 }, gtk[4] = { 0 };
            if (wm_prop32(c, w, a_ext, ext, 4) != 4) memset(ext, 0, sizeof(ext));
            if (wm_prop32(c, w, a_gtk, gtk, 4) != 4) memset(gtk, 0, sizeof(gtk));
            char cls[96];
            wm_x11_class(c, w, cls, sizeof(cls));
            int32_t x = 0, y = 0;
            uint32_t ww = 0, hh = 0;
            os_lin_x11_visible_rect(tr->dst_x, tr->dst_y, g->width, g->height, ext, gtk, &x, &y, &ww, &hh);
            wm_put(o, "WIN\t%u\t%u\t%d\t%d\t%u\t%u\t%d\t%d\t%s\n", w, pid, x, y, ww, hh,
                   wm_has_atom(states, ns, a_fs) ? 1 : 0, wm_has_atom(states, ns, a_hidden) ? 1 : 0, cls);
            emitted++;
        }
        free(g);
        free(tr);
    }
    xcb_disconnect(c);
}

static void wm_x11_send(xcb_connection_t *c, xcb_window_t root, xcb_window_t w, xcb_atom_t type,
                        uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3, uint32_t d4) {
    if (type == XCB_ATOM_NONE) return;
    xcb_client_message_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = w;
    ev.type = type;
    ev.data.data32[0] = d0;
    ev.data.data32[1] = d1;
    ev.data.data32[2] = d2;
    ev.data.data32[3] = d3;
    ev.data.data32[4] = d4;
    xcb_send_event(c, 0, root, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY, (const char *)&ev);
}

#define WM_STATE_REMOVE 0u
#define WM_STATE_ADD    1u
#define WM_SOURCE_PAGER 2u

static uint64_t wm_mono_ms(void) {
    struct timespec ts = { 0, 0 };
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000uLL + (uint64_t)ts.tv_nsec / 1000000uLL;
}

static void wm_x11_read_extents(xcb_connection_t *c, xcb_window_t win,
                                xcb_atom_t a_ext, xcb_atom_t a_gtk, OsLinX11Extents *out) {
    if (wm_prop32(c, win, a_ext, out->net, 4) != 4) memset(out->net, 0, sizeof(out->net));
    if (wm_prop32(c, win, a_gtk, out->gtk, 4) != 4) memset(out->gtk, 0, sizeof(out->gtk));
}

static uint64_t wm_x11_apply(uint64_t wid, float x, float y, float w, float h, uint64_t op) {
    if (wid == 0 || wid > 0xFFFFFFFFuLL) return 0;
    int scr_num = 0;
    xcb_connection_t *c = xcb_connect(NULL, &scr_num);
    if (!c || xcb_connection_has_error(c)) {
        if (c) xcb_disconnect(c);
        return 0;
    }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    for (int i = 0; i < scr_num && it.rem; i++) xcb_screen_next(&it);
    if (!it.rem) {
        xcb_disconnect(c);
        return 0;
    }
    xcb_window_t root = it.data->root;
    xcb_window_t win = (xcb_window_t)wid;
    // Only ever touch a managed client window.
    static uint32_t clients[WM_MAX_CLIENTS];
    uint32_t ncl = wm_prop32(c, root, wm_atom(c, "_NET_CLIENT_LIST"), clients, WM_MAX_CLIENTS);
    if (!wm_has_atom(clients, ncl, win)) {
        xcb_disconnect(c);
        return 0;
    }
    xcb_atom_t a_state = wm_atom(c, "_NET_WM_STATE");
    xcb_atom_t a_fs = wm_atom(c, "_NET_WM_STATE_FULLSCREEN");
    uint64_t ok = 0;
    if (op == WM_OP_SET_FRAME) {
        xcb_atom_t a_max_v = wm_atom(c, "_NET_WM_STATE_MAXIMIZED_VERT");
        xcb_atom_t a_max_h = wm_atom(c, "_NET_WM_STATE_MAXIMIZED_HORZ");
        xcb_atom_t a_ext = wm_atom(c, "_NET_FRAME_EXTENTS");
        xcb_atom_t a_gtk = wm_atom(c, "_GTK_FRAME_EXTENTS");
        uint32_t states[32];
        uint32_t ns = wm_prop32(c, win, a_state, states, 32);
        bool was_max = os_lin_x11_state_is_max_or_fs(states, ns, a_max_v, a_max_h, a_fs);
        OsLinX11Extents cur = { { 0 }, { 0 } };
        wm_x11_read_extents(c, win, a_ext, a_gtk, &cur);
        wm_x11_send(c, root, win, a_state, WM_STATE_REMOVE, a_max_v, a_max_h, WM_SOURCE_PAGER, 0);
        wm_x11_send(c, root, win, a_state, WM_STATE_REMOVE, a_fs, 0, WM_SOURCE_PAGER, 0);
        if (was_max) {
            (void)xcb_flush(c);
            OsLinX11UnmaxWait uw = { .before = cur, .start_ms = wm_mono_ms(), .cleared_ms = 0, .cleared = false };
            const struct timespec step = { 0, (long)OS_LIN_X11_UNMAX_POLL_MS * 1000000L };
            for (;;) {
                ns = wm_prop32(c, win, a_state, states, 32);
                bool still = os_lin_x11_state_is_max_or_fs(states, ns, a_max_v, a_max_h, a_fs);
                wm_x11_read_extents(c, win, a_ext, a_gtk, &cur);
                if (os_lin_x11_unmax_wait_done(&uw, still, &cur, wm_mono_ms())) break;
                (void)nanosleep(&step, NULL);
            }
        }
        int32_t mx = 0, my = 0, cw = 0, ch = 0;
        os_lin_x11_moveresize_rect(wm_round(x), wm_round(y), wm_round(w), wm_round(h), cur.net, cur.gtk, &mx, &my, &cw, &ch);
        // NorthWest gravity: x/y name the frame's outer top-left; width/height are the client's.
        uint32_t flags = 1u | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (WM_SOURCE_PAGER << 12);
        wm_x11_send(c, root, win, wm_atom(c, "_NET_MOVERESIZE_WINDOW"), flags,
                    (uint32_t)mx, (uint32_t)my, (uint32_t)cw, (uint32_t)ch);
        ok = 1;
    } else if (op == WM_OP_EXIT_FS || op == WM_OP_ENTER_FS) {
        wm_x11_send(c, root, win, a_state, op == WM_OP_ENTER_FS ? WM_STATE_ADD : WM_STATE_REMOVE, a_fs, 0, WM_SOURCE_PAGER, 0);
        ok = 1;
    }
    if (ok) {
        // Wait for a round-trip so the X server processes queued ClientMessages before
        // disconnect; Xorg drops unread bytes when data and hangup arrive together.
        xcb_generic_error_t *err = NULL;
        xcb_get_input_focus_reply_t *sync = xcb_get_input_focus_reply(c, xcb_get_input_focus(c), &err);
        if (!sync || err) ok = 0;
        free(sync);
        free(err);
    }
    xcb_disconnect(c);
    return ok;
}

#include "os_linux_wm_hypr.h"

static _Atomic bool g_wm_hypr_lua_mode = false;

static uint64_t wm_hypr_apply(uint64_t addr, float x, float y, float w, float h, uint64_t op) {
    int32_t rx = 0, ry = 0, rw = 0, rh = 0;
    if (op == WM_OP_SET_FRAME) {
        rx = wm_round(x);
        ry = wm_round(y);
        rw = wm_round(w);
        rh = wm_round(h);
    }
    bool lua = atomic_load_explicit(&g_wm_hypr_lua_mode, memory_order_relaxed);
    char cmd[768];
    size_t expected = wm_hypr_format_cmd(cmd, sizeof(cmd), lua, addr, rx, ry, rw, rh, op);
    if (expected == 0) return 0;
    // Fits a 5-command batch of Hyprland Lua syntax-error replies (~200 B each) so
    // wm_read_all does not drop the reply on overflow before Lua mode is detected.
    char reply[2048];
    size_t rlen = wm_hypr_request(cmd, reply, sizeof(reply));
    if (wm_hypr_reply_ok(reply, rlen, expected)) return 1u;
    if (!lua && wm_hypr_reply_is_lua_mode(reply, rlen)) {
        atomic_store_explicit(&g_wm_hypr_lua_mode, true, memory_order_relaxed);
        expected = wm_hypr_format_cmd(cmd, sizeof(cmd), true, addr, rx, ry, rw, rh, op);
        if (expected == 0) return 0;
        rlen = wm_hypr_request(cmd, reply, sizeof(reply));
        return wm_hypr_reply_ok(reply, rlen, expected) ? 1u : 0u;
    }
    return 0;
}

#include "os_linux_wm_active.h"

// Sway IPC RUN_COMMAND (type 0) replies with a non-empty JSON array of objects,
// one per command, each carrying a boolean "success" field (sway-ipc(7)).
// Fail closed on empty, malformed, truncated, or partially failed replies.
static bool wm_sway_reply_ok(const char *reply, size_t len) {
    if (!reply || len == 0) return false;
    const char *end = reply + len;
    const char *p = wm_json_ws(reply, end);
    if (p >= end || *p != '[') return false;
    p = wm_json_ws(p + 1, end);
    size_t count = 0;
    for (;;) {
        if (p >= end || *p != '{') return false;
        p = wm_json_ws(p + 1, end);
        if (p < end && *p == '}') return false;
        bool saw_success = false;
        for (;;) {
            char key[32];
            p = wm_json_str(p, end, key, sizeof(key));
            if (!p) return false;
            p = wm_json_ws(p, end);
            if (p >= end || *p != ':') return false;
            p = wm_json_ws(p + 1, end);
            if (strcmp(key, "success") == 0) {
                if (saw_success) return false;
                if (end - p < 4 || memcmp(p, "true", 4) != 0) return false;
                p += 4;
                if (p < end && *p != ',' && *p != '}' &&
                    *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') return false;
                saw_success = true;
            } else {
                const char *next = wm_json_skip(p, end, 1);
                if (!next || next == p) return false;
                p = next;
            }
            p = wm_json_ws(p, end);
            if (p < end && *p == ',') { p = wm_json_ws(p + 1, end); continue; }
            if (p < end && *p == '}') { p++; break; }
            return false;
        }
        if (!saw_success) return false;
        count++;
        p = wm_json_ws(p, end);
        if (p < end && *p == ',') { p = wm_json_ws(p + 1, end); continue; }
        if (p < end && *p == ']') { p++; break; }
        return false;
    }
    return count > 0 && wm_json_ws(p, end) == end;
}

static uint64_t wm_sway_apply(uint64_t con_id, float x, float y, float w, float h, uint64_t op) {
    char cmd[256];
    int n = 0;
    if (op == WM_OP_SET_FRAME) {
        n = snprintf(cmd, sizeof(cmd),
                     "[con_id=%" PRIu64 "] fullscreen disable, floating enable, resize set width %d px height %d px, move absolute position %d px %d px",
                     con_id, wm_round(w), wm_round(h), wm_round(x), wm_round(y));
    } else if (op == WM_OP_EXIT_FS || op == WM_OP_ENTER_FS) {
        n = snprintf(cmd, sizeof(cmd), "[con_id=%" PRIu64 "] fullscreen %s", con_id, op == WM_OP_ENTER_FS ? "enable" : "disable");
    }
    if (n <= 0 || (size_t)n >= sizeof(cmd)) return 0;
    char reply[2048];
    size_t rlen = wm_sway_request(WM_SWAY_RUN_COMMAND, cmd, reply, sizeof(reply));
    return wm_sway_reply_ok(reply, rlen) ? 1u : 0u;
}

uint64_t switchblade_mac_window_metrics_read(uint64_t host, uint64_t scan, uint8_t *buf, uint64_t cap) {
    (void)scan;
    if (gui2_linux_shell_is_headless(host) || !buf || cap == 0) return 0;
    WmOut o = { .buf = (char *)buf, .cap = (size_t)cap, .len = 0, .full = false };
    WmBackend be = wm_backend();
    static const char *names[] = { "unsupported", "x11", "hyprland", "sway" };
    wm_put(&o, "WINFRAME_LINUX_V1\nBACKEND\t%s\nSELF\t%d\n", names[be], (int)getpid());
    if (be == WM_X11) {
        wm_x11_metrics(&o);
    } else if (be == WM_HYPRLAND || be == WM_SWAY) {
        size_t tcap = (size_t)cap;
        char *tmp = (char *)malloc(tcap);
        if (tmp) {
            if (be == WM_HYPRLAND) {
                wm_put_json(&o, "monitors", tmp, wm_hypr_request("j/monitors", tmp, tcap));
                wm_put_json(&o, "clients", tmp, wm_hypr_request("j/clients", tmp, tcap));
            } else {
                wm_put_json(&o, "tree", tmp, wm_sway_request(WM_SWAY_GET_TREE, "", tmp, tcap));
            }
            free(tmp);
        }
    }
    return o.full ? 0 : (uint64_t)o.len;
}

uint64_t switchblade_mac_window_set_frame(uint64_t host, uint64_t wid, uint64_t pid, float x, float y, float w, float h, uint64_t op) {
    if (gui2_linux_shell_is_headless(host) || wid == 0) return 0;
    if (pid != 0 && pid == (uint64_t)getpid()) return 0;
    if (op == WM_OP_SET_FRAME && !wm_rect_ok(x, y, w, h)) return 0;
    switch (wm_backend()) {
        case WM_X11: return wm_x11_apply(wid, x, y, w, h, op);
        case WM_HYPRLAND: return wm_hypr_apply(wid, x, y, w, h, op);
        case WM_SWAY: return wm_sway_apply(wid, x, y, w, h, op);
        case WM_NONE: break;
    }
    return 0;
}
