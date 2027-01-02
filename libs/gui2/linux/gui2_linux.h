#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../../ui/ui_clips.h"
#include "../../ui/ui_host_abi.h"
#include "../../switchblade_host/mac/switchblade_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

// HostEvent.mods bit set on held-key auto-repeat (matches macOS and Windows).
#ifndef UI_MOD_REPEAT
#define UI_MOD_REPEAT 16u
#endif

// HostEvent.mods bit set on secondary (right-button) EV_DOWN (matches macOS and Windows).
#ifndef UI_MOD_RIGHT_BUTTON
#define UI_MOD_RIGHT_BUTTON 32u
#endif

#define GUI2_LINUX_GLYPH_ATLAS_DIM 2048u
#define GUI2_LINUX_ICON_ATLAS_DIM  2048u
#define GUI2_QUAD_FROST            16u
#define GUI2_RUN_OV                128u

#define GUI2_ICON_SF_SYMBOL   0u
#define GUI2_ICON_FILE_PATH   1u
#define GUI2_ICON_EMOJI       2u
#define GUI2_ICON_PREWARM     3u
#define GUI2_ICON_FOLDER      4u
#define GUI2_ICON_EXT         5u
#define GUI2_ICON_CAMERA_FEED 6u
#define GUI2_ICON_IMAGE_FILE  7u
#define GUI2_ICON_FAVICON     8u
#define GUI2_ICON_THUMB       9u

#define GUI2_EV_TICK   SWITCHBLADE_EV_TICK
#define GUI2_EV_RESIZE SWITCHBLADE_EV_RESIZE
#define GUI2_EV_MOVE   SWITCHBLADE_EV_MOVE
#define GUI2_EV_DOWN   SWITCHBLADE_EV_DOWN
#define GUI2_EV_UP     SWITCHBLADE_EV_UP
#define GUI2_EV_SCROLL SWITCHBLADE_EV_SCROLL
#define GUI2_EV_KEY    SWITCHBLADE_EV_KEY
#define GUI2_EV_TEXT   SWITCHBLADE_EV_TEXT
#define GUI2_EV_MENU   SWITCHBLADE_EV_MENU
#define GUI2_EV_QUIT   SWITCHBLADE_EV_QUIT
#define GUI2_EV_HOTKEY SWITCHBLADE_EV_HOTKEY
#define GUI2_EV_BLUR   SWITCHBLADE_EV_BLUR
#define GUI2_EV_FOCUS  SWITCHBLADE_EV_FOCUS

#define GUI2_TICK_CAMERA_FRAME SWITCHBLADE_TICK_CAMERA_FRAME
#define GUI2_TICK_ANIMATION    SWITCHBLADE_TICK_ANIMATION

#define GUI2_MENU_GLASS_CHANGED      SWITCHBLADE_MENU_GLASS_CHANGED
#define GUI2_MENU_GLASS_SAVE         SWITCHBLADE_MENU_GLASS_SAVE
#define GUI2_MENU_GLASS_COPY         SWITCHBLADE_MENU_GLASS_COPY
#define GUI2_MENU_GLASS_PRESET       SWITCHBLADE_MENU_GLASS_PRESET
#define GUI2_MENU_KNOBS_CLOSED       SWITCHBLADE_MENU_KNOBS_CLOSED
#define GUI2_MENU_STATUS_OPEN        SWITCHBLADE_MENU_STATUS_OPEN
#define GUI2_MENU_STATUS_SETTINGS    SWITCHBLADE_MENU_STATUS_SETTINGS
#define GUI2_MENU_TOGGLE_MENUBAR     SWITCHBLADE_MENU_TOGGLE_MENUBAR
#define GUI2_MENU_COLOR_PICKED       SWITCHBLADE_MENU_COLOR_PICKED
#define GUI2_MENU_COLOR_CANCELLED    SWITCHBLADE_MENU_COLOR_CANCELLED
#define GUI2_MENU_SCHEDULE_READY     SWITCHBLADE_MENU_SCHEDULE_READY
#define GUI2_MENU_CLIP_OCR_READY     SWITCHBLADE_MENU_CLIP_OCR_READY
#define GUI2_MENU_SCREEN_OCR_READY   SWITCHBLADE_MENU_SCREEN_OCR_READY
#define GUI2_MENU_SCREEN_CAPTURE_READY SWITCHBLADE_MENU_SCREEN_CAPTURE_READY
#define GUI2_MENU_SCRIPT_DONE        SWITCHBLADE_MENU_SCRIPT_DONE
#define GUI2_MENU_UPDATE_READY       SWITCHBLADE_MENU_UPDATE_READY
#define GUI2_MENU_CONTROL_REQ        SWITCHBLADE_MENU_CONTROL_REQ
#define GUI2_MENU_DICT_READY         SWITCHBLADE_MENU_DICT_READY
#define GUI2_MENU_TABS_READY         SWITCHBLADE_MENU_TABS_READY
#define GUI2_MENU_MEDIA_READY        SWITCHBLADE_MENU_MEDIA_READY
#define GUI2_MENU_APPS_READY         SWITCHBLADE_MENU_APPS_READY
#define GUI2_MENU_FILES_CHANGED      SWITCHBLADE_MENU_FILES_CHANGED
#define GUI2_MENU_CONTEXT_READY      SWITCHBLADE_MENU_CONTEXT_READY

typedef enum {
    GUI2_LINUX_SURFACE_HEADLESS = 0,
    GUI2_LINUX_SURFACE_WAYLAND  = 1,
    GUI2_LINUX_SURFACE_XCB      = 2,
} Gui2LinuxSurfaceKind;

typedef struct {
    Gui2LinuxSurfaceKind kind;
    void    *display_or_conn;
    void    *wl_surface;
    uint32_t xcb_window;
    uint32_t buffer_scale; // Wayland wl_surface buffer_scale (>= 1); 0/1 means unaligned
} Gui2LinuxSurfaceDesc;

typedef struct Gui2LinuxText Gui2LinuxText;
typedef struct Gui2LinuxIcon Gui2LinuxIcon;
typedef struct Gui2LinuxGpu  Gui2LinuxGpu;

// Text (Inter + JetBrains Mono via Fontconfig + HarfBuzz + FreeType R8 4-subpixel-bin atlas)
Gui2LinuxText *gui2_linux_text_create(void);
void           gui2_linux_text_destroy(Gui2LinuxText *t);
bool           gui2_linux_text_metrics(Gui2LinuxText *t, uint16_t size_milli, uint8_t face, float scale, float out[4]);
uint64_t       gui2_linux_text_measure_milli(Gui2LinuxText *t, const uint8_t *utf8, uint32_t len, uint16_t size_milli, uint8_t weight, float scale);
uint64_t       gui2_linux_text_field_offsets(Gui2LinuxText *t, const uint8_t *utf8, uint32_t len, uint16_t size_milli, uint8_t weight, float scale, const uint64_t *bytes, uint64_t count, float *out, uint64_t cap);
// A shaped run keeps two adjacent slots: the rounded ink intersection
// and the unclipped viewport used for scroll feathering.
static inline bool gui2_run_clip(ClipRect *clips, uint32_t *n, uint32_t cap, uint32_t frame_clips,
                                blood_f32x4 bounds, blood_f32x4 clip, bool indexed, uint32_t *slot) {
    if (*n + 1u >= cap) return false;
    ClipRect parent = { .rect = clip };
    if (indexed) {
        uint32_t ix;
        __builtin_memcpy(&ix, &clip, sizeof(ix));
        if (ix >= frame_clips) return false;
        parent = clips[ix];
        clip = parent.rect;
    }
    if (clip[0] != 0 || clip[1] != 0 || clip[2] != 0 || clip[3] != 0) {
        float x = __builtin_fmaxf(bounds[0], clip[0]);
        float y = __builtin_fmaxf(bounds[1], clip[1]);
        float r = __builtin_fminf(bounds[0] + bounds[2], clip[0] + clip[2]);
        float b = __builtin_fminf(bounds[1] + bounds[3], clip[1] + clip[3]);
        if (!(r > x && b > y)) return false;
        bounds = (blood_f32x4){x, y, r - x, b - y};
    }
    *slot = *n;
    // Tagged page clips feather at the page boundaries, not each run's ink bounds.
    clips[(*n)++] = parent.radii[3] == -1.0f ? (ClipRect){ .rect = bounds, .radii = parent.radii }
                                           : ui_clip_intersect_aabb(parent, bounds[0], bounds[1], bounds[2], bounds[3]);
    clips[(*n)++] = parent;
    return true;
}

uint32_t       gui2_linux_text_shape_runs(
    Gui2LinuxText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay_layer,
    float scale,
    GlyphInst *out_glyphs, uint32_t glyph_start, uint32_t glyph_cap,
    ClipRect *out_clips, uint32_t *io_clip_count, uint32_t clip_cap, uint32_t frame_clips,
    bool *out_atlas_dirty
);
const uint8_t *gui2_linux_text_atlas_pixels(const Gui2LinuxText *t);

// Icons (Cairo 2x anti-aliased SF-style vector symbols + Noto Color Emoji + librsvg2/libpng desktop icons)
Gui2LinuxIcon *gui2_linux_icon_create(void);
void           gui2_linux_icon_destroy(Gui2LinuxIcon *ic);
uint32_t       gui2_linux_icon_shape_runs(
    Gui2LinuxIcon *ic,
    const IconRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay_layer,
    float scale,
    GlyphInst *out_insts, uint32_t inst_start, uint32_t inst_cap,
    ClipRect *out_clips, uint32_t *io_clip_count, uint32_t clip_cap, uint32_t frame_clips,
    bool *out_atlas_dirty
);
const uint8_t *gui2_linux_icon_atlas_pixels(const Gui2LinuxIcon *ic);

// GPU (wgpu-native v29 Vulkan: 2-layer quads + icons + glyphs + 6-pass Gaussian QUAD_FROST blur!)
Gui2LinuxGpu *gui2_linux_gpu_create(const Gui2LinuxSurfaceDesc *surf, uint32_t width_pt, uint32_t height_pt, float scale, bool light_bg);
void          gui2_linux_gpu_resize(Gui2LinuxGpu *g, uint32_t width_pt, uint32_t height_pt, float scale);
void          gui2_linux_gpu_set_light_bg(Gui2LinuxGpu *g, bool light_bg);
void          gui2_linux_gpu_set_panel_backing(Gui2LinuxGpu *g, bool enabled);
// SwitchbladeGlassKnobs.preset_id bit 11 (GLASS_KNOBS_SURFACE_ALPHA_BIT in src/ui/glass.blood):
// active theme.toml set surface = "#RRGGBBAA", so live Linux panels skip the fixed backing.
#define GUI2_GLASS_KNOBS_SURFACE_ALPHA_BIT 0x800u
static inline bool gui2_linux_wants_panel_backing(bool headless, uint32_t preset_id) {
    return !headless && (preset_id & GUI2_GLASS_KNOBS_SURFACE_ALPHA_BIT) == 0u;
}
bool          gui2_linux_gpu_metrics(Gui2LinuxGpu *g, uint16_t size_milli, uint8_t face, float out[4]);
uint64_t      gui2_linux_gpu_measure_milli(Gui2LinuxGpu *g, const uint8_t *utf8, uint32_t len, uint16_t size_milli, uint8_t weight);
uint64_t      gui2_linux_gpu_field_offsets(Gui2LinuxGpu *g, const uint8_t *utf8, uint32_t len, uint16_t size_milli, uint8_t weight, const uint64_t *bytes, uint64_t count, float *out, uint64_t cap);
uint64_t      gui2_linux_gpu_render(
    Gui2LinuxGpu *g,
    const QuadInst *quads, uint32_t quad_count,
    const TriInst *tris, uint64_t tri_count,
    const IconRun *icons, uint32_t icon_count,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint64_t stroke_count,
    const ImageInst *images, uint64_t image_count,
    const ClipRect *clips, uint64_t clip_count,
    bool preview_backdrop
);
uint32_t      gui2_linux_gpu_upload_image(Gui2LinuxGpu *g, uint32_t image, const uint8_t *rgba, uint64_t len, uint32_t w, uint32_t h);
void          gui2_linux_gpu_release_image(Gui2LinuxGpu *g, uint32_t image);
void          gui2_linux_gpu_thumbs_sync(Gui2LinuxGpu *g);
uint64_t      gui2_linux_gpu_resolve_thumb(Gui2LinuxGpu *g, uint64_t host, uint64_t kind, const uint8_t *spec, uint64_t spec_len, uint64_t w_pt_milli, uint64_t h_pt_milli, uint64_t radius_milli, float scale);
uint64_t      gui2_linux_gpu_evict_thumb(Gui2LinuxGpu *g, const uint8_t *path, uint64_t path_len);
uint64_t      gui2_linux_gpu_read_pixels(Gui2LinuxGpu *g, uint8_t *dst, uint64_t dst_cap);
bool          gui2_linux_gpu_save_png(Gui2LinuxGpu *g, const char *path);
void          gui2_linux_gpu_destroy(Gui2LinuxGpu *g);

#ifdef __cplusplus
}
#endif

// Pure C11 integer parsers (avoid glibc 2.38 __isoc23_strtol/__isoc23_fscanf so binary runs on GLIBC 2.35+)
static inline uint64_t gui2_parse_u64(const char *s, const char **end_out) {
    while (*s == ' ' || *s == '\t') s++;
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10uLL + (uint64_t)(*s - '0'); s++; }
    if (end_out) *end_out = s;
    return v;
}
static inline int64_t gui2_parse_i64(const char *s, const char **end_out) {
    while (*s == ' ' || *s == '\t') s++;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') { s++; }
    int64_t v = (int64_t)gui2_parse_u64(s, end_out);
    return neg ? -v : v;
}
// Split a .desktop `Key = Value` line (trailing CR/LF already stripped) in place,
// ignoring space/tab around '=' per Desktop Entry Spec 1.5 section 3.3.
static inline bool gui2_linux_desktop_split_kv(char *line, const char **key_out, const char **val_out) {
    if (!line || line[0] == '\0' || line[0] == '#' || line[0] == '[') return false;
    char *eq = line;
    while (*eq && *eq != '=') eq++;
    if (*eq != '=') return false;
    char *ke = eq;
    while (ke > line && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
    if (ke == line) return false;
    *ke = '\0';
    char *vs = eq + 1;
    while (*vs == ' ' || *vs == '\t') vs++;
    *key_out = line;
    *val_out = vs;
    return true;
}
bool gui2_linux_rasterize_svg_rgba(const char *path, uint32_t px_w, uint32_t px_h, uint8_t *out_rgba);
void     gui2_linux_shell_post_menu(uint64_t host, int32_t a, int32_t b);
bool     gui2_linux_shell_is_headless(uint64_t host);
bool     gui2_linux_shell_is_visible(uint64_t host);
uint64_t gui2_linux_shell_field_offsets(uint64_t host, const uint8_t *text, uint64_t len, float size, uint64_t face, const uint64_t *bytes, uint64_t count, float *out, uint64_t cap);
uint64_t gui2_linux_shell_set_panel_height(uint64_t host, uint64_t h_pt, bool sync_tx);
void     gui2_linux_shell_set_logical_size(uint64_t host, uint32_t w_pt, uint32_t h_pt);
uint64_t gui2_linux_shell_set_ime_cursor(uint64_t host, const UiImeCursor *cursor, uint64_t count);
uint64_t gui2_linux_shell_ime_preedit(uint64_t host, uint8_t *out, uint64_t out_cap);
uint64_t gui2_linux_shell_ime_commit(uint64_t host, uint8_t *out, uint64_t out_cap);
uint64_t gui2_linux_shell_idle_secs(void);
void     gui2_linux_shell_prepare_relaunch(uint64_t host);
bool gui2_linux_gpu_rebind_surface(Gui2LinuxGpu *g, const Gui2LinuxSurfaceDesc *sd, uint32_t w_pt, uint32_t h_pt, float scale);
void gui2_linux_gpu_release_hidden(Gui2LinuxGpu *g);

// Per-path icon eviction, so a changed .desktop entry (or a full catalog reload) re-rasterizes only
// the icons that actually moved. Both run on the render thread (the main thread that drains wakes).
void gui2_linux_icon_evict_path(Gui2LinuxIcon *ic, const uint8_t *path, uint32_t len);
void gui2_linux_icon_invalidate_all(Gui2LinuxIcon *ic);
void gui2_linux_gpu_evict_icon_path(Gui2LinuxGpu *g, const uint8_t *path, uint32_t len);
void gui2_linux_gpu_invalidate_all_icons(Gui2LinuxGpu *g);
void gui2_linux_shell_evict_icons(uint64_t host, const uint8_t *path, uint32_t len, bool all);

#define GUI2_LINUX_MAX_APP_DIRS 24
typedef struct {
    char dir[512];
    int  prio;
} Gui2LinuxAppDir;

// Resolves XDG_DATA_HOME, XDG_DATA_DIRS, flatpak, and snap .desktop directories in precedence
// order. When existing_only is false, missing directories are kept so the inotify watcher can
// attach ancestor watches and pick them up once created.
int gui2_linux_collect_app_dirs(const char *home_override, bool existing_only,
                                Gui2LinuxAppDir *dirs, int max_dirs);

// XDG .desktop catalog scan: the exact 11-column TSV CatalogIndex.parse_tsv reads. Shared by the
// synchronous ABI scan (os_linux.c) and the inotify rescan thread (watch_linux.c).
uint64_t gui2_linux_scan_apps_buf(uint8_t *buf, uint64_t cap);
bool gui2_linux_find_desktop_icon(const char *desktop_path, char *out, uint64_t out_sz);
void gui2_linux_run_doctor(void);

// Live app + file watching (watch_linux.c). Same C ABI as the macOS shim.
uint64_t switchblade_mac_watch_start(uint64_t host, const uint8_t *home, uint64_t home_len, const uint8_t *custom_root, uint64_t root_len, const uint8_t *cache_path, uint64_t cache_len);
uint64_t switchblade_mac_watch_stop(uint64_t host);
uint64_t switchblade_mac_apps_request_rescan(uint64_t host, uint64_t discard_cache);
uint64_t switchblade_mac_watch_drain_apps(uint64_t host, uint8_t *buf, uint64_t cap);
uint64_t switchblade_mac_watch_drain_files(uint64_t host, uint8_t *buf, uint64_t cap);

// Longest prefix of len UTF-8 bytes fitting in max_len without splitting a multi-byte codepoint.
static inline size_t gui2_linux_utf8_floor(const uint8_t *bytes, size_t len, size_t max_len) {
    if (!bytes || len == 0 || max_len == 0) return 0;
    if (max_len >= len) return len;
    size_t n = max_len;
    while (n > 0u && (bytes[n] & 0xC0u) == 0x80u) n--;
    return n;
}

typedef struct {
    const uint8_t *stdin_buf;
    size_t         stdin_len;
    const char    *chdir_script;
    const char    *cwd;
    const char    *env_arg;
    const char    *env_sel;
    int            timeout_ms;
    /// On timeout, send SIGTERM and wait up to this many ms before SIGKILL (0 = SIGKILL at once).
    int            term_grace_ms;
    /// Optional flag set true only when the child hit timeout_ms (not when it exited 124 itself).
    bool          *out_timed_out;
    bool           merge_stderr;
    bool           drain_to_eof;
    /// Run the child with LC_ALL=C so tools that localize their output stay parseable.
    bool           force_c_locale;
    /// Strip sensitive inherited env vars and stale SWITCHBLADE_ARG/SELECTION before exec.
    bool           scrub_env;
} Gui2LinuxChildOpts;

void   gui2_linux_theme_refresh(uint64_t host);
bool   gui2_linux_has_cmd(const char *cmd);
int    gui2_linux_fork_detached(void);
bool   gui2_linux_spawn_detached(char *const argv[]);
size_t gui2_linux_run_child(char *const argv[], const Gui2LinuxChildOpts *opts, char *out, size_t cap, int *out_exit_code);
bool   gui2_linux_write_private_bytes(const char *path, const uint8_t *data, size_t data_len);
