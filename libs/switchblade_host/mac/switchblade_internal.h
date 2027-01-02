// Internal Objective-C / C interfaces shared across libs/switchblade_host/mac/*.m.
// Calls libs/ui/mac/ui_abi.h hooks (blood_ui_post_event, blood_mac_nswindow,
// blood_mac_set_external_texture, blood_ui_upload_external_pixels, blood_ui_image, blood_ui_evict_icon).
#pragma once
#import <Cocoa/Cocoa.h>
#include "switchblade_abi.h"
#include "../../ui/mac/ui_abi.h"

// Confetti blood burst overlay (confetti_mac.m): tears down a live burst and any armed headless proof pass.
void switchblade_confetti_shutdown(uint64_t host);

// Shared async HTTP client (http_mac.m): cancels in-flight requests and clears queued frames.
void switchblade_http_shutdown(uint64_t host);

// Glass Knobs HUD panel (knobs_mac.m).
typedef void (*Gui2KnobsCallback)(void *ctx, int32_t menu_a, int32_t menu_b, const SwitchbladeGlassKnobs *knobs);
void *gui2_knobs_create(Gui2KnobsCallback cb, void *ctx);
void     gui2_knobs_sync(void *handle, const SwitchbladeGlassKnobs *knobs);
void     gui2_knobs_sync_presets(void *handle, const uint8_t *tsv, size_t len);
uint64_t gui2_knobs_take_pending_name(void *handle, uint8_t *buf, uint64_t cap);
bool     gui2_knobs_prompt_active(void);
void     gui2_knobs_set_visible(void *handle, bool visible, NSRect launcherCardScreenRect);
void     gui2_knobs_destroy(void *handle);

// Camera capture (camera_mac.m) onto external texture slot SWITCHBLADE_CAMERA_EXTERNAL_SLOT (1).
typedef void (*Gui2CameraFrameCb)(void *ctx);
typedef void (*Gui2CameraPermCb)(void *ctx, bool granted);
void    *gui2_camera_create(Gui2CameraFrameCb cb, void *ctx);
uint32_t gui2_camera_start(void *h, bool headless);
void     gui2_camera_stop(void *h);
uint32_t gui2_camera_switch(void *h, bool headless);
uint32_t gui2_camera_select(void *h, uint64_t idx, bool headless);
uint64_t gui2_camera_devices(void *h, bool headless, uint8_t *out, uint64_t cap);
void     gui2_camera_sync_to_host(void *h, uint64_t host, bool headless);
uint32_t gui2_camera_status(void *h, char *out, uint64_t cap);
uint32_t gui2_camera_status_code(void *h);
uint64_t gui2_camera_dimensions(void *h);
int64_t  gui2_camera_scan_read(void *h, uint8_t *out, uint64_t cap);
uint64_t gui2_camera_snap(void *h, const uint8_t *dir, uint64_t dir_len, bool headless, uint8_t *out_path, uint64_t out_cap);
void     gui2_camera_set_permission_cb(void *h, Gui2CameraPermCb cb);
uint32_t gui2_camera_request_permission(void *h);
bool     gui2_camera_perm_prompt_active(void);
void     gui2_camera_destroy(void *h);

// Async notification callback typedef shared across macOS host modules.
typedef void (*Gui2AsyncNotifyCb)(void *ctx, int32_t menu_a);

// Thumbnail, favicon & clipboard preview loader (thumb_mac.m) onto blood_ui_image slots 1..240 (241..256 reserved for GIFs).
typedef struct SwitchbladeThumbCache SwitchbladeThumbCache;
SwitchbladeThumbCache *switchblade_thumbs_create(uint64_t host, bool headless);
void                   switchblade_thumbs_sync(SwitchbladeThumbCache *tc);
uint64_t               switchblade_thumbs_resolve(SwitchbladeThumbCache *tc, uint64_t kind, const uint8_t *spec, uint64_t spec_len, uint64_t w_pt_milli, uint64_t h_pt_milli, uint64_t radius_milli, float scale);
uint64_t               switchblade_thumbs_evict(SwitchbladeThumbCache *tc, const uint8_t *path, uint64_t path_len);
void                   switchblade_thumbs_release_previews(SwitchbladeThumbCache *tc);
void                   switchblade_thumbs_destroy(SwitchbladeThumbCache *tc);

// System helpers (sys_mac.m, sys_media_mac.m, sys_schedule_mac.m).
typedef void (*Gui2ColorPickCb)(void *ctx, bool picked, uint8_t r, uint8_t g, uint8_t b);
typedef void (*Gui2QuickLookCloseCb)(void *ctx);
typedef void (*Gui2AppPathCb)(void *ctx, const uint8_t *path, uint32_t path_len);
uint64_t gui2_sys_quicklook(const uint8_t *path, uint64_t path_len, bool headless, void *ctx, Gui2QuickLookCloseCb on_close);
bool     gui2_sys_quicklook_visible(void);
void     gui2_sys_quicklook_close(void);
uint64_t gui2_sys_pick_color(void *ctx, Gui2ColorPickCb cb, bool headless);
uint64_t gui2_sys_save_pasteboard_image(NSPasteboard *pb, const uint8_t *dir, uint64_t dir_len, uint8_t *out_buf, uint64_t out_cap);
uint64_t gui2_sys_write_pasteboard_image(const uint8_t *path, uint64_t path_len);
uint64_t gui2_sys_scan_apps_ex(
    const uint8_t *cache_path, uint64_t cache_len, uint64_t ignore_cache,
    uint8_t *buf, uint64_t cap,
    Gui2AppPathCb changed, void *changed_ctx
);
void     gui2_sys_running_apps_refresh(void);
bool     gui2_sys_schedule_perm_prompt_active(void);
bool     gui2_sys_schedule_perm_take_refocus(void);
bool     gui2_sys_prompt_camera_access(uint64_t host);

// Contacts (contacts_mac.m).
#define CONTACTS_MAX_CARDS 4096u
uint64_t switchblade_contacts_generation(void);
NSData  *switchblade_contact_thumbnail(uint64_t token);
void     switchblade_contacts_on_focus(uint64_t host);
void     switchblade_contacts_shutdown(void);
bool     gui2_contacts_perm_prompt_active(void);
bool     gui2_contacts_perm_take_refocus(void);
uint64_t gui2_contacts_perm_bits(void);
uint64_t gui2_contacts_manage_access(uint64_t host);

// System Settings preference pane opener (desktop_chrome_mac.m).
uint64_t desktop_open_pref_pane(NSString *spec);

// Notifications (notify_mac.m).
bool     gui2_notify_perm_prompt_active(void);
void     gui2_notify_install_delegate(void);

// Bluetooth paired-device enumeration (bluetooth_mac.m).
bool     gui2_bluetooth_perm_prompt_active(void);

// Open Browser Tabs Automation prompt (tabs_mac.m).
bool     gui2_tabs_perm_prompt_active(void);

// Now Playing Automation permission state and explicit prompt (media_mac.m).
bool     gui2_media_perm_prompt_active(void);
bool     gui2_media_perm_take_refocus(void);
uint64_t gui2_media_perm_bits(void);
uint64_t gui2_media_manage_access(uint64_t host);

// Shared Automation (Apple Events) permission preflight for a running app identifier (media_mac.m,
// backed by ae_perm_mac.h). Returns procNotFound without touching TCC when the target is not
// running, demotes ask_user on the main thread, and bounds silent checks with a single process-wide
// probe pool so a wedged target returns errAETimeout instead of stalling callers.
OSStatus g2_ae_permission(NSString *target_id, bool ask_user);

// Bounded blur-suppression guard for async/non-modal permission prompts (matches the 60 s AX cap).
// Prevents an ignored notification banner or stalled TCC callback from keeping the panel open forever.
#define DESKTOP_PERM_SUPPRESS_MAX_NS (60uLL * 1000000000uLL)

typedef struct {
    uint32_t ignored_mask;
    uint32_t seen_mask;
    uint64_t since_ns;
} DesktopPermGuard;

static inline uint32_t desktop_perm_prompt_mask(void) {
    return (gui2_camera_perm_prompt_active()       ? (1u << 0) : 0u) |
           (gui2_sys_schedule_perm_prompt_active() ? (1u << 1) : 0u) |
           (gui2_notify_perm_prompt_active()       ? (1u << 2) : 0u) |
           (gui2_contacts_perm_prompt_active()     ? (1u << 3) : 0u) |
           (gui2_bluetooth_perm_prompt_active()    ? (1u << 4) : 0u) |
           (gui2_tabs_perm_prompt_active()         ? (1u << 5) : 0u) |
           (gui2_media_perm_prompt_active()        ? (1u << 6) : 0u);
}

static inline void desktop_perm_prompt_reset_on_show(DesktopPermGuard *g, uint32_t active_mask) {
    g->ignored_mask = active_mask;
    g->seen_mask = 0u;
    g->since_ns = 0uLL;
}

static inline bool desktop_perm_prompt_suppresses(DesktopPermGuard *g, uint32_t active_mask, uint64_t now_ns) {
    g->ignored_mask &= active_mask;
    uint32_t live = active_mask & ~g->ignored_mask;
    if (live == 0u) {
        g->seen_mask = 0u;
        g->since_ns = 0uLL;
        return false;
    }
    if ((live & ~g->seen_mask) != 0u) g->since_ns = now_ns;
    g->seen_mask = live;
    if (now_ns >= g->since_ns && (now_ns - g->since_ns) >= DESKTOP_PERM_SUPPRESS_MAX_NS) {
        g->ignored_mask |= live;
        g->seen_mask = 0u;
        g->since_ns = 0uLL;
        return false;
    }
    return true;
}

// Script Commands & Tier 0 Extensions (scripts_mac.m, ext_mac.m).
#define GUI2_SUBTASK_STDIN_MAX      (256u * 1024u)
#define GUI2_SUBTASK_ENV_MAX        (64u * 1024u)
#define GUI2_SUBTASK_EXIT_NOT_FOUND 127
#define GUI2_SUBTASK_EXIT_TIMED_OUT 124
NSString *gui2_subtask_run_blocking(NSString *exe_path, NSArray<NSString *> *args, NSData *stdin_data, NSString *cwd_str, NSString *fallback_cwd, NSDictionary<NSString *, NSString *> *extra_env, double timeout_s, int *exit_code);
typedef void (^Gui2Progress)(NSString *lines);
NSString *gui2_subtask_run_streaming(NSString *exe_path, NSArray<NSString *> *args, NSData *stdin_data, NSString *cwd_str, NSString *fallback_cwd, NSDictionary<NSString *, NSString *> *extra_env, Gui2Progress progress, double timeout_s, int *exit_code);
void     gui2_scripts_push_progress(NSString *tag, uint64_t mode_code, NSString *lines);
uint64_t gui2_scripts_run_async(void *ctx, Gui2AsyncNotifyCb cb, bool headless, const uint8_t *path, uint64_t path_len, uint64_t mode_code, const uint8_t *arg, uint64_t arg_len, const uint8_t *stdin_text, uint64_t stdin_len, const uint8_t *cwd, uint64_t cwd_len, const uint8_t *sel, uint64_t sel_len);
void     gui2_scripts_push_result_record(NSString *tag, int exit_code, uint64_t mode_code, NSString *text);
NSString *ext_augmented_path_string(void);

// Active browser tab & OS deep-link queue (ctl_mac.m, url_mac.m).
uint64_t gui2_ctl_read_active_browser_tab(pid_t prev_pid, uint8_t *buf, uint64_t cap);
bool     switchblade_ctl_enqueue_url(const char *json, size_t len);
bool     switchblade_ctl_has_pending_url(void);
void     switchblade_url_attach(uint64_t host);
void     switchblade_url_detach(uint64_t host);
void     switchblade_drop_attach(uint64_t host);
void     switchblade_drop_detach(uint64_t host);

// Cancellable hidden-state memory trim for persisted clipboard blobs and libmalloc (secret_mac.m).
void     switchblade_hide_trim_set_hidden(bool hidden);
void     switchblade_hide_trim_cancel(void);

// Desktop host state & wake-up helpers (desktop_mac.m).
uint64_t switchblade_desktop_attached_host(uint64_t host);
uint64_t switchblade_desktop_live_host(uint64_t host);
void     switchblade_desktop_notify_host(uint64_t host, int32_t menu_a);
void     switchblade_desktop_notify_b(uint64_t host, int32_t menu_a, int32_t b);
void     switchblade_post_oc_ready(void *host_ctx, int32_t menu_a);

// Synthetic CGEvent user-data tag ('SWBLDSYN') so Switchblade's CGEventTap ignores its own Backspace / Cmd+V posts.
#define SWITCHBLADE_SYNTH_EVENT_TAG 0x5357424C4453594EuLL

// Global snippet auto-expansion (snippets_mac.m) & shared desktop paste helpers (desktop_mac.m).
bool switchblade_desktop_is_headless(void);
// Cached kCGSessionOnConsoleKey state; lock-free atomic load, safe inside event-tap callbacks.
bool switchblade_session_on_console(void);
bool ax_can_post_events(void);
bool ax_is_password_manager_bundle(NSString *bid);
void switchblade_desktop_expand_snippet_for_pid(pid_t expected_pid, NSUInteger backspace_utf16_count, NSString *expanded_text, uint64_t cursor_back);
void switchblade_snippets_on_panel_visible(bool visible);
void switchblade_snippets_on_console(bool on_console);
void switchblade_snippets_shutdown(void);

// Summon key capture (summon_keys_mac.m): main thread only.
void switchblade_summon_keys_on_visible(bool visible);
void switchblade_summon_keys_on_trust(bool trusted);
void switchblade_summon_keys_on_console(bool on_console);
void switchblade_summon_keys_shutdown(void);
// HID worker: request the tap separately from consuming F18. No waiting under the core lock.
void switchblade_summon_keys_request_hyper(bool on);
bool switchblade_summon_keys_set_hyper(bool on, bool shift, uint32_t quick);

// Tap thread publishes liveness without entering the HID queue.
void switchblade_hyperkey_on_tap(bool live);
void switchblade_hyperkey_on_console(bool on_console);
void switchblade_clip_on_console(bool on_console);
bool switchblade_hyperkey_consuming(void);
void switchblade_hyperkey_shutdown(void);
// A quick Hyperkey press set to Caps Lock: flip the Caps Lock state.
void switchblade_hyperkey_toggle_caps_lock(void);

// Live apps & file discovery (watch_mac.m).
typedef void (*Gui2IconPathCb)(void *ctx, const uint8_t *path, uint32_t len);
typedef void (*Gui2IconWipeCb)(void *ctx);

uint64_t gui2_watch_start(
    void *ctx, Gui2AsyncNotifyCb notify, Gui2IconPathCb evict, Gui2IconWipeCb wipe,
    const uint8_t *home, uint64_t home_len,
    const uint8_t *custom_root, uint64_t root_len,
    const uint8_t *cache_path, uint64_t cache_len,
    bool headless
);