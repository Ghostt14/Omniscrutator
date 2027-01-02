// C ABI between Blood (libs/switchblade_host/host.blood's DesktopHost) and Switchblade's macOS desktop modules.
// Zero symbol overlap with libs/ui/mac/ui_abi.h (blood_mac_*).
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct SwitchbladeGlassKnobs {
    float    native_style;
    float    glass_opacity;
    float    backdrop_frost;
    float    native_tint;
    float    shadow_opacity;
    float    fill_alpha;
    float    rim_alpha;
    float    edge_glow;
    float    edge_band_px;
    float    rim_focus;
    float    inner_wash;
    float    pill_fill;
    float    pill_rim;
    uint32_t preset_id;
    uint32_t fill_rgb;
    uint32_t rim_rgb;
} SwitchbladeGlassKnobs;

_Static_assert(sizeof(SwitchbladeGlassKnobs) == 64, "SwitchbladeGlassKnobs: size");
_Static_assert(_Alignof(SwitchbladeGlassKnobs) == 4, "SwitchbladeGlassKnobs: align");
_Static_assert(offsetof(SwitchbladeGlassKnobs, preset_id) == 52, "SwitchbladeGlassKnobs.preset_id: offset");
_Static_assert(offsetof(SwitchbladeGlassKnobs, rim_rgb) == 60, "SwitchbladeGlassKnobs.rim_rgb: offset");


typedef struct ConfettiParticle {
    float x0;
    float y0;
    float vx;
    float vy;
    float radius_pt;
    float span_s;
    float shape;
    float amp;
    float film;
    float delay_s;
    float life_s;
    uint32_t kind_seed;
} ConfettiParticle;
_Static_assert(sizeof(ConfettiParticle) == 48, "ConfettiParticle: size");
_Static_assert(_Alignof(ConfettiParticle) == 4, "ConfettiParticle: align");
_Static_assert(offsetof(ConfettiParticle, x0) == 0, "ConfettiParticle.x0: offset");
_Static_assert(offsetof(ConfettiParticle, y0) == 4, "ConfettiParticle.y0: offset");
_Static_assert(offsetof(ConfettiParticle, vx) == 8, "ConfettiParticle.vx: offset");
_Static_assert(offsetof(ConfettiParticle, vy) == 12, "ConfettiParticle.vy: offset");
_Static_assert(offsetof(ConfettiParticle, radius_pt) == 16, "ConfettiParticle.radius_pt: offset");
_Static_assert(offsetof(ConfettiParticle, span_s) == 20, "ConfettiParticle.span_s: offset");
_Static_assert(offsetof(ConfettiParticle, shape) == 24, "ConfettiParticle.shape: offset");
_Static_assert(offsetof(ConfettiParticle, amp) == 28, "ConfettiParticle.amp: offset");
_Static_assert(offsetof(ConfettiParticle, film) == 32, "ConfettiParticle.film: offset");
_Static_assert(offsetof(ConfettiParticle, delay_s) == 36, "ConfettiParticle.delay_s: offset");
_Static_assert(offsetof(ConfettiParticle, life_s) == 40, "ConfettiParticle.life_s: offset");
_Static_assert(offsetof(ConfettiParticle, kind_seed) == 44, "ConfettiParticle.kind_seed: offset");

typedef struct ConfettiUniforms {
    float viewport_w;
    float viewport_h;
    float elapsed_s;
    float gravity;
    float drag;
    float total_s;
    float scale;
    float spec_strength;
    float bg_r;
    float bg_g;
    float bg_b;
    uint32_t flags;
    float rest_r;
    float rest_g;
    float rest_b;
    float field_du;
    float peak_r;
    float peak_g;
    float peak_b;
    float field_dv;
} ConfettiUniforms;
_Static_assert(sizeof(ConfettiUniforms) == 80, "ConfettiUniforms: size");
_Static_assert(_Alignof(ConfettiUniforms) == 4, "ConfettiUniforms: align");
_Static_assert(offsetof(ConfettiUniforms, viewport_w) == 0, "ConfettiUniforms.viewport_w: offset");
_Static_assert(offsetof(ConfettiUniforms, viewport_h) == 4, "ConfettiUniforms.viewport_h: offset");
_Static_assert(offsetof(ConfettiUniforms, elapsed_s) == 8, "ConfettiUniforms.elapsed_s: offset");
_Static_assert(offsetof(ConfettiUniforms, gravity) == 12, "ConfettiUniforms.gravity: offset");
_Static_assert(offsetof(ConfettiUniforms, drag) == 16, "ConfettiUniforms.drag: offset");
_Static_assert(offsetof(ConfettiUniforms, total_s) == 20, "ConfettiUniforms.total_s: offset");
_Static_assert(offsetof(ConfettiUniforms, scale) == 24, "ConfettiUniforms.scale: offset");
_Static_assert(offsetof(ConfettiUniforms, spec_strength) == 28, "ConfettiUniforms.spec_strength: offset");
_Static_assert(offsetof(ConfettiUniforms, bg_r) == 32, "ConfettiUniforms.bg_r: offset");
_Static_assert(offsetof(ConfettiUniforms, bg_g) == 36, "ConfettiUniforms.bg_g: offset");
_Static_assert(offsetof(ConfettiUniforms, bg_b) == 40, "ConfettiUniforms.bg_b: offset");
_Static_assert(offsetof(ConfettiUniforms, flags) == 44, "ConfettiUniforms.flags: offset");
_Static_assert(offsetof(ConfettiUniforms, rest_r) == 48, "ConfettiUniforms.rest_r: offset");
_Static_assert(offsetof(ConfettiUniforms, rest_g) == 52, "ConfettiUniforms.rest_g: offset");
_Static_assert(offsetof(ConfettiUniforms, rest_b) == 56, "ConfettiUniforms.rest_b: offset");
_Static_assert(offsetof(ConfettiUniforms, field_du) == 60, "ConfettiUniforms.field_du: offset");
_Static_assert(offsetof(ConfettiUniforms, peak_r) == 64, "ConfettiUniforms.peak_r: offset");
_Static_assert(offsetof(ConfettiUniforms, peak_g) == 68, "ConfettiUniforms.peak_g: offset");
_Static_assert(offsetof(ConfettiUniforms, peak_b) == 72, "ConfettiUniforms.peak_b: offset");
_Static_assert(offsetof(ConfettiUniforms, field_dv) == 76, "ConfettiUniforms.field_dv: offset");

// HostEvent.kind values matching libs/ui/shell_core.blood (EV_MENU = 9, EV_QUIT = 10!).
#define SWITCHBLADE_EV_TICK    1u
#define SWITCHBLADE_EV_RESIZE  2u
#define SWITCHBLADE_EV_MOVE    3u
#define SWITCHBLADE_EV_DOWN    4u
#define SWITCHBLADE_EV_UP      5u
#define SWITCHBLADE_EV_SCROLL  6u
#define SWITCHBLADE_EV_KEY     7u
#define SWITCHBLADE_EV_TEXT    8u
#define SWITCHBLADE_EV_MENU    9u
#define SWITCHBLADE_EV_QUIT    10u
#define SWITCHBLADE_EV_HOTKEY  11u
#define SWITCHBLADE_EV_BLUR    12u
#define SWITCHBLADE_EV_FOCUS   13u
#define SWITCHBLADE_EV_MODS    14u

// HostEvent.a codes on a Menu event (SWITCHBLADE_EV_MENU == 9u).
#define SWITCHBLADE_MENU_GLASS_CHANGED      100
#define SWITCHBLADE_MENU_GLASS_SAVE         101
#define SWITCHBLADE_MENU_GLASS_COPY         102
#define SWITCHBLADE_MENU_GLASS_PRESET       103
#define SWITCHBLADE_MENU_KNOBS_CLOSED       104
#define SWITCHBLADE_MENU_STATUS_OPEN        105
#define SWITCHBLADE_MENU_STATUS_SETTINGS    106
#define SWITCHBLADE_MENU_TOGGLE_MENUBAR     107
#define SWITCHBLADE_MENU_STATUS_JOIN_MEETING 108
#define SWITCHBLADE_MENU_STATUS_KEEP_AWAKE_OFF 109
#define SWITCHBLADE_MENU_STATUS_OPEN_SCHEDULE 110
#define SWITCHBLADE_MENU_STATUS_DISMISS_MEETING 111
#define SWITCHBLADE_MENU_GLASS_NEW          112
#define SWITCHBLADE_MENU_GLASS_RENAME       113
#define SWITCHBLADE_MENU_GLASS_DELETE       114
#define SWITCHBLADE_MENU_COLOR_PICKED       200
#define SWITCHBLADE_MENU_COLOR_CANCELLED    201
#define SWITCHBLADE_MENU_SCHEDULE_READY     302
#define SWITCHBLADE_MENU_CLIP_OCR_READY     303
#define SWITCHBLADE_MENU_SCREEN_OCR_READY   304
#define SWITCHBLADE_MENU_SCRIPT_DONE        305
#define SWITCHBLADE_MENU_UPDATE_READY       306
#define SWITCHBLADE_MENU_CONTROL_REQ        307
#define SWITCHBLADE_MENU_DICT_READY         309
#define SWITCHBLADE_MENU_TABS_READY         310
#define SWITCHBLADE_MENU_MEDIA_READY        311
#define SWITCHBLADE_MENU_APPS_READY         312
#define SWITCHBLADE_MENU_FILES_CHANGED      313
#define SWITCHBLADE_MENU_WINDOWS_READY      315
#define SWITCHBLADE_MENU_CMD_TAB_NEXT       316
#define SWITCHBLADE_MENU_CMD_TAB_PREV       317
#define SWITCHBLADE_MENU_CMD_TAB_APP        318
#define SWITCHBLADE_MENU_CMD_TAB_APP_PREV   319
#define SWITCHBLADE_MENU_CMD_TAB_COMMIT     320
#define SWITCHBLADE_MENU_CMD_TAB_CANCEL     321
#define SWITCHBLADE_MENU_UNINSTALL_SCAN_READY 322
#define SWITCHBLADE_MENU_UNINSTALL_DONE     323
#define SWITCHBLADE_MENU_FOCUS_CHECK        324
#define SWITCHBLADE_MENU_BLUETOOTH_READY    325
#define SWITCHBLADE_MENU_MENU_ITEMS_READY   326
#define SWITCHBLADE_MENU_SCHEDULE_CREATE_DONE 327
#define SWITCHBLADE_MENU_CONTACTS_READY     329
#define SWITCHBLADE_MENU_RUNNING_APPS_CHANGED 331
#define SWITCHBLADE_MENU_SYSTEM_WAKE        332
#define SWITCHBLADE_MENU_STORAGE_READY     333
// The system switched between Dark and Light Mode: b is 1 for Dark, 0 for Light.
#define SWITCHBLADE_MENU_APPEARANCE_CHANGED 334
#define SWITCHBLADE_MENU_AUDIO_READY        335
// Async hotkey bind result (e.g. Wayland GlobalShortcuts portal): b is 1/0 for summon (id 1), or +id/-id for id >= 2.
#define SWITCHBLADE_MENU_HOTKEY_STATUS      336
// Async Eject All Disks finished with failures: b is the count of disks that could not be ejected.
#define SWITCHBLADE_MENU_EJECT_FAILED       337
#define SWITCHBLADE_MENU_CONTEXT_READY      401
#define SWITCHBLADE_MENU_EMOJI_SEMANTIC_READY 411
// A scheduled paste returns a ticket (>1). Event b is +ticket for dispatch or -ticket for cancellation.
#define SWITCHBLADE_MENU_PASTE_DISPATCHED 412
// A negative ticket here means a prefix was sent before the inline paste stopped.
#define SWITCHBLADE_MENU_PASTE_PARTIAL 413
#define SWITCHBLADE_MENU_HTTP_READY 414
// One or more file URLs were dropped onto the panel; drain via switchblade_mac_drop_read.
#define SWITCHBLADE_MENU_FILES_DROPPED 415
// Async Ask AI screen capture finished; read via switchblade_mac_screen_capture_read.
#define SWITCHBLADE_MENU_SCREEN_CAPTURE_READY 416
// Async offline Apple Translation finished; read via switchblade_mac_translate_read.
#define SWITCHBLADE_MENU_TRANSLATE_READY 417
// Floating timer pill button clicks (macOS): b carries the displayed u32 timer_id.
#define SWITCHBLADE_MENU_FLOATING_TIMER_TOGGLE  418
#define SWITCHBLADE_MENU_FLOATING_TIMER_DISMISS 419
// Floating timer pill state codes for switchblade_mac_set_floating_timer.
#define SWITCHBLADE_FLOAT_TIMER_HIDDEN  0
#define SWITCHBLADE_FLOAT_TIMER_RUNNING 1
#define SWITCHBLADE_FLOAT_TIMER_PAUSED  2
#define SWITCHBLADE_FLOAT_TIMER_DONE    3

// HostEvent.a codes on a Tick event (SWITCHBLADE_EV_TICK == 1u).
#define SWITCHBLADE_TICK_CAMERA_FRAME 2
#define SWITCHBLADE_TICK_ANIMATION    3
#define SWITCHBLADE_TICK_AX_CHANGED   4
#define SWITCHBLADE_TICK_CLIPBOARD    5

// External texture slot in libs/ui: slot 1 for Camera Mirror.
#define SWITCHBLADE_CAMERA_EXTERNAL_SLOT  1u

// Thumbnail / favicon / preview kinds for switchblade_mac_resolve_thumb.
#define SWITCHBLADE_THUMB_MINI    1u
#define SWITCHBLADE_THUMB_FAVICON 2u
#define SWITCHBLADE_THUMB_CARD    3u
#define SWITCHBLADE_THUMB_PREVIEW 4u
#define SWITCHBLADE_THUMB_CONTACT 5u
// Flag bit OR'd into kind: probe without decoding, queuing, or marking failed.
// Returns the cached packed handle on a fresh hit, (1uLL << 63) (slot 0) when an
// in-flight or pending-upload decode already retains a staged blob, or 0 on a miss.
#define SWITCHBLADE_THUMB_PEEK    256u

// Application lifecycle operations for switchblade_mac_app_lifecycle.
#define SWITCHBLADE_APP_OP_QUIT       1u
#define SWITCHBLADE_APP_OP_FORCE_QUIT 2u
#define SWITCHBLADE_APP_OP_RESTART    3u
#define SWITCHBLADE_APP_OP_HIDE       4u
#define SWITCHBLADE_APP_OP_UNHIDE     5u
// Tracked quit: -1 refused, 0 failed, 1 pending, 2 exited, 3 already stopped.
#define SWITCHBLADE_APP_OP_TRACK_QUIT 6u
#define SWITCHBLADE_APP_OP_TRACK_FORCE_QUIT 7u
#define SWITCHBLADE_APP_OP_QUIT_STATUS 8u
// Hide the target app only when it is frontmost with an on-screen window (1 = hide sent, 0 = otherwise).
#define SWITCHBLADE_APP_OP_HIDE_IF_FRONTMOST 9u

// Window switcher operations for switchblade_mac_windows_action.
#define SWITCHBLADE_WIN_OP_FOCUS      1u
#define SWITCHBLADE_WIN_OP_CLOSE      2u
#define SWITCHBLADE_WIN_OP_MINIMIZE   3u
#define SWITCHBLADE_WIN_OP_QUIT       4u

// Host-side system command operations for switchblade_mac_system_command.
#define SWITCHBLADE_SYS_OP_KEEP_AWAKE_STATUS     1u
#define SWITCHBLADE_SYS_OP_KEEP_AWAKE_TOGGLE     2u
#define SWITCHBLADE_SYS_OP_HIDDEN_FILES_STATUS   3u
#define SWITCHBLADE_SYS_OP_HIDDEN_FILES_TOGGLE   4u
#define SWITCHBLADE_SYS_OP_MIC_MUTE_TOGGLE       5u
#define SWITCHBLADE_SYS_OP_EJECT_ALL_DISKS       6u
#define SWITCHBLADE_SYS_OP_DISMISS_NOTIFICATIONS 7u
#define SWITCHBLADE_SYS_OP_LOCK_SCREEN           8u
#define SWITCHBLADE_SYS_OP_LOGIN_ITEM_STATUS     18u
#define SWITCHBLADE_SYS_OP_LOGIN_ITEM_ENABLE     19u
#define SWITCHBLADE_SYS_OP_LOGIN_ITEM_DISABLE    20u

// Bluetooth device operations for switchblade_mac_bluetooth_action.
#define SWITCHBLADE_BT_OP_CONNECT      1u
#define SWITCHBLADE_BT_OP_DISCONNECT   2u

// OS secret store operations for switchblade_mac_secret_op.
#define SWITCHBLADE_SECRET_OP_GET      1u
#define SWITCHBLADE_SECRET_OP_SET      2u

// In-memory encrypted clipboard image cache operations for switchblade_mac_clip_blob_op.
#define SWITCHBLADE_BLOB_OP_SET_CAPTURE    1u
#define SWITCHBLADE_BLOB_OP_PUT            2u
#define SWITCHBLADE_BLOB_OP_GET            3u
#define SWITCHBLADE_BLOB_OP_REMOVE         4u
#define SWITCHBLADE_BLOB_OP_CLEAR          5u
#define SWITCHBLADE_BLOB_OP_PUT_PERSISTED  6u
#define SWITCHBLADE_BLOB_OP_GET_SEQ        7u
#define SWITCHBLADE_BLOB_OP_MARK_PERSISTED 8u
#define SWITCHBLADE_BLOB_OP_TRIM_PERSISTED 9u

// Config bits for switchblade_mac_set_cmd_tab_switcher; 0 disables.
#define SWITCHBLADE_CMD_TAB_ON            1u
#define SWITCHBLADE_CMD_TAB_GRAVE         2u

// Hyperkey config bits for switchblade_mac_hyperkey_set; bits 2-3 are quick press (SkQuick), bits 4-7 are key index.
#define SWITCHBLADE_HYPERKEY_ON           1u
#define SWITCHBLADE_HYPERKEY_SHIFT        2u
#define SWITCHBLADE_HYPERKEY_QUICK_ESCAPE 4u
#define SWITCHBLADE_HYPERKEY_QUICK_CAPS   8u
#define SWITCHBLADE_HYPERKEY_QUICK_SUMMON 12u
// What switchblade_mac_hyperkey_set reports; 0 is off.
#define SWITCHBLADE_HYPERKEY_ACTIVE       1u
#define SWITCHBLADE_HYPERKEY_NEEDS_AX     2u
#define SWITCHBLADE_HYPERKEY_FAILED       3u
#define SWITCHBLADE_HYPERKEY_NEEDS_INPUT  4u
#define SWITCHBLADE_HYPERKEY_POLL         256u
#define SWITCHBLADE_HYPERKEY_PENDING      5u
#define SWITCHBLADE_HYPERKEY_READY        6u
#define SWITCHBLADE_HYPERKEY_NO_KEYBOARD  7u

// Flags bitmask for the shared HTTP transport (switchblade_mac_http_send).
#define SWITCHBLADE_HTTP_NO_REDIRECT    1u
#define SWITCHBLADE_HTTP_STREAM         2u
#define SWITCHBLADE_HTTP_STOP_HEAD      4u
#define SWITCHBLADE_HTTP_PUBLIC_ONLY    8u
#define SWITCHBLADE_HTTP_RETAIN_METRICS 16u

#ifdef __cplusplus
extern "C" {
#endif

// Panel lifecycle, Knobs HUD, blur guards, drag, headless CLI, active text measurement.
uint64_t switchblade_mac_attach_panel(uint64_t host, uint64_t corner_radius_q4, uint64_t start_hidden);
uint64_t switchblade_mac_on_set_visible(uint64_t host, uint64_t visible);
uint64_t switchblade_mac_set_panel_height(uint64_t host, uint64_t h_pt, uint64_t sync_tx);
uint64_t switchblade_mac_set_panel_resizable(uint64_t host, uint64_t enabled);
uint64_t switchblade_mac_detach_panel(uint64_t host);
uint64_t switchblade_mac_should_suppress_blur(uint64_t host);
// Orders a shown panel front and key again without activating the app; 1 when it is the key window after.
uint64_t switchblade_mac_reassert_panel_key(uint64_t host);
uint64_t switchblade_mac_start_drag(uint64_t host);
uint64_t switchblade_mac_start_file_drag(uint64_t host, const uint8_t *path, uint64_t path_len);
uint64_t switchblade_mac_reset_panel_position(uint64_t host);
uint64_t switchblade_mac_headless_step(uint64_t host);
uint64_t switchblade_mac_sync_frame(uint64_t host);
uint64_t switchblade_mac_present_diag(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_set_glass_knobs(uint64_t host, const SwitchbladeGlassKnobs *knobs, uint64_t count);
uint64_t switchblade_mac_read_glass_knobs(uint64_t host, SwitchbladeGlassKnobs *knobs, uint64_t cap);
uint64_t switchblade_mac_set_glass_presets(uint64_t host, const uint8_t *tsv, uint64_t tsv_len);
uint64_t switchblade_mac_read_glass_preset_name(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_toggle_knobs(uint64_t host, uint64_t mode);
uint64_t switchblade_mac_set_menu_bar_visible(uint64_t host, uint64_t visible);
uint64_t switchblade_mac_set_menu_bar_title(uint64_t host, const uint8_t *title, uint64_t title_len);
uint64_t switchblade_mac_set_menu_bar_meeting(uint64_t host, const uint8_t *line, uint64_t line_len);
uint64_t switchblade_mac_set_floating_timer(uint64_t host, uint64_t timer_id, uint64_t state, const uint8_t *clock, uint64_t clock_len);
uint64_t switchblade_mac_set_app_icon(const uint8_t *slug, uint64_t len);
uint64_t switchblade_mac_app_icon_path(const uint8_t *slug, uint64_t slug_len, uint8_t *out, uint64_t out_cap);
float    switchblade_mac_measure_text_active(const uint8_t *text, uint64_t text_len, float size_pt, uint64_t weight);
uint64_t switchblade_mac_should_reduce_motion(void);

// Thumbnail, favicon & clipboard preview image slots (1..240 in libs/ui via blood_ui_image; 241..256 are reserved for animated GIFs).
uint64_t switchblade_mac_resolve_thumb(uint64_t host, uint64_t kind, const uint8_t *spec, uint64_t spec_len, uint64_t w_pt_milli, uint64_t h_pt_milli, uint64_t radius_milli);
uint64_t switchblade_mac_evict_thumb(uint64_t host, const uint8_t *path, uint64_t path_len);

// Clipboard & Pasteboard.
uint64_t switchblade_mac_read_clipboard(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_read_clipboard_for_paste(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_write_clipboard(uint64_t host, const uint8_t *text, uint64_t text_len);
uint64_t switchblade_mac_clipboard_set_secret(const uint8_t *text, uint64_t text_len);
uint64_t switchblade_mac_clipboard_sync(uint64_t host);
uint64_t switchblade_mac_clipboard_watch(uint64_t host, uint64_t enabled);
uint64_t switchblade_mac_clipboard_poll(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_clipboard_poll_image(uint64_t host, const uint8_t *dir, uint64_t dir_len, uint8_t *out_buf, uint64_t out_cap);
uint64_t switchblade_mac_read_clipboard_image(uint64_t host, const uint8_t *dir, uint64_t dir_len, uint8_t *out_buf, uint64_t out_cap);
uint64_t switchblade_mac_drop_read(uint64_t host, uint8_t *out_buf, uint64_t out_cap);
uint64_t switchblade_mac_clipboard_source(uint64_t host, uint8_t *out_buf, uint64_t out_cap);
uint64_t switchblade_mac_write_clipboard_image(uint64_t host, const uint8_t *path, uint64_t path_len);
uint64_t switchblade_mac_write_clipboard_file(uint64_t host, const uint8_t *path, uint64_t path_len);
uint64_t switchblade_mac_clipboard_read_rich(uint64_t host, uint64_t fmt, uint8_t *out_buf, uint64_t out_cap);
uint64_t switchblade_mac_write_clipboard_rich(uint64_t host, const uint8_t *text, uint64_t text_len, const uint8_t *rtf, uint64_t rtf_len, const uint8_t *html, uint64_t html_len);
uint64_t switchblade_mac_ax_paste_back_rich(uint64_t host, const uint8_t *text, uint64_t text_len, const uint8_t *rtf, uint64_t rtf_len, const uint8_t *html, uint64_t html_len);

// Vision OCR & Screen OCR.
uint64_t switchblade_mac_ocr_image(uint64_t host, const uint8_t *path, uint64_t path_len);
uint64_t switchblade_mac_ocr_worker(const uint8_t *path, uint64_t path_len, uint64_t join_newline);
uint64_t switchblade_mac_ocr_drain(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_screen_ocr(uint64_t host);
uint64_t switchblade_mac_screen_ocr_read(uint64_t host, uint8_t *buf, uint64_t cap);
// Async screen capture to a private 0600 PNG in dir (mode: 0 = region, 1 = active window).
uint64_t switchblade_mac_screen_capture(uint64_t host, uint64_t mode, const uint8_t *dir, uint64_t dir_len);
uint64_t switchblade_mac_screen_capture_read(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_screenshots_search(uint64_t host, uint64_t seq, const uint8_t *query, uint64_t query_len);
uint64_t switchblade_mac_screenshots_read(uint64_t host, uint8_t *buf, uint64_t cap);

// Dictionary + Thesaurus + Etymology.
uint64_t switchblade_mac_dict_lookup(const uint8_t *query, uint64_t query_len, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_dict_request(uint64_t host, const uint8_t *query, uint64_t query_len);
uint64_t switchblade_mac_dict_read(uint64_t host, uint8_t *buf, uint64_t cap);

// Offline on-device translation (macOS 26+ Translation.framework; 0/no-op elsewhere).
// Passing seq == 0 cancels any in-flight request and clears the unread reply slot.
uint64_t switchblade_mac_translate_available(void);
uint64_t switchblade_mac_translate_request(uint64_t host, uint64_t seq, const uint8_t *src, uint64_t src_len, const uint8_t *dst, uint64_t dst_len, const uint8_t *text, uint64_t text_len);
uint64_t switchblade_mac_translate_read(uint64_t host, uint8_t *buf, uint64_t cap);

// Notifications.
uint64_t switchblade_mac_notify_ask(uint64_t host);
uint64_t switchblade_mac_notify(uint64_t host, const uint8_t *title, uint64_t title_len, const uint8_t *body, uint64_t body_len);
uint64_t switchblade_mac_notify_meetings_sync(uint64_t host, const uint8_t *tsv, uint64_t tsv_len);

// Browser tabs.
uint64_t switchblade_mac_tabs_request(uint64_t host);
uint64_t switchblade_mac_tabs_read(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_tab_focus(uint64_t host, const uint8_t *bundle, uint64_t bundle_len, uint64_t win_idx, uint64_t tab_idx);
uint64_t switchblade_mac_tab_close(uint64_t host, const uint8_t *bundle, uint64_t bundle_len, uint64_t win_idx, uint64_t tab_idx);
uint64_t switchblade_mac_firefox_bookmarks_read(const uint8_t *db_path, uint64_t db_path_len, uint8_t *buf, uint64_t cap);

// Media transport & Now Playing.
uint64_t switchblade_mac_media_request(uint64_t host, const uint8_t *art_dir, uint64_t art_dir_len);
uint64_t switchblade_mac_media_read(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_media_command(uint64_t host, uint64_t cmd);

// Filesystem, timezone, Quick Look, color picker.
uint64_t switchblade_mac_write_private_file(const uint8_t *path, uint64_t path_len, const uint8_t *data, uint64_t data_len);
uint64_t switchblade_mac_unlink_file(const uint8_t *path, uint64_t path_len);
int64_t  switchblade_mac_secret_op(uint64_t op, const uint8_t *service, uint64_t service_len, const uint8_t *account, uint64_t account_len, const uint8_t *val, uint64_t val_len, uint8_t *out, uint64_t out_cap);
int64_t  switchblade_mac_clip_blob_op(uint64_t op, const uint8_t *path, uint64_t path_len, const uint8_t *data, uint64_t data_len, uint8_t *out, uint64_t out_cap);
int64_t  switchblade_mac_tz_offset_s(void);
uint64_t switchblade_mac_quicklook(uint64_t host, const uint8_t *path, uint64_t path_len);
uint64_t switchblade_mac_pick_color(uint64_t host);
int64_t  switchblade_mac_pick_import(uint64_t host, uint8_t *buf, uint64_t cap);

// Script commands & Tier 0 extensions.
uint64_t switchblade_mac_scan_scripts(const uint8_t *dir, uint64_t dir_len, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_run_script(uint64_t host, const uint8_t *path, uint64_t path_len, uint64_t mode_code, const uint8_t *arg, uint64_t arg_len, const uint8_t *stdin_text, uint64_t stdin_len, const uint8_t *cwd, uint64_t cwd_len, const uint8_t *sel, uint64_t sel_len);
uint64_t switchblade_mac_script_read(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_ext_read_manifest(const uint8_t *path, uint64_t path_len, uint8_t *out, uint64_t out_cap);
uint64_t switchblade_mac_ext_verify_app_bundle(const uint8_t *app_path, uint64_t app_len);
uint64_t switchblade_mac_ext_check_exec(const uint8_t *bin, uint64_t bin_len, const uint8_t *app_path, uint64_t app_len, uint8_t *resolved_out, uint64_t out_cap);
uint64_t switchblade_mac_ext_run_argv(uint64_t host, const uint8_t *tag, uint64_t tag_len, const uint8_t *argv_nul, uint64_t argv_len, uint64_t mode_code, const uint8_t *stdin_text, uint64_t stdin_len, const uint8_t *cwd, uint64_t cwd_len, const uint8_t *sel, uint64_t sel_len, const uint8_t *app_path, uint64_t app_len);

// Automatic updates.
uint64_t switchblade_mac_update_env(uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_update_fetch(uint64_t host, const uint8_t *url, uint64_t url_len, const uint8_t *ua, uint64_t ua_len, const uint8_t *etag, uint64_t etag_len);
uint64_t switchblade_mac_update_stage(uint64_t host, const uint8_t *url, uint64_t url_len, const uint8_t *ua, uint64_t ua_len, const uint8_t *sha, uint64_t sha_len, uint64_t expected_size, const uint8_t *ver, uint64_t ver_len, const uint8_t *work_root, uint64_t root_len);
uint64_t switchblade_mac_update_install(uint64_t host, const uint8_t *staged_app, uint64_t app_len, const uint8_t *staged_dir, uint64_t dir_len, const uint8_t *dest_app, uint64_t dest_len, const uint8_t *ver, uint64_t ver_len, const uint8_t *sha, uint64_t sha_len);
uint64_t switchblade_mac_update_remove_dir(const uint8_t *path, uint64_t path_len);
uint64_t switchblade_mac_update_drain(uint64_t host, uint8_t *buf, uint64_t cap);

// Active browser tab + Unix socket control API + stdin.
uint64_t switchblade_mac_read_active_browser_tab(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_ctl_start(uint64_t host, const uint8_t *path, uint64_t path_len);
uint64_t switchblade_mac_ctl_take(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_ctl_reply(uint64_t host, uint64_t req_id, const uint8_t *resp, uint64_t resp_len);
uint64_t switchblade_mac_ctl_stop(uint64_t host);
uint64_t switchblade_mac_ctl_call(const uint8_t *path, uint64_t path_len, const uint8_t *req, uint64_t req_len, uint8_t *out, uint64_t out_cap);
uint64_t switchblade_mac_stdin_readline(uint8_t *buf, uint64_t cap);

// CoreAudio.
uint64_t switchblade_mac_audio_read(uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_audio_read_passive(uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_audio_set_default(uint64_t device_id, uint64_t is_input);
uint64_t switchblade_mac_audio_set_volume(uint64_t pct_0_100);
uint64_t switchblade_mac_audio_set_mute(uint64_t muted);

// Processes, apps, watchers, URLs.
uint64_t switchblade_mac_list_processes(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_sysmon_read(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_kill_process(uint64_t host, uint64_t pid, uint64_t force);
uint64_t switchblade_mac_scan_apps(const uint8_t *cache_path, uint64_t cache_len, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_running_apps(uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_watch_start(uint64_t host, const uint8_t *home, uint64_t home_len, const uint8_t *custom_root, uint64_t root_len, const uint8_t *cache_path, uint64_t cache_len);
uint64_t switchblade_mac_watch_stop(uint64_t host);
uint64_t switchblade_mac_apps_request_rescan(uint64_t host, uint64_t discard_cache);
uint64_t switchblade_mac_watch_drain_apps(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_watch_drain_files(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_open_app_url(const uint8_t *path, uint64_t path_len);
uint64_t switchblade_mac_apps_for_file(const uint8_t *path, uint64_t path_len, uint8_t *out, uint64_t out_cap);
uint64_t switchblade_mac_open_file_with(const uint8_t *file_path, uint64_t file_len, const uint8_t *app_path, uint64_t app_len);
int64_t  switchblade_mac_app_lifecycle(const uint8_t *path_or_bid, uint64_t len, uint64_t op);
uint64_t switchblade_mac_system_command(uint64_t op);
uint64_t switchblade_mac_open_url(const uint8_t *url, uint64_t url_len);

// Weather locale, shared async HTTP, schedule, TCC permissions.
uint64_t switchblade_mac_weather_locale(uint8_t *buf, uint64_t cap);
// Shared async HTTP client and async 0600 image-to-PNG transcoder (posts SWITCHBLADE_MENU_HTTP_READY).
// Image completion posts 'R' status 200 (empty meta/body) on success or 'E' with body "image_decode" on failure.
uint64_t switchblade_mac_http_send(uint64_t host, uint64_t req_id, const uint8_t *spec, uint64_t spec_len, const uint8_t *body, uint64_t body_len);
uint64_t switchblade_mac_http_cancel(uint64_t host, uint64_t req_id);
uint64_t switchblade_mac_http_drain(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_image_to_png(uint64_t host, uint64_t req_id, const uint8_t *data, uint64_t data_len, uint64_t max_w, uint64_t max_h, const uint8_t *dest_path, uint64_t dest_len);
uint64_t switchblade_mac_schedule_request(uint64_t host, uint64_t days, uint64_t ask_perm);
uint64_t switchblade_mac_schedule_read(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_schedule_create(uint64_t host, const uint8_t *title, uint64_t title_len, int64_t year, uint64_t month, uint64_t day, uint64_t hour, uint64_t minute, uint64_t duration_min, uint64_t recur_packed);
uint64_t switchblade_mac_open_calendar_settings(void);
uint64_t switchblade_mac_open_calendar_app(void);
uint64_t switchblade_mac_contacts_request(uint64_t host, uint64_t ask_perm);
uint64_t switchblade_mac_contacts_read(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_open_contacts_settings(void);
uint64_t switchblade_mac_ax_is_trusted(void);
uint64_t switchblade_mac_permissions_status(void);
uint64_t switchblade_mac_request_permission(uint64_t host, uint64_t kind);
uint64_t switchblade_mac_open_accessibility_settings(void);
// 1 when the system is in Dark Mode, 0 in Light Mode.
uint64_t switchblade_mac_system_is_dark(void);
uint64_t switchblade_mac_spotlight_cmd_space_active(void);
uint64_t switchblade_mac_set_spotlight_cmd_space(uint64_t enabled);
uint64_t switchblade_mac_open_keyboard_shortcuts(void);

// Camera Mirror (external texture slot 1).
uint64_t switchblade_mac_camera_start(uint64_t host);
uint64_t switchblade_mac_camera_stop(uint64_t host);
uint64_t switchblade_mac_camera_switch(uint64_t host);
uint64_t switchblade_mac_camera_devices(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_camera_select(uint64_t host, uint64_t index);
uint64_t switchblade_mac_camera_snap(uint64_t host, const uint8_t *dir, uint64_t dir_len, uint8_t *out_path, uint64_t out_cap);
uint64_t switchblade_mac_camera_status(uint64_t host, uint8_t *name_buf, uint64_t name_cap);
uint64_t switchblade_mac_camera_size(uint64_t host);
int64_t  switchblade_mac_camera_scan_read(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_camera_request_permission(uint64_t host);
uint64_t switchblade_mac_open_camera_settings(void);

// Confetti: the Flood's blood on a click-through full-screen overlay window (gone after uniforms->total_s),
// or a frozen frame on the headless target when uniforms->flags has bit 1 (headless proof). 1 when started.
uint64_t switchblade_mac_confetti_fire(uint64_t host, const ConfettiParticle *particles, uint64_t particle_count, const ConfettiUniforms *uniforms, uint64_t uniform_count);

// Accessibility context, paste-back & global snippet auto-expansion.
uint64_t switchblade_mac_ax_read_context(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_ax_paste_back(uint64_t host, const uint8_t *buf, uint64_t len, uint64_t cursor_back);
uint64_t switchblade_mac_ax_paste_back_secret(uint64_t host, const uint8_t *buf, uint64_t len);
uint64_t switchblade_mac_ax_paste_back_image(uint64_t host, const uint8_t *path, uint64_t path_len);
uint64_t switchblade_mac_ax_paste_back_file(uint64_t host, const uint8_t *path, uint64_t path_len);
uint64_t switchblade_mac_open_dialog_status(uint64_t host);
uint64_t switchblade_mac_open_dialog_use(uint64_t host, uint64_t expected_seq, const uint8_t *path, uint64_t path_len);
uint64_t switchblade_mac_snippets_sync(uint64_t host, const uint8_t *tsv, uint64_t tsv_len);
uint64_t switchblade_mac_snippets_pending(uint64_t host);
uint64_t switchblade_mac_snippets_take(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_snippets_apply(uint64_t host, const uint8_t *text, uint64_t text_len, uint64_t cursor_back);
// Holds keys typed right after the summon hotkey (`key_code` + exactly `mods`, UI_MOD_* bits) until
// the panel takes them; key_code >= 128 disarms. 1 while the event tap is live.
uint64_t switchblade_mac_set_summon_keys(uint64_t host, uint64_t key_code, uint64_t mods);
// Bind `hotkey_id` to a single double-tap modifier bit (`mods`), or unbind when `mods == 0`.
uint64_t switchblade_mac_set_double_tap_hotkey(uint64_t host, uint64_t hotkey_id, uint64_t mods);
uint64_t switchblade_mac_set_hotkey_recorder(uint64_t host, uint64_t enabled);
// Desktop-assigned summon hotkey label (e.g. Wayland GlobalShortcuts trigger_description); bytes written, 0 when none.
uint64_t switchblade_mac_read_summon_hotkey(uint64_t host, uint8_t *buf, uint64_t cap);
// Desktop-assigned hotkey label for `id` (1 = summon, >= 100 = custom); bytes written, 0 when none.
uint64_t switchblade_mac_read_hotkey_trigger(uint64_t host, uint64_t id, uint8_t *buf, uint64_t cap);
// Opt-in Cmd+Tab / Cmd+` window switcher interception on the same HID tap (SWITCHBLADE_CMD_TAB_* bits; 0 disables).
uint64_t switchblade_mac_set_cmd_tab_switcher(uint64_t host, uint64_t flags);
// Submit a macOS remap asynchronously. Empty documents request a baseline or
// recheck the current key. POLL returns cached status; READY exposes the
// recovered baseline to Blood. Off replays the private undo before clearing it.
uint64_t switchblade_mac_hyperkey_set(uint64_t host, uint64_t config, const uint8_t *apply, uint64_t apply_len, const uint8_t *restore, uint64_t restore_len, const uint8_t *marker, uint64_t marker_len);
// Baseline UserKeyMapping array as JSON; bytes written, zero on failure.
uint64_t switchblade_mac_hyperkey_read_mapping(uint64_t host, uint8_t *buf, uint64_t cap);
// Open Windows switcher: enumerate real windows (WINS_V1 TSV -> SWITCHBLADE_MENU_WINDOWS_READY) and focus/close/minimize/quit.
// Returns a non-zero scan sequence tag (1..=INT32_MAX) echoed in the event's `b` field, or 0 on failure.
uint64_t switchblade_mac_windows_request(uint64_t host);
uint64_t switchblade_mac_windows_read(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_windows_action(uint64_t host, uint64_t wid, uint64_t pid, uint64_t op);
// Storage: a scan supersedes its predecessor, and an empty path cancels it.
uint64_t switchblade_mac_import_review(uint64_t host, const uint8_t *text, uint64_t len, uint64_t ready, uint64_t skipped, uint64_t expanding);
int64_t  switchblade_mac_import_password(uint64_t host, uint64_t retry, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_storage_scan(uint64_t host, const uint8_t *path, uint64_t len, uint64_t refresh);
uint64_t switchblade_mac_storage_trash(uint64_t host, const uint8_t *bytes, uint64_t len);
uint64_t switchblade_mac_storage_read(uint64_t host, uint8_t *buf, uint64_t cap);
// Clean App Uninstaller: scan removable .app + allowlisted ~/Library data and move checked items to Trash.
// Window management: WINFRAME_V1 snapshot + in-place frame/fullscreen set on the prior window.
uint64_t switchblade_mac_window_metrics_read(uint64_t host, uint64_t scan, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_window_set_frame(uint64_t host, uint64_t wid, uint64_t pid, float x, float y, float w, float h, uint64_t op);
// Uninstall: scan/exec return worker tickets (0 on rejection). Read the matching V2
// result on notification. Exec accepts a scan ticket, strategy and checked row indices.
uint64_t switchblade_mac_uninstall_scan(uint64_t host, const uint8_t *app_path, uint64_t app_path_len);
uint64_t switchblade_mac_uninstall_read(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_uninstall_exec(uint64_t host, const uint8_t *selection_tsv, uint64_t selection_len);
// Bluetooth device enumeration + connect/disconnect (BT_V1 TSV -> SWITCHBLADE_MENU_BLUETOOTH_READY).
uint64_t switchblade_mac_bluetooth_request(uint64_t host, uint64_t ask_perm);
uint64_t switchblade_mac_bluetooth_read(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_bluetooth_action(uint64_t host, uint64_t addr48, uint64_t op);
// Search Menu Items: resolve a target app and walk its menu bar into MENU_ITEMS_V1, then press a leaf.
uint64_t switchblade_mac_menu_items_request(uint64_t host, uint64_t reuse, uint64_t prefetch, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_menu_items_read(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_menu_items_press(uint64_t host, uint64_t pid, const uint8_t *spec, uint64_t spec_len);

// AI commands: hidden-panel Accessibility selection capture (posts SWITCHBLADE_MENU_CONTEXT_READY),
// pinned paste-back, and the floating toast.
uint64_t switchblade_mac_ai_capture_selection(uint64_t host);
uint64_t switchblade_mac_ai_toast(uint64_t host, const uint8_t *text, uint64_t text_len, uint64_t ttl_ms);
uint64_t switchblade_mac_ai_pin_target(uint64_t host);
uint64_t switchblade_mac_ai_paste_back(uint64_t host, const uint8_t *text, uint64_t text_len);
uint64_t switchblade_mac_emoji_semantic_init(uint64_t host, const uint8_t *tsv, uint64_t tsv_len);
uint64_t switchblade_mac_emoji_semantic_query(const uint8_t *query, uint64_t query_len, uint8_t *out, uint64_t out_cap);

/* Resident hot host: all calls occur between frames on the main thread. */
int32_t switchblade_hot_load(const uint8_t *, uint64_t, const uint8_t *, uint64_t, uint8_t *, uint64_t);
uint64_t switchblade_hot_call_init(uint64_t, uint64_t);
uint64_t switchblade_hot_call_tick(uint64_t, uint64_t, uint64_t, uint64_t);
void switchblade_hot_call_export_session(uint64_t, uint64_t, uint64_t);
void switchblade_hot_call_shutdown(uint64_t, uint64_t, uint64_t, uint64_t);
uint64_t switchblade_hot_active_gen(void);
uint64_t switchblade_mac_hot_request(uint64_t, const uint8_t *, uint64_t);
uint64_t switchblade_hot_take_request(uint8_t *, uint64_t);
void switchblade_hot_set_message(const uint8_t *, uint64_t);
uint64_t switchblade_hot_get_message(uint8_t *, uint64_t);
int32_t switchblade_hot_prepare(const uint8_t *, uint64_t, const uint8_t *, uint64_t, uint8_t *, uint64_t);
int32_t switchblade_hot_finish(uint8_t *, uint64_t);
uint64_t switchblade_hot_load_us(void);

#ifdef __cplusplus
}
#endif
