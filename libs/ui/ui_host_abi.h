// Single C SSOT for Blood's unified cross-platform WindowHost ABI (libs/ui/host_abi.blood, 48
// host functions), shared by macOS (libs/ui/mac/), Linux (libs/ui/linux/), and Windows (libs/ui/win/).
// GPU instance and event structs come from mac/ui_types.h (derived from libs/ui/gpu_abi.blood).
#pragma once
#include "mac/ui_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// blood_ui_open's kind (libs/ui/host_abi.blood's SurfaceMode.open_bits()): a titled, resizable
// window, a borderless floating panel, or a transparent non-key overlay HUD; flag bits may be
// OR-ed in (flags == 0 keeps legacy Standard/FloatingPanel defaults).
#define UI_WINDOW_STANDARD        0u
#define UI_WINDOW_FLOATING_PANEL  1u
#define UI_WINDOW_OVERLAY_HUD     2u
#define UI_WINDOW_KIND_MASK       0x7Fu
#define UI_WINDOW_START_HIDDEN    0x80u
#define UI_WINDOW_HEADLESS_DAEMON 0x100u
#define UI_WINDOW_NO_KEY          0x200u
#define UI_WINDOW_IGNORES_MOUSE   0x400u
#define UI_WINDOW_ACTIVATING      0x800u
#define UI_WINDOW_UNIFIED_TOOLBAR 0x1000u
#define UI_WINDOW_SCALE_1X        0x2000u

// Per-process window handle table capacity (matches libs/ui/ui_host_table.h; handles pack
// ((gen << 32) | (slot + 1)) for ABA safety; 0 is invalid/full).
#ifndef UI_MAX_WINDOWS
#define UI_MAX_WINDOWS            16u
#endif

// Window stacking levels for blood_ui_set_window_level (libs/ui/host_abi.blood's WindowLevel).
#define UI_WINDOW_LEVEL_NORMAL       0u
#define UI_WINDOW_LEVEL_FLOATING     1u
#define UI_WINDOW_LEVEL_STATUS       2u
#define UI_WINDOW_LEVEL_POPUP        3u
#define UI_WINDOW_LEVEL_SCREEN_SAVER 4u

// blood_ui_present_frame flag bits: synchronous subview transaction, offscreen render, or cache warmup.
#define UI_PRESENT_PREWARM        0x20u
#ifndef UI_PRESENT_SYNC_TX
#define UI_PRESENT_SYNC_TX        0x10u
#endif
#ifndef UI_PRESENT_OFFSCREEN
#define UI_PRESENT_OFFSCREEN      0x8u
#endif

// HostEvent.kind values matching libs/ui/shell_core.blood.
#define UI_EV_HOTKEY      11u
#define UI_EV_BLUR        12u
#define UI_EV_FOCUS       13u
#define UI_EV_MODS        14u
#define UI_EV_PREEDIT     15u
#define UI_EV_COMMIT      16u
#define UI_EV_A11Y_ACTION 17u
// UI_EV_COMMIT mods bit: set when active marked/preedit text preceded the commit.
#define UI_COMMIT_COMPOSED 1u

// Wire key codes carried in HostEvent.a (matching libs/ui/shell_core.blood's HOST_KEY_*).
// Arrow and navigation/editing keys use AppKit function-key scalars 0xF700..0xF703 and
// 0xF728..0xF72D across macOS, Linux, and Windows without changing HostEvent layout.
#define UI_KEY_TAB        9
#define UI_KEY_ENTER      13
#define UI_KEY_ESCAPE     27
#define UI_KEY_SPACE      32
#define UI_KEY_BACKSPACE  127
#define UI_KEY_UP         0xF700
#define UI_KEY_DOWN       0xF701
#define UI_KEY_LEFT       0xF702
#define UI_KEY_RIGHT      0xF703
#define UI_KEY_DELETE     0xF728
#define UI_KEY_HOME       0xF729
#define UI_KEY_END        0xF72B
#define UI_KEY_PAGE_UP    0xF72C
#define UI_KEY_PAGE_DOWN  0xF72D

// UI_EV_A11Y_ACTION mods values (libs/ui/shell_core.blood's A11Y_ACT_*).
#define UI_A11Y_ACT_PRESS 1u
#define UI_A11Y_ACT_FOCUS 2u
#define UI_A11Y_ACT_VOICE 3u
// UiA11yNode.role discriminants matching libs/ui/a11y.blood's Role.raw().
#define UI_A11Y_ROLE_GROUP       0u
#define UI_A11Y_ROLE_GRID        1u
#define UI_A11Y_ROLE_SCROLL_VIEW 2u
#define UI_A11Y_ROLE_LIST        3u
#define UI_A11Y_ROLE_LIST_ITEM   4u
#define UI_A11Y_ROLE_HEADING     5u
#define UI_A11Y_ROLE_LABEL       6u
#define UI_A11Y_ROLE_BUTTON      7u
#define UI_A11Y_ROLE_TEXT_FIELD  8u
#define UI_A11Y_ROLE_SWITCH      9u
#define UI_A11Y_ROLE_DIALOG      10u
#define UI_A11Y_ROLE_EMBED       11u
// UiA11yNode.flags bits matching libs/ui/a11y.blood's CHECKED/EXPANDED/SELECTED/DISABLED/SELECTABLE.
#define UI_A11Y_FLAG_CHECKED  1u
#define UI_A11Y_FLAG_EXPANDED 2u
#define UI_A11Y_FLAG_SELECTED 4u
#define UI_A11Y_FLAG_DISABLED 8u
#define UI_A11Y_FLAG_SELECTABLE 16u

// Per-window UTF-8 IME preedit/commit staging buffer capacity in bytes (matches libs/ui/ui_ime.h).
#ifndef UI_IME_BUF_CAP
#define UI_IME_BUF_CAP        1024u
#endif

// Modifier bits blood_ui_register_hotkey and HostEvent.mods share.
#define UI_MOD_CMD   1u
#define UI_MOD_SHIFT 2u
#define UI_MOD_OPT   4u
#define UI_MOD_CTRL  8u

// IconRun.kind values (libs/ui/gpu_abi.blood's ICON_*); bit 7 puts an icon on the overlay layer.
#define UI_ICON_SYMBOL     0u
#define UI_ICON_FILE       1u
#define UI_ICON_EMOJI      2u
#define UI_ICON_PREWARM    3u
#define UI_ICON_OVERLAY    0x80u
#define UI_ICON_MULTICOLOR 0x08u

// Generic haptic patterns (libs/ui/host_abi.blood's HAPTIC_*).
#define UI_HAPTIC_ALIGNMENT    0u
#define UI_HAPTIC_LEVEL_CHANGE 1u
#define UI_HAPTIC_GENERIC      2u

// An ImageInst.image with UI_IMAGE_EXTERNAL set samples external texture slot
// (image & ~UI_IMAGE_EXTERNAL), 1..UI_MAX_EXTERNAL, rather than an uploaded image.
#define UI_IMAGE_EXTERNAL 0x80000000u
#define UI_MAX_EXTERNAL   64u

// UiDisplayMetrics.flags bits (libs/ui/display.blood's DISPLAY_*).
#define UI_DISPLAY_HAS_NOTCH       1u
#define UI_DISPLAY_IS_PRIMARY      2u
#define UI_DISPLAY_TOP_LEFT_ORIGIN 4u

#ifndef UI_DISPLAY_METRICS_DEFINED
#define UI_DISPLAY_METRICS_DEFINED
// Cross-platform screen geometry & notch-safe insets matching libs/ui/display.blood's DisplayMetrics:
// 64 bytes, 16-aligned, zero implicit padding.
typedef struct UiDisplayMetrics {
    blood_f32x4 frame;
    blood_f32x4 visible;
    blood_f32x4 safe_insets;
    float aux_top_left_w;
    float aux_top_right_w;
    float scale;
    uint32_t flags;
} UiDisplayMetrics;
_Static_assert(sizeof(UiDisplayMetrics) == 64, "UiDisplayMetrics: size");
_Static_assert(_Alignof(UiDisplayMetrics) == 16, "UiDisplayMetrics: align");
_Static_assert(offsetof(UiDisplayMetrics, frame) == 0, "UiDisplayMetrics.frame: offset");
_Static_assert(offsetof(UiDisplayMetrics, visible) == 16, "UiDisplayMetrics.visible: offset");
_Static_assert(offsetof(UiDisplayMetrics, safe_insets) == 32, "UiDisplayMetrics.safe_insets: offset");
_Static_assert(offsetof(UiDisplayMetrics, aux_top_left_w) == 48, "UiDisplayMetrics.aux_top_left_w: offset");
_Static_assert(offsetof(UiDisplayMetrics, aux_top_right_w) == 52, "UiDisplayMetrics.aux_top_right_w: offset");
_Static_assert(offsetof(UiDisplayMetrics, scale) == 56, "UiDisplayMetrics.scale: offset");
_Static_assert(offsetof(UiDisplayMetrics, flags) == 60, "UiDisplayMetrics.flags: offset");
#endif

#ifndef UI_A11Y_NODE_DEFINED
#define UI_A11Y_NODE_DEFINED
// Cross-platform C ABI semantic node matching libs/ui/a11y.blood's A11yNode:
// 64 bytes, align 8, zero implicit padding.
typedef struct UiA11yNode {
    uint64_t id;
    uint64_t parent;
    float    x;
    float    y;
    float    w;
    float    h;
    uint32_t label_at;
    uint32_t label_len;
    uint32_t value_at;
    uint32_t value_len;
    uint32_t pos_in_set;
    uint32_t set_size;
    uint8_t  role;
    uint8_t  flags;
    uint16_t reserved;
    uint32_t pad;
} UiA11yNode;
_Static_assert(sizeof(UiA11yNode) == 64, "UiA11yNode: size");
_Static_assert(_Alignof(UiA11yNode) == 8, "UiA11yNode: align");
_Static_assert(offsetof(UiA11yNode, id) == 0, "UiA11yNode.id: offset");
_Static_assert(offsetof(UiA11yNode, parent) == 8, "UiA11yNode.parent: offset");
_Static_assert(offsetof(UiA11yNode, x) == 16, "UiA11yNode.x: offset");
_Static_assert(offsetof(UiA11yNode, y) == 20, "UiA11yNode.y: offset");
_Static_assert(offsetof(UiA11yNode, w) == 24, "UiA11yNode.w: offset");
_Static_assert(offsetof(UiA11yNode, h) == 28, "UiA11yNode.h: offset");
_Static_assert(offsetof(UiA11yNode, label_at) == 32, "UiA11yNode.label_at: offset");
_Static_assert(offsetof(UiA11yNode, label_len) == 36, "UiA11yNode.label_len: offset");
_Static_assert(offsetof(UiA11yNode, value_at) == 40, "UiA11yNode.value_at: offset");
_Static_assert(offsetof(UiA11yNode, value_len) == 44, "UiA11yNode.value_len: offset");
_Static_assert(offsetof(UiA11yNode, pos_in_set) == 48, "UiA11yNode.pos_in_set: offset");
_Static_assert(offsetof(UiA11yNode, set_size) == 52, "UiA11yNode.set_size: offset");
_Static_assert(offsetof(UiA11yNode, role) == 56, "UiA11yNode.role: offset");
_Static_assert(offsetof(UiA11yNode, flags) == 57, "UiA11yNode.flags: offset");
_Static_assert(offsetof(UiA11yNode, reserved) == 58, "UiA11yNode.reserved: offset");
_Static_assert(offsetof(UiA11yNode, pad) == 60, "UiA11yNode.pad: offset");
#endif

#ifndef UI_IME_CURSOR_DEFINED
#define UI_IME_CURSOR_DEFINED
// Committed IME cursor snapshot matching libs/ui/host_abi.blood's ImeCursor:
// 32 bytes, align 4, zero implicit padding.
typedef struct UiImeCursor {
    float    x;
    float    y;
    float    w;
    float    h;
    uint32_t sel_start;
    uint32_t sel_end;
    uint32_t active;
    uint32_t pad;
} UiImeCursor;
_Static_assert(sizeof(UiImeCursor) == 32, "UiImeCursor: size");
_Static_assert(_Alignof(UiImeCursor) == 4, "UiImeCursor: align");
_Static_assert(offsetof(UiImeCursor, x) == 0, "UiImeCursor.x: offset");
_Static_assert(offsetof(UiImeCursor, y) == 4, "UiImeCursor.y: offset");
_Static_assert(offsetof(UiImeCursor, w) == 8, "UiImeCursor.w: offset");
_Static_assert(offsetof(UiImeCursor, h) == 12, "UiImeCursor.h: offset");
_Static_assert(offsetof(UiImeCursor, sel_start) == 16, "UiImeCursor.sel_start: offset");
_Static_assert(offsetof(UiImeCursor, sel_end) == 20, "UiImeCursor.sel_end: offset");
_Static_assert(offsetof(UiImeCursor, active) == 24, "UiImeCursor.active: offset");
_Static_assert(offsetof(UiImeCursor, pad) == 28, "UiImeCursor.pad: offset");
#endif

// Capabilities.bits flags (libs/ui/host_abi.blood's CAP_*), returned by blood_ui_capabilities().
#ifndef UI_CAP_DEFINES
#define UI_CAP_DEFINES
#define UI_CAP_TRIS              (1uLL << 0)
#define UI_CAP_ICONS             (1uLL << 1)
#define UI_CAP_GLASS             (1uLL << 2)
#define UI_CAP_HAPTICS           (1uLL << 3)
#define UI_CAP_HOTKEYS           (1uLL << 4)
#define UI_CAP_EXTERNAL_TEX      (1uLL << 5)
#define UI_CAP_SHADER_RELOAD     (1uLL << 6)
#define UI_CAP_UI_SCALE          (1uLL << 7)
#define UI_CAP_PANEL_ORIGIN      (1uLL << 8)
#define UI_CAP_LAYER_OVERLAY     (1uLL << 9)
#define UI_CAP_SCREEN_SHARE_PRIV (1uLL << 10)
#define UI_CAP_DOCK_ICON         (1uLL << 11)
#define UI_CAP_HIDE_TO_APP       (1uLL << 12)
#define UI_CAP_A11Y              (1uLL << 13)
#define UI_CAP_IME               (1uLL << 14)
#endif

// Synchronous modal/live-resize callback invoked on the UI thread while blood_ui_poll_live
// is inside an OS modal tracking loop, or when draining EV_RESIZE on a custom headless shell.
// Returning non-zero marks the event handled synchronously; returning 0 leaves it in target_host's
// inbox. Re-entrant invocations while a callback is already active on the thread are suppressed.
typedef uint64_t (*UiLiveEventFn)(uint64_t target_host, const HostEvent *ev, uint64_t ctx);

// Unified cross-platform extern service WindowHost ABI (libs/ui/host_abi.blood): 48 host functions,
// plus the Blood callback blood_ui_live_relayout_cb (UiLiveEventFn) that hosts call back into.
// Core (26):
uint64_t blood_ui_capabilities(void);
uint64_t blood_ui_open(uint64_t w, uint64_t h, const uint8_t *title, uint64_t title_len, uint64_t kind);
uint64_t blood_ui_close(uint64_t host);
uint64_t blood_ui_set_visible(uint64_t host, uint64_t visible);
uint64_t blood_ui_set_window_level(uint64_t host, uint64_t level);
void     blood_ui_set_logical_size(uint64_t host, uint32_t w_pt, uint32_t h_pt);
uint64_t blood_ui_set_min_size(uint64_t host, float min_w_pt, float min_h_pt);
uint64_t blood_ui_toggle_fullscreen(uint64_t host);
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
uint64_t blood_ui_poll(uint64_t host, uint64_t wait_ms, HostEvent *ev_buf, uint64_t ev_cap);
uint64_t blood_ui_poll_live(
    uint64_t host, uint64_t wait_ms, HostEvent *ev_buf, uint64_t ev_cap,
    UiLiveEventFn on_live, uint64_t ctx
);
// clips is the frame's clip table (FrameBuffers.clips): StrokeInst.meta[0] and TriInst.meta[0]
// index it; the host appends its own text and icon clips after it.
uint64_t blood_ui_present_frame(
    uint64_t host, const QuadInst *quads, uint64_t quad_count, const TriInst *tris, uint64_t tri_count,
    const IconRun *icons, uint64_t icon_count, const TextRun *runs, uint64_t run_count,
    const uint8_t *text_bytes, uint64_t text_len, const StrokeInst *strokes, uint64_t stroke_count,
    const ImageInst *images, uint64_t image_count, const ClipRect *clips, uint64_t clip_count,
    uint64_t flags, uint64_t sidebar_w_milli
);
uint64_t blood_ui_font(uint64_t host, uint64_t face, const uint8_t *spec, uint64_t spec_len, uint64_t weight);
uint64_t blood_ui_field_offsets(uint64_t host, const uint8_t *text, uint64_t len, float size, uint64_t face, const uint64_t *bytes, uint64_t count, float *out, uint64_t cap);
uint64_t blood_ui_clipboard_read(uint64_t host, uint8_t *out, uint64_t cap);
uint64_t blood_ui_clipboard_write(uint64_t host, const uint8_t *text, uint64_t len);
float    blood_ui_measure_text(uint64_t host, const uint8_t *text, uint64_t text_len, float size_pt, uint64_t weight, const uint8_t *family, uint64_t family_len);
// out[0..4] = ascent, descent (positive), leading, cap height in points; returns slots written, 0 if none.
uint64_t blood_ui_font_metrics(uint64_t host, float size_pt, uint64_t face, float *out, uint64_t out_cap);
uint64_t blood_ui_image(uint64_t host, uint64_t image, const uint8_t *rgba, uint64_t rgba_len, uint64_t w, uint64_t h);
uint64_t blood_ui_image_release(uint64_t host, uint64_t image);
uint64_t blood_ui_screenshot(uint64_t host, const uint8_t *path, uint64_t path_len);
uint64_t blood_ui_read_pixels(uint64_t host, uint8_t *dst, uint64_t dst_cap);
uint64_t blood_ui_display_at_pointer(uint64_t host, UiDisplayMetrics *out, uint64_t out_cap);
uint64_t blood_ui_window_display(uint64_t host, UiDisplayMetrics *out, uint64_t out_cap);
uint64_t blood_ui_set_ui_scale(uint64_t host, uint64_t scale_milli);
float    blood_ui_ui_scale(uint64_t host);
// Capability-gated (22; return 0 cleanly when their UI_CAP_* bit is unset):
uint64_t blood_ui_register_hotkey(uint64_t host, uint64_t id, uint64_t key_code, uint64_t mods);
uint64_t blood_ui_unregister_hotkey(uint64_t host, uint64_t id);
uint64_t blood_ui_set_glass(uint64_t host, const GlassKnobs *knobs, uint64_t count);
uint64_t blood_ui_upload_external_pixels(uint64_t host, uint64_t slot, const uint8_t *pixels, uint64_t pixels_len, uint64_t w, uint64_t h, uint64_t row_bytes, uint64_t order);
uint64_t blood_ui_clear_external_texture(uint64_t host, uint64_t slot);
// Pending token or zero if complete. Passing zero selects the most recent submission.
uint64_t blood_ui_gpu_fence(uint64_t host, uint64_t token);
uint64_t blood_ui_evict_icon(uint64_t host, const uint8_t *key, uint64_t key_len);
uint64_t blood_ui_haptic(uint64_t host, uint64_t kind);
uint64_t blood_ui_set_screen_share_private(uint64_t host, uint64_t hidden);
uint64_t blood_ui_set_dock_icon_visible(uint64_t host, uint64_t visible);
uint64_t blood_ui_panel_has_key_focus(uint64_t host);
uint64_t blood_ui_panel_origin(uint64_t host, float *xy_out, uint64_t xy_cap);
uint64_t blood_ui_set_panel_origin(uint64_t host, float x, float y);
uint64_t blood_ui_hide_to_app(uint64_t host, int32_t target_pid);
int32_t  blood_ui_launch_prev_pid(uint64_t host);
uint64_t blood_ui_reload_shaders(uint64_t host, const uint8_t *msl_src, uint64_t msl_len);
uint64_t blood_ui_shader_reload_status(uint64_t host, uint8_t *msg_out, uint64_t msg_cap);
uint64_t blood_ui_a11y_update(
    uint64_t host,
    const UiA11yNode *nodes, uint64_t node_count,
    const uint64_t *removed, uint64_t removed_count,
    const uint8_t *text_bytes, uint64_t text_len,
    uint64_t focus_id, uint64_t has_focus
);
uint64_t blood_ui_a11y_announce(uint64_t host, const uint8_t *text, uint64_t text_len, uint64_t polite);
uint64_t blood_ui_set_ime_cursor(uint64_t host, const UiImeCursor *cursor, uint64_t count);
uint64_t blood_ui_ime_preedit(uint64_t host, uint8_t *out, uint64_t out_cap);
uint64_t blood_ui_ime_commit(uint64_t host, uint8_t *out, uint64_t out_cap);

#ifdef __cplusplus
}
#endif
