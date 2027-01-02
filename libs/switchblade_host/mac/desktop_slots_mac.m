// External Metal texture slot bridges (Camera Mirror slot 1) & thumb slots
// (libs/switchblade_host/mac/desktop_slots_mac.m).
#include "desktop_internal.h"
#include <string.h>

uint64_t switchblade_mac_resolve_thumb(
    uint64_t host,
    uint64_t kind,
    const uint8_t *spec,
    uint64_t spec_len,
    uint64_t w_pt_milli,
    uint64_t h_pt_milli,
    uint64_t radius_milli
) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !d->thumbs) return 0;
    float ui_sc = blood_ui_ui_scale(host);
    return switchblade_thumbs_resolve(d->thumbs, kind, spec, spec_len, w_pt_milli, h_pt_milli, radius_milli, d->scale * ui_sc);
}

uint64_t switchblade_mac_evict_thumb(uint64_t host, const uint8_t *path, uint64_t path_len) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !d->thumbs) return 0;
    return switchblade_thumbs_evict(d->thumbs, path, path_len);
}

static void on_camera_permission(void *ctx, bool granted) {
    (void)granted;
    SwitchbladeDesktop *d = (SwitchbladeDesktop *)ctx;
    if (d && desktop_current() == d) desktop_reassert_key(d, false);
}

static void on_camera_frame(void *ctx) {
    SwitchbladeDesktop *d = (SwitchbladeDesktop *)ctx;
    if (!d || desktop_current() != d || !atomic_load(&d->camera_active) || d->host == 0) return;
    (void)blood_ui_post_event(d->host, SWITCHBLADE_EV_TICK, 0u, SWITCHBLADE_TICK_CAMERA_FRAME, 0);
}

static void *desktop_ensure_camera(SwitchbladeDesktop *d) {
    if (!d) return NULL;
    if (!d->camera_ctrl) d->camera_ctrl = gui2_camera_create(on_camera_frame, d);
    return d->camera_ctrl;
}

uint64_t switchblade_mac_camera_start(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d) return 0;
    @autoreleasepool {
        if (!desktop_ensure_camera(d)) return 0;
        (void)blood_ui_clear_external_texture(d->host, SWITCHBLADE_CAMERA_EXTERNAL_SLOT);
        atomic_store(&d->camera_active, true);
        uint32_t st = gui2_camera_start(d->camera_ctrl, d->headless);
        if (d->headless) gui2_camera_sync_to_host(d->camera_ctrl, d->host, true);
        return (uint64_t)st;
    }
}

uint64_t switchblade_mac_camera_request_permission(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || d->headless) return 0;
    @autoreleasepool {
        if (!desktop_ensure_camera(d)) return 0;
        gui2_camera_set_permission_cb(d->camera_ctrl, on_camera_permission);
        (void)blood_ui_clear_external_texture(d->host, SWITCHBLADE_CAMERA_EXTERNAL_SLOT);
        atomic_store(&d->camera_active, true);
        return (uint64_t)gui2_camera_request_permission(d->camera_ctrl);
    }
}

uint64_t switchblade_mac_open_camera_settings(void) {
    @autoreleasepool {
        return desktop_open_pref_pane(@"x-apple.systempreferences:com.apple.preference.security?Privacy_Camera");
    }
}

uint64_t switchblade_mac_camera_stop(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d) return 0;
    atomic_store(&d->camera_active, false);
    (void)blood_ui_clear_external_texture(d->host, SWITCHBLADE_CAMERA_EXTERNAL_SLOT);
    if (d->camera_ctrl) {
        @autoreleasepool { gui2_camera_stop(d->camera_ctrl); }
    }
    return 1uLL;
}

uint64_t switchblade_mac_set_panel_resizable(uint64_t host, uint64_t enabled) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d) return 0;
    if (enabled != 0uLL) d->h_pt = 460u;
    return blood_mac_set_panel_resizable(host, enabled, d->w_pt, 460u);
}

uint64_t switchblade_mac_camera_switch(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !d->camera_ctrl) return 0;
    @autoreleasepool {
        (void)blood_ui_clear_external_texture(d->host, SWITCHBLADE_CAMERA_EXTERNAL_SLOT);
        uint32_t st = gui2_camera_switch(d->camera_ctrl, d->headless);
        if (d->headless) gui2_camera_sync_to_host(d->camera_ctrl, d->host, true);
        return (uint64_t)st;
    }
}

uint64_t switchblade_mac_camera_devices(uint64_t host, uint8_t *buf, uint64_t cap) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !buf || cap == 0) return 0;
    @autoreleasepool {
        return desktop_ensure_camera(d) ? gui2_camera_devices(d->camera_ctrl, d->headless, buf, cap) : 0;
    }
}

uint64_t switchblade_mac_camera_select(uint64_t host, uint64_t index) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d) return 0;
    @autoreleasepool {
        if (!desktop_ensure_camera(d)) return 0;
        (void)blood_ui_clear_external_texture(d->host, SWITCHBLADE_CAMERA_EXTERNAL_SLOT);
        atomic_store(&d->camera_active, true);
        uint32_t st = gui2_camera_select(d->camera_ctrl, index, d->headless);
        if (d->headless) gui2_camera_sync_to_host(d->camera_ctrl, d->host, true);
        return (uint64_t)st;
    }
}

uint64_t switchblade_mac_camera_snap(uint64_t host, const uint8_t *dir, uint64_t dir_len, uint8_t *out_path, uint64_t out_cap) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !d->camera_ctrl) return 0;
    @autoreleasepool {
        uint64_t n = gui2_camera_snap(d->camera_ctrl, dir, dir_len, d->headless, out_path, out_cap);
        if (!d->headless) {
            d->pb_last_change_count = [NSPasteboard generalPasteboard].changeCount;
        }
        return n;
    }
}

uint64_t switchblade_mac_camera_status(uint64_t host, uint8_t *name_buf, uint64_t name_cap) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !d->camera_ctrl) return 0;
    char tmp[128];
    tmp[0] = 0;
    uint32_t st = gui2_camera_status(d->camera_ctrl, tmp, sizeof(tmp));
    uint64_t n = 0;
    if (name_buf && name_cap > 0) {
        n = (uint64_t)g2_utf8_floor((const uint8_t *)tmp, strlen(tmp), (size_t)name_cap);
        if (n > 0) memcpy(name_buf, tmp, (size_t)n);
    }
    return ((uint64_t)st) | (n << 8);
}

uint64_t switchblade_mac_camera_size(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !d->camera_ctrl) return (1280uLL << 32) | 720uLL;
    return gui2_camera_dimensions(d->camera_ctrl);
}

int64_t switchblade_mac_camera_scan_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !d->camera_ctrl || !buf || cap == 0) return 0;
    @autoreleasepool {
        return gui2_camera_scan_read(d->camera_ctrl, buf, cap);
    }
}


uint64_t switchblade_mac_sync_frame(uint64_t host) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d) return 0;
    if (d->camera_ctrl && atomic_load(&d->camera_active)) {
        @autoreleasepool {
            gui2_camera_sync_to_host(d->camera_ctrl, d->host, d->headless);
        }
    }
    if (d->thumbs) {
        switchblade_thumbs_sync(d->thumbs);
    }
    return 1uLL;
}

uint64_t switchblade_mac_present_diag(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host; (void)buf; (void)cap;
    return 0uLL;
}
