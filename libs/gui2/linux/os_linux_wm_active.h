// Included by os_linux_wm.c (keeps os_linux_wm.c under the 800-line cap).
// ---- Active application lookup for clipboard provenance (X11 / Hyprland / sway / COSMIC) ----
#include "os_linux_wm_cosmic.h"

static const char *wm_json_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

// Parse a JSON string starting at '"'; returns pointer past closing '"', or NULL on malformed input.
// When `out` is non-NULL, unescapes simple escapes and folds control chars to spaces.
static const char *wm_json_str(const char *p, const char *end, char *out, size_t cap) {
    if (out && cap) out[0] = '\0';
    if (p >= end || *p != '"') return NULL;
    p++;
    size_t k = 0;
    while (p < end) {
        char c = *p++;
        if (c == '"') {
            if (out && cap) out[k] = '\0';
            return p;
        }
        if (c == '\\') {
            if (p >= end) return NULL;
            char e = *p++;
            if (e == 'u') {
                if (end - p < 4) return NULL;
                p += 4;
                c = '?';
            } else if (e == '"' || e == '\\' || e == '/') {
                c = e;
            } else {
                c = ' ';
            }
        }
        if (out && k + 1u < cap) out[k++] = c;
    }
    return NULL;
}

static const char *wm_json_skip(const char *p, const char *end, int depth) {
    if (depth > 32) return NULL;
    p = wm_json_ws(p, end);
    if (p >= end) return NULL;
    if (*p == '"') return wm_json_str(p, end, NULL, 0);
    if (*p == '{' || *p == '[') {
        char close_ch = (*p == '{') ? '}' : ']';
        p = wm_json_ws(p + 1, end);
        if (p < end && *p == close_ch) return p + 1;
        while (p < end) {
            if (close_ch == '}') {
                p = wm_json_str(p, end, NULL, 0);
                if (!p) return NULL;
                p = wm_json_ws(p, end);
                if (p >= end || *p != ':') return NULL;
                p++;
            }
            p = wm_json_skip(p, end, depth + 1);
            if (!p) return NULL;
            p = wm_json_ws(p, end);
            if (p < end && *p == ',') { p = wm_json_ws(p + 1, end); continue; }
            return (p < end && *p == close_ch) ? p + 1 : NULL;
        }
        return NULL;
    }
    while (p < end && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    return p;
}

static void wm_json_obj_pair(const char *p, const char *end, const char *k1, char *o1, size_t c1,
                             const char *k2, char *o2, size_t c2) {
    p = wm_json_ws(p, end);
    if (p >= end || *p != '{') return;
    p = wm_json_ws(p + 1, end);
    while (p < end && *p != '}') {
        char key[32];
        p = wm_json_str(p, end, key, sizeof(key));
        if (!p) return;
        p = wm_json_ws(p, end);
        if (p >= end || *p != ':') return;
        p = wm_json_ws(p + 1, end);
        if (p < end && *p == '"' && strcmp(key, k1) == 0) p = wm_json_str(p, end, o1, c1);
        else if (p < end && *p == '"' && strcmp(key, k2) == 0) p = wm_json_str(p, end, o2, c2);
        else p = wm_json_skip(p, end, 1);
        if (!p) return;
        p = wm_json_ws(p, end);
        if (p < end && *p == ',') p = wm_json_ws(p + 1, end);
        else break;
    }
}

static const char *wm_json_u64(const char *p, const char *end, uint64_t *out) {
    if (out) *out = 0u;
    if (p >= end || *p < '0' || *p > '9') return NULL;
    uint64_t v = 0u;
    bool overflow = false;
    while (p < end && *p >= '0' && *p <= '9') {
        uint64_t d = (uint64_t)(*p++ - '0');
        if (v > (UINT64_MAX - d) / 10u) overflow = true;
        else v = v * 10u + d;
    }
    if (out && !overflow) *out = v;
    return p;
}

static uint64_t wm_parse_hex_u64(const char *s) {
    if (!s || s[0] != '0' || (s[1] != 'x' && s[1] != 'X') || s[2] == '\0') return 0u;
    uint64_t v = 0u;
    for (const char *p = s + 2; *p; p++) {
        int hv = os_lin_hex_val(*p);
        if (hv < 0 || v > (UINT64_MAX >> 4)) return 0u;
        v = (v << 4) | (uint64_t)hv;
    }
    return v;
}

static void wm_hypr_parse_active(const char *p, const char *end, OsLinActiveTarget *out) {
    p = wm_json_ws(p, end);
    if (p >= end || *p != '{') return;
    p = wm_json_ws(p + 1, end);
    while (p < end && *p != '}') {
        char key[32];
        p = wm_json_str(p, end, key, sizeof(key));
        if (!p) return;
        p = wm_json_ws(p, end);
        if (p >= end || *p != ':') return;
        p = wm_json_ws(p + 1, end);
        if (p < end && *p == '"' && strcmp(key, "initialClass") == 0) {
            p = wm_json_str(p, end, out->app_id, sizeof(out->app_id));
        } else if (p < end && *p == '"' && strcmp(key, "class") == 0) {
            p = wm_json_str(p, end, out->app_name, sizeof(out->app_name));
        } else if (p < end && *p >= '0' && *p <= '9' && strcmp(key, "pid") == 0) {
            p = wm_json_u64(p, end, &out->pid);
        } else if (p < end && *p == '"' && strcmp(key, "address") == 0) {
            char addr[64] = { 0 };
            p = wm_json_str(p, end, addr, sizeof(addr));
            if (p) out->window_id = wm_parse_hex_u64(addr);
        } else {
            p = wm_json_skip(p, end, 1);
        }
        if (!p) return;
        p = wm_json_ws(p, end);
        if (p < end && *p == ',') p = wm_json_ws(p + 1, end);
        else break;
    }
}

// Walk a sway GET_TREE node (or array of nodes) to find the object with `"focused": true`.
static bool wm_sway_find_focused(const char *p, const char *end, OsLinActiveTarget *out,
                                 int depth, const char **next_out) {
    if (depth > 32) return false;
    p = wm_json_ws(p, end);
    if (p >= end || *p != '{') return false;
    bool focused = false;
    uint64_t pid = 0u, node_id = 0u;
    char app_id[128] = { 0 }, wp_inst[128] = { 0 }, wp_cls[128] = { 0 };
    p = wm_json_ws(p + 1, end);
    while (p < end && *p != '}') {
        char key[32];
        p = wm_json_str(p, end, key, sizeof(key));
        if (!p) return false;
        p = wm_json_ws(p, end);
        if (p >= end || *p != ':') return false;
        p = wm_json_ws(p + 1, end);
        if (strcmp(key, "focused") == 0 && end - p >= 4 && memcmp(p, "true", 4) == 0) {
            focused = true;
            p += 4;
        } else if (strcmp(key, "app_id") == 0 && p < end && *p == '"') {
            p = wm_json_str(p, end, app_id, sizeof(app_id));
        } else if (strcmp(key, "pid") == 0 && p < end && *p >= '0' && *p <= '9') {
            p = wm_json_u64(p, end, &pid);
        } else if (strcmp(key, "id") == 0 && p < end && *p >= '0' && *p <= '9') {
            p = wm_json_u64(p, end, &node_id);
        } else if (strcmp(key, "window_properties") == 0 && p < end && *p == '{') {
            wm_json_obj_pair(p, end, "instance", wp_inst, sizeof(wp_inst), "class", wp_cls, sizeof(wp_cls));
            p = wm_json_skip(p, end, depth + 1);
        } else if ((strcmp(key, "nodes") == 0 || strcmp(key, "floating_nodes") == 0) && p < end && *p == '[') {
            p = wm_json_ws(p + 1, end);
            while (p < end && *p != ']') {
                const char *after = NULL;
                if (wm_sway_find_focused(p, end, out, depth + 1, &after)) return true;
                if (!after) return false;
                p = wm_json_ws(after, end);
                if (p < end && *p == ',') p = wm_json_ws(p + 1, end);
                else break;
            }
            if (p >= end || *p != ']') return false;
            p++;
        } else {
            p = wm_json_skip(p, end, depth + 1);
        }
        if (!p) return false;
        p = wm_json_ws(p, end);
        if (p < end && *p == ',') p = wm_json_ws(p + 1, end);
        else break;
    }
    if (p < end && *p == '}' && next_out) *next_out = p + 1;
    if (!focused) return false;
    if (app_id[0]) {
        snprintf(out->app_id, sizeof(out->app_id), "%s", app_id);
        snprintf(out->app_name, sizeof(out->app_name), "%s", app_id);
        out->pid = pid;
        out->window_id = node_id;
        return true;
    }
    if (wp_inst[0] || wp_cls[0]) {
        snprintf(out->app_id, sizeof(out->app_id), "%s", wp_inst[0] ? wp_inst : wp_cls);
        snprintf(out->app_name, sizeof(out->app_name), "%s", wp_cls[0] ? wp_cls : wp_inst);
        out->pid = pid;
        out->window_id = node_id;
        return true;
    }
    return false;
}

// Identify the focused application and optional (pid, window_id) identity.
// Supported on X11 (_NET_ACTIVE_WINDOW / WM_CLASS / _NET_WM_PID), Hyprland (j/activewindow),
// sway (GET_TREE), and COSMIC (ext_foreign_toplevel_list_v1 + zcosmic_toplevel_info_v1 v2).
// Other Wayland compositors (e.g. GNOME, KDE) do not expose the active app_id without a portal or
// compositor extension, so this returns false rather than guessing from XWayland.
static bool wm_query_active(OsLinActiveTarget *out, bool allow_clip_owner) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    WmBackend be = wm_backend();
    if (be == WM_X11) {
        int scr_num = 0;
        xcb_connection_t *c = xcb_connect(NULL, &scr_num);
        if (!c || xcb_connection_has_error(c)) {
            if (c) xcb_disconnect(c);
            return false;
        }
        xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
        for (int i = 0; i < scr_num && it.rem; i++) xcb_screen_next(&it);
        if (it.rem) {
            uint32_t active = 0;
            (void)wm_prop32(c, it.data->root, wm_atom(c, "_NET_ACTIVE_WINDOW"), &active, 1);
            if (active == 0 && allow_clip_owner) {
                xcb_atom_t clip = wm_atom(c, "CLIPBOARD");
                xcb_get_selection_owner_reply_t *own =
                    clip != XCB_ATOM_NONE ? xcb_get_selection_owner_reply(c, xcb_get_selection_owner(c, clip), NULL) : NULL;
                if (own) { active = own->owner; free(own); }
            }
            if (active != 0) {
                wm_x11_class_pair(c, (xcb_window_t)active, out->app_id, sizeof(out->app_id),
                                  out->app_name, sizeof(out->app_name));
                out->window_id = (uint64_t)active;
                uint32_t pid = 0;
                if (wm_prop32(c, (xcb_window_t)active, wm_atom(c, "_NET_WM_PID"), &pid, 1) == 1u) {
                    out->pid = (uint64_t)pid;
                }
            }
        }
        xcb_disconnect(c);
    } else if (be == WM_HYPRLAND) {
        char buf[8192];
        size_t n = wm_hypr_request("j/activewindow", buf, sizeof(buf) - 1u);
        if (n > 0) {
            buf[n] = '\0';
            wm_hypr_parse_active(buf, buf + n, out);
        }
    } else if (be == WM_SWAY) {
        const size_t cap = 262144u;
        char *buf = (char *)malloc(cap);
        if (buf) {
            size_t n = wm_sway_request(WM_SWAY_GET_TREE, "", buf, cap - 1u);
            if (n > 0) {
                buf[n] = '\0';
                (void)wm_sway_find_focused(buf, buf + n, out, 0, NULL);
            }
            free(buf);
        }
    } else if (wm_env_set("WAYLAND_DISPLAY") && os_lin_is_cosmic_desktop()) {
        if (!wm_cosmic_active_app(out->app_id, sizeof(out->app_id),
                                  out->app_name, sizeof(out->app_name))) {
            return false;
        }
    } else {
        return false;
    }
    os_lin_trim_clean(out->app_id);
    os_lin_trim_clean(out->app_name);
    if (!out->app_id[0] && out->app_name[0]) snprintf(out->app_id, sizeof(out->app_id), "%s", out->app_name);
    if (!out->app_name[0] && out->app_id[0]) snprintf(out->app_name, sizeof(out->app_name), "%s", out->app_id);
    return out->app_id[0] != '\0' || out->app_name[0] != '\0';
}

// Strict focused-window lookup for AI target pinning and selection capture.
// Unlike os_lin_active_app, never falls back to the X11 CLIPBOARD selection owner.
bool os_lin_active_target(OsLinActiveTarget *out) {
    return wm_query_active(out, false);
}

// Focused application as (id, name) for clipboard Ignored Apps matching and paste chords.
bool os_lin_active_app(char *id_out, size_t id_sz, char *name_out, size_t name_sz) {
    if (!id_out || id_sz == 0 || !name_out || name_sz == 0) return false;
    id_out[0] = '\0';
    name_out[0] = '\0';
    OsLinActiveTarget t;
    if (!wm_query_active(&t, true)) return false;
    snprintf(id_out, id_sz, "%s", t.app_id);
    snprintf(name_out, name_sz, "%s", t.app_name);
    return true;
}
