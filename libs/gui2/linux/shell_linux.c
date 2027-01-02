#define _GNU_SOURCE
#include "shell_linux_internal.h"
#include "shell_linux_hotkeys_portal.h"
#include "malloc_linux.h"
#include "../../ui/ui_host_table.h"
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static UiHostTable g_shells = UI_HOST_TABLE_INIT;
static _Atomic uint64_t g_active_handle;
#define BORROW_SHELL(var, host) UI_HOST_BORROW(LinuxShell, var, &g_shells, (host))

static void destroy_shell(LinuxShell *s);

static uint64_t register_shell(LinuxShell *s) {
    uint64_t handle = ui_host_table_alloc(&g_shells, s);
    if (!handle) {
        destroy_shell(s);
        return 0;
    }
    atomic_store(&g_active_handle, handle);
    return handle;
}
static _Atomic uint64_t g_last_activity_ns = 0uLL;

uint64_t gui2_linux_shell_idle_secs(void) {
    uint64_t last = atomic_load(&g_last_activity_ns);
    uint64_t now = sb_sh_mono_ns();
    if (last == 0uLL || now <= last) return 0uLL;
    return (now - last) / 1000000000uLL;
}

void gui2_linux_shell_prepare_relaunch(uint64_t host) {
    uint64_t handle = host ? host : atomic_load(&g_active_handle);
    BORROW_SHELL(s, handle);
    if (!s) return;
    if (s->daemon_fd >= 0) {
        close(s->daemon_fd);
        s->daemon_fd = -1;
        if (s->sock_path[0]) {
            unlink(s->sock_path);
            s->sock_path[0] = '\0';
        }
    }
}

static void push_ev(LinuxShell *s, HostEvent ev) {
    if (ev.kind == GUI2_EV_KEY || ev.kind == GUI2_EV_TEXT || ev.kind == GUI2_EV_DOWN ||
        ev.kind == GUI2_EV_UP || ev.kind == GUI2_EV_SCROLL || ev.kind == GUI2_EV_HOTKEY ||
        ev.kind == UI_EV_PREEDIT || ev.kind == UI_EV_COMMIT) {
        atomic_store(&g_last_activity_ns, sb_sh_mono_ns());
    }
    pthread_mutex_lock(&s->inbox_mu);
    (void)sb_sh_inbox_push_locked(s, ev);
    pthread_mutex_unlock(&s->inbox_mu);
}

void sb_sh_push_ev(LinuxShell *s, HostEvent ev) {
    push_ev(s, ev);
}

bool gui2_linux_shell_is_headless(uint64_t host) {
    BORROW_SHELL(s, host);
    return !s || s->headless;
}

bool gui2_linux_shell_is_visible(uint64_t host) {
    BORROW_SHELL(s, host);
    return s && !s->headless && s->visible;
}

// Per-path (or whole-atlas) icon eviction, called from the watcher drains on the main thread so
// unchanged app icons never re-rasterize.
void gui2_linux_shell_evict_icons(uint64_t host, const uint8_t *path, uint32_t len, bool all) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu) return;
    if (all) gui2_linux_gpu_invalidate_all_icons(s->gpu);
    else gui2_linux_gpu_evict_icon_path(s->gpu, path, len);
}

void sb_sh_wake(LinuxShell *s) {
    if (s && s->wake_w >= 0) {
        uint8_t byte = 1;
        ssize_t ignored = write(s->wake_w, &byte, 1);
        (void)ignored;
    }
}

void gui2_linux_shell_post_menu(uint64_t host, int32_t a, int32_t b) {
    uint64_t handle = host ? host : atomic_load(&g_active_handle);
    BORROW_SHELL(s, handle);
    if (!s) return;
    push_ev(s, (HostEvent){ .kind = GUI2_EV_MENU, .a = a, .b = b, .t_ns = sb_sh_mono_ns() });
    sb_sh_wake(s);
}

uint64_t blood_ui_open(uint64_t w, uint64_t h, const uint8_t *title, uint64_t title_len, uint64_t kind) {
    (void)title; (void)title_len;
    signal(SIGPIPE, SIG_IGN);
    (void)sb_malloc_tune();
    atomic_store(&g_last_activity_ns, sb_sh_mono_ns());

    LinuxShell *s = (LinuxShell *)calloc(1, sizeof(LinuxShell));
    if (!s) return 0;
    pthread_mutex_init(&s->inbox_mu, NULL);
    s->daemon_fd = -1;
    s->wake_r = -1;
    s->wake_w = -1;
    s->w_pt = w > 0 ? (uint32_t)w : 750u;
    s->h_pt = h > 0 ? (uint32_t)h : 460u;
    s->base_scale = (kind & UI_WINDOW_SCALE_1X) != 0 ? 1.0f : 2.0f;
    s->ui_scale = 1.0f;
    s->scale = s->base_scale;
    if ((kind & UI_WINDOW_START_HIDDEN) != 0u) s->start_hidden = true;
    if ((kind & UI_WINDOW_HEADLESS_DAEMON) != 0u) {
        s->headless = true;
        s->headless_daemon = true;
        s->single_instance = false;
        s->daemon_mode = false;
    }

    bool want_quit = false;
    sb_sh_parse_cmdline(s, &want_quit);

    if (want_quit) {
        char sp[256];
        if (sb_sh_resolve_daemon_sock_path(sp, sizeof(sp), false)) {
            sb_sh_send_daemon_cmd(sp, "quit\n");
        }
        _exit(0);
    }

    // Single-instance instant summon: if Switchblade daemon is already running, toggle it in <1ms and exit!
    if (s->single_instance && !s->headless) {
        if (!sb_sh_claim_daemon_socket(s)) {
            _exit(0);
        }
    }

    int pfd[2];
    if (pipe(pfd) == 0) {
        fcntl(pfd[0], F_SETFL, O_NONBLOCK);
        fcntl(pfd[1], F_SETFL, O_NONBLOCK);
        fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
        fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
        s->wake_r = pfd[0];
        s->wake_w = pfd[1];
    }

    if (!s->headless) {
        if (getenv("WAYLAND_DISPLAY") && sb_sh_try_wayland(s)) {
            return register_shell(s);
        }
        if (getenv("DISPLAY") && sb_sh_try_xcb(s)) {
            return register_shell(s);
        }
        if (!s->png_path[0]) {
            if (getenv("WAYLAND_DISPLAY") || getenv("DISPLAY")) {
                fprintf(stderr, "switchblade: failed to open a Wayland/X11 window or initialize the GPU renderer (check Vulkan/OpenGL drivers)\n");
            } else {
                fprintf(stderr, "switchblade: no Wayland (WAYLAND_DISPLAY) or X11 (DISPLAY) server found; pass --headless-render <out.png> for offscreen capture\n");
            }
            if (s->daemon_fd >= 0) {
                close(s->daemon_fd);
                if (s->sock_path[0]) unlink(s->sock_path);
            }
            if (s->wake_r >= 0) close(s->wake_r);
            if (s->wake_w >= 0) close(s->wake_w);
            pthread_mutex_destroy(&s->inbox_mu);
            free(s);
            return 0;
        }
    }

    s->headless = true;
    s->single_instance = false;
    s->daemon_mode = false;
    s->visible = true;
    s->kind = GUI2_LINUX_SURFACE_HEADLESS;
    Gui2LinuxSurfaceDesc hd = { .kind = GUI2_LINUX_SURFACE_HEADLESS };
    s->gpu = gui2_linux_gpu_create(&hd, s->w_pt, s->h_pt, s->scale, s->light_mode);
    if (!s->gpu) { destroy_shell(s); return 0; }
    return register_shell(s);
}

uint64_t blood_ui_set_visible(uint64_t host, uint64_t visible) {
    BORROW_SHELL(s, host);
    if (!s || s->headless) return 1;
    bool want = visible != 0;
    if (!s->daemon_mode) {
        if (!want && s->visible) {
            s->visible = false;
            s->closed = true;
            push_ev(s, (HostEvent){ .kind = GUI2_EV_QUIT, .t_ns = sb_sh_mono_ns() });
        }
        return 1;
    }

    if (want && !s->visible) {
        if (!sb_sh_display_show(s)) return 0;
        s->visible = true;
        s->shown_at_ns = sb_sh_mono_ns();
        // app_present encoded frame 0 while s->visible was still false (before host_set_visible), so no
        // buffer was presented onto the new surface yet. Push an immediate redraw + wake so Wayland maps
        // xdg_toplevel and X11 paints frame 0 in 0 ms.
        uint64_t now = s->shown_at_ns;
        push_ev(s, (HostEvent){ .kind = GUI2_EV_RESIZE, .a = (int32_t)(s->w_pt * 16u), .b = (int32_t)(s->h_pt * 16u), .t_ns = now });
        push_ev(s, (HostEvent){ .kind = GUI2_EV_TICK, .a = GUI2_TICK_ANIMATION, .t_ns = now });
        sb_sh_wake(s);
    } else if (!want && s->visible) {
        s->visible = false;
        sb_sh_display_hide(s);
    }
    return 1;
}

static int utf8_cp_at_index(const char *str, int want_ix, uint32_t *out_cp) {
    const uint8_t *p = (const uint8_t *)str;
    int n = 0;
    while (*p) {
        uint8_t c = p[0];
        uint32_t cp = c;
        size_t step = 1;
        if ((c & 0xE0u) == 0xC0u && (p[1] & 0xC0u) == 0x80u) {
            cp = ((uint32_t)(c & 0x1Fu) << 6) | (p[1] & 0x3Fu); step = 2;
        } else if ((c & 0xF0u) == 0xE0u && (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u) {
            cp = ((uint32_t)(c & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu); step = 3;
        } else if ((c & 0xF8u) == 0xF0u && (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u && (p[3] & 0xC0u) == 0x80u) {
            cp = ((uint32_t)(c & 0x07u) << 18) | ((uint32_t)(p[1] & 0x3Fu) << 12) | ((uint32_t)(p[2] & 0x3Fu) << 6) | (p[3] & 0x3Fu); step = 4;
        }
        if (n == want_ix && out_cp) *out_cp = cp;
        p += step;
        n++;
    }
    return n;
}

static uint64_t headless_next_panel_event(LinuxShell *s, HostEvent *ev_buf, uint64_t ev_cap) {
    if (ev_cap < 1) return 0;
    HostEvent ev = { 0 };
    ev.t_ns = 1000000000uLL + (uint64_t)s->script_step * 8333333uLL;
    int step = s->script_step++;
    uint32_t qcp = 0, aqcp = 0;
    int qlen = utf8_cp_at_index(s->headless_query, step, &qcp);
    int downs = s->headless_downs > 0 ? s->headless_downs : 0;
    int pin_n = s->headless_pin ? 1 : 0;
    int pre = qlen + downs + pin_n;
    int act_n = s->headless_actions ? 1 : 0;
    int aqlen = utf8_cp_at_index(s->headless_actions_query, step - pre - act_n, &aqcp);
    int ticks = s->has_headless_ticks ? s->headless_ticks : 16;

    if (step < qlen) {
        ev.kind = GUI2_EV_TEXT; ev.b = (int32_t)qcp;
    } else if (step < qlen + downs) {
        ev.kind = GUI2_EV_KEY; ev.a = 0xF701;
    } else if (pin_n && step == qlen + downs) {
        ev.kind = GUI2_EV_KEY; ev.a = 112; ev.mods = 1u;
    } else if (act_n && step == pre) {
        ev.kind = GUI2_EV_KEY; ev.a = 107; ev.mods = 1u;
    } else if (step < pre + act_n + aqlen) {
        ev.kind = GUI2_EV_TEXT; ev.b = (int32_t)aqcp;
    } else if (step < pre + act_n + aqlen + ticks) {
        ev.kind = GUI2_EV_TICK;
    } else {
        if (s->png_path[0]) gui2_linux_gpu_save_png(s->gpu, s->png_path);
        ev.kind = GUI2_EV_QUIT;
    }
    ev_buf[0] = ev;
    return 1;
}

static _Thread_local bool in_live_callback;

uint64_t blood_ui_poll(uint64_t host, uint64_t wait_ms, HostEvent *ev_buf, uint64_t ev_cap) {
    BORROW_SHELL(s, host);
    if (in_live_callback || !s || !ev_buf || ev_cap == 0) return 0;
    if (s->headless && !s->headless_daemon) return headless_next_panel_event(s, ev_buf, ev_cap);

    sb_sh_display_pump(s);
    sb_sh_handle_daemon_clients(s);

    pthread_mutex_lock(&s->inbox_mu);
    bool empty = (s->head == s->tail);
    pthread_mutex_unlock(&s->inbox_mu);

    if (empty) {
        int timeout_ms = (wait_ms > 2000uLL) ? 2000 : (int)wait_ms;
        if (s->visible && s->animating) timeout_ms = 8;
        else if (s->visible && s->wl_rep.active && s->wl_rep.rate_hz > 0) {
            uint64_t now = sb_sh_mono_ns();
            int64_t rem = (s->wl_rep.next_ns > now) ? (int64_t)((s->wl_rep.next_ns - now) / 1000000uLL) : 1;
            if (rem < 1) rem = 1;
            if (rem < timeout_ms) timeout_ms = (int)rem;
        }
        if (s->visible && s->focus.blur_pending) {
            timeout_ms = sb_sh_focus_clamp_wait_ms(&s->focus, sb_sh_mono_ns(), timeout_ms);
        }
        if (timeout_ms < 1) timeout_ms = 1;

        struct pollfd pfds[4];
        int nfds = 0;
        int disp_idx = -1, daemon_idx = -1, wake_idx = -1, clip_idx = -1;
        int dfd = sb_sh_display_fd(s);
        if (dfd >= 0) {
            disp_idx = nfds;
            pfds[nfds++] = (struct pollfd){ .fd = dfd, .events = POLLIN };
        }
        if (s->daemon_fd >= 0) {
            daemon_idx = nfds;
            pfds[nfds++] = (struct pollfd){ .fd = s->daemon_fd, .events = POLLIN };
        }
        if (s->wake_r >= 0) {
            wake_idx = nfds;
            pfds[nfds++] = (struct pollfd){ .fd = s->wake_r, .events = POLLIN };
        }
        int cfd = s->headless ? -1 : os_lin_clip_watch_prepare(&timeout_ms);
        if (cfd >= 0) { clip_idx = nfds; pfds[nfds++] = (struct pollfd){ .fd = cfd, .events = POLLIN }; }

        bool wl_prepared = sb_sh_wayland_prepare_read(s);

        pthread_mutex_lock(&s->inbox_mu);
        bool still_empty = (s->head == s->tail);
        pthread_mutex_unlock(&s->inbox_mu);
        if (!still_empty) {
            if (wl_prepared) sb_sh_wayland_cancel_read(s);
            goto drain_inbox;
        }

        int r = poll(pfds, (nfds_t)nfds, timeout_ms);
        short disp_revents = (disp_idx >= 0) ? pfds[disp_idx].revents : 0;
        sb_sh_display_finish_poll(s, wl_prepared, r, disp_revents);
        if (r > 0) {
            if (daemon_idx >= 0 && (pfds[daemon_idx].revents & POLLIN)) {
                sb_sh_handle_daemon_clients(s);
            }
            if (wake_idx >= 0 && (pfds[wake_idx].revents & POLLIN)) {
                uint8_t drain[64];
                while (read(s->wake_r, drain, sizeof(drain)) > 0) {}
            }
        } else if (r == 0 && s->visible && s->animating) {
            push_ev(s, (HostEvent){ .kind = GUI2_EV_TICK, .a = GUI2_TICK_ANIMATION, .t_ns = sb_sh_mono_ns() });
        }
        if (!s->headless && os_lin_clip_watch_finish(r > 0 && clip_idx >= 0 ? pfds[clip_idx].revents : 0))
            push_ev(s, (HostEvent){ .kind = GUI2_EV_TICK, .a = SWITCHBLADE_TICK_CLIPBOARD, .t_ns = sb_sh_mono_ns() });
    }

drain_inbox:;
    uint64_t out = 0;
    pthread_mutex_lock(&s->inbox_mu);
    while (out < ev_cap && s->head != s->tail) {
        ev_buf[out++] = s->inbox[s->head];
        s->head = (s->head + 1u) % INBOX_CAP;
    }
    pthread_mutex_unlock(&s->inbox_mu);
    return out;
}

uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    BORROW_SHELL(s, host);
    if (!s) return 0;
    push_ev(s, (HostEvent){ .kind = (uint32_t)kind, .mods = (uint32_t)mods, .a = (int32_t)a, .b = (int32_t)b, .t_ns = sb_sh_mono_ns() });
    sb_sh_wake(s);
    return 1;
}

uint64_t blood_ui_set_min_size(uint64_t host, float min_w_pt, float min_h_pt) {
    BORROW_SHELL(s, host);
    if (!s || !isfinite(min_w_pt) || !isfinite(min_h_pt)) return 0;
    s->min_w_pt = fminf(fmaxf(0.0f, min_w_pt), 16384.0f);
    s->min_h_pt = fminf(fmaxf(0.0f, min_h_pt), 16384.0f);
    return 1;
}

uint64_t blood_ui_poll_live(
    uint64_t host, uint64_t wait_ms, HostEvent *ev_buf, uint64_t ev_cap,
    UiLiveEventFn on_live, uint64_t ctx
) {
    uint64_t n = blood_ui_poll(host, wait_ms, ev_buf, ev_cap);
    if (!on_live) return n;
    uint64_t out = 0;
    for (uint64_t i = 0; i < n; i++) {
        HostEvent ev = ev_buf[i];
        if (ev.kind == GUI2_EV_RESIZE) {
            BORROW_SHELL(s, host);
            if (!s) break;
            float rw = fmaxf(fmaxf(10.0f, s->min_w_pt), (float)ev.a / 16.0f);
            float rh = fmaxf(fmaxf(10.0f, s->min_h_pt), (float)ev.b / 16.0f);
            if (rw > 16384.0f) rw = 16384.0f;
            if (rh > 16384.0f) rh = 16384.0f;
            uint32_t w = (uint32_t)lroundf(rw), h = (uint32_t)lroundf(rh);
            if (w != s->w_pt || h != s->h_pt) {
                s->w_pt = w;
                s->h_pt = h;
                if (s->gpu) gui2_linux_gpu_resize(s->gpu, w, h, s->scale);
            }
            ev.a = (int32_t)lroundf(rw * 16.0f);
            ev.b = (int32_t)lroundf(rh * 16.0f);
            UI_HOST_END_BORROW(s);
            in_live_callback = true;
            uint64_t handled = on_live(host, &ev, ctx);
            in_live_callback = false;
            if (handled) continue;
        }
        ev_buf[out++] = ev;
    }
    return out;
}

uint64_t blood_ui_read_pixels(uint64_t host, uint8_t *dst, uint64_t dst_cap) {
    BORROW_SHELL(s, host);
    return s ? gui2_linux_gpu_read_pixels(s->gpu, dst, dst_cap) : 0;
}

uint64_t blood_ui_present_frame(
    uint64_t host, const QuadInst *quads, uint64_t quad_count, const TriInst *tris, uint64_t tri_count,
    const IconRun *icons, uint64_t icon_count, const TextRun *runs, uint64_t run_count,
    const uint8_t *text_bytes, uint64_t text_len, const StrokeInst *strokes, uint64_t stroke_count,
    const ImageInst *images, uint64_t image_count, const ClipRect *clips, uint64_t clip_count,
    uint64_t flags, uint64_t sidebar_w_milli
) {
    (void)sidebar_w_milli;
    BORROW_SHELL(s, host);
    if (!s || !s->gpu) return 0;
    s->animating = (flags & 1u) != 0u;
    if (!s->headless && !s->visible && (flags & UI_PRESENT_OFFSCREEN) == 0u) return 0;
    uint64_t us = gui2_linux_gpu_render(
        s->gpu, quads, (uint32_t)quad_count, tris, tri_count,
        icons, (uint32_t)icon_count,
        runs, (uint32_t)run_count,
        text_bytes, text_len,
        strokes, stroke_count, images, image_count, clips, clip_count,
        s->png_path[0] != '\0'
    );
    sb_sh_display_flush_present(s);
    return us;
}

uint64_t blood_ui_set_glass(uint64_t host, const GlassKnobs *knobs, uint64_t count) {
    BORROW_SHELL(s, host);
    if (!s || !knobs || count == 0) return 0;
    s->light_mode = (knobs[0].appearance == GlassAppearance_Light);
    if (s->gpu) gui2_linux_gpu_set_light_bg(s->gpu, s->light_mode);
    return 1;
}

uint64_t blood_ui_evict_icon(uint64_t host, const uint8_t *key, uint64_t key_len) {
    gui2_linux_shell_evict_icons(host, key, (uint32_t)key_len, key_len == 0);
    return 1;
}

uint64_t blood_ui_screenshot(uint64_t host, const uint8_t *path, uint64_t path_len) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu || !path || path_len == 0 || path_len >= 4096u) return 0;
    char cpath[4096];
    memcpy(cpath, path, (size_t)path_len);
    cpath[path_len] = '\0';
    return gui2_linux_gpu_save_png(s->gpu, cpath) ? 1u : 0u;
}

uint64_t blood_ui_toggle_fullscreen(uint64_t host) { (void)host; return 0; }
uint64_t blood_ui_font(uint64_t host, uint64_t face, const uint8_t *spec, uint64_t spec_len, uint64_t weight) {
    (void)host; (void)face; (void)spec; (void)spec_len; (void)weight; return 0;
}
uint64_t blood_ui_image(uint64_t host, uint64_t image, const uint8_t *rgba, uint64_t rgba_len, uint64_t w, uint64_t h) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu || image > UINT32_MAX || w > UINT32_MAX || h > UINT32_MAX) return 0;
    return gui2_linux_gpu_upload_image(s->gpu, (uint32_t)image, rgba, rgba_len, (uint32_t)w, (uint32_t)h);
}
uint64_t blood_ui_image_release(uint64_t host, uint64_t image) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu || image == 0 || image > UINT32_MAX) return 0;
    gui2_linux_gpu_release_image(s->gpu, (uint32_t)image);
    return 1;
}
uint64_t blood_ui_upload_external_pixels(uint64_t host, uint64_t slot, const uint8_t *pixels, uint64_t pixels_len, uint64_t w, uint64_t h, uint64_t row_bytes, uint64_t order) {
    (void)host; (void)slot; (void)pixels; (void)pixels_len; (void)w; (void)h; (void)row_bytes; (void)order; return 0;
}
uint64_t blood_ui_clear_external_texture(uint64_t host, uint64_t slot) { (void)host; (void)slot; return 0; }
uint64_t blood_ui_panel_has_key_focus(uint64_t host) { (void)host; return 1; }
uint64_t blood_ui_panel_origin(uint64_t host, float *xy_out, uint64_t xy_cap) { (void)host; (void)xy_out; (void)xy_cap; return 0; }
uint64_t blood_ui_set_panel_origin(uint64_t host, float x, float y) { (void)host; (void)x; (void)y; return 0; }
uint64_t blood_ui_set_ui_scale(uint64_t host, uint64_t scale_milli) {
    BORROW_SHELL(s, host);
    if (!s || scale_milli == 0uLL) return 0u;
    if (scale_milli < 750uLL) scale_milli = 750uLL;
    if (scale_milli > 1600uLL) scale_milli = 1600uLL;
    float next_ui = (float)scale_milli / 1000.0f;
    if (fabsf(next_ui - s->ui_scale) < 0.0005f) return 1u;
    s->ui_scale = next_ui;
    float base = s->base_scale > 0.0f ? s->base_scale : 2.0f;
    s->scale = base * s->ui_scale;
    if (!s->headless) sb_sh_display_apply_scale(s);
    if (s->gpu && (s->headless || s->visible)) {
        gui2_linux_gpu_resize(s->gpu, s->w_pt, s->h_pt, s->scale);
    }
    if (!s->headless && s->visible) {
        push_ev(s, (HostEvent){ .kind = GUI2_EV_TICK, .a = GUI2_TICK_ANIMATION, .t_ns = sb_sh_mono_ns() });
        sb_sh_wake(s);
    }
    return 1u;
}
float blood_ui_ui_scale(uint64_t host) {
    BORROW_SHELL(s, host);
    return (s && s->ui_scale > 0.0f) ? s->ui_scale : 1.0f;
}

static void shell_apply_logical_size(LinuxShell *s, uint32_t w_pt, uint32_t h_pt, bool defer_commit) {
    if (w_pt < 16u) w_pt = 16u;
    if (w_pt > 16384u) w_pt = 16384u;
    if (h_pt < 16u) h_pt = 16u;
    if (h_pt > 16384u) h_pt = 16384u;
    if (w_pt == s->w_pt && h_pt == s->h_pt) return;
    s->w_pt = w_pt;
    s->h_pt = h_pt;
    if (!s->headless) sb_sh_display_apply_size(s, false, defer_commit);
    if (s->gpu && (s->headless || s->visible)) {
        gui2_linux_gpu_resize(s->gpu, s->w_pt, s->h_pt, s->scale);
    }
}

void gui2_linux_shell_set_logical_size(uint64_t host, uint32_t w_pt, uint32_t h_pt) {
    BORROW_SHELL(s, host);
    if (!s || w_pt == 0u || h_pt == 0u) return;
    shell_apply_logical_size(s, w_pt, h_pt, false);
}

uint64_t gui2_linux_shell_set_ime_cursor(uint64_t host, const UiImeCursor *cursor, uint64_t count) {
    BORROW_SHELL(s, host);
    if (!s || !cursor || count == 0uLL) return 0uLL;
    pthread_mutex_lock(&s->inbox_mu);
    sb_ime_set_cursor(&s->ime, cursor[0]);
    pthread_mutex_unlock(&s->inbox_mu);
    if (!s->headless) sb_sh_display_ime_cursor(s);
    return 1uLL;
}

uint64_t gui2_linux_shell_ime_preedit(uint64_t host, uint8_t *out, uint64_t out_cap) {
    BORROW_SHELL(s, host);
    if (!s || !out || out_cap == 0uLL) return 0uLL;
    size_t cap = out_cap > (uint64_t)UI_IME_BUF_CAP ? (size_t)UI_IME_BUF_CAP : (size_t)out_cap;
    pthread_mutex_lock(&s->inbox_mu);
    size_t n = sb_ime_read_preedit(&s->ime, out, cap);
    pthread_mutex_unlock(&s->inbox_mu);
    if (n > 0u) atomic_store(&g_last_activity_ns, sb_sh_mono_ns());
    return (uint64_t)n;
}

uint64_t gui2_linux_shell_ime_commit(uint64_t host, uint8_t *out, uint64_t out_cap) {
    BORROW_SHELL(s, host);
    if (!s || !out || out_cap == 0uLL) return 0uLL;
    size_t cap = out_cap > (uint64_t)UI_IME_BUF_CAP ? (size_t)UI_IME_BUF_CAP : (size_t)out_cap;
    pthread_mutex_lock(&s->inbox_mu);
    size_t n = sb_ime_pop_commit(&s->ime, out, cap);
    pthread_mutex_unlock(&s->inbox_mu);
    if (n > 0u) atomic_store(&g_last_activity_ns, sb_sh_mono_ns());
    return (uint64_t)n;
}

uint64_t gui2_linux_shell_set_panel_height(uint64_t host, uint64_t h_pt, bool sync_tx) {
    BORROW_SHELL(s, host);
    if (!s) return 0uLL;
    uint32_t next_h = sb_sh_clamp_panel_height(h_pt);
    shell_apply_logical_size(s, s->w_pt, next_h, sync_tx);
    return 1uLL;
}

uint64_t blood_ui_reload_shaders(uint64_t host, const uint8_t *msl_src, uint64_t msl_len) { (void)host; (void)msl_src; (void)msl_len; return 0; }
uint64_t blood_ui_shader_reload_status(uint64_t host, uint8_t *msg_out, uint64_t msg_cap) { (void)host; (void)msg_out; (void)msg_cap; return 0; }

// Keep HostText's widths and line metrics on the same quantized font.
static uint16_t text_size_milli(float pt) {
    if (!(pt > 0.0f) || !isfinite(pt)) return 0u;
    return (uint16_t)fminf(65535.0f, fmaxf(1.0f, roundf(pt * 16.0f)));
}

float blood_ui_measure_text(uint64_t host, const uint8_t *text, uint64_t text_len, float size_pt, uint64_t weight, const uint8_t *family, uint64_t family_len) {
    (void)family; (void)family_len;
    uint16_t size_milli = text_size_milli(size_pt);
    if (!size_milli || !text || text_len > UINT32_MAX) return 0.0f;
    if (weight >= UINT8_MAX) weight = 0;
    BORROW_SHELL(s, host);
    if (!s || !s->gpu) return 0.0f;
    uint64_t milli = gui2_linux_gpu_measure_milli(s->gpu, text, (uint32_t)text_len, size_milli, (uint8_t)weight);
    return (float)milli / 16.0f;
}

uint64_t gui2_linux_shell_field_offsets(
    uint64_t host, const uint8_t *text, uint64_t len, float size,
    uint64_t face, const uint64_t *bytes, uint64_t count, float *out, uint64_t cap
) {
    uint16_t size_milli = text_size_milli(size);
    if (!size_milli || !text || len > UINT32_MAX) return 0;
    if (face >= UINT8_MAX) face = 0;
    BORROW_SHELL(s, host);
    if (!s || !s->gpu) return 0;
    return gui2_linux_gpu_field_offsets(s->gpu, text, (uint32_t)len, size_milli, (uint8_t)face, bytes, count, out, cap);
}

uint64_t blood_ui_font_metrics(uint64_t host, float size_pt, uint64_t face, float *out, uint64_t out_cap) {
    uint16_t sm = text_size_milli(size_pt);
    if (!out || out_cap < 4 || !sm || face > UINT32_MAX) return 0;
    BORROW_SHELL(s, host);
    if (!s || !s->gpu) return 0;
    uint8_t slot = face < UINT8_MAX ? (uint8_t)face : 0;
    return gui2_linux_gpu_metrics(s->gpu, sm, slot, out) ? 4 : 0;
}

float switchblade_mac_measure_text_active(const uint8_t *text, uint64_t text_len, float size_pt, uint64_t weight) {
    uint16_t size_milli = text_size_milli(size_pt);
    if (!size_milli || !text || text_len > UINT32_MAX) return 0.0f;
    if (weight >= UINT8_MAX) weight = 0;
    uint64_t handle = atomic_load(&g_active_handle);
    BORROW_SHELL(s, handle);
    if (!s || !s->gpu) return (float)text_len * size_pt * 0.55f;
    uint64_t milli = gui2_linux_gpu_measure_milli(s->gpu, text, (uint32_t)text_len, size_milli, (uint8_t)weight);
    return (float)milli / 16.0f;
}

uint64_t switchblade_mac_set_glass_knobs(uint64_t host, const SwitchbladeGlassKnobs *knobs, uint64_t count) {
    BORROW_SHELL(s, host);
    if (!s || !knobs || count == 0) return 0;
    sb_sh_apply_glass_knobs(s, &knobs[0]); return 1;
}
uint64_t switchblade_mac_read_glass_knobs(uint64_t host, SwitchbladeGlassKnobs *knobs, uint64_t cap) {
    BORROW_SHELL(s, host);
    if (!s || !s->has_knobs || !knobs || cap == 0) return 0;
    knobs[0] = s->knobs; return 1;
}
uint64_t switchblade_mac_attach_panel(uint64_t host, uint64_t corner_radius_milli, uint64_t start_hidden) {
    (void)host; (void)corner_radius_milli; (void)start_hidden; return 1;
}
uint64_t switchblade_mac_on_set_visible(uint64_t host, uint64_t visible) {
    if (visible) gui2_linux_theme_refresh(host);
    return 1;
}
uint64_t switchblade_mac_detach_panel(uint64_t host) {
    (void)switchblade_mac_watch_stop(host);
    return 1;
}
uint64_t switchblade_mac_should_suppress_blur(uint64_t host) { (void)host; return 0; }
uint64_t switchblade_mac_start_drag(uint64_t host) { (void)host; return 0; }
uint64_t switchblade_mac_start_file_drag(uint64_t host, const uint8_t *path, uint64_t path_len) { (void)host; (void)path; (void)path_len; return 0; }
uint64_t switchblade_mac_reset_panel_position(uint64_t host) {
    BORROW_SHELL(s, host);
    if (!s) return 0;
    if (s->headless) return 1;
    if (s->kind == GUI2_LINUX_SURFACE_XCB && s->xcb_conn && s->xcb_win) {
        sb_sh_display_apply_size(s, true, false);
        return 1;
    }
    return (s->kind == GUI2_LINUX_SURFACE_WAYLAND && s->wl_layer_surf) ? 1 : 0;
}
uint64_t switchblade_mac_headless_step(uint64_t host) { (void)host; return 0; }
uint64_t switchblade_mac_sync_frame(uint64_t host) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu) return 0;
    gui2_linux_gpu_thumbs_sync(s->gpu);
    return 1;
}
uint64_t switchblade_mac_resolve_thumb(uint64_t host, uint64_t kind, const uint8_t *spec, uint64_t spec_len, uint64_t w_pt_milli, uint64_t h_pt_milli, uint64_t radius_milli) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu) return 0;
    return gui2_linux_gpu_resolve_thumb(s->gpu, host, kind, spec, spec_len, w_pt_milli, h_pt_milli, radius_milli, s->scale);
}
uint64_t switchblade_mac_evict_thumb(uint64_t host, const uint8_t *path, uint64_t path_len) {
    BORROW_SHELL(s, host);
    if (!s || !s->gpu) return 0;
    return gui2_linux_gpu_evict_thumb(s->gpu, path, path_len);
}

static void on_portal_hotkey(void *ctx, uint32_t id) {
    LinuxShell *s = (LinuxShell *)ctx;
    if (!s || id == 0u) return;
    push_ev(s, (HostEvent){ .kind = GUI2_EV_HOTKEY, .a = (int32_t)id, .t_ns = sb_sh_mono_ns() });
    sb_sh_wake(s);
}
static void on_portal_hotkey_status(void *ctx, uint32_t id, bool bound) {
    LinuxShell *s = (LinuxShell *)ctx;
    if (!s || id == 0u || id > (uint32_t)INT32_MAX) return;
    int32_t b = id == 1u ? (bound ? 1 : 0) : (bound ? (int32_t)id : -(int32_t)id);
    push_ev(s, (HostEvent){ .kind = GUI2_EV_MENU, .a = SWITCHBLADE_MENU_HOTKEY_STATUS, .b = b, .t_ns = sb_sh_mono_ns() });
    sb_sh_wake(s);
}

static SbHotkeyMgr *ensure_hotkey_mgr(LinuxShell *s) {
    if (!s->hk) {
        s->hk = (SbHotkeyMgr *)calloc(1, sizeof(SbHotkeyMgr));
        if (s->hk) s->hk->recording = s->hk_recording;
    }
    return s->hk;
}

static void shutdown_hotkeys(LinuxShell *s) {
    if (!s || !s->hk) return;
    if (s->hk->portal) {
        sb_hk_portal_destroy(s->hk->portal);
        s->hk->portal = NULL;
    }
    if (s->kind == GUI2_LINUX_SURFACE_XCB && s->xcb_conn && s->xcb_root) {
        SbHkXcbCtx ctx = { .conn = s->xcb_conn, .root = s->xcb_root };
        SbHkX11Ops ops = sb_hk_xcb_ops(&ctx);
        sb_hk_x11_ungrab_all(s->hk, &ops);
    }
    free(s->hk);
    s->hk = NULL;
}

uint64_t blood_ui_register_hotkey(uint64_t host, uint64_t id, uint64_t key_code, uint64_t mods) {
    BORROW_SHELL(s, host);
    if (!s || s->headless) return 0uLL;
    SbHotkeyMgr *mgr = ensure_hotkey_mgr(s);
    if (!mgr) return 0uLL;
    if (s->kind == GUI2_LINUX_SURFACE_XCB && s->xcb_conn && s->xcb_root && s->xkb_map) {
        SbHkXcbCtx ctx = { .conn = s->xcb_conn, .root = s->xcb_root };
        SbHkX11Ops ops = sb_hk_xcb_ops(&ctx);
        return sb_hk_x11_register(mgr, &ops, s->xkb_map, id, key_code, mods) ? 1uLL : 0uLL;
    }
    if (s->kind == GUI2_LINUX_SURFACE_WAYLAND) {
        return sb_hk_portal_register_ex(mgr, NULL, on_portal_hotkey, s, on_portal_hotkey_status, s, id, key_code, mods) ? 1uLL : 0uLL;
    }
    return 0uLL;
}

uint64_t blood_ui_unregister_hotkey(uint64_t host, uint64_t id) {
    BORROW_SHELL(s, host);
    if (!s || !s->hk) return 0uLL;
    if (s->kind == GUI2_LINUX_SURFACE_XCB && s->xcb_conn && s->xcb_root) {
        SbHkXcbCtx ctx = { .conn = s->xcb_conn, .root = s->xcb_root };
        SbHkX11Ops ops = sb_hk_xcb_ops(&ctx);
        return sb_hk_x11_unregister(s->hk, &ops, id) ? 1uLL : 0uLL;
    }
    if (s->kind == GUI2_LINUX_SURFACE_WAYLAND) {
        return sb_hk_portal_unregister(s->hk, id) ? 1uLL : 0uLL;
    }
    return 0uLL;
}

uint64_t switchblade_mac_set_hotkey_recorder(uint64_t host, uint64_t enabled) {
    BORROW_SHELL(s, host);
    if (!s || s->headless) return 0uLL;
    bool rec = enabled != 0uLL;
    s->hk_recording = rec;
    if (s->hk) {
        if (s->kind == GUI2_LINUX_SURFACE_XCB && s->xcb_conn && s->xcb_root) {
            SbHkXcbCtx ctx = { .conn = s->xcb_conn, .root = s->xcb_root };
            SbHkX11Ops ops = sb_hk_xcb_ops(&ctx);
            sb_hk_x11_set_recording(s->hk, &ops, s->xkb_map, rec);
        } else if (s->kind == GUI2_LINUX_SURFACE_WAYLAND) {
            sb_hk_portal_set_recording(s->hk, rec);
        } else {
            s->hk->recording = rec;
        }
    }
    return 1uLL;
}

uint64_t switchblade_mac_read_hotkey_trigger(uint64_t host, uint64_t id, uint8_t *buf, uint64_t cap) {
    BORROW_SHELL(s, host);
    if (!s || s->headless || s->kind != GUI2_LINUX_SURFACE_WAYLAND || !s->hk || id > UINT32_MAX) return 0uLL;
    return sb_hk_portal_read_trigger(s->hk, (uint32_t)id, buf, cap);
}
uint64_t switchblade_mac_read_summon_hotkey(uint64_t host, uint8_t *buf, uint64_t cap) { return switchblade_mac_read_hotkey_trigger(host, 1uLL, buf, cap); }

static void destroy_shell(LinuxShell *s) {
    // Join the portal thread and release X11 grabs before closing wake_w, display, or inbox_mu.
    shutdown_hotkeys(s);
    if (s->daemon_fd >= 0) {
        close(s->daemon_fd);
        if (s->sock_path[0]) unlink(s->sock_path);
    }
    if (s->wake_r >= 0) close(s->wake_r);
    if (s->wake_w >= 0) close(s->wake_w);
    if (s->gpu) gui2_linux_gpu_destroy(s->gpu);
    sb_sh_display_cleanup(s);
    pthread_mutex_destroy(&s->inbox_mu);
    free(s);
}

static void wake_for_close(void *ptr) { sb_sh_wake(ptr); }

uint64_t blood_ui_close(uint64_t host) {
    LinuxShell *s = ui_host_table_release(&g_shells, host, wake_for_close);
    if (!s) return 0;
    uint64_t active = host;
    atomic_compare_exchange_strong(&g_active_handle, &active, 0);
    // Join the watcher and cancel in-flight HTTP before closing the wake pipe and mutex.
    (void)switchblade_mac_watch_stop(host);
    switchblade_http_shutdown(host);
    destroy_shell(s);
    return 1;
}
