// Linux IME support:
//   1. Core (always included): pure, zero-allocation zwp_text_input_v3 state machine
//      backed by libs/ui/ui_ime.h (RFC-3629 UTF-8 clamping + UiImeCommitQueue FIFO).
//   2. Protocol (SB_SH_IME_WAYLAND_PROTO): self-contained sb_-prefixed Wayland client
//      descriptors and inline proxy wrappers for zwp_text_input_manager_v3 and
//      zwp_text_input_v3 (text-input-unstable-v3, version 1).
//   3. Shell wiring (SB_SH_IME_WAYLAND_SHELL): Wayland listener callbacks and
//      LinuxShell helpers included exclusively by shell_linux_wayland.h.

#ifndef SB_SHELL_LINUX_IME_CORE_H
#define SB_SHELL_LINUX_IME_CORE_H

#include "../../ui/ui_host_abi.h"
#include "../../ui/ui_ime.h"
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Default cursor rectangle (logical pt) at the Root search input (matches SPINE_X=19,
// y=16, h=24 in src/main.blood) until blood_ui_set_ime_cursor provides a live caret.
#define SB_IME_DEFAULT_X 19.0f
#define SB_IME_DEFAULT_Y 16.0f
#define SB_IME_DEFAULT_W 2.0f
#define SB_IME_DEFAULT_H 24.0f
#define SB_IME_COORD_MAX 32767
#define SB_IME_DEL_MAX   4096u

typedef struct SbImeRect {
    int32_t x, y, w, h;
} SbImeRect;

typedef struct SbImeSyncAction {
    bool      send_enable;
    bool      send_disable;
    bool      send_rect;
    bool      send_commit;
    SbImeRect rect;
} SbImeSyncAction;

typedef struct SbImeDoneOut {
    bool     applied;
    bool     serial_matched;
    bool     clear_preedit;
    bool     has_commit;
    bool     commit_composed;
    uint32_t commit_len;
    uint32_t commit_first_scalar;
    char     commit_buf[UI_IME_BUF_CAP];
    // UTF-8 byte counts requested by delete_surrounding_text. Because UiImeCursor
    // carries no surrounding document bytes (and set_surrounding_text is not sent),
    // the shell cannot safely convert byte counts to keystrokes without risking
    // deleting multiple multi-byte CJK scalars; callers record and reset them here.
    uint32_t del_before;
    uint32_t del_after;
    bool     emit_preedit;
    uint32_t preedit_len;
    uint32_t preedit_sel_start;
    uint32_t preedit_sel_end;
} SbImeDoneOut;

// Zero-initialized SbImeState is valid and idle.
typedef struct SbImeState {
    bool        entered;
    bool        enabled;
    bool        cursor_explicit;
    bool        cursor_dirty;
    bool        has_sent_rect;
    uint32_t    commit_serial;
    uint32_t    last_done_serial;
    UiImeCursor cursor;
    SbImeRect   sent_rect;

    // Active (applied) preedit snapshot returned by blood_ui_ime_preedit.
    char     preedit[UI_IME_BUF_CAP];
    uint32_t preedit_len;
    uint32_t preedit_sel_start;
    uint32_t preedit_sel_end;

    // Double-buffered pending state, applied and reset on zwp_text_input_v3.done.
    char     pend_preedit[UI_IME_BUF_CAP];
    uint32_t pend_preedit_len;
    uint32_t pend_preedit_sel_start;
    uint32_t pend_preedit_sel_end;
    char     pend_commit[UI_IME_BUF_CAP];
    uint32_t pend_commit_len;
    uint32_t pend_del_before;
    uint32_t pend_del_after;

    // Committed UTF-8 payloads paired 1:1 with UI_EV_COMMIT events in the inbox.
    UiImeCommitQueue commits;
} SbImeState;

static inline bool sb_ime_rect_eq(SbImeRect a, SbImeRect b) {
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

static inline int32_t sb_ime_clamp_coord(float v, float fallback, int32_t lo, int32_t hi) {
    float x = isfinite(v) ? v : fallback;
    if (x < (float)lo) return lo;
    if (x > (float)hi) return hi;
    return (int32_t)lroundf(x);
}

static inline bool sb_ime_wants_enabled(const SbImeState *st) {
    return st && (!st->cursor_explicit || st->cursor.active != 0u);
}

static inline SbImeRect sb_ime_compute_rect(const SbImeState *st, float ui_scale) {
    float sc = (isfinite(ui_scale) && ui_scale > 0.0f) ? ui_scale : 1.0f;
    float x = SB_IME_DEFAULT_X;
    float y = SB_IME_DEFAULT_Y;
    float w = SB_IME_DEFAULT_W;
    float h = SB_IME_DEFAULT_H;
    if (st && st->cursor_explicit && st->cursor.active != 0u) {
        x = st->cursor.x;
        y = st->cursor.y;
        w = st->cursor.w;
        h = st->cursor.h;
    }
    return (SbImeRect){
        .x = sb_ime_clamp_coord(x * sc, SB_IME_DEFAULT_X, -SB_IME_COORD_MAX, SB_IME_COORD_MAX),
        .y = sb_ime_clamp_coord(y * sc, SB_IME_DEFAULT_Y, -SB_IME_COORD_MAX, SB_IME_COORD_MAX),
        .w = sb_ime_clamp_coord(w * sc, SB_IME_DEFAULT_W, 1, SB_IME_COORD_MAX),
        .h = sb_ime_clamp_coord(h * sc, SB_IME_DEFAULT_H, 1, SB_IME_COORD_MAX),
    };
}

static inline void sb_ime_clear_pending(SbImeState *st) {
    if (!st) return;
    st->pend_preedit[0] = '\0';
    st->pend_preedit_len = 0u;
    st->pend_preedit_sel_start = 0u;
    st->pend_preedit_sel_end = 0u;
    st->pend_commit[0] = '\0';
    st->pend_commit_len = 0u;
    st->pend_del_before = 0u;
    st->pend_del_after = 0u;
}

static inline bool sb_ime_clear_active_preedit(SbImeState *st) {
    if (!st) return false;
    bool had = st->preedit_len > 0u;
    st->preedit[0] = '\0';
    st->preedit_len = 0u;
    st->preedit_sel_start = 0u;
    st->preedit_sel_end = 0u;
    return had;
}

// Marks the text-input object as entered on our focused surface; returns true if
// leftover active preedit was cleared. Caller should follow with sb_ime_plan_sync()
// to emit enable + content_type + cursor_rectangle + commit.
static inline bool sb_ime_on_enter(SbImeState *st) {
    if (!st) return false;
    sb_ime_clear_pending(st);
    bool had = sb_ime_clear_active_preedit(st);
    st->entered = true;
    st->enabled = false;
    st->has_sent_rect = false;
    st->cursor_dirty = true;
    return had;
}

// Marks the text-input object as left (or the surface as hidden). Preserves
// commit_serial because zwp_text_input_v3 counts commits across the object's lifetime.
// Pass emit_disable = false on a compositor leave event: per text-input-unstable-v3,
// the compositor clears the current surface and must ignore requests until the next
// enter, so sending disable + commit after leave can drift commit_serial. Pass
// emit_disable = true on client-initiated hide while the surface is still mapped.
static inline void sb_ime_on_leave(
    SbImeState *st, bool reset_explicit, bool emit_disable,
    bool *out_had_preedit, bool *out_send_disable
) {
    if (out_had_preedit) *out_had_preedit = false;
    if (out_send_disable) *out_send_disable = false;
    if (!st) return;
    bool send_dis = st->enabled && emit_disable;
    sb_ime_clear_pending(st);
    bool had = sb_ime_clear_active_preedit(st);
    st->entered = false;
    st->enabled = false;
    st->has_sent_rect = false;
    st->cursor_dirty = false;
    if (reset_explicit) {
        st->cursor_explicit = false;
        st->cursor = (UiImeCursor){ 0 };
    }
    if (send_dis) st->commit_serial++;
    if (out_had_preedit) *out_had_preedit = had;
    if (out_send_disable) *out_send_disable = send_dis;
}

// Resets protocol-object tracking when zwp_text_input_v3 itself is destroyed.
static inline void sb_ime_on_destroy(SbImeState *st) {
    if (!st) return;
    sb_ime_clear_pending(st);
    (void)sb_ime_clear_active_preedit(st);
    st->entered = false;
    st->enabled = false;
    st->has_sent_rect = false;
    st->cursor_dirty = false;
    st->commit_serial = 0u;
    st->last_done_serial = 0u;
}

static inline void sb_ime_set_cursor(SbImeState *st, UiImeCursor next) {
    if (!st) return;
    bool changed = !st->cursor_explicit ||
                   st->cursor.active != next.active ||
                   st->cursor.x != next.x || st->cursor.y != next.y ||
                   st->cursor.w != next.w || st->cursor.h != next.h;
    st->cursor_explicit = true;
    st->cursor = next;
    if (next.active == 0u) {
        sb_ime_clear_pending(st);
        (void)sb_ime_clear_active_preedit(st);
    }
    if (changed) st->cursor_dirty = true;
}

// Computes the minimal zwp_text_input_v3 request batch needed to reconcile `st`
// with the compositor and advances `commit_serial` when `send_commit` is set.
static inline SbImeSyncAction sb_ime_plan_sync(SbImeState *st, float ui_scale) {
    SbImeSyncAction act = { 0 };
    if (!st || !st->entered) return act;
    bool want = sb_ime_wants_enabled(st);
    if (want && !st->enabled) {
        SbImeRect r = sb_ime_compute_rect(st, ui_scale);
        act.send_enable = true;
        act.send_rect = true;
        act.send_commit = true;
        act.rect = r;
        st->enabled = true;
        st->sent_rect = r;
        st->has_sent_rect = true;
        st->cursor_dirty = false;
        st->commit_serial++;
    } else if (!want && st->enabled) {
        act.send_disable = true;
        act.send_commit = true;
        st->enabled = false;
        st->has_sent_rect = false;
        st->cursor_dirty = false;
        st->commit_serial++;
    } else if (want && st->enabled) {
        SbImeRect r = sb_ime_compute_rect(st, ui_scale);
        if (!st->has_sent_rect || !sb_ime_rect_eq(r, st->sent_rect)) {
            act.send_rect = true;
            act.send_commit = true;
            act.rect = r;
            st->sent_rect = r;
            st->has_sent_rect = true;
            st->commit_serial++;
        }
        st->cursor_dirty = false;
    } else {
        st->cursor_dirty = false;
    }
    return act;
}

static inline void sb_ime_stage_preedit(
    SbImeState *st, const char *text, int32_t cursor_begin, int32_t cursor_end
) {
    if (!st) return;
    if (!text) {
        st->pend_preedit[0] = '\0';
        st->pend_preedit_len = 0u;
        st->pend_preedit_sel_start = 0u;
        st->pend_preedit_sel_end = 0u;
        return;
    }
    size_t raw = strnlen(text, UI_IME_BUF_CAP - 1u);
    size_t n = ui_utf8_clamp((const uint8_t *)text, raw, UI_IME_BUF_CAP - 1u);
    if (n > 0u) memcpy(st->pend_preedit, text, n);
    st->pend_preedit[n] = '\0';
    st->pend_preedit_len = (uint32_t)n;

    uint32_t sel_s = 0u, sel_e = 0u;
    if (n > 0u && cursor_begin >= 0 && cursor_end >= 0) {
        size_t b = (size_t)cursor_begin > n ? n : (size_t)cursor_begin;
        size_t e = (size_t)cursor_end > n ? n : (size_t)cursor_end;
        sel_s = (uint32_t)ui_utf8_clamp((const uint8_t *)st->pend_preedit, n, b);
        sel_e = (uint32_t)ui_utf8_clamp((const uint8_t *)st->pend_preedit, n, e);
        if (sel_s > sel_e) {
            uint32_t tmp = sel_s;
            sel_s = sel_e;
            sel_e = tmp;
        }
    }
    st->pend_preedit_sel_start = sel_s;
    st->pend_preedit_sel_end = sel_e;
}

static inline void sb_ime_stage_commit(SbImeState *st, const char *text) {
    if (!st) return;
    if (!text) {
        st->pend_commit[0] = '\0';
        st->pend_commit_len = 0u;
        return;
    }
    size_t raw = strnlen(text, UI_IME_BUF_CAP - 1u);
    size_t n = ui_utf8_clamp((const uint8_t *)text, raw, UI_IME_BUF_CAP - 1u);
    if (n > 0u) memcpy(st->pend_commit, text, n);
    st->pend_commit[n] = '\0';
    st->pend_commit_len = (uint32_t)n;
}

static inline void sb_ime_stage_delete_surrounding(
    SbImeState *st, uint32_t before_len, uint32_t after_len
) {
    if (!st) return;
    st->pend_del_before = before_len > SB_IME_DEL_MAX ? SB_IME_DEL_MAX : before_len;
    st->pend_del_after = after_len > SB_IME_DEL_MAX ? SB_IME_DEL_MAX : after_len;
}

// Atomically applies double-buffered pending state on zwp_text_input_v3.done in the
// spec order (clear old preedit -> delete surrounding -> commit -> new preedit) and
// resets pending state to its initial empty values. Per text-input-unstable-v3, a
// done with serial != commit_serial still applies text changes while enabled, but
// sets out->serial_matched = false so the caller does not send state requests.
static inline void sb_ime_apply_done(SbImeState *st, uint32_t serial, SbImeDoneOut *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!st) return;
    st->last_done_serial = serial;
    if (!st->entered || !st->enabled) {
        sb_ime_clear_pending(st);
        return;
    }

    bool had_preedit = st->preedit_len > 0u;
    bool has_commit = st->pend_commit_len > 0u;
    bool has_del = st->pend_del_before > 0u || st->pend_del_after > 0u;
    bool has_new_preedit = st->pend_preedit_len > 0u;
    bool clear_first = had_preedit && (has_commit || has_del || !has_new_preedit);

    bool emit_preedit = false;
    if (has_new_preedit) {
        bool same = !clear_first &&
                    st->preedit_len == st->pend_preedit_len &&
                    st->preedit_sel_start == st->pend_preedit_sel_start &&
                    st->preedit_sel_end == st->pend_preedit_sel_end &&
                    memcmp(st->preedit, st->pend_preedit, st->pend_preedit_len) == 0;
        memcpy(st->preedit, st->pend_preedit, st->pend_preedit_len);
        st->preedit[st->pend_preedit_len] = '\0';
        st->preedit_len = st->pend_preedit_len;
        st->preedit_sel_start = st->pend_preedit_sel_start;
        st->preedit_sel_end = st->pend_preedit_sel_end;
        emit_preedit = !same;
    } else if (had_preedit) {
        (void)sb_ime_clear_active_preedit(st);
    }

    if (out) {
        out->applied = true;
        out->serial_matched = (serial == st->commit_serial);
        out->clear_preedit = clear_first;
        out->del_before = st->pend_del_before;
        out->del_after = st->pend_del_after;
        if (has_commit) {
            out->has_commit = true;
            out->commit_composed = had_preedit;
            out->commit_len = st->pend_commit_len;
            memcpy(out->commit_buf, st->pend_commit, st->pend_commit_len);
            out->commit_buf[st->pend_commit_len] = '\0';
            out->commit_first_scalar = ui_utf8_first_scalar(
                (const uint8_t *)out->commit_buf, out->commit_len);
        }
        out->emit_preedit = emit_preedit;
        if (emit_preedit) {
            out->preedit_len = st->preedit_len;
            out->preedit_sel_start = st->preedit_sel_start;
            out->preedit_sel_end = st->preedit_sel_end;
        }
    }

    sb_ime_clear_pending(st);
}

static inline size_t sb_ime_read_preedit(const SbImeState *st, uint8_t *out, size_t out_cap) {
    if (!st || !out || out_cap == 0u || st->preedit_len == 0u) return 0u;
    size_t cap = out_cap > UI_IME_BUF_CAP ? UI_IME_BUF_CAP : out_cap;
    size_t n = ui_utf8_clamp((const uint8_t *)st->preedit, st->preedit_len, cap);
    if (n > 0u) memcpy(out, st->preedit, n);
    if (n < cap) out[n] = 0u;
    return n;
}

static inline size_t sb_ime_pop_commit(SbImeState *st, uint8_t *out, size_t out_cap) {
    if (!st || !out || out_cap == 0u) return 0u;
    size_t cap = out_cap > UI_IME_BUF_CAP ? UI_IME_BUF_CAP : out_cap;
    return ui_ime_commit_queue_pop(&st->commits, out, cap);
}

#endif // SB_SHELL_LINUX_IME_CORE_H

// ---- zwp_text_input_v3 / zwp_text_input_manager_v3 (v1) ----

#if defined(SB_SH_IME_WAYLAND_PROTO) && !defined(SB_SHELL_LINUX_IME_PROTO_H)
#define SB_SHELL_LINUX_IME_PROTO_H

#include <wayland-client.h>

struct sb_zwp_text_input_v3;
struct sb_zwp_text_input_manager_v3;

enum {
    SB_ZWP_TI_V3_DESTROY               = 0,
    SB_ZWP_TI_V3_ENABLE                = 1,
    SB_ZWP_TI_V3_DISABLE               = 2,
    SB_ZWP_TI_V3_SET_SURROUNDING_TEXT  = 3,
    SB_ZWP_TI_V3_SET_TEXT_CHANGE_CAUSE = 4,
    SB_ZWP_TI_V3_SET_CONTENT_TYPE      = 5,
    SB_ZWP_TI_V3_SET_CURSOR_RECTANGLE  = 6,
    SB_ZWP_TI_V3_COMMIT                = 7,

    SB_ZWP_TI_MGR_V3_DESTROY           = 0,
    SB_ZWP_TI_MGR_V3_GET_TEXT_INPUT    = 1,
};

enum {
    SB_ZWP_TI_V3_CONTENT_HINT_NONE      = 0x0,
    SB_ZWP_TI_V3_CONTENT_PURPOSE_NORMAL = 0,
};

struct sb_zwp_text_input_v3_listener {
    void (*enter)(void *data, struct sb_zwp_text_input_v3 *ti, struct wl_surface *surface);
    void (*leave)(void *data, struct sb_zwp_text_input_v3 *ti, struct wl_surface *surface);
    void (*preedit_string)(void *data, struct sb_zwp_text_input_v3 *ti,
                           const char *text, int32_t cursor_begin, int32_t cursor_end);
    void (*commit_string)(void *data, struct sb_zwp_text_input_v3 *ti, const char *text);
    void (*delete_surrounding_text)(void *data, struct sb_zwp_text_input_v3 *ti,
                                    uint32_t before_length, uint32_t after_length);
    void (*done)(void *data, struct sb_zwp_text_input_v3 *ti, uint32_t serial);
};

static const struct wl_interface *const sb_ti_null_types[4] = { NULL, NULL, NULL, NULL };
static const struct wl_interface *const sb_ti_surface_types[1] = { &wl_surface_interface };

static const struct wl_message sb_zwp_text_input_v3_requests[] = {
    { "destroy",               "",     (const struct wl_interface **)sb_ti_null_types },
    { "enable",                "",     (const struct wl_interface **)sb_ti_null_types },
    { "disable",               "",     (const struct wl_interface **)sb_ti_null_types },
    { "set_surrounding_text",  "sii",  (const struct wl_interface **)sb_ti_null_types },
    { "set_text_change_cause", "u",    (const struct wl_interface **)sb_ti_null_types },
    { "set_content_type",      "uu",   (const struct wl_interface **)sb_ti_null_types },
    { "set_cursor_rectangle",  "iiii", (const struct wl_interface **)sb_ti_null_types },
    { "commit",                "",     (const struct wl_interface **)sb_ti_null_types },
};

static const struct wl_message sb_zwp_text_input_v3_events[] = {
    { "enter",                   "o",    (const struct wl_interface **)sb_ti_surface_types },
    { "leave",                   "o",    (const struct wl_interface **)sb_ti_surface_types },
    { "preedit_string",          "?sii", (const struct wl_interface **)sb_ti_null_types },
    { "commit_string",           "?s",   (const struct wl_interface **)sb_ti_null_types },
    { "delete_surrounding_text", "uu",   (const struct wl_interface **)sb_ti_null_types },
    { "done",                    "u",    (const struct wl_interface **)sb_ti_null_types },
};

static const struct wl_interface sb_zwp_text_input_v3_interface = {
    "zwp_text_input_v3", 1,
    8, sb_zwp_text_input_v3_requests,
    6, sb_zwp_text_input_v3_events,
};

static const struct wl_interface *const sb_ti_mgr_get_types[2] = {
    &sb_zwp_text_input_v3_interface,
    &wl_seat_interface,
};

static const struct wl_message sb_zwp_text_input_manager_v3_requests[] = {
    { "destroy",        "",   (const struct wl_interface **)sb_ti_null_types },
    { "get_text_input", "no", (const struct wl_interface **)sb_ti_mgr_get_types },
};

static const struct wl_interface sb_zwp_text_input_manager_v3_interface = {
    "zwp_text_input_manager_v3", 1,
    2, sb_zwp_text_input_manager_v3_requests,
    0, NULL,
};

static inline void sb_zwp_text_input_manager_v3_destroy(struct sb_zwp_text_input_manager_v3 *mgr) {
    wl_proxy_marshal_flags((struct wl_proxy *)mgr, SB_ZWP_TI_MGR_V3_DESTROY, NULL,
                           wl_proxy_get_version((struct wl_proxy *)mgr), WL_MARSHAL_FLAG_DESTROY);
}

static inline struct sb_zwp_text_input_v3 *sb_zwp_text_input_manager_v3_get_text_input(
    struct sb_zwp_text_input_manager_v3 *mgr, struct wl_seat *seat
) {
    return (struct sb_zwp_text_input_v3 *)wl_proxy_marshal_flags(
        (struct wl_proxy *)mgr, SB_ZWP_TI_MGR_V3_GET_TEXT_INPUT,
        &sb_zwp_text_input_v3_interface,
        wl_proxy_get_version((struct wl_proxy *)mgr), 0, NULL, seat);
}

static inline int sb_zwp_text_input_v3_add_listener(
    struct sb_zwp_text_input_v3 *ti,
    const struct sb_zwp_text_input_v3_listener *listener, void *data
) {
    return wl_proxy_add_listener((struct wl_proxy *)ti, (void (**)(void))listener, data);
}

static inline void sb_zwp_text_input_v3_destroy(struct sb_zwp_text_input_v3 *ti) {
    wl_proxy_marshal_flags((struct wl_proxy *)ti, SB_ZWP_TI_V3_DESTROY, NULL,
                           wl_proxy_get_version((struct wl_proxy *)ti), WL_MARSHAL_FLAG_DESTROY);
}

static inline void sb_zwp_text_input_v3_enable(struct sb_zwp_text_input_v3 *ti) {
    wl_proxy_marshal_flags((struct wl_proxy *)ti, SB_ZWP_TI_V3_ENABLE, NULL,
                           wl_proxy_get_version((struct wl_proxy *)ti), 0);
}

static inline void sb_zwp_text_input_v3_disable(struct sb_zwp_text_input_v3 *ti) {
    wl_proxy_marshal_flags((struct wl_proxy *)ti, SB_ZWP_TI_V3_DISABLE, NULL,
                           wl_proxy_get_version((struct wl_proxy *)ti), 0);
}

static inline void sb_zwp_text_input_v3_set_content_type(
    struct sb_zwp_text_input_v3 *ti, uint32_t hint, uint32_t purpose
) {
    wl_proxy_marshal_flags((struct wl_proxy *)ti, SB_ZWP_TI_V3_SET_CONTENT_TYPE, NULL,
                           wl_proxy_get_version((struct wl_proxy *)ti), 0, hint, purpose);
}

static inline void sb_zwp_text_input_v3_set_cursor_rectangle(
    struct sb_zwp_text_input_v3 *ti, int32_t x, int32_t y, int32_t width, int32_t height
) {
    wl_proxy_marshal_flags((struct wl_proxy *)ti, SB_ZWP_TI_V3_SET_CURSOR_RECTANGLE, NULL,
                           wl_proxy_get_version((struct wl_proxy *)ti), 0, x, y, width, height);
}

static inline void sb_zwp_text_input_v3_commit(struct sb_zwp_text_input_v3 *ti) {
    wl_proxy_marshal_flags((struct wl_proxy *)ti, SB_ZWP_TI_V3_COMMIT, NULL,
                           wl_proxy_get_version((struct wl_proxy *)ti), 0);
}

#endif // SB_SH_IME_WAYLAND_PROTO

// ---- LinuxShell Wayland wiring ----

#if defined(SB_SH_IME_WAYLAND_SHELL) && !defined(SB_SHELL_LINUX_IME_SHELL_H)
#define SB_SHELL_LINUX_IME_SHELL_H

static inline void sb_sh_ime_emit_done_locked(LinuxShell *s, const SbImeDoneOut *out, uint64_t ts) {
    if (!s || !out || !out->applied) return;
    if (out->clear_preedit) {
        (void)sb_sh_inbox_push_locked(s, (HostEvent){
            .kind = UI_EV_PREEDIT, .mods = 0u, .a = 0, .b = 0, .t_ns = ts,
        });
    }
    if (out->has_commit && out->commit_len > 0u) {
        uint32_t queued = ui_ime_commit_queue_push(
            &s->ime.commits, (const uint8_t *)out->commit_buf, out->commit_len);
        if (queued > 0u) {
            bool ok = sb_sh_inbox_push_locked(s, (HostEvent){
                .kind = UI_EV_COMMIT,
                .mods = out->commit_composed ? UI_COMMIT_COMPOSED : 0u,
                .a = (int32_t)queued,
                .b = (int32_t)out->commit_first_scalar,
                .t_ns = ts,
            });
            if (!ok) ui_ime_commit_queue_unpush(&s->ime.commits);
        }
    }
    if (out->emit_preedit) {
        (void)sb_sh_inbox_push_locked(s, (HostEvent){
            .kind = UI_EV_PREEDIT,
            .mods = out->preedit_len,
            .a = (int32_t)out->preedit_sel_start,
            .b = (int32_t)out->preedit_sel_end,
            .t_ns = ts,
        });
    }
}

static inline void sb_sh_wl_ime_send_action(LinuxShell *s, SbImeSyncAction act) {
    if (!s || !s->wl_ti || !act.send_commit) return;
    if (act.send_enable) {
        sb_zwp_text_input_v3_enable(s->wl_ti);
        sb_zwp_text_input_v3_set_content_type(
            s->wl_ti, SB_ZWP_TI_V3_CONTENT_HINT_NONE, SB_ZWP_TI_V3_CONTENT_PURPOSE_NORMAL);
    }
    if (act.send_disable) {
        sb_zwp_text_input_v3_disable(s->wl_ti);
    }
    if (act.send_rect) {
        sb_zwp_text_input_v3_set_cursor_rectangle(
            s->wl_ti, act.rect.x, act.rect.y, act.rect.w, act.rect.h);
    }
    sb_zwp_text_input_v3_commit(s->wl_ti);
    if (s->wl_dpy) wl_display_flush(s->wl_dpy);
}

// Matches sb_sh_wayland_surface_dims_ex: surface-local coordinates follow ui_scale
// when wp_viewporter is attached, or scale / buffer_scale otherwise.
static inline float sb_sh_wl_ime_surface_scale(const LinuxShell *s) {
    if (!s) return 1.0f;
    float ui_sc = (isfinite(s->ui_scale) && s->ui_scale > 0.0f) ? s->ui_scale : 1.0f;
    if (s->wl_viewport || !isfinite(s->scale) || s->scale <= 0.0f) return ui_sc;
    uint32_t bs = 1u;
    float base = (isfinite(s->base_scale) && s->base_scale > 0.0f) ? s->base_scale : 1.0f;
    int sc_i = (int)roundf(base);
    if (sc_i > 1 && s->wl_dpy && s->wl_surf && wl_surface_get_version(s->wl_surf) >= 3u) {
        bs = (uint32_t)sc_i;
    }
    return s->scale / (float)bs;
}

static inline void sb_sh_wl_ime_sync_cursor(LinuxShell *s) {
    if (!s || s->kind != GUI2_LINUX_SURFACE_WAYLAND || !s->wl_ti) return;
    float surf_sc = sb_sh_wl_ime_surface_scale(s);
    pthread_mutex_lock(&s->inbox_mu);
    SbImeSyncAction act = sb_ime_plan_sync(&s->ime, surf_sc);
    pthread_mutex_unlock(&s->inbox_mu);
    sb_sh_wl_ime_send_action(s, act);
}

static inline void sb_sh_wl_ime_leave_common(LinuxShell *s, bool reset_explicit, bool emit_disable) {
    if (!s) return;
    bool had_preedit = false, send_disable = false;
    bool can_disable = emit_disable && s->wl_ti != NULL;
    uint64_t ts = sb_sh_mono_ns();
    pthread_mutex_lock(&s->inbox_mu);
    sb_ime_on_leave(&s->ime, reset_explicit, can_disable, &had_preedit, &send_disable);
    if (had_preedit) {
        (void)sb_sh_inbox_push_locked(s, (HostEvent){
            .kind = UI_EV_PREEDIT, .mods = 0u, .a = 0, .b = 0, .t_ns = ts,
        });
    }
    pthread_mutex_unlock(&s->inbox_mu);
    if (send_disable && s->wl_ti) {
        sb_zwp_text_input_v3_disable(s->wl_ti);
        sb_zwp_text_input_v3_commit(s->wl_ti);
        if (s->wl_dpy) wl_display_flush(s->wl_dpy);
    }
}

static inline void sb_sh_wl_ime_on_hide(LinuxShell *s) {
    sb_sh_wl_ime_leave_common(s, true, true);
}

static void sb_sh_wl_ti_enter(void *d, struct sb_zwp_text_input_v3 *ti, struct wl_surface *sf) {
    (void)ti;
    LinuxShell *s = (LinuxShell *)d;
    if (!s || !sf || sf != s->wl_surf) return;
    float surf_sc = sb_sh_wl_ime_surface_scale(s);
    uint64_t ts = sb_sh_mono_ns();
    pthread_mutex_lock(&s->inbox_mu);
    if (sb_ime_on_enter(&s->ime)) {
        (void)sb_sh_inbox_push_locked(s, (HostEvent){
            .kind = UI_EV_PREEDIT, .mods = 0u, .a = 0, .b = 0, .t_ns = ts,
        });
    }
    SbImeSyncAction act = sb_ime_plan_sync(&s->ime, surf_sc);
    pthread_mutex_unlock(&s->inbox_mu);
    sb_sh_wl_ime_send_action(s, act);
}

static void sb_sh_wl_ti_leave(void *d, struct sb_zwp_text_input_v3 *ti, struct wl_surface *sf) {
    (void)ti;
    LinuxShell *s = (LinuxShell *)d;
    if (!s) return;
    // libwayland delivers sf == NULL for an in-flight leave of an already-destroyed surface.
    if (sf && s->wl_surf && sf != s->wl_surf) return;
    sb_sh_wl_ime_leave_common(s, false, false);
}

static void sb_sh_wl_ti_preedit(
    void *d, struct sb_zwp_text_input_v3 *ti, const char *text, int32_t begin, int32_t end
) {
    (void)ti;
    LinuxShell *s = (LinuxShell *)d;
    if (!s) return;
    pthread_mutex_lock(&s->inbox_mu);
    sb_ime_stage_preedit(&s->ime, text, begin, end);
    pthread_mutex_unlock(&s->inbox_mu);
}

static void sb_sh_wl_ti_commit(void *d, struct sb_zwp_text_input_v3 *ti, const char *text) {
    (void)ti;
    LinuxShell *s = (LinuxShell *)d;
    if (!s) return;
    pthread_mutex_lock(&s->inbox_mu);
    sb_ime_stage_commit(&s->ime, text);
    pthread_mutex_unlock(&s->inbox_mu);
}

static void sb_sh_wl_ti_delete_surrounding(
    void *d, struct sb_zwp_text_input_v3 *ti, uint32_t before_len, uint32_t after_len
) {
    (void)ti;
    LinuxShell *s = (LinuxShell *)d;
    if (!s) return;
    pthread_mutex_lock(&s->inbox_mu);
    sb_ime_stage_delete_surrounding(&s->ime, before_len, after_len);
    pthread_mutex_unlock(&s->inbox_mu);
}

static void sb_sh_wl_ti_done(void *d, struct sb_zwp_text_input_v3 *ti, uint32_t serial) {
    (void)ti;
    LinuxShell *s = (LinuxShell *)d;
    if (!s) return;
    SbImeDoneOut out;
    SbImeSyncAction act = { 0 };
    float surf_sc = sb_sh_wl_ime_surface_scale(s);
    uint64_t ts = sb_sh_mono_ns();
    pthread_mutex_lock(&s->inbox_mu);
    sb_ime_apply_done(&s->ime, serial, &out);
    sb_sh_ime_emit_done_locked(s, &out, ts);
    if (out.applied && out.serial_matched && s->ime.cursor_dirty) {
        act = sb_ime_plan_sync(&s->ime, surf_sc);
    }
    pthread_mutex_unlock(&s->inbox_mu);
    sb_sh_wl_ime_send_action(s, act);
}

static const struct sb_zwp_text_input_v3_listener sb_sh_wl_ti_l = {
    .enter                   = sb_sh_wl_ti_enter,
    .leave                   = sb_sh_wl_ti_leave,
    .preedit_string          = sb_sh_wl_ti_preedit,
    .commit_string           = sb_sh_wl_ti_commit,
    .delete_surrounding_text = sb_sh_wl_ti_delete_surrounding,
    .done                    = sb_sh_wl_ti_done,
};

static inline void sb_sh_wl_ime_maybe_create(LinuxShell *s) {
    if (!s || !s->wl_ti_mgr || !s->wl_seat || s->wl_ti) return;
    s->wl_ti = sb_zwp_text_input_manager_v3_get_text_input(s->wl_ti_mgr, s->wl_seat);
    if (s->wl_ti) {
        sb_zwp_text_input_v3_add_listener(s->wl_ti, &sb_sh_wl_ti_l, s);
    }
}

static inline void sb_sh_wl_ime_destroy(LinuxShell *s) {
    if (!s) return;
    if (s->wl_ti) {
        sb_zwp_text_input_v3_destroy(s->wl_ti);
        s->wl_ti = NULL;
    }
    if (s->wl_ti_mgr) {
        sb_zwp_text_input_manager_v3_destroy(s->wl_ti_mgr);
        s->wl_ti_mgr = NULL;
    }
    pthread_mutex_lock(&s->inbox_mu);
    sb_ime_on_destroy(&s->ime);
    pthread_mutex_unlock(&s->inbox_mu);
}

#endif // SB_SH_IME_WAYLAND_SHELL
