// Self-contained Wayland client protocol descriptors and inline proxy wrappers for:
//   - wp_viewporter / wp_viewport (stable, v1)
//   - wp_fractional_scale_manager_v1 / wp_fractional_scale_v1 (staging, v1)
//   - zwlr_layer_shell_v1 / zwlr_layer_surface_v1 (wlr-protocols unstable v1, up to v4)
//
// All C types and wl_interface symbols carry the sb_ prefix so they never collide with
// system headers or symbols linked from Vulkan WSI / wgpu-native. Wire names, opcodes,
// signatures, and enum values match the upstream Wayland protocol XML specifications.
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <wayland-client.h>

struct sb_wp_viewporter;
struct sb_wp_viewport;
struct sb_wp_fractional_scale_manager_v1;
struct sb_wp_fractional_scale_v1;
struct sb_zwlr_layer_shell_v1;
struct sb_zwlr_layer_surface_v1;

// ---- wp_viewporter / wp_viewport (v1) ----

enum {
    SB_WP_VIEWPORTER_DESTROY      = 0,
    SB_WP_VIEWPORTER_GET_VIEWPORT = 1,
    SB_WP_VIEWPORT_DESTROY        = 0,
    SB_WP_VIEWPORT_SET_SOURCE     = 1,
    SB_WP_VIEWPORT_SET_DEST       = 2,
};

static const struct wl_interface *const sb_wl_null_types[4] = { NULL, NULL, NULL, NULL };

static const struct wl_message sb_wp_viewport_requests[] = {
    { "destroy",         "",     (const struct wl_interface **)sb_wl_null_types },
    { "set_source",      "ffff", (const struct wl_interface **)sb_wl_null_types },
    { "set_destination", "ii",   (const struct wl_interface **)sb_wl_null_types },
};

static const struct wl_interface sb_wp_viewport_interface = {
    "wp_viewport", 1,
    3, sb_wp_viewport_requests,
    0, NULL,
};

static const struct wl_interface *const sb_wp_viewporter_get_types[] = {
    &sb_wp_viewport_interface,
    &wl_surface_interface,
};

static const struct wl_message sb_wp_viewporter_requests[] = {
    { "destroy",      "",   (const struct wl_interface **)sb_wl_null_types },
    { "get_viewport", "no", (const struct wl_interface **)sb_wp_viewporter_get_types },
};

static const struct wl_interface sb_wp_viewporter_interface = {
    "wp_viewporter", 1,
    2, sb_wp_viewporter_requests,
    0, NULL,
};

static inline void sb_wp_viewporter_destroy(struct sb_wp_viewporter *vp) {
    wl_proxy_marshal_flags((struct wl_proxy *)vp, SB_WP_VIEWPORTER_DESTROY, NULL,
                           wl_proxy_get_version((struct wl_proxy *)vp), WL_MARSHAL_FLAG_DESTROY);
}

static inline struct sb_wp_viewport *sb_wp_viewporter_get_viewport(
    struct sb_wp_viewporter *vp, struct wl_surface *surface
) {
    return (struct sb_wp_viewport *)wl_proxy_marshal_flags(
        (struct wl_proxy *)vp, SB_WP_VIEWPORTER_GET_VIEWPORT, &sb_wp_viewport_interface,
        wl_proxy_get_version((struct wl_proxy *)vp), 0, NULL, surface);
}

static inline void sb_wp_viewport_destroy(struct sb_wp_viewport *vp) {
    wl_proxy_marshal_flags((struct wl_proxy *)vp, SB_WP_VIEWPORT_DESTROY, NULL,
                           wl_proxy_get_version((struct wl_proxy *)vp), WL_MARSHAL_FLAG_DESTROY);
}

static inline void sb_wp_viewport_set_destination(struct sb_wp_viewport *vp, int32_t width, int32_t height) {
    wl_proxy_marshal_flags((struct wl_proxy *)vp, SB_WP_VIEWPORT_SET_DEST, NULL,
                           wl_proxy_get_version((struct wl_proxy *)vp), 0, width, height);
}

// ---- wp_fractional_scale_manager_v1 / wp_fractional_scale_v1 (v1) ----

enum {
    SB_WP_FRAC_MGR_DESTROY              = 0,
    SB_WP_FRAC_MGR_GET_FRACTIONAL_SCALE = 1,
    SB_WP_FRAC_SCALE_DESTROY            = 0,
};

struct sb_wp_fractional_scale_v1_listener {
    void (*preferred_scale)(void *data, struct sb_wp_fractional_scale_v1 *fs, uint32_t scale);
};

static const struct wl_message sb_wp_fractional_scale_v1_requests[] = {
    { "destroy", "", (const struct wl_interface **)sb_wl_null_types },
};

static const struct wl_message sb_wp_fractional_scale_v1_events[] = {
    { "preferred_scale", "u", (const struct wl_interface **)sb_wl_null_types },
};

static const struct wl_interface sb_wp_fractional_scale_v1_interface = {
    "wp_fractional_scale_v1", 1,
    1, sb_wp_fractional_scale_v1_requests,
    1, sb_wp_fractional_scale_v1_events,
};

static const struct wl_interface *const sb_wp_frac_mgr_get_types[] = {
    &sb_wp_fractional_scale_v1_interface,
    &wl_surface_interface,
};

static const struct wl_message sb_wp_fractional_scale_manager_v1_requests[] = {
    { "destroy",              "",   (const struct wl_interface **)sb_wl_null_types },
    { "get_fractional_scale", "no", (const struct wl_interface **)sb_wp_frac_mgr_get_types },
};

static const struct wl_interface sb_wp_fractional_scale_manager_v1_interface = {
    "wp_fractional_scale_manager_v1", 1,
    2, sb_wp_fractional_scale_manager_v1_requests,
    0, NULL,
};

static inline void sb_wp_fractional_scale_manager_v1_destroy(struct sb_wp_fractional_scale_manager_v1 *mgr) {
    wl_proxy_marshal_flags((struct wl_proxy *)mgr, SB_WP_FRAC_MGR_DESTROY, NULL,
                           wl_proxy_get_version((struct wl_proxy *)mgr), WL_MARSHAL_FLAG_DESTROY);
}

static inline struct sb_wp_fractional_scale_v1 *sb_wp_fractional_scale_manager_v1_get_fractional_scale(
    struct sb_wp_fractional_scale_manager_v1 *mgr, struct wl_surface *surface
) {
    return (struct sb_wp_fractional_scale_v1 *)wl_proxy_marshal_flags(
        (struct wl_proxy *)mgr, SB_WP_FRAC_MGR_GET_FRACTIONAL_SCALE, &sb_wp_fractional_scale_v1_interface,
        wl_proxy_get_version((struct wl_proxy *)mgr), 0, NULL, surface);
}

static inline int sb_wp_fractional_scale_v1_add_listener(
    struct sb_wp_fractional_scale_v1 *fs,
    const struct sb_wp_fractional_scale_v1_listener *listener, void *data
) {
    return wl_proxy_add_listener((struct wl_proxy *)fs, (void (**)(void))listener, data);
}

static inline void sb_wp_fractional_scale_v1_destroy(struct sb_wp_fractional_scale_v1 *fs) {
    wl_proxy_marshal_flags((struct wl_proxy *)fs, SB_WP_FRAC_SCALE_DESTROY, NULL,
                           wl_proxy_get_version((struct wl_proxy *)fs), WL_MARSHAL_FLAG_DESTROY);
}

// ---- zwlr_layer_shell_v1 / zwlr_layer_surface_v1 (up to v4) ----

enum {
    SB_WLR_LAYER_BACKGROUND = 0,
    SB_WLR_LAYER_BOTTOM     = 1,
    SB_WLR_LAYER_TOP        = 2,
    SB_WLR_LAYER_OVERLAY    = 3,
};

enum {
    SB_WLR_ANCHOR_TOP    = 1,
    SB_WLR_ANCHOR_BOTTOM = 2,
    SB_WLR_ANCHOR_LEFT   = 4,
    SB_WLR_ANCHOR_RIGHT  = 8,
};

enum {
    SB_WLR_KBD_NONE      = 0,
    SB_WLR_KBD_EXCLUSIVE = 1,
    SB_WLR_KBD_ON_DEMAND = 2, // since version 4
};

enum {
    SB_WLR_LAYER_SHELL_GET_LAYER_SURFACE = 0,
    SB_WLR_LAYER_SHELL_DESTROY           = 1, // since version 3

    SB_WLR_LAYER_SURFACE_SET_SIZE         = 0,
    SB_WLR_LAYER_SURFACE_SET_ANCHOR       = 1,
    SB_WLR_LAYER_SURFACE_SET_EXCL_ZONE    = 2,
    SB_WLR_LAYER_SURFACE_SET_MARGIN       = 3,
    SB_WLR_LAYER_SURFACE_SET_KBD_INTERACT = 4,
    SB_WLR_LAYER_SURFACE_GET_POPUP        = 5,
    SB_WLR_LAYER_SURFACE_ACK_CONFIGURE    = 6,
    SB_WLR_LAYER_SURFACE_DESTROY          = 7,
    SB_WLR_LAYER_SURFACE_SET_LAYER        = 8, // since version 2
};

struct sb_zwlr_layer_surface_v1_listener {
    void (*configure)(void *data, struct sb_zwlr_layer_surface_v1 *ls,
                      uint32_t serial, uint32_t width, uint32_t height);
    void (*closed)(void *data, struct sb_zwlr_layer_surface_v1 *ls);
};

static const struct wl_message sb_zwlr_layer_surface_v1_requests[] = {
    { "set_size",                   "uu",   (const struct wl_interface **)sb_wl_null_types },
    { "set_anchor",                 "u",    (const struct wl_interface **)sb_wl_null_types },
    { "set_exclusive_zone",         "i",    (const struct wl_interface **)sb_wl_null_types },
    { "set_margin",                 "iiii", (const struct wl_interface **)sb_wl_null_types },
    { "set_keyboard_interactivity", "u",    (const struct wl_interface **)sb_wl_null_types },
    { "get_popup",                  "o",    (const struct wl_interface **)sb_wl_null_types },
    { "ack_configure",              "u",    (const struct wl_interface **)sb_wl_null_types },
    { "destroy",                    "",     (const struct wl_interface **)sb_wl_null_types },
    { "set_layer",                  "2u",   (const struct wl_interface **)sb_wl_null_types },
};

static const struct wl_message sb_zwlr_layer_surface_v1_events[] = {
    { "configure", "uuu", (const struct wl_interface **)sb_wl_null_types },
    { "closed",    "",    (const struct wl_interface **)sb_wl_null_types },
};

static const struct wl_interface sb_zwlr_layer_surface_v1_interface = {
    "zwlr_layer_surface_v1", 4,
    9, sb_zwlr_layer_surface_v1_requests,
    2, sb_zwlr_layer_surface_v1_events,
};

static const struct wl_interface *const sb_zwlr_layer_shell_get_types[] = {
    &sb_zwlr_layer_surface_v1_interface,
    &wl_surface_interface,
    &wl_output_interface,
    NULL,
    NULL,
};

static const struct wl_message sb_zwlr_layer_shell_v1_requests[] = {
    { "get_layer_surface", "no?ous", (const struct wl_interface **)sb_zwlr_layer_shell_get_types },
    { "destroy",           "3",      (const struct wl_interface **)sb_wl_null_types },
};

static const struct wl_interface sb_zwlr_layer_shell_v1_interface = {
    "zwlr_layer_shell_v1", 4,
    2, sb_zwlr_layer_shell_v1_requests,
    0, NULL,
};

static inline struct sb_zwlr_layer_surface_v1 *sb_zwlr_layer_shell_v1_get_layer_surface(
    struct sb_zwlr_layer_shell_v1 *shell, struct wl_surface *surface,
    struct wl_output *output, uint32_t layer, const char *ns
) {
    return (struct sb_zwlr_layer_surface_v1 *)wl_proxy_marshal_flags(
        (struct wl_proxy *)shell, SB_WLR_LAYER_SHELL_GET_LAYER_SURFACE,
        &sb_zwlr_layer_surface_v1_interface,
        wl_proxy_get_version((struct wl_proxy *)shell), 0,
        NULL, surface, output, layer, ns);
}

static inline void sb_zwlr_layer_shell_v1_destroy(struct sb_zwlr_layer_shell_v1 *shell) {
    uint32_t ver = wl_proxy_get_version((struct wl_proxy *)shell);
    if (ver >= 3u) {
        wl_proxy_marshal_flags((struct wl_proxy *)shell, SB_WLR_LAYER_SHELL_DESTROY, NULL,
                               ver, WL_MARSHAL_FLAG_DESTROY);
    } else {
        wl_proxy_destroy((struct wl_proxy *)shell);
    }
}

static inline int sb_zwlr_layer_surface_v1_add_listener(
    struct sb_zwlr_layer_surface_v1 *ls,
    const struct sb_zwlr_layer_surface_v1_listener *listener, void *data
) {
    return wl_proxy_add_listener((struct wl_proxy *)ls, (void (**)(void))listener, data);
}

static inline void sb_zwlr_layer_surface_v1_set_size(
    struct sb_zwlr_layer_surface_v1 *ls, uint32_t width, uint32_t height
) {
    wl_proxy_marshal_flags((struct wl_proxy *)ls, SB_WLR_LAYER_SURFACE_SET_SIZE, NULL,
                           wl_proxy_get_version((struct wl_proxy *)ls), 0, width, height);
}

static inline void sb_zwlr_layer_surface_v1_set_anchor(struct sb_zwlr_layer_surface_v1 *ls, uint32_t anchor) {
    wl_proxy_marshal_flags((struct wl_proxy *)ls, SB_WLR_LAYER_SURFACE_SET_ANCHOR, NULL,
                           wl_proxy_get_version((struct wl_proxy *)ls), 0, anchor);
}

static inline void sb_zwlr_layer_surface_v1_set_exclusive_zone(struct sb_zwlr_layer_surface_v1 *ls, int32_t zone) {
    wl_proxy_marshal_flags((struct wl_proxy *)ls, SB_WLR_LAYER_SURFACE_SET_EXCL_ZONE, NULL,
                           wl_proxy_get_version((struct wl_proxy *)ls), 0, zone);
}

static inline void sb_zwlr_layer_surface_v1_set_margin(
    struct sb_zwlr_layer_surface_v1 *ls, int32_t top, int32_t right, int32_t bottom, int32_t left
) {
    wl_proxy_marshal_flags((struct wl_proxy *)ls, SB_WLR_LAYER_SURFACE_SET_MARGIN, NULL,
                           wl_proxy_get_version((struct wl_proxy *)ls), 0, top, right, bottom, left);
}

static inline void sb_zwlr_layer_surface_v1_set_keyboard_interactivity(
    struct sb_zwlr_layer_surface_v1 *ls, uint32_t mode
) {
    wl_proxy_marshal_flags((struct wl_proxy *)ls, SB_WLR_LAYER_SURFACE_SET_KBD_INTERACT, NULL,
                           wl_proxy_get_version((struct wl_proxy *)ls), 0, mode);
}

static inline void sb_zwlr_layer_surface_v1_ack_configure(struct sb_zwlr_layer_surface_v1 *ls, uint32_t serial) {
    wl_proxy_marshal_flags((struct wl_proxy *)ls, SB_WLR_LAYER_SURFACE_ACK_CONFIGURE, NULL,
                           wl_proxy_get_version((struct wl_proxy *)ls), 0, serial);
}

static inline void sb_zwlr_layer_surface_v1_destroy(struct sb_zwlr_layer_surface_v1 *ls) {
    wl_proxy_marshal_flags((struct wl_proxy *)ls, SB_WLR_LAYER_SURFACE_DESTROY, NULL,
                           wl_proxy_get_version((struct wl_proxy *)ls), WL_MARSHAL_FLAG_DESTROY);
}

// ---- wp_cursor_shape_manager_v1 / wp_cursor_shape_device_v1 (staging, v1) ----

struct sb_wp_cursor_shape_manager_v1;
struct sb_wp_cursor_shape_device_v1;

enum {
    SB_WP_CURSOR_SHAPE_MGR_DESTROY     = 0,
    SB_WP_CURSOR_SHAPE_MGR_GET_POINTER = 1,
    SB_WP_CURSOR_SHAPE_DEV_DESTROY     = 0,
    SB_WP_CURSOR_SHAPE_DEV_SET_SHAPE   = 1,
    SB_WP_CURSOR_SHAPE_DEFAULT         = 1,
};

static const struct wl_message sb_wp_cursor_shape_device_v1_requests[] = {
    { "destroy",   "",   (const struct wl_interface **)sb_wl_null_types },
    { "set_shape", "uu", (const struct wl_interface **)sb_wl_null_types },
};

static const struct wl_interface sb_wp_cursor_shape_device_v1_interface = {
    "wp_cursor_shape_device_v1", 1,
    2, sb_wp_cursor_shape_device_v1_requests,
    0, NULL,
};

static const struct wl_interface *const sb_wp_cursor_shape_mgr_ptr_types[] = {
    &sb_wp_cursor_shape_device_v1_interface,
    &wl_pointer_interface,
};

static const struct wl_interface *const sb_wp_cursor_shape_mgr_tool_types[] = {
    &sb_wp_cursor_shape_device_v1_interface,
    NULL,
};

static const struct wl_message sb_wp_cursor_shape_manager_v1_requests[] = {
    { "destroy",            "",   (const struct wl_interface **)sb_wl_null_types },
    { "get_pointer",        "no", (const struct wl_interface **)sb_wp_cursor_shape_mgr_ptr_types },
    { "get_tablet_tool_v2", "no", (const struct wl_interface **)sb_wp_cursor_shape_mgr_tool_types },
};

static const struct wl_interface sb_wp_cursor_shape_manager_v1_interface = {
    "wp_cursor_shape_manager_v1", 1,
    3, sb_wp_cursor_shape_manager_v1_requests,
    0, NULL,
};

static inline void sb_wp_cursor_shape_manager_v1_destroy(struct sb_wp_cursor_shape_manager_v1 *mgr) {
    wl_proxy_marshal_flags((struct wl_proxy *)mgr, SB_WP_CURSOR_SHAPE_MGR_DESTROY, NULL,
                           wl_proxy_get_version((struct wl_proxy *)mgr), WL_MARSHAL_FLAG_DESTROY);
}

static inline struct sb_wp_cursor_shape_device_v1 *sb_wp_cursor_shape_manager_v1_get_pointer(
    struct sb_wp_cursor_shape_manager_v1 *mgr, struct wl_pointer *pointer
) {
    return (struct sb_wp_cursor_shape_device_v1 *)wl_proxy_marshal_flags(
        (struct wl_proxy *)mgr, SB_WP_CURSOR_SHAPE_MGR_GET_POINTER,
        &sb_wp_cursor_shape_device_v1_interface,
        wl_proxy_get_version((struct wl_proxy *)mgr), 0, NULL, pointer);
}

static inline void sb_wp_cursor_shape_device_v1_destroy(struct sb_wp_cursor_shape_device_v1 *dev) {
    wl_proxy_marshal_flags((struct wl_proxy *)dev, SB_WP_CURSOR_SHAPE_DEV_DESTROY, NULL,
                           wl_proxy_get_version((struct wl_proxy *)dev), WL_MARSHAL_FLAG_DESTROY);
}

static inline void sb_wp_cursor_shape_device_v1_set_shape(
    struct sb_wp_cursor_shape_device_v1 *dev, uint32_t serial, uint32_t shape
) {
    wl_proxy_marshal_flags((struct wl_proxy *)dev, SB_WP_CURSOR_SHAPE_DEV_SET_SHAPE, NULL,
                           wl_proxy_get_version((struct wl_proxy *)dev), 0, serial, shape);
}
