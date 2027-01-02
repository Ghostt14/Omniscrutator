// Internal shared definitions for the Switchblade Linux shell (libs/gui2/linux/shell_linux*.c).
// Non-inline internal symbols use the sb_sh_* prefix to avoid collisions across libgui2linux.a.
#pragma once

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "gui2_linux.h"
#include "os_linux_internal.h"
#include "shell_linux_display_util.h"
#include "shell_linux_ime.h"
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include <xcb/xcb.h>

struct wl_display;
struct wl_registry;
struct wl_compositor;
struct xdg_wm_base;
struct wl_seat;
struct wl_keyboard;
struct wl_pointer;
struct wl_output;
struct wl_shm;
struct wl_buffer;
struct wl_surface;
struct xdg_surface;
struct xdg_toplevel;
struct sb_wp_viewporter;
struct sb_wp_viewport;
struct sb_wp_fractional_scale_manager_v1;
struct sb_wp_fractional_scale_v1;
struct sb_zwlr_layer_shell_v1;
struct sb_zwlr_layer_surface_v1;
struct sb_zwp_text_input_manager_v3;
struct sb_zwp_text_input_v3;
struct sb_wp_cursor_shape_manager_v1;
struct sb_wp_cursor_shape_device_v1;
struct wl_cursor_theme;
struct xkb_context;
struct xkb_keymap;
struct xkb_state;
struct xkb_compose_state;
struct SbHotkeyMgr;
struct SbWlClipState;

#define INBOX_CAP 256u
#define SB_MAX_WL_OUTPUTS 16u

typedef struct SbWlOutput {
    uint32_t          name;
    struct wl_output *proxy;
    int32_t           scale;
} SbWlOutput;

typedef struct SbWlBackdrop {
    uint32_t                         output_name;
    bool                             has_output;
    bool                             configured;
    struct wl_surface               *surf;
    struct sb_zwlr_layer_surface_v1 *layer;
    struct sb_wp_viewport           *viewport;
} SbWlBackdrop;

typedef struct LinuxShell {
    Gui2LinuxSurfaceKind kind;
    Gui2LinuxGpu        *gpu;
    uint32_t             w_pt, h_pt;
    float                min_w_pt, min_h_pt;
    float                base_scale;
    float                ui_scale;
    float                scale;
    bool                 headless;
    bool                 headless_daemon;
    bool                 light_mode;
    // `single_instance` owns the shared live daemon socket; `daemon_mode` keeps the windowed
    // shell alive across hide/close (and honors `start_hidden`), including isolated `--resident` runs.
    bool                 single_instance;
    bool                 daemon_mode;
    bool                 start_hidden;
    bool                 visible;
    bool                 closed;
    bool                 configured;
    bool                 animating;
    uint64_t             shown_at_ns;
    SbFocusBlur          focus;

    // Single-instance Unix daemon socket + thread-safe wake pipe
    int              daemon_fd;
    char             sock_path[256];
    int              wake_r, wake_w;
    pthread_mutex_t  inbox_mu;

    // Parsed /proc/self/cmdline options
    char        png_path[512];
    char        headless_query[256];
    char        headless_actions_query[256];
    int         headless_downs;
    int         headless_ticks;
    bool        has_headless_ticks;
    bool        headless_pin;
    bool        headless_actions;
    int         script_step;

    // Wayland
    struct wl_display    *wl_dpy;
    struct wl_registry   *wl_reg;
    struct wl_compositor *wl_comp;
    struct xdg_wm_base   *xdg_base;
    struct wl_seat       *wl_seat;
    struct wl_keyboard   *wl_kbd;
    struct wl_pointer    *wl_ptr;
    SbWlOutput            wl_outputs[SB_MAX_WL_OUTPUTS];
    struct wl_shm        *wl_shm;
    struct wl_surface    *wl_surf;
    struct wl_surface    *wl_ptr_surf;
    struct xdg_surface   *xdg_surf;
    struct xdg_toplevel  *xdg_top;
    struct sb_wp_viewporter                  *wl_viewporter;
    struct sb_wp_viewport                    *wl_viewport;
    struct sb_wp_fractional_scale_manager_v1 *wl_frac_mgr;
    struct sb_wp_fractional_scale_v1         *wl_frac_scale;
    struct sb_zwlr_layer_shell_v1            *wl_layer_shell;
    struct sb_zwlr_layer_surface_v1          *wl_layer_surf;
    struct sb_zwp_text_input_manager_v3      *wl_ti_mgr;
    struct sb_zwp_text_input_v3              *wl_ti;
    struct SbWlClipState                     *wl_clip;
    bool                                      wl_has_data_control;
    struct sb_wp_cursor_shape_manager_v1     *wl_cursor_shape_mgr;
    struct sb_wp_cursor_shape_device_v1      *wl_cursor_shape_dev;
    struct wl_surface                        *wl_cursor_surf;
    struct wl_cursor_theme                   *wl_cursor_theme;
    int                                       wl_cursor_theme_size;
    SbWlBackdrop          wl_backdrops[SB_MAX_WL_OUTPUTS];
    struct wl_buffer     *wl_backdrop_buf;
    uint32_t              wl_layer_shell_ver;
    uint32_t              wl_frac_scale_120;
    struct xkb_context       *xkb_ctx;
    struct xkb_keymap        *xkb_map;
    struct xkb_state         *xkb_st;
    struct xkb_compose_state *xkb_compose_st;
    double                ptr_x, ptr_y;
    bool                  wl_ptr_down;
    SbWlScrollFrame       wl_scroll;
    int32_t               wl_out_scale;
    int32_t               wl_bounds_w, wl_bounds_h;

    // Wayland key repeat state
    SbWlKeyRepeat         wl_rep;

    // XCB
    xcb_connection_t *xcb_conn;
    xcb_window_t      xcb_root;
    xcb_window_t      xcb_win;
    xcb_colormap_t    xcb_cmap;
    xcb_atom_t        xcb_wm_protocols;
    xcb_atom_t        xcb_wm_delete;
    xcb_atom_t        xcb_net_active;
    xcb_atom_t        xcb_kde_blur;
    xcb_atom_t        xcb_xkb_rules_atom;
    uint8_t           xcb_xkb_event_base;
    uint8_t           xcb_randr_event_base;
    uint8_t           xcb_xkb_group;
    SbXcbKeyRepeat    xcb_rep;
    SbXcbKeyRepeat    xcb_hk_rep;
    uint8_t           xcb_hk_grab_kc;
    uint16_t          xcb_xkb_rules_len;
    char              xcb_xkb_rules_cache[512];

    SwitchbladeGlassKnobs knobs;
    bool       has_knobs;

    SbImeState          ime;
    struct SbHotkeyMgr *hk;
    bool                hk_recording;

    HostEvent inbox[INBOX_CAP];
    uint32_t  head, tail;
} LinuxShell;

// Caller must hold s->inbox_mu. Returns false when the ring is full so callers
// pairing an event with a side FIFO (e.g. UI_EV_COMMIT) can roll back cleanly.
static inline bool sb_sh_inbox_push_locked(LinuxShell *s, HostEvent ev) {
    if (s->head != s->tail && (ev.kind == GUI2_EV_RESIZE || ev.kind == GUI2_EV_MOVE)) {
        HostEvent *prev = &s->inbox[(s->tail + INBOX_CAP - 1u) % INBOX_CAP];
        if (prev->kind == ev.kind && prev->mods == ev.mods) {
            *prev = ev;
            return true;
        }
    }
    uint32_t next = (s->tail + 1u) % INBOX_CAP;
    if (next == s->head) return false;
    s->inbox[s->tail] = ev;
    s->tail = next;
    return true;
}

static inline uint64_t sb_sh_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000uLL + (uint64_t)ts.tv_nsec;
}

static inline void sb_sh_apply_glass_knobs(LinuxShell *s, const SwitchbladeGlassKnobs *k) {
    s->knobs = *k;
    s->has_knobs = true;
    if (s->gpu) {
        gui2_linux_gpu_set_panel_backing(s->gpu, gui2_linux_wants_panel_backing(s->headless, k->preset_id));
    }
}

// Core shell helpers (shell_linux.c)
void     sb_sh_push_ev(LinuxShell *s, HostEvent ev);
void     sb_sh_wake(LinuxShell *s);
// XKB keyboard translation, Compose, and XCB XKB extension helpers (shell_linux_xkb.c)
uint32_t sb_sh_xkb_mods(struct xkb_state *st);
uint32_t sb_sh_normalize_mods(uint32_t m);
void     sb_sh_xkb_compose_init(LinuxShell *s);
void     sb_sh_xkb_compose_reset(LinuxShell *s);
void     sb_sh_push_xkb_key(LinuxShell *s, uint32_t kc_xkb, uint32_t override_mods, bool use_override, bool is_repeat);
void     sb_sh_xkb_cleanup(LinuxShell *s);
void     sb_sh_xcb_xkb_init(LinuxShell *s);
void     sb_sh_xcb_xkb_reload(LinuxShell *s, bool force);
void     sb_sh_xcb_xkb_handle_event(LinuxShell *s, const xcb_generic_event_t *ev);

// Single-instance daemon socket + CLI parsing (shell_linux_daemon.c)
typedef enum SbDaemonCmdStatus {
    SB_DAEMON_CMD_OK = 0,
    SB_DAEMON_CMD_BUSY,
    SB_DAEMON_CMD_UNREACHABLE,
    SB_DAEMON_CMD_ERROR,
} SbDaemonCmdStatus;

bool              sb_sh_resolve_daemon_sock_path(char *out, size_t out_sz, bool create_dir);
SbDaemonCmdStatus sb_sh_send_daemon_cmd_status(const char *sock_path, const char *cmd);
bool              sb_sh_send_daemon_cmd(const char *sock_path, const char *cmd);
int               sb_sh_bind_daemon_socket(const char *sock_path);
bool              sb_sh_claim_daemon_socket(LinuxShell *s);
void sb_sh_parse_argv(LinuxShell *s, int argc, const char *const *argv, const char *env_ctl, bool *want_quit);
void sb_sh_parse_cmdline(LinuxShell *s, bool *want_quit);
void sb_sh_handle_daemon_clients(LinuxShell *s);

// Wayland and XCB display backends (shell_linux_display.c)
bool sb_sh_try_wayland(LinuxShell *s);
bool sb_sh_try_xcb(LinuxShell *s);
void sb_sh_display_cleanup(LinuxShell *s);
bool sb_sh_display_show(LinuxShell *s);
void sb_sh_display_hide(LinuxShell *s);
void sb_sh_display_apply_size(LinuxShell *s, bool recenter, bool defer_commit);
void sb_sh_display_apply_scale(LinuxShell *s);
void sb_sh_display_ime_cursor(LinuxShell *s);
void sb_sh_display_flush_present(LinuxShell *s);
void sb_sh_display_pump(LinuxShell *s);
int  sb_sh_display_fd(LinuxShell *s);
bool sb_sh_wayland_prepare_read(LinuxShell *s);
void sb_sh_wayland_cancel_read(LinuxShell *s);
void sb_sh_display_finish_poll(LinuxShell *s, bool wl_prepared, int poll_r, short revents);
