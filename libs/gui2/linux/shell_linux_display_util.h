// Pure sizing, Wayland scroll-frame, and X11 HiDPI/placement helpers for shell_linux_display.c.
// Kept header-only (static inline) so unit tests can exercise them without a live display server.
#pragma once

#include "os_linux_internal.h"
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/xcb.h>

#define SB_PANEL_MIN_H_PT     56u
#define SB_PANEL_MAX_H_PT     460u
#define SB_WL_WHEEL_STEP_PT   48.0
#define SB_WL_AXIS_UNIT_PT    10.0
#define SB_BLUR_SHOW_GRACE_NS 250000000uLL
#define SB_BLUR_DEBOUNCE_NS   150000000uLL

// Tracks keyboard focus and debounces transient focus-loss blur events (for example,
// wl-paste's temporary focus-stealing popup surface on compositors without data-control,
// or same-batch leave->enter / FocusOut->FocusIn handshakes on Wayland and XWayland).
// Explicit dismissals (close, backdrop click, daemon "hide") bypass this immediately.
typedef struct {
    bool     has_focus;
    bool     blur_pending;
    uint64_t blur_due_ns;
} SbFocusBlur;

static inline void sb_sh_focus_reset(SbFocusBlur *fb) {
    fb->has_focus = false;
    fb->blur_pending = false;
    fb->blur_due_ns = 0uLL;
}

static inline void sb_sh_focus_on_enter(SbFocusBlur *fb) {
    fb->has_focus = true;
    fb->blur_pending = false;
    fb->blur_due_ns = 0uLL;
}

static inline void sb_sh_focus_on_leave(
    SbFocusBlur *fb, uint64_t now_ns, bool daemon_mode, bool visible, uint64_t shown_at_ns
) {
    bool had_focus = fb->has_focus;
    fb->has_focus = false;
    if (!had_focus || !daemon_mode || !visible) return;
    if (now_ns <= shown_at_ns || (now_ns - shown_at_ns) <= SB_BLUR_SHOW_GRACE_NS) return;
    if (!fb->blur_pending) {
        fb->blur_pending = true;
        fb->blur_due_ns = now_ns + SB_BLUR_DEBOUNCE_NS;
    }
}

// Returns true once when a pending blur reaches its deadline. Callers must drain readable
// display events first so a queued enter/FocusIn cancels a transient blur.
static inline bool sb_sh_focus_take_blur(
    SbFocusBlur *fb, uint64_t now_ns, bool daemon_mode, bool visible
) {
    if (!fb->blur_pending) return false;
    if (!daemon_mode || !visible || fb->has_focus) {
        fb->blur_pending = false;
        fb->blur_due_ns = 0uLL;
        return false;
    }
    if (now_ns < fb->blur_due_ns) return false;
    fb->blur_pending = false;
    fb->blur_due_ns = 0uLL;
    return true;
}

static inline int sb_sh_focus_clamp_wait_ms(const SbFocusBlur *fb, uint64_t now_ns, int timeout_ms) {
    if (!fb->blur_pending) return timeout_ms;
    if (now_ns >= fb->blur_due_ns) return 1;
    uint64_t rem_ms = (fb->blur_due_ns - now_ns + 999999uLL) / 1000000uLL;
    if (rem_ms < 1uLL) rem_ms = 1uLL;
    return (timeout_ms > 0 && rem_ms < (uint64_t)timeout_ms) ? (int)rem_ms : timeout_ms;
}

// Wayland client-side key repeat state (wl_keyboard::repeat_info + key press/release).
// Per the Wayland protocol, rate == 0 disables repeat immediately and must not re-arm
// an already-held key until a later positive rate is followed by a fresh press.
typedef struct {
    int32_t  rate_hz;
    int32_t  delay_ms;
    bool     active;
    uint32_t kc_xkb;
    uint64_t next_ns;
} SbWlKeyRepeat;

static inline void sb_sh_wl_repeat_stop(SbWlKeyRepeat *r) {
    r->active = false;
    r->kc_xkb = 0u;
    r->next_ns = 0uLL;
}

static inline void sb_sh_wl_repeat_init(SbWlKeyRepeat *r) {
    r->rate_hz = 30;
    r->delay_ms = 350;
    sb_sh_wl_repeat_stop(r);
}

static inline void sb_sh_wl_repeat_set_info(SbWlKeyRepeat *r, int32_t rate, int32_t delay) {
    r->rate_hz = rate > 0 ? rate : 0;
    r->delay_ms = delay > 0 ? delay : 350;
    if (r->rate_hz <= 0) sb_sh_wl_repeat_stop(r);
}

static inline void sb_sh_wl_repeat_press(SbWlKeyRepeat *r, uint32_t kc_xkb, bool key_repeats, uint64_t now_ns) {
    if (!key_repeats || r->rate_hz <= 0) return;
    int32_t dl = r->delay_ms > 0 ? r->delay_ms : 350;
    r->active = true;
    r->kc_xkb = kc_xkb;
    r->next_ns = now_ns + (uint64_t)dl * 1000000uLL;
}

static inline void sb_sh_wl_repeat_release(SbWlKeyRepeat *r, uint32_t kc_xkb) {
    if (r->active && r->kc_xkb == kc_xkb) sb_sh_wl_repeat_stop(r);
}

static inline bool sb_sh_wl_repeat_take(SbWlKeyRepeat *r, uint64_t now_ns, uint32_t *out_kc_xkb) {
    if (!r->active) return false;
    if (r->rate_hz <= 0) {
        sb_sh_wl_repeat_stop(r);
        return false;
    }
    if (now_ns < r->next_ns) return false;
    uint64_t interval_ns = 1000000000uLL / (uint64_t)r->rate_hz;
    if (interval_ns == 0uLL) interval_ns = 1uLL;
    r->next_ns = now_ns + interval_ns;
    if (out_kc_xkb) *out_kc_xkb = r->kc_xkb;
    return true;
}

// X11/XCB auto-repeat tracker. With XKB DetectableAutoRepeat enabled, a held key sends
// consecutive KeyPress events without a KeyRelease in between. Without it, the server
// emits a synthetic KeyRelease/KeyPress pair sharing the same keycode and timestamp.
typedef struct {
    bool            detectable;
    bool            has_last_rel;
    uint8_t         last_rel_kc;
    xcb_timestamp_t last_rel_time;
    uint32_t        down[8];
} SbXcbKeyRepeat;

static inline void sb_sh_xcb_repeat_reset(SbXcbKeyRepeat *r) {
    r->has_last_rel = false;
    r->last_rel_kc = 0u;
    r->last_rel_time = 0u;
    memset(r->down, 0, sizeof(r->down));
}

static inline bool sb_sh_xcb_repeat_press(SbXcbKeyRepeat *r, uint8_t kc, xcb_timestamp_t t) {
    if (r->detectable) {
        uint32_t bit = 1u << (kc & 31u);
        bool rep = (r->down[kc >> 5] & bit) != 0u;
        r->down[kc >> 5] |= bit;
        return rep;
    }
    bool rep = r->has_last_rel && r->last_rel_kc == kc && r->last_rel_time == t;
    r->has_last_rel = false;
    return rep;
}

static inline void sb_sh_xcb_repeat_release(SbXcbKeyRepeat *r, uint8_t kc, xcb_timestamp_t t) {
    if (r->detectable) {
        r->down[kc >> 5] &= ~(1u << (kc & 31u));
        return;
    }
    r->has_last_rel = true;
    r->last_rel_kc = kc;
    r->last_rel_time = t;
}

// Root-window passive-grab hotkey repeat tracker. Kept separate from the panel's
// SbXcbKeyRepeat so show/hide/focus changes caused by a hotkey do not reset it.
// In X11, releasing the key that activated a GrabKey ends the grab, so any other
// key still held will not deliver its KeyRelease to the root window.
static inline void sb_sh_xcb_hk_reset(SbXcbKeyRepeat *r, uint8_t *grab_kc) {
    sb_sh_xcb_repeat_reset(r);
    if (grab_kc) *grab_kc = 0u;
}

static inline bool sb_sh_xcb_hk_should_fire(SbXcbKeyRepeat *r, uint8_t *grab_kc,
                                            uint32_t hk_id, uint8_t kc, xcb_timestamp_t t) {
    if (hk_id == 0u) return false;
    if (r->detectable) {
        bool same_ts_rep = r->has_last_rel && r->last_rel_kc == kc && r->last_rel_time == t && t != 0u;
        r->has_last_rel = false;
        if (grab_kc && *grab_kc == 0u) *grab_kc = kc;
        bool down_rep = sb_sh_xcb_repeat_press(r, kc, t);
        return !down_rep && !same_ts_rep;
    }
    return !sb_sh_xcb_repeat_press(r, kc, t);
}

static inline void sb_sh_xcb_hk_release(SbXcbKeyRepeat *r, uint8_t *grab_kc,
                                        uint8_t kc, xcb_timestamp_t t) {
    if (r->detectable) {
        if (grab_kc && *grab_kc != 0u && kc == *grab_kc) {
            sb_sh_xcb_repeat_reset(r);
            *grab_kc = 0u;
        } else {
            sb_sh_xcb_repeat_release(r, kc, t);
        }
        // Also remember the release timestamp in case a server still emits a synthetic
        // same-timestamp KeyRelease/KeyPress pair across a passive GrabKey.
        r->has_last_rel = true;
        r->last_rel_kc = kc;
        r->last_rel_time = t;
        return;
    }
    sb_sh_xcb_repeat_release(r, kc, t);
}

#define SB_SH_XCB_WIN_EVENT_MASK \
    (XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY | \
     XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE | XCB_EVENT_MASK_BUTTON_PRESS | \
     XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION | \
     XCB_EVENT_MASK_BUTTON_MOTION | XCB_EVENT_MASK_LEAVE_WINDOW | XCB_EVENT_MASK_FOCUS_CHANGE)

// True when an X11 LeaveNotify should move the pointer off-panel to clear hover.
// Skips child-window transitions, transient grabs, and leaves while button 1 is held
// so scrollbar and text-selection drags keep tracking past the panel edge; the
// matching NotifyUngrab leave after button release clears hover if still outside.
static inline bool sb_sh_xcb_should_clear_hover(const xcb_leave_notify_event_t *ln, xcb_window_t win) {
    if (!ln || win == 0u || ln->event != win) return false;
    if (ln->detail == XCB_NOTIFY_DETAIL_INFERIOR) return false;
    if (ln->mode != XCB_NOTIFY_MODE_NORMAL && ln->mode != XCB_NOTIFY_MODE_UNGRAB) return false;
    return (ln->state & XCB_BUTTON_MASK_1) == 0u;
}

// Mirrors wl_pointer_axis / wl_pointer_axis_source numeric values so callers without
// <wayland-client.h> (such as unit tests) can drive SbWlScrollFrame directly.
enum {
    SB_WL_AXIS_VERTICAL   = 0,
    SB_WL_AXIS_HORIZONTAL = 1,
};

enum {
    SB_WL_AXIS_SRC_WHEEL      = 0,
    SB_WL_AXIS_SRC_FINGER     = 1,
    SB_WL_AXIS_SRC_CONTINUOUS = 2,
    SB_WL_AXIS_SRC_WHEEL_TILT = 3,
};

typedef struct {
    double   axis[2];
    int32_t  disc[2];
    int32_t  v120[2];
    bool     has_axis[2];
    bool     has_disc[2];
    bool     has_v120[2];
    uint32_t source;
    bool     has_source;
} SbWlScrollFrame;

static inline uint32_t sb_sh_clamp_panel_height(uint64_t h_pt) {
    if (h_pt < (uint64_t)SB_PANEL_MIN_H_PT) return SB_PANEL_MIN_H_PT;
    if (h_pt > (uint64_t)SB_PANEL_MAX_H_PT) return SB_PANEL_MAX_H_PT;
    return (uint32_t)h_pt;
}

// Computes Wayland xdg_toplevel logical size (lw, lh) and backing buffer pixel size (pw, ph)
// using the exact same rounding as sb_wgpu_configure_targets so pw % bs == 0 and ph % bs == 0.
static inline void sb_sh_wayland_surface_dims(
    uint32_t w_pt, uint32_t h_pt, float ui_scale, float scale, uint32_t buffer_scale,
    int32_t *out_lw, int32_t *out_lh, uint32_t *out_pw, uint32_t *out_ph
) {
    uint32_t bs = buffer_scale > 1u ? buffer_scale : 1u;
    float ui_sc = ui_scale > 0.0f ? ui_scale : 1.0f;
    float log_scale = (scale > 0.0f) ? (scale / (float)bs) : ui_sc;
    int32_t lw = (int32_t)fmaxf(1.0f, roundf((float)w_pt * log_scale));
    int32_t lh = (int32_t)fmaxf(1.0f, roundf((float)h_pt * log_scale));
    if (out_lw) *out_lw = lw;
    if (out_lh) *out_lh = lh;
    if (out_pw) *out_pw = (uint32_t)lw * bs;
    if (out_ph) *out_ph = (uint32_t)lh * bs;
}

// Computes Wayland surface-local logical size (lw, lh) and backing buffer pixel size (pw, ph).
// With wp_viewporter active (buffer_scale == 1), logical size follows ui_scale only and backing
// pixels follow roundf(pt * scale), matching sb_wgpu_configure_targets with buffer_scale == 1.
static inline void sb_sh_wayland_surface_dims_ex(
    uint32_t w_pt, uint32_t h_pt, float ui_scale, float scale,
    uint32_t buffer_scale, bool use_viewport,
    int32_t *out_lw, int32_t *out_lh, uint32_t *out_pw, uint32_t *out_ph
) {
    if (!use_viewport) {
        sb_sh_wayland_surface_dims(w_pt, h_pt, ui_scale, scale, buffer_scale, out_lw, out_lh, out_pw, out_ph);
        return;
    }
    float ui_sc = ui_scale > 0.0f ? ui_scale : 1.0f;
    float eff_sc = scale > 0.0f ? scale : ui_sc;
    int32_t lw = (int32_t)fmaxf(1.0f, roundf((float)w_pt * ui_sc));
    int32_t lh = (int32_t)fmaxf(1.0f, roundf((float)h_pt * ui_sc));
    uint32_t pw = (uint32_t)fmaxf(1.0f, roundf((float)w_pt * eff_sc));
    uint32_t ph = (uint32_t)fmaxf(1.0f, roundf((float)h_pt * eff_sc));
    if (out_lw) *out_lw = lw;
    if (out_lh) *out_lh = lh;
    if (out_pw) *out_pw = pw;
    if (out_ph) *out_ph = ph;
}

// Request ordering for updating a fixed-size xdg_toplevel (min == max) so pending
// state never transiently violates min <= max on either axis before wl_surface.commit.
typedef enum {
    SB_WL_BOUNDS_MIN_FIRST = 0, // initial, unchanged, or shrinking: lower min before max
    SB_WL_BOUNDS_MAX_FIRST = 1, // growing (no axis shrinking): raise max before min
    SB_WL_BOUNDS_RELAX_MIN = 2, // mixed grow/shrink: clear min(0, 0), set max, then set min
} SbWlBoundsOrder;

static inline SbWlBoundsOrder sb_sh_xdg_bounds_order(
    int32_t prev_w, int32_t prev_h, int32_t next_w, int32_t next_h
) {
    if (prev_w <= 0 || prev_h <= 0) return SB_WL_BOUNDS_MIN_FIRST;
    bool grow = (next_w > prev_w) || (next_h > prev_h);
    bool shrink = (next_w < prev_w) || (next_h < prev_h);
    if (grow && shrink) return SB_WL_BOUNDS_RELAX_MIN;
    return grow ? SB_WL_BOUNDS_MAX_FIRST : SB_WL_BOUNDS_MIN_FIRST;
}
static inline void sb_sh_wl_scroll_reset(SbWlScrollFrame *f) {
    memset(f, 0, sizeof(*f));
}

static inline void sb_sh_wl_scroll_source(SbWlScrollFrame *f, uint32_t src) {
    f->source = src;
    f->has_source = true;
}

static inline void sb_sh_wl_scroll_axis(SbWlScrollFrame *f, uint32_t ax, double val) {
    if (ax > 1u) return;
    f->axis[ax] += val;
    f->has_axis[ax] = true;
}

static inline void sb_sh_wl_scroll_discrete(SbWlScrollFrame *f, uint32_t ax, int32_t steps) {
    if (ax > 1u || steps == 0) return;
    f->disc[ax] += steps;
    f->has_disc[ax] = true;
}

static inline void sb_sh_wl_scroll_value120(SbWlScrollFrame *f, uint32_t ax, int32_t v120) {
    if (ax > 1u || v120 == 0) return;
    f->v120[ax] += v120;
    f->has_v120[ax] = true;
}

static inline double sb_sh_wl_scroll_axis_pt(const SbWlScrollFrame *f, uint32_t ax) {
    // Wayland positive is down/right; GUI2_EV_SCROLL matches macOS/X11 (negative is down/right).
    if (f->has_v120[ax]) return -(double)f->v120[ax] * (SB_WL_WHEEL_STEP_PT / 120.0);
    if (f->has_disc[ax]) return -(double)f->disc[ax] * SB_WL_WHEEL_STEP_PT;
    if (!f->has_axis[ax]) return 0.0;
    bool is_wheel = f->has_source &&
                    (f->source == SB_WL_AXIS_SRC_WHEEL || f->source == SB_WL_AXIS_SRC_WHEEL_TILT);
    double gain = is_wheel ? (SB_WL_WHEEL_STEP_PT / SB_WL_AXIS_UNIT_PT) : 1.0;
    return -f->axis[ax] * gain;
}

// Consumes one wl_pointer.frame of accumulated scroll state into 1/16 pt (dx, dy) deltas.
static inline bool sb_sh_wl_scroll_take(SbWlScrollFrame *f, int32_t *out_dx16, int32_t *out_dy16) {
    double dx_pt = sb_sh_wl_scroll_axis_pt(f, SB_WL_AXIS_HORIZONTAL);
    double dy_pt = sb_sh_wl_scroll_axis_pt(f, SB_WL_AXIS_VERTICAL);
    sb_sh_wl_scroll_reset(f);
    int32_t dx16 = (int32_t)lround(dx_pt * 16.0);
    int32_t dy16 = (int32_t)lround(dy_pt * 16.0);
    if (out_dx16) *out_dx16 = dx16;
    if (out_dy16) *out_dy16 = dy16;
    return dx16 != 0 || dy16 != 0;
}

// Parses the last valid "Xft.dpi: <num>" line from an X11 RESOURCE_MANAGER string (not NUL-terminated).
// Returns 0.0 when absent or out of the sane [48, 600] DPI range.
static inline double sb_sh_x11_parse_xft_dpi(const char *res, size_t len) {
    if (!res || len == 0u) return 0.0;
    double found = 0.0;
    size_t pos = 0u;
    while (pos < len) {
        size_t end = pos;
        while (end < len && res[end] != '\n') end++;
        size_t p = pos;
        pos = (end < len) ? end + 1u : len;
        while (end > p && (res[end - 1u] == '\r' || res[end - 1u] == ' ' || res[end - 1u] == '\t')) end--;
        while (p < end && (res[p] == ' ' || res[p] == '\t')) p++;
        if (p >= end || res[p] == '!' || res[p] == '#') continue;
        if (end - p <= 7u || memcmp(res + p, "Xft.dpi", 7u) != 0) continue;
        p += 7u;
        while (p < end && (res[p] == ' ' || res[p] == '\t')) p++;
        if (p >= end || res[p] != ':') continue;
        p++;
        while (p < end && (res[p] == ' ' || res[p] == '\t')) p++;
        size_t vlen = end - p;
        if (vlen == 0u || vlen >= 32u) continue;
        char buf[32];
        memcpy(buf, res + p, vlen);
        buf[vlen] = '\0';
        const char *vend = buf;
        double v = os_lin_parse_f64_simple(buf, &vend);
        if (vend == buf || *vend != '\0') continue;
        if (isfinite(v) && v >= 48.0 && v <= 600.0) found = v;
    }
    return found;
}

// Computes physical monitor DPI from RandR dimensions, rejecting zero, out-of-range,
// anisotropic, and bogus EDID aspect-ratio placeholders (such as 160x90 mm or 1600x900 mm).
static inline double sb_sh_x11_monitor_dpi(int32_t w_px, int32_t h_px, uint32_t w_mm, uint32_t h_mm) {
    if (w_px < 640 || h_px < 480) return 0.0;
    if (w_mm < 100u || w_mm > 3000u || h_mm < 60u || h_mm > 2000u) return 0.0;
    if ((w_mm == 160u && h_mm == 90u) || (w_mm == 1600u && h_mm == 900u)) return 0.0;
    double dpi_x = (double)w_px * 25.4 / (double)w_mm;
    double dpi_y = (double)h_px * 25.4 / (double)h_mm;
    double hi = fmax(dpi_x, dpi_y);
    if (fabs(dpi_x - dpi_y) > 0.25 * hi) return 0.0;
    double dpi = 0.5 * (dpi_x + dpi_y);
    return (isfinite(dpi) && dpi >= 48.0 && dpi <= 480.0) ? dpi : 0.0;
}

static inline float sb_sh_clamp_base_scale(float sc) {
    if (!isfinite(sc) || sc < 1.0f) return 1.0f;
    if (sc > 4.0f) return 4.0f;
    return sc;
}

// Picks the X11 base scale: SWITCHBLADE_SCALE > Xft.dpi (0.25x steps) > RandR physical DPI (integer) > 1.0.
static inline bool sb_sh_parse_env_scale(const char *env_scale, float *out) {
    if (!env_scale) return false;
    const char *p = env_scale;
    while (*p == ' ' || *p == '\t') p++;
    if (!((*p >= '0' && *p <= '9') || ((*p == '+' || *p == '-') && p[1] >= '0' && p[1] <= '9'))) return false;
    const char *end = p;
    double v = os_lin_parse_f64_simple(p, &end);
    while (*end == ' ' || *end == '\t') end++;
    if (end == p || *end != '\0' || !isfinite(v)) return false;
    if (out) *out = sb_sh_clamp_base_scale((float)v);
    return true;
}

// Decides whether to use zwlr_layer_shell_v1 instead of xdg_toplevel.
// Resident (daemon_mode) sessions default to layer-shell when advertised; one-shot and --demo
// windows stay ordinary xdg_toplevel windows unless SWITCHBLADE_WAYLAND_LAYER_SHELL=1.
// SWITCHBLADE_WAYLAND_LAYER_SHELL=0 (or false/no) opts out everywhere.
static inline bool sb_sh_wayland_use_layer_shell(bool has_layer_shell, bool daemon_mode, const char *env_opt) {
    if (!has_layer_shell) return false;
    if (env_opt && env_opt[0]) {
        if (strcmp(env_opt, "0") == 0 || strcmp(env_opt, "false") == 0 || strcmp(env_opt, "no") == 0) return false;
        if (strcmp(env_opt, "1") == 0 || strcmp(env_opt, "true") == 0 || strcmp(env_opt, "yes") == 0) return true;
    }
    return daemon_mode;
}

// Picks the Wayland base scale and wl_surface buffer_scale:
//   SWITCHBLADE_SCALE > wp_fractional_scale_v1 (scale_120 / 120.0, when wp_viewporter is bound)
//   > integer wl_output.scale > 1.0.
// Whenever wp_viewporter is active, buffer_scale is always 1 so fractional updates never need
// to change wl_surface buffer_scale or rebind the swapchain.
static inline float sb_sh_wayland_pick_scale(
    const char *env_scale, bool has_viewporter, uint32_t frac_scale_120,
    int32_t out_scale, uint32_t surf_ver, uint32_t *out_buffer_scale
) {
    float env_v = 1.0f;
    bool has_env = sb_sh_parse_env_scale(env_scale, &env_v);
    if (has_viewporter) {
        if (out_buffer_scale) *out_buffer_scale = 1u;
        if (has_env) return env_v;
        if (frac_scale_120 > 0u) return sb_sh_clamp_base_scale((float)frac_scale_120 / 120.0f);
        int sc_i = out_scale < 1 ? 1 : (out_scale > 4 ? 4 : out_scale);
        return (float)sc_i;
    }
    int sc_i = has_env ? (int)roundf(env_v) : out_scale;
    if (sc_i < 1) sc_i = 1;
    if (sc_i > 4) sc_i = 4;
    if (out_buffer_scale) *out_buffer_scale = (sc_i > 1 && surf_ver >= 3u) ? (uint32_t)sc_i : 1u;
    return (float)sc_i;
}

static inline float sb_sh_x11_pick_scale(
    const char *env_scale, const char *res_mgr, size_t res_len,
    const OsLinMonitor *mons, uint32_t nmon
) {
    float env_v = 1.0f;
    if (sb_sh_parse_env_scale(env_scale, &env_v)) return env_v;
    double xft_dpi = sb_sh_x11_parse_xft_dpi(res_mgr, res_len);
    if (xft_dpi > 0.0) {
        return sb_sh_clamp_base_scale(roundf((float)(xft_dpi / 96.0) * 4.0f) / 4.0f);
    }
    if (mons && nmon > 0u) {
        double fallback_dpi = 0.0;
        for (uint32_t i = 0u; i < nmon; i++) {
            double d = sb_sh_x11_monitor_dpi(mons[i].w, mons[i].h, mons[i].w_mm, mons[i].h_mm);
            if (d <= 0.0) continue;
            if (mons[i].primary) return sb_sh_clamp_base_scale(roundf((float)(d / 96.0)));
            if (fallback_dpi <= 0.0) fallback_dpi = d;
        }
        if (fallback_dpi > 0.0) return sb_sh_clamp_base_scale(roundf((float)(fallback_dpi / 96.0)));
    }
    return 1.0f;
}

static inline float sb_sh_x11_detect_scale(xcb_connection_t *c, xcb_window_t root, const char *env_scale) {
    float env_v = 1.0f;
    if (sb_sh_parse_env_scale(env_scale, &env_v)) return env_v;
    if (!c || root == XCB_NONE) return 1.0f;
    xcb_get_property_reply_t *rr = xcb_get_property_reply(
        c, xcb_get_property(c, 0, root, XCB_ATOM_RESOURCE_MANAGER, XCB_ATOM_STRING, 0, 16384u), NULL);
    const char *res = NULL;
    size_t res_len = 0u;
    if (rr && rr->format == 8) {
        res = (const char *)xcb_get_property_value(rr);
        int n = xcb_get_property_value_length(rr);
        if (n > 0) res_len = (size_t)n;
    }
    if (sb_sh_x11_parse_xft_dpi(res, res_len) > 0.0) {
        float sc = sb_sh_x11_pick_scale(NULL, res, res_len, NULL, 0u);
        free(rr);
        return sc;
    }
    free(rr);
    OsLinMonitor mons[16];
    uint32_t nmon = os_lin_x11_monitors(c, root, mons, 16u);
    return sb_sh_x11_pick_scale(NULL, NULL, 0u, mons, nmon);
}

static inline void sb_sh_xcb_set_normal_hints(
    xcb_connection_t *c, xcb_window_t win,
    int16_t x, int16_t y, uint32_t pw, uint32_t ph, bool with_pos
) {
    // ICCCM WM_NORMAL_HINTS (18 uint32s): PPosition (4) | PMinSize (16) | PMaxSize (32).
    uint32_t h[18] = { 0 };
    h[0] = (1u << 4) | (1u << 5) | (with_pos ? (1u << 2) : 0u);
    if (with_pos) { h[1] = (uint32_t)(int32_t)x; h[2] = (uint32_t)(int32_t)y; }
    h[5] = pw; h[6] = ph;
    h[7] = pw; h[8] = ph;
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_NORMAL_HINTS, XCB_ATOM_WM_SIZE_HINTS, 32, 18, h);
}

static inline void sb_sh_xcb_compute_panel_pos(
    xcb_connection_t *c, xcb_window_t root, xcb_window_t self_win, xcb_atom_t net_active,
    uint16_t pw, uint16_t ph, int32_t root_w, int32_t root_h, int16_t *out_x, int16_t *out_y
) {
    OsLinMonitor mons[16];
    uint32_t nmon = os_lin_x11_monitors(c, root, mons, 16u);
    if (nmon == 0u && (root_w <= 0 || root_h <= 0)) {
        xcb_get_geometry_reply_t *gr = xcb_get_geometry_reply(c, xcb_get_geometry(c, root), NULL);
        if (gr) { root_w = gr->width; root_h = gr->height; free(gr); }
    }
    bool has_ptr = false, has_act = false;
    int32_t ptr_x = 0, ptr_y = 0, act_x = 0, act_y = 0;
    if (nmon > 1u) {
        xcb_query_pointer_reply_t *pr = xcb_query_pointer_reply(c, xcb_query_pointer(c, root), NULL);
        if (pr && pr->same_screen) { has_ptr = true; ptr_x = pr->root_x; ptr_y = pr->root_y; }
        free(pr);
        if (net_active != XCB_ATOM_NONE) {
            xcb_get_property_reply_t *ar = xcb_get_property_reply(
                c, xcb_get_property(c, 0, root, net_active, XCB_ATOM_WINDOW, 0, 1), NULL);
            xcb_window_t aw = (ar && ar->format == 32 && xcb_get_property_value_length(ar) >= 4)
                              ? *(const xcb_window_t *)xcb_get_property_value(ar) : XCB_NONE;
            free(ar);
            if (aw != XCB_NONE && aw != self_win) {
                xcb_get_geometry_reply_t *ag = xcb_get_geometry_reply(c, xcb_get_geometry(c, aw), NULL);
                xcb_translate_coordinates_reply_t *tr = ag ? xcb_translate_coordinates_reply(
                    c, xcb_translate_coordinates(c, aw, root, 0, 0), NULL) : NULL;
                if (ag && tr && tr->same_screen) {
                    has_act = true;
                    act_x = (int32_t)tr->dst_x + (int32_t)ag->width / 2;
                    act_y = (int32_t)tr->dst_y + (int32_t)ag->height / 2;
                }
                free(tr);
                free(ag);
            }
        }
    }
    os_lin_x11_pick_panel_pos(mons, nmon, root_w, root_h, has_ptr, ptr_x, ptr_y, has_act, act_x, act_y, pw, ph, out_x, out_y);
}
