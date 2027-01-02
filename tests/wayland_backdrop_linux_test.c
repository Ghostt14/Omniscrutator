// Unit tests for multi-output Wayland wl_output tracking and per-output LAYER_OVERLAY
// click-away backdrops in shell_linux_wayland.h (no display required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/wayland_backdrop_linux_test.c \
//     $(pkg-config --cflags --libs wayland-client xcb) -lm \
//     -o .build/wayland_backdrop_linux_test && .build/wayland_backdrop_linux_test
#define _GNU_SOURCE
#include "shell_linux_wayland.h"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// ---- Minimal shell/GPU stubs required by shell_linux_wayland.h ----

static uint32_t g_clip_ticks = 0u;
void sb_sh_push_ev(LinuxShell *s, HostEvent ev) {
    (void)s;
    if (ev.kind == GUI2_EV_TICK && ev.a == SWITCHBLADE_TICK_CLIPBOARD) g_clip_ticks++;
}
void sb_sh_display_apply_size(LinuxShell *s, bool recenter, bool defer_commit) {
    (void)s; (void)recenter; (void)defer_commit;
}
void gui2_linux_gpu_resize(Gui2LinuxGpu *g, uint32_t w, uint32_t h, float sc) {
    (void)g; (void)w; (void)h; (void)sc;
}

// ---- Fake libwayland proxy runtime (overrides shared-lib symbols) ----

#define MAX_FAKE_PROXIES 512u

typedef struct FakeProxy {
    const struct wl_interface *iface;
    uint32_t                   version;
    bool                       alive;
    bool                       released;
    bool                       raw_destroyed;
    uint32_t                   create_seq;
    uint32_t                   destroy_seq;
    uint32_t                   first_commit_seq;
    uint32_t                   commits;
    const void                *listener;
    void                      *listener_data;
    // Recorded request arguments
    void                      *surface_arg;
    void                      *output_arg;
    uint32_t                   layer_arg;
    char                       ns[64];
    void                      *attached_buf;
    int32_t                    dest_w;
    int32_t                    dest_h;
    uint32_t                   kbd_mode;
    uint32_t                   kbd_set_count;
    uint32_t                   acked_serial;
} FakeProxy;

static FakeProxy g_proxies[MAX_FAKE_PROXIES];
static uint32_t  g_nproxies = 0u;
static uint32_t  g_seq = 0u;
static uint32_t  g_flushes = 0u;
static int       g_fail_layer_surface_on = 0; // 1-based index of get_layer_surface call to fail
static int       g_layer_surface_calls = 0;

static void fake_reset(void) {
    memset(g_proxies, 0, sizeof(g_proxies));
    g_nproxies = 0u;
    g_seq = 0u;
    g_flushes = 0u;
    g_fail_layer_surface_on = 0;
    g_layer_surface_calls = 0;
}

static FakeProxy *fake_alloc(const struct wl_interface *iface, uint32_t ver) {
    assert(g_nproxies < MAX_FAKE_PROXIES);
    FakeProxy *p = &g_proxies[g_nproxies++];
    memset(p, 0, sizeof(*p));
    p->iface = iface;
    p->version = ver;
    p->alive = true;
    p->create_seq = ++g_seq;
    return p;
}

static FakeProxy *as_fake(void *ptr) {
    assert(ptr != NULL);
    FakeProxy *p = (FakeProxy *)ptr;
    assert(p >= g_proxies && p < g_proxies + g_nproxies);
    return p;
}

static uint32_t fake_count_alive(const struct wl_interface *iface) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < g_nproxies; i++) {
        if (g_proxies[i].alive && (!iface || g_proxies[i].iface == iface)) n++;
    }
    return n;
}

uint32_t wl_proxy_get_version(struct wl_proxy *proxy) {
    FakeProxy *p = as_fake(proxy);
    assert(p->alive);
    return p->version;
}

int wl_proxy_add_listener(struct wl_proxy *proxy, void (**implementation)(void), void *data) {
    FakeProxy *p = as_fake(proxy);
    assert(p->alive);
    p->listener = (const void *)implementation;
    p->listener_data = data;
    return 0;
}

void wl_proxy_destroy(struct wl_proxy *proxy) {
    FakeProxy *p = as_fake(proxy);
    assert(p->alive);
    p->alive = false;
    p->raw_destroyed = true;
    p->destroy_seq = ++g_seq;
}

struct wl_proxy *wl_proxy_marshal_flags(
    struct wl_proxy *proxy, uint32_t opcode, const struct wl_interface *interface,
    uint32_t version, uint32_t flags, ...
) {
    FakeProxy *p = as_fake(proxy);
    assert(p->alive);

    va_list ap;
    va_start(ap, flags);

    FakeProxy *ret = NULL;
    if (p->iface == &sb_zwlr_layer_shell_v1_interface &&
        opcode == SB_WLR_LAYER_SHELL_GET_LAYER_SURFACE) {
        g_layer_surface_calls++;
        (void)va_arg(ap, void *); // new_id placeholder
        void *surf = va_arg(ap, void *);
        void *out = va_arg(ap, void *);
        uint32_t layer = va_arg(ap, uint32_t);
        const char *ns = va_arg(ap, const char *);
        if (g_fail_layer_surface_on != g_layer_surface_calls) {
            ret = fake_alloc(interface, version);
            ret->surface_arg = surf;
            ret->output_arg = out;
            ret->layer_arg = layer;
            snprintf(ret->ns, sizeof(ret->ns), "%s", ns ? ns : "");
        }
    } else if (interface != NULL) {
        ret = fake_alloc(interface, version);
    } else if (p->iface == &wl_surface_interface) {
        if (opcode == WL_SURFACE_ATTACH) {
            p->attached_buf = va_arg(ap, void *);
        } else if (opcode == WL_SURFACE_COMMIT) {
            p->commits++;
            if (p->first_commit_seq == 0u) p->first_commit_seq = ++g_seq;
        }
    } else if (p->iface == &sb_wp_viewport_interface && opcode == SB_WP_VIEWPORT_SET_DEST) {
        p->dest_w = va_arg(ap, int32_t);
        p->dest_h = va_arg(ap, int32_t);
    } else if (p->iface == &sb_zwlr_layer_surface_v1_interface) {
        if (opcode == SB_WLR_LAYER_SURFACE_SET_KBD_INTERACT) {
            p->kbd_mode = va_arg(ap, uint32_t);
            p->kbd_set_count++;
        } else if (opcode == SB_WLR_LAYER_SURFACE_ACK_CONFIGURE) {
            p->acked_serial = va_arg(ap, uint32_t);
        }
    } else if (p->iface == &wl_output_interface && opcode == WL_OUTPUT_RELEASE) {
        p->released = true;
    } else if (p->iface == &wl_data_device_interface && opcode == WL_DATA_DEVICE_RELEASE) {
        p->released = true;
    } else if (p->iface == &wl_data_offer_interface && opcode == WL_DATA_OFFER_RECEIVE) {
        const char *mime = va_arg(ap, const char *);
        int fd = va_arg(ap, int);
        snprintf(p->ns, sizeof(p->ns), "%s", mime ? mime : "");
        p->dest_w = fd;
    }

    va_end(ap);

    if (flags & WL_MARSHAL_FLAG_DESTROY) {
        p->alive = false;
        p->destroy_seq = ++g_seq;
    }
    return (struct wl_proxy *)ret;
}

int wl_display_flush(struct wl_display *display) {
    (void)display;
    g_flushes++;
    return 0;
}

// ---- Helpers ----

static void init_shell(LinuxShell *s, uint32_t layer_shell_ver) {
    fake_reset();
    memset(s, 0, sizeof(*s));
    s->daemon_mode = true;
    s->visible = true;
    s->wl_out_scale = 1;
    s->wl_dpy = (struct wl_display *)fake_alloc(&wl_display_interface, 1u);
    s->wl_reg = (struct wl_registry *)fake_alloc(&wl_registry_interface, 1u);
    s->wl_comp = (struct wl_compositor *)fake_alloc(&wl_compositor_interface, 4u);
    s->wl_shm = (struct wl_shm *)fake_alloc(&wl_shm_interface, 1u);
    s->wl_viewporter = (struct sb_wp_viewporter *)fake_alloc(&sb_wp_viewporter_interface, 1u);
    s->wl_layer_shell = (struct sb_zwlr_layer_shell_v1 *)fake_alloc(&sb_zwlr_layer_shell_v1_interface, layer_shell_ver);
    s->wl_layer_shell_ver = layer_shell_ver;
}

static void send_backdrop_cfg(SbWlBackdrop *b, uint32_t serial, uint32_t w, uint32_t h) {
    FakeProxy *lp = as_fake(b->layer);
    assert(lp->alive && lp->listener != NULL);
    const struct sb_zwlr_layer_surface_v1_listener *l = lp->listener;
    l->configure(lp->listener_data, b->layer, serial, w, h);
}

static void send_backdrop_closed(struct sb_zwlr_layer_surface_v1 *ls) {
    FakeProxy *lp = as_fake(ls);
    const struct sb_zwlr_layer_surface_v1_listener *l = lp->listener;
    l->closed(lp->listener_data, ls);
}

static void send_output_scale(SbWlOutput *o, int32_t factor) {
    FakeProxy *op = as_fake(o->proxy);
    const struct wl_output_listener *l = op->listener;
    l->scale(op->listener_data, o->proxy, factor);
}

static uint32_t count_active_backdrops(const LinuxShell *s) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < SB_MAX_WL_OUTPUTS; i++) {
        if (s->wl_backdrops[i].layer) n++;
    }
    return n;
}

// ---- Tests ----

static void test_zero_outputs_fallback(void) {
    LinuxShell s;
    init_shell(&s, 4u);
    s.wl_surf = wl_compositor_create_surface(s.wl_comp);

    assert(sb_sh_wl_attach_layer_role(&s, 750, 460, true));
    assert(count_active_backdrops(&s) == 1u);
    assert(!s.wl_backdrops[0].has_output);
    assert(s.wl_backdrops[0].layer != NULL);
    assert(as_fake(s.wl_backdrops[0].layer)->output_arg == NULL);
    assert(as_fake(s.wl_backdrops[0].layer)->layer_arg == SB_WLR_LAYER_OVERLAY);
    assert(as_fake(s.wl_layer_surf)->kbd_mode == SB_WLR_KBD_EXCLUSIVE);
    assert(sb_sh_wl_is_backdrop_surface(&s, s.wl_backdrops[0].surf));
    assert(!sb_sh_wl_is_backdrop_surface(&s, s.wl_surf));
    assert(!sb_sh_wl_is_backdrop_surface(&s, NULL));

    // global_remove(0) must not tear down the NULL-output fallback backdrop.
    sb_sh_wl_output_remove(&s, 0u);
    assert(count_active_backdrops(&s) == 1u);
    assert(s.wl_backdrop_buf != NULL);

    // Ready waits for both panel and backdrop configure.
    assert(!sb_sh_wl_ready(&s));
    s.configured = true;
    assert(!sb_sh_wl_ready(&s));
    send_backdrop_cfg(&s.wl_backdrops[0], 11u, 1920u, 1080u);
    assert(sb_sh_wl_ready(&s));
    assert(sb_sh_wl_finish_wait(&s));

    sb_sh_wl_destroy_surface_exts(&s);
    wl_surface_destroy(s.wl_surf);
    s.wl_surf = NULL;
    assert(fake_count_alive(&wl_surface_interface) == 0u);
    assert(fake_count_alive(&wl_buffer_interface) == 0u);
    assert(fake_count_alive(&sb_zwlr_layer_surface_v1_interface) == 0u);
    assert(fake_count_alive(&sb_wp_viewport_interface) == 0u);
}

static void test_multi_output_create_order_and_shared_buffer(void) {
    LinuxShell s;
    init_shell(&s, 4u);
    sb_sh_wl_output_add(&s, s.wl_reg, 10u, 4u);
    sb_sh_wl_output_add(&s, s.wl_reg, 20u, 3u);
    sb_sh_wl_output_add(&s, s.wl_reg, 30u, 2u);
    // Duplicate registry name is ignored.
    sb_sh_wl_output_add(&s, s.wl_reg, 20u, 3u);
    assert(fake_count_alive(&wl_output_interface) == 3u);
    assert(as_fake(s.wl_outputs[0].proxy)->version == 3u);
    assert(as_fake(s.wl_outputs[2].proxy)->version == 2u);

    s.wl_surf = wl_compositor_create_surface(s.wl_comp);
    assert(sb_sh_wl_attach_layer_role(&s, 750, 460, true));
    assert(count_active_backdrops(&s) == 3u);
    assert(fake_count_alive(&wl_buffer_interface) == 1u);
    assert(fake_count_alive(&wl_shm_pool_interface) == 0u);

    FakeProxy *panel_ls = as_fake(s.wl_layer_surf);
    assert(panel_ls->kbd_mode == SB_WLR_KBD_EXCLUSIVE);
    FakeProxy *buf = as_fake(s.wl_backdrop_buf);
    FakeProxy *bd_surfs[3];

    // Every backdrop is created and initially committed strictly before the panel's layer surface.
    for (uint32_t i = 0u; i < 3u; i++) {
        SbWlBackdrop *b = &s.wl_backdrops[i];
        assert(b->has_output && b->output_name == s.wl_outputs[i].name);
        FakeProxy *lp = as_fake(b->layer);
        FakeProxy *sp = as_fake(b->surf);
        bd_surfs[i] = sp;
        assert(lp->output_arg == s.wl_outputs[i].proxy);
        assert(lp->layer_arg == SB_WLR_LAYER_OVERLAY);
        assert(lp->kbd_mode == SB_WLR_KBD_NONE);
        assert(lp->listener_data == &s);
        assert(lp->create_seq < panel_ls->create_seq);
        assert(sp->first_commit_seq > 0u && sp->first_commit_seq < panel_ls->create_seq);
        assert(sb_sh_wl_is_backdrop_surface(&s, b->surf));
    }
    assert(!sb_sh_wl_is_backdrop_surface(&s, s.wl_surf));

    // Ready requires panel AND all 3 backdrops (zero-sized configure does not count).
    s.configured = true;
    send_backdrop_cfg(&s.wl_backdrops[0], 1u, 0u, 1080u);
    assert(!s.wl_backdrops[0].configured && !sb_sh_wl_ready(&s));
    send_backdrop_cfg(&s.wl_backdrops[0], 2u, 1920u, 1080u);
    assert(!sb_sh_wl_ready(&s));
    send_backdrop_cfg(&s.wl_backdrops[1], 3u, 2560u, 1440u);
    assert(!sb_sh_wl_ready(&s));
    send_backdrop_cfg(&s.wl_backdrops[2], 4u, 3840u, 2160u);
    assert(sb_sh_wl_ready(&s));
    assert(sb_sh_wl_finish_wait(&s));
    assert(panel_ls->kbd_mode == SB_WLR_KBD_EXCLUSIVE);
    assert(g_flushes == 3u);

    for (uint32_t i = 0u; i < 3u; i++) {
        assert(bd_surfs[i]->attached_buf == buf);
        assert(bd_surfs[i]->commits == 2u); // initial commit + post-configure buffer commit
    }

    // Teardown destroys every backdrop surface strictly before the shared 1x1 wl_buffer.
    sb_sh_wl_backdrop_destroy(&s);
    assert(!buf->alive && s.wl_backdrop_buf == NULL);
    for (uint32_t i = 0u; i < 3u; i++) {
        assert(!bd_surfs[i]->alive);
        assert(bd_surfs[i]->destroy_seq < buf->destroy_seq);
    }
    sb_sh_wl_destroy_surface_exts(&s);
    wl_surface_destroy(s.wl_surf);
    sb_sh_wl_outputs_destroy(&s);
    assert(fake_count_alive(&wl_output_interface) == 0u);
}

static void test_partial_and_total_timeout(void) {
    // v4+: partial timeout drops only unconfigured backdrop and downgrades panel to ON_DEMAND.
    LinuxShell s;
    init_shell(&s, 4u);
    sb_sh_wl_output_add(&s, s.wl_reg, 1u, 3u);
    sb_sh_wl_output_add(&s, s.wl_reg, 2u, 3u);
    sb_sh_wl_output_add(&s, s.wl_reg, 3u, 3u);
    s.wl_surf = wl_compositor_create_surface(s.wl_comp);
    assert(sb_sh_wl_attach_layer_role(&s, 750, 460, true));

    FakeProxy *panel_ls = as_fake(s.wl_layer_surf);
    FakeProxy *buf = as_fake(s.wl_backdrop_buf);
    struct wl_surface *unconf_surf = s.wl_backdrops[1].surf;
    s.wl_ptr_surf = unconf_surf;

    send_backdrop_cfg(&s.wl_backdrops[0], 1u, 1920u, 1080u);
    send_backdrop_cfg(&s.wl_backdrops[2], 2u, 1920u, 1080u);
    s.configured = true;
    assert(!sb_sh_wl_ready(&s));

    assert(sb_sh_wl_finish_wait(&s));
    assert(count_active_backdrops(&s) == 2u);
    assert(s.wl_backdrops[0].layer != NULL && s.wl_backdrops[2].layer != NULL);
    assert(s.wl_backdrops[1].layer == NULL && s.wl_backdrops[1].surf == NULL);
    assert(!as_fake(unconf_surf)->alive);
    assert(s.wl_ptr_surf == NULL);
    assert(!sb_sh_wl_is_backdrop_surface(&s, unconf_surf));
    assert(buf->alive && s.wl_backdrop_buf == (struct wl_buffer *)buf);
    assert(panel_ls->kbd_mode == SB_WLR_KBD_ON_DEMAND);
    assert(sb_sh_wl_ready(&s));

    // v3: partial timeout still drops unconfigured backdrop, does not send v4-only ON_DEMAND.
    LinuxShell s3;
    init_shell(&s3, 3u);
    sb_sh_wl_output_add(&s3, s3.wl_reg, 1u, 3u);
    sb_sh_wl_output_add(&s3, s3.wl_reg, 2u, 3u);
    s3.wl_surf = wl_compositor_create_surface(s3.wl_comp);
    assert(sb_sh_wl_attach_layer_role(&s3, 750, 460, true));
    FakeProxy *panel3 = as_fake(s3.wl_layer_surf);
    uint32_t kbd_calls_before = panel3->kbd_set_count;
    s3.configured = true;
    // Total timeout: 0 of 2 configured -> both destroyed and shared buffer freed after surfaces.
    FakeProxy *buf3 = as_fake(s3.wl_backdrop_buf);
    FakeProxy *sp0 = as_fake(s3.wl_backdrops[0].surf);
    FakeProxy *sp1 = as_fake(s3.wl_backdrops[1].surf);
    assert(sb_sh_wl_finish_wait(&s3));
    assert(count_active_backdrops(&s3) == 0u);
    assert(!buf3->alive && s3.wl_backdrop_buf == NULL);
    assert(sp0->destroy_seq < buf3->destroy_seq && sp1->destroy_seq < buf3->destroy_seq);
    assert(panel3->kbd_set_count == kbd_calls_before);
    assert(panel3->kbd_mode == SB_WLR_KBD_EXCLUSIVE);

    // Panel itself unconfigured -> finish_wait returns false.
    s3.configured = false;
    assert(!sb_sh_wl_finish_wait(&s3));
}

static void test_closed_and_global_remove_and_hotplug(void) {
    LinuxShell s;
    init_shell(&s, 4u);
    sb_sh_wl_output_add(&s, s.wl_reg, 100u, 3u);
    sb_sh_wl_output_add(&s, s.wl_reg, 200u, 2u);
    sb_sh_wl_output_add(&s, s.wl_reg, 300u, 3u);
    send_output_scale(&s.wl_outputs[0], 1);
    send_output_scale(&s.wl_outputs[1], 2);
    send_output_scale(&s.wl_outputs[2], 1);
    assert(s.wl_out_scale == 2);

    s.wl_surf = wl_compositor_create_surface(s.wl_comp);
    assert(sb_sh_wl_attach_layer_role(&s, 750, 460, true));
    for (uint32_t i = 0u; i < 3u; i++) send_backdrop_cfg(&s.wl_backdrops[i], i + 1u, 1920u, 1080u);
    s.configured = true;

    FakeProxy *buf = as_fake(s.wl_backdrop_buf);
    struct sb_zwlr_layer_surface_v1 *ls0 = s.wl_backdrops[0].layer;
    struct sb_zwlr_layer_surface_v1 *ls1 = s.wl_backdrops[1].layer;
    struct sb_zwlr_layer_surface_v1 *ls2 = s.wl_backdrops[2].layer;

    // 1. layer_surface.closed on slot 0 while hovered clears wl_ptr_surf and does not shift slots.
    s.wl_ptr_surf = s.wl_backdrops[0].surf;
    send_backdrop_closed(ls0);
    assert(s.wl_ptr_surf == NULL);
    assert(s.wl_backdrops[0].layer == NULL);
    assert(s.wl_backdrops[1].layer == ls1 && s.wl_backdrops[2].layer == ls2);
    assert(buf->alive);
    // Repeated closed for already-removed ls0 is a safe no-op.
    sb_sh_wl_backdrop_closed(&s, ls0);
    assert(count_active_backdrops(&s) == 2u);

    // 2. Unrelated global_remove is a no-op.
    sb_sh_wl_output_remove(&s, 999u);
    assert(count_active_backdrops(&s) == 2u);

    // 3. global_remove on v2 output 200 while hovered destroys its backdrop, raw-destroys proxy,
    //    and recomputes wl_out_scale from 2 back down to 1.
    FakeProxy *out1 = as_fake(s.wl_outputs[1].proxy);
    s.wl_ptr_surf = s.wl_backdrops[1].surf;
    sb_sh_wl_output_remove(&s, 200u);
    assert(s.wl_ptr_surf == NULL);
    assert(s.wl_backdrops[1].layer == NULL && s.wl_outputs[1].proxy == NULL);
    assert(!out1->alive && out1->raw_destroyed && !out1->released);
    assert(s.wl_out_scale == 1);
    assert(s.wl_backdrops[2].layer == ls2 && buf->alive);
    assert(as_fake(s.wl_layer_surf)->alive);

    // 4. Hot-plug while visible binds into the freed slot 1 without mapping a late backdrop.
    sb_sh_wl_output_add(&s, s.wl_reg, 400u, 3u);
    assert(s.wl_outputs[1].proxy != NULL && s.wl_outputs[1].name == 400u);
    assert(s.wl_backdrops[1].layer == NULL);
    assert(count_active_backdrops(&s) == 1u);

    // 5. global_remove on v3 output 300 uses wl_output.release and frees shared buffer (last slot).
    FakeProxy *out2 = as_fake(s.wl_outputs[2].proxy);
    FakeProxy *sp2 = as_fake(s.wl_backdrops[2].surf);
    sb_sh_wl_output_remove(&s, 300u);
    assert(!out2->alive && out2->released && !out2->raw_destroyed);
    assert(count_active_backdrops(&s) == 0u);
    assert(!buf->alive && s.wl_backdrop_buf == NULL);
    assert(sp2->destroy_seq < buf->destroy_seq);

    // 6. Hide and re-show covers remaining outputs (100 and hot-plugged 400).
    sb_sh_wl_destroy_surface_exts(&s);
    wl_surface_destroy(s.wl_surf);
    s.wl_surf = wl_compositor_create_surface(s.wl_comp);
    s.configured = false;
    assert(sb_sh_wl_attach_layer_role(&s, 750, 460, true));
    assert(count_active_backdrops(&s) == 2u);
    assert(s.wl_backdrops[0].output_name == 100u);
    assert(s.wl_backdrops[1].output_name == 400u);

    sb_sh_wl_destroy_surface_exts(&s);
    wl_surface_destroy(s.wl_surf);
    sb_sh_wl_outputs_destroy(&s);
    assert(fake_count_alive(&wl_surface_interface) == 0u);
    assert(fake_count_alive(&wl_buffer_interface) == 0u);
    assert(fake_count_alive(&wl_output_interface) == 0u);
}

static void test_output_cap_and_partial_create_failure(void) {
    LinuxShell s;
    init_shell(&s, 4u);
    for (uint32_t i = 0u; i < SB_MAX_WL_OUTPUTS + 4u; i++) {
        sb_sh_wl_output_add(&s, s.wl_reg, 1000u + i, 3u);
    }
    assert(fake_count_alive(&wl_output_interface) == SB_MAX_WL_OUTPUTS);
    sb_sh_wl_outputs_destroy(&s);
    assert(fake_count_alive(&wl_output_interface) == 0u);

    // Partial creation failure on the 2nd output leaves 1st backdrop active, cleans up 2nd slot,
    // and selects ON_DEMAND on v4+ so the uncovered monitor cannot trap keyboard focus.
    sb_sh_wl_output_add(&s, s.wl_reg, 1u, 3u);
    sb_sh_wl_output_add(&s, s.wl_reg, 2u, 3u);
    s.wl_surf = wl_compositor_create_surface(s.wl_comp);
    g_layer_surface_calls = 0;
    g_fail_layer_surface_on = 2;
    assert(sb_sh_wl_attach_layer_role(&s, 750, 460, true));
    assert(count_active_backdrops(&s) == 1u);
    assert(s.wl_backdrops[0].layer != NULL && s.wl_backdrops[1].surf == NULL);
    assert(as_fake(s.wl_layer_surf)->kbd_mode == SB_WLR_KBD_ON_DEMAND);
    assert(s.wl_backdrop_buf != NULL);

    sb_sh_wl_destroy_surface_exts(&s);
    wl_surface_destroy(s.wl_surf);
    sb_sh_wl_outputs_destroy(&s);
    assert(fake_count_alive(&wl_surface_interface) == 0u);
    assert(fake_count_alive(&wl_buffer_interface) == 0u);
    assert(fake_count_alive(&sb_wp_viewport_interface) == 0u);
}

static void test_wl_data_device_offer_lifecycle(void) {
    LinuxShell s;
    static int dpy_tag = 0;
    fake_reset();
    g_clip_ticks = 0u;
    memset(&s, 0, sizeof(s));
    s.visible = true;
    s.wl_dpy = (struct wl_display *)&dpy_tag;
    s.wl_reg = (struct wl_registry *)fake_alloc(&wl_registry_interface, 1u);

    // Manager advertised before seat; version clamped to 3.
    sb_sh_wl_bind_ext_global(&s, s.wl_reg, 10u, "wl_data_device_manager", 5u);
    assert(s.wl_clip != NULL && s.wl_clip->mgr != NULL && s.wl_clip->dev == NULL);
    assert(as_fake(s.wl_clip->mgr)->version == 3u);

    s.wl_seat = (struct wl_seat *)fake_alloc(&wl_seat_interface, 7u);
    sb_sh_wl_clip_maybe_create(&s);
    assert(s.wl_clip->dev != NULL);
    FakeProxy *dev_fp = as_fake(s.wl_clip->dev);
    const struct wl_data_device_listener *dl = (const struct wl_data_device_listener *)dev_fp->listener;
    assert(dl != NULL);

    // 1. Uncommitted pending offer replaced by a second data_offer is destroyed.
    struct wl_data_offer *o_stale = (struct wl_data_offer *)fake_alloc(&wl_data_offer_interface, 3u);
    struct wl_data_offer *o1 = (struct wl_data_offer *)fake_alloc(&wl_data_offer_interface, 3u);
    dl->data_offer(dev_fp->listener_data, s.wl_clip->dev, o_stale);
    dl->data_offer(dev_fp->listener_data, s.wl_clip->dev, o1);
    assert(!as_fake(o_stale)->alive && as_fake(o1)->alive);

    const struct wl_data_offer_listener *ol = (const struct wl_data_offer_listener *)as_fake(o1)->listener;
    ol->offer(as_fake(o1)->listener_data, o1, "text/plain;charset=utf-8");
    ol->offer(as_fake(o1)->listener_data, o1, "image/png");
    ol->source_actions(as_fake(o1)->listener_data, o1, 1u);
    ol->action(as_fake(o1)->listener_data, o1, 1u);
    dl->selection(dev_fp->listener_data, s.wl_clip->dev, o1);
    assert(g_clip_ticks == 1u);

    OsLinWlOfferSnap snap = { 0 };
    assert(kSbWlClipOfferOps.snapshot(s.wl_clip, &snap));
    assert(snap.gen > 0u && snap.has_offer && !snap.overflow);
    assert(strcmp(snap.mimes, "text/plain;charset=utf-8\nimage/png\n") == 0);
    uint64_t gen1 = snap.gen;

    // receive() forwards mime + fd and flushes display; stale gen is rejected.
    g_flushes = 0u;
    assert(!kSbWlClipOfferOps.receive(s.wl_clip, gen1 + 99u, "image/png", 1));
    assert(kSbWlClipOfferOps.receive(s.wl_clip, gen1, "image/png", 1));
    assert(strcmp(as_fake(o1)->ns, "image/png") == 0 && as_fake(o1)->dest_w == 1 && g_flushes == 1u);

    // 2. Drag-and-drop offer is destroyed on enter without disturbing selection or gen.
    struct wl_data_offer *o_dnd = (struct wl_data_offer *)fake_alloc(&wl_data_offer_interface, 3u);
    dl->data_offer(dev_fp->listener_data, s.wl_clip->dev, o_dnd);
    ol->offer(as_fake(o_dnd)->listener_data, o_dnd, "text/uri-list");
    dl->enter(dev_fp->listener_data, s.wl_clip->dev, 1u, NULL, 0, 0, o_dnd);
    dl->motion(dev_fp->listener_data, s.wl_clip->dev, 2u, 0, 0);
    dl->drop(dev_fp->listener_data, s.wl_clip->dev);
    dl->leave(dev_fp->listener_data, s.wl_clip->dev);
    assert(!as_fake(o_dnd)->alive && as_fake(o1)->alive);
    assert(kSbWlClipOfferOps.snapshot(s.wl_clip, &snap) && snap.gen == gen1 && snap.has_offer);

    // 3. MIME overflow sets overflow=true and refuses receive(); previous selection is destroyed.
    struct wl_data_offer *o_big = (struct wl_data_offer *)fake_alloc(&wl_data_offer_interface, 3u);
    dl->data_offer(dev_fp->listener_data, s.wl_clip->dev, o_big);
    char long_mime[128];
    memset(long_mime, 'a', sizeof(long_mime) - 1u);
    long_mime[sizeof(long_mime) - 1u] = '\0';
    for (int i = 0; i < 40; i++) ol->offer(as_fake(o_big)->listener_data, o_big, long_mime);
    dl->selection(dev_fp->listener_data, s.wl_clip->dev, o_big);
    assert(!as_fake(o1)->alive && as_fake(o_big)->alive);
    assert(kSbWlClipOfferOps.snapshot(s.wl_clip, &snap) && snap.gen > gen1 && snap.overflow);
    assert(!kSbWlClipOfferOps.receive(s.wl_clip, snap.gen, "text/plain", 1));

    // 4. Compositors advertising data-control do not get extra TICK_CLIPBOARD wakes.
    sb_sh_wl_bind_ext_global(&s, s.wl_reg, 11u, "ext_data_control_manager_v1", 1u);
    assert(s.wl_has_data_control);
    uint32_t ticks_before = g_clip_ticks;
    dl->selection(dev_fp->listener_data, s.wl_clip->dev, NULL);
    assert(!as_fake(o_big)->alive && g_clip_ticks == ticks_before);
    assert(kSbWlClipOfferOps.snapshot(s.wl_clip, &snap) && !snap.has_offer && !snap.overflow);

    // 4b. Blur after selection(NULL) preserves gen > 0 and !has_offer so explicit clear survives.
    uint64_t clear_gen = snap.gen;
    assert(clear_gen > 0u);
    sb_sh_wl_clip_on_blur(&s);
    assert(kSbWlClipOfferOps.snapshot(s.wl_clip, &snap) && snap.gen == clear_gen && !snap.has_offer);

    // 4c. Blur and hide drop active + pending offers and reset gen to 0 without pushing a tick;
    //     exact mixed-case MIME spelling is forwarded verbatim on receive().
    s.wl_has_data_control = false;
    struct wl_data_offer *o_blur = (struct wl_data_offer *)fake_alloc(&wl_data_offer_interface, 3u);
    struct wl_data_offer *o_bpend = (struct wl_data_offer *)fake_alloc(&wl_data_offer_interface, 3u);
    dl->data_offer(dev_fp->listener_data, s.wl_clip->dev, o_blur);
    ol->offer(as_fake(o_blur)->listener_data, o_blur, "image/PNG");
    dl->selection(dev_fp->listener_data, s.wl_clip->dev, o_blur);
    dl->data_offer(dev_fp->listener_data, s.wl_clip->dev, o_bpend);
    assert(kSbWlClipOfferOps.snapshot(s.wl_clip, &snap) && snap.gen > clear_gen && snap.has_offer);
    uint64_t blur_gen = snap.gen;
    g_flushes = 0u;
    assert(kSbWlClipOfferOps.receive(s.wl_clip, blur_gen, "image/PNG", 2));
    assert(strcmp(as_fake(o_blur)->ns, "image/PNG") == 0 && as_fake(o_blur)->dest_w == 2 && g_flushes == 1u);
    ticks_before = g_clip_ticks;
    sb_sh_wl_clip_on_blur(&s);
    assert(!as_fake(o_blur)->alive && !as_fake(o_bpend)->alive && g_clip_ticks == ticks_before);
    assert(kSbWlClipOfferOps.snapshot(s.wl_clip, &snap) && snap.gen == 0u && !snap.has_offer &&
           !snap.overflow && snap.mimes[0] == '\0');
    assert(!kSbWlClipOfferOps.receive(s.wl_clip, blur_gen, "image/PNG", 2) && g_flushes == 1u);

    // Re-focus selection gets a strictly monotonic gen; hide (destroy_surface_exts) also drops it.
    struct wl_data_offer *o_hide = (struct wl_data_offer *)fake_alloc(&wl_data_offer_interface, 3u);
    dl->data_offer(dev_fp->listener_data, s.wl_clip->dev, o_hide);
    ol->offer(as_fake(o_hide)->listener_data, o_hide, "text/plain");
    dl->selection(dev_fp->listener_data, s.wl_clip->dev, o_hide);
    assert(kSbWlClipOfferOps.snapshot(s.wl_clip, &snap) && snap.gen > blur_gen && snap.has_offer);
    sb_sh_wl_destroy_surface_exts(&s);
    assert(!as_fake(o_hide)->alive);
    assert(kSbWlClipOfferOps.snapshot(s.wl_clip, &snap) && snap.gen == 0u && !snap.has_offer);

    // 5. Teardown destroys any remaining pending/selection offer, releases dev (v3), destroys mgr.
    struct wl_data_offer *o_sel = (struct wl_data_offer *)fake_alloc(&wl_data_offer_interface, 3u);
    struct wl_data_offer *o_pend = (struct wl_data_offer *)fake_alloc(&wl_data_offer_interface, 3u);
    dl->data_offer(dev_fp->listener_data, s.wl_clip->dev, o_sel);
    dl->selection(dev_fp->listener_data, s.wl_clip->dev, o_sel);
    dl->data_offer(dev_fp->listener_data, s.wl_clip->dev, o_pend);
    sb_sh_wl_clip_destroy(&s);
    assert(s.wl_clip == NULL && dev_fp->released);
    assert(fake_count_alive(&wl_data_offer_interface) == 0u);
    assert(fake_count_alive(&wl_data_device_interface) == 0u);
    assert(fake_count_alive(&wl_data_device_manager_interface) == 0u);
}

static void check_destroy_order(uint32_t n_outputs, bool ptr_on_backdrop) {
    LinuxShell s;
    init_shell(&s, 4u);
    for (uint32_t i = 0u; i < n_outputs; i++) {
        sb_sh_wl_output_add(&s, s.wl_reg, 10u * (i + 1u), 4u);
    }
    s.wl_surf = wl_compositor_create_surface(s.wl_comp);
    assert(sb_sh_wl_attach_layer_role(&s, 750, 460, true));
    uint32_t n_bd = n_outputs > 0u ? n_outputs : 1u;
    assert(count_active_backdrops(&s) == n_bd);
    s.configured = true;

    FakeProxy *panel_ls = as_fake(s.wl_layer_surf);
    FakeProxy *buf = as_fake(s.wl_backdrop_buf);
    FakeProxy *bd_layers[3];
    FakeProxy *bd_surfs[3];
    assert(n_bd <= 3u);
    for (uint32_t i = 0u; i < n_bd; i++) {
        send_backdrop_cfg(&s.wl_backdrops[i], i + 1u, 1920u, 1080u);
        bd_layers[i] = as_fake(s.wl_backdrops[i].layer);
        bd_surfs[i] = as_fake(s.wl_backdrops[i].surf);
    }
    assert(sb_sh_wl_ready(&s));
    s.wl_ptr_surf = ptr_on_backdrop ? s.wl_backdrops[n_bd - 1u].surf : s.wl_surf;
    s.wl_ptr_down = true;

    // Backdrops (layer, surface, and shared 1x1 buffer) must be destroyed strictly before
    // the panel's layer surface so refocus cannot hit-test a lingering non-focusable backdrop.
    sb_sh_wl_destroy_surface_exts(&s);
    assert(s.wl_ptr_surf == NULL && !s.wl_ptr_down);
    assert(!panel_ls->alive && s.wl_layer_surf == NULL);
    assert(!buf->alive && s.wl_backdrop_buf == NULL);
    for (uint32_t i = 0u; i < n_bd; i++) {
        assert(!bd_layers[i]->alive && !bd_surfs[i]->alive);
        assert(bd_layers[i]->destroy_seq < bd_surfs[i]->destroy_seq);
        assert(bd_surfs[i]->destroy_seq < buf->destroy_seq);
        assert(bd_layers[i]->destroy_seq < panel_ls->destroy_seq);
        assert(bd_surfs[i]->destroy_seq < panel_ls->destroy_seq);
    }
    assert(buf->destroy_seq < panel_ls->destroy_seq);

    // Calling teardown again is a safe no-op.
    sb_sh_wl_destroy_surface_exts(&s);
    wl_surface_destroy(s.wl_surf);
    s.wl_surf = NULL;
    sb_sh_wl_outputs_destroy(&s);
    assert(fake_count_alive(&wl_surface_interface) == 0u);
    assert(fake_count_alive(&wl_buffer_interface) == 0u);
    assert(fake_count_alive(&sb_zwlr_layer_surface_v1_interface) == 0u);
    assert(fake_count_alive(&sb_wp_viewport_interface) == 0u);
    assert(fake_count_alive(&wl_output_interface) == 0u);
}

static void test_destroy_backdrops_before_panel(void) {
    check_destroy_order(1u, true);
    check_destroy_order(1u, false);
    check_destroy_order(3u, true);
    check_destroy_order(3u, false);
    check_destroy_order(0u, true);
}

int main(void) {
    test_zero_outputs_fallback();
    test_multi_output_create_order_and_shared_buffer();
    test_destroy_backdrops_before_panel();
    test_partial_and_total_timeout();
    test_closed_and_global_remove_and_hotplug();
    test_output_cap_and_partial_create_failure();
    test_wl_data_device_offer_lifecycle();
    printf("wayland_backdrop_linux_test: ok\n");
    return 0;
}
