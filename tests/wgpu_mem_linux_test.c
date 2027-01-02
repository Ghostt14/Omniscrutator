// Headless wgpu tests for the Linux renderer's memory use: Vulkan-first backend selection,
// in-place image re-uploads, and draw buffers released while hidden.
// Link with -Wl,--wrap= for each __wrap_ function below; see tools/test_host.blood.
#define _GNU_SOURCE
#include "wgpu_linux_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s:%d %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

#define DIM 128u
#define FRAME_BYTES ((size_t)DIM * DIM * 4u)

WGPUInstance __real_wgpuCreateInstance(const WGPUInstanceDescriptor *d);
WGPUFuture __real_wgpuInstanceRequestAdapter(WGPUInstance i, const WGPURequestAdapterOptions *o, WGPURequestAdapterCallbackInfo cb);
WGPUSurface __real_wgpuInstanceCreateSurface(WGPUInstance i, const WGPUSurfaceDescriptor *d);
void __real_wgpuSurfaceRelease(WGPUSurface s);
WGPUTexture __real_wgpuDeviceCreateTexture(WGPUDevice dev, const WGPUTextureDescriptor *d);
void __real_wgpuTextureDestroy(WGPUTexture t);
WGPUBindGroup __real_wgpuDeviceCreateBindGroup(WGPUDevice dev, const WGPUBindGroupDescriptor *d);

enum { DENY_NONE, DENY_VULKAN, DENY_SURFACES, DENY_ALL };

static struct {
    int deny;
    bool fake_surfaces;
    bool fail_surface_create;
    int instances, surfaces, live_surfaces;
    WGPUInstanceBackend backends[4];
    WGPUInstance last_instance;
    WGPUSType last_surface_stype;
    void *last_xcb_conn;
    uint32_t last_xcb_win;
    int textures, destroyed, bind_groups;
} spy;

WGPUInstance __wrap_wgpuCreateInstance(const WGPUInstanceDescriptor *d) {
    const WGPUInstanceExtras *x = (const WGPUInstanceExtras *)d->nextInChain;
    CHECK(x && x->chain.sType == (WGPUSType)WGPUSType_InstanceExtras);
    CHECK((x->flags & WGPUInstanceFlag_AllowUnderlyingNoncompliantAdapter) != 0);
    CHECK((x->flags & WGPUInstanceFlag_WithEnv) != 0);
    CHECK(spy.instances < 4);
    spy.backends[spy.instances++] = x->backends;
    spy.last_instance = __real_wgpuCreateInstance(d);
    return spy.last_instance;
}

WGPUFuture __wrap_wgpuInstanceRequestAdapter(WGPUInstance i, const WGPURequestAdapterOptions *o, WGPURequestAdapterCallbackInfo cb) {
    CHECK(i == spy.last_instance);
    bool vk = o->backendType == WGPUBackendType_Vulkan;
    if (spy.deny == DENY_ALL || (spy.deny == DENY_VULKAN && vk) ||
        (spy.deny == DENY_SURFACES && o->compatibleSurface)) {
        cb.callback(WGPURequestAdapterStatus_Unavailable, NULL, (WGPUStringView){ "denied", 6 }, cb.userdata1, cb.userdata2);
        return (WGPUFuture){ 0 };
    }
    WGPURequestAdapterOptions real = *o;
    if (spy.fake_surfaces) real.compatibleSurface = NULL;
    return __real_wgpuInstanceRequestAdapter(i, &real, cb);
}

WGPUSurface __wrap_wgpuInstanceCreateSurface(WGPUInstance i, const WGPUSurfaceDescriptor *d) {
    if (!spy.fake_surfaces) return __real_wgpuInstanceCreateSurface(i, d);
    CHECK(i == spy.last_instance);
    CHECK(spy.live_surfaces == 0); // the previous instance's surface is gone first
    spy.surfaces++;
    spy.last_surface_stype = (d && d->nextInChain) ? d->nextInChain->sType : 0;
    if (spy.last_surface_stype == WGPUSType_SurfaceSourceXCBWindow) {
        const WGPUSurfaceSourceXCBWindow *x = (const WGPUSurfaceSourceXCBWindow *)d->nextInChain;
        spy.last_xcb_conn = x->connection;
        spy.last_xcb_win = x->window;
    }
    if (spy.fail_surface_create) return NULL;
    spy.live_surfaces++;
    return (WGPUSurface)&spy.surfaces;
}

void __wrap_wgpuSurfaceRelease(WGPUSurface s) {
    if (!spy.fake_surfaces) { __real_wgpuSurfaceRelease(s); return; }
    spy.live_surfaces--;
}

WGPUTexture __wrap_wgpuDeviceCreateTexture(WGPUDevice dev, const WGPUTextureDescriptor *d) {
    spy.textures++;
    return __real_wgpuDeviceCreateTexture(dev, d);
}

void __wrap_wgpuTextureDestroy(WGPUTexture t) {
    spy.destroyed++;
    __real_wgpuTextureDestroy(t);
}

WGPUBindGroup __wrap_wgpuDeviceCreateBindGroup(WGPUDevice dev, const WGPUBindGroupDescriptor *d) {
    spy.bind_groups++;
    return __real_wgpuDeviceCreateBindGroup(dev, d);
}

static WGPUHubReport report(Gui2LinuxGpu *g) {
    WGPUGlobalReport r;
    memset(&r, 0, sizeof(r));
    wgpuGenerateReport(g->instance, &r);
    return r.hub;
}

static void reset_spy(int deny, bool fake_surfaces) {
    memset(&spy, 0, sizeof(spy));
    spy.deny = deny;
    spy.fake_surfaces = fake_surfaces;
}

// Create a renderer, capturing what it logs.
static Gui2LinuxGpu *create_logged(const Gui2LinuxSurfaceDesc *sd, char *log, size_t cap) {
    FILE *f = tmpfile();
    CHECK(f != NULL);
    fflush(stderr);
    int saved = dup(STDERR_FILENO);
    dup2(fileno(f), STDERR_FILENO);
    Gui2LinuxGpu *g = gui2_linux_gpu_create(sd, DIM, DIM, 1.0f, false);
    fflush(stderr);
    dup2(saved, STDERR_FILENO);
    close(saved);
    rewind(f);
    log[fread(log, 1, cap - 1, f)] = '\0';
    fclose(f);
    return g;
}

static void test_backends(Gui2LinuxGpu *g) {
    CHECK(spy.instances == 1 && spy.backends[0] == WGPUInstanceBackend_Vulkan);
    WGPUAdapterInfo info = WGPU_ADAPTER_INFO_INIT;
    wgpuAdapterGetInfo(g->adapter, &info);
    CHECK(info.backendType == WGPUBackendType_Vulkan);
    wgpuAdapterInfoFreeMembers(info);

    // No Vulkan adapter: retry on a second instance with every backend.
    char log[2048];
    reset_spy(DENY_VULKAN, false);
    Gui2LinuxGpu *fb = create_logged(NULL, log, sizeof(log));
    CHECK(fb != NULL);
    CHECK(spy.instances == 2 && spy.backends[0] == WGPUInstanceBackend_Vulkan && spy.backends[1] == WGPUInstanceBackend_All);
    CHECK(fb->instance == spy.last_instance);
    gui2_linux_gpu_destroy(fb);

    const char *msg = "switchblade: no Vulkan or OpenGL adapter found; install a Vulkan driver (e.g. mesa-vulkan-drivers)";
    reset_spy(DENY_ALL, false);
    CHECK(create_logged(NULL, log, sizeof(log)) == NULL);
    CHECK(strstr(log, msg) != NULL);

    // Without a Vulkan adapter no surface is made on the Vulkan-only instance (wgpu would abort).
    Gui2LinuxSurfaceDesc xcb = { .kind = GUI2_LINUX_SURFACE_XCB, .xcb_window = 1 };
    reset_spy(DENY_ALL, true);
    CHECK(create_logged(&xcb, log, sizeof(log)) == NULL);
    CHECK(strstr(log, msg) != NULL);
    CHECK(spy.instances == 2 && spy.surfaces == 1 && spy.live_surfaces == 0);

    // A Vulkan adapter that can't present: the fallback instance gets a surface of its own.
    reset_spy(DENY_SURFACES, true);
    CHECK(create_logged(&xcb, log, sizeof(log)) == NULL);
    CHECK(strstr(log, msg) != NULL);
    CHECK(spy.instances == 2 && spy.surfaces == 2 && spy.live_surfaces == 0);
    reset_spy(DENY_NONE, false);
}

static void fill(uint8_t *px, size_t n, uint8_t r, uint8_t g, uint8_t b) {
    for (size_t i = 0; i < n; i++) {
        px[i * 4] = r; px[i * 4 + 1] = g; px[i * 4 + 2] = b; px[i * 4 + 3] = 255;
    }
}

static ImageInst image_at(uint32_t id, float x, float y, float s) {
    ImageInst im;
    memset(&im, 0, sizeof(im));
    im.rect = (blood_f32x4){ x, y, s, s };
    im.uv = (blood_f32x4){ 0, 0, 1, 1 };
    im.tint = (blood_f16x4){ (_Float16)1, (_Float16)1, (_Float16)1, (_Float16)1 };
    im.image = id;
    return im;
}

static void draw_image(Gui2LinuxGpu *g, uint32_t id) {
    ImageInst im = image_at(id, 0, 0, DIM);
    CHECK(gui2_linux_gpu_render(g, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, &im, 1, NULL, 0, false) > 0u);
}

static const uint8_t *center(Gui2LinuxGpu *g, uint8_t *out) {
    CHECK(gui2_linux_gpu_read_pixels(g, out, FRAME_BYTES) == FRAME_BYTES);
    return out + ((size_t)DIM / 2 * DIM + DIM / 2) * 4u;
}

static bool is_red(const uint8_t *p) { return p[2] >= 250 && p[0] <= 5 && p[3] >= 250; }
static bool is_blue(const uint8_t *p) { return p[0] >= 250 && p[2] <= 5 && p[3] >= 250; }

static void test_images(Gui2LinuxGpu *g, uint8_t *out) {
    uint8_t red[8 * 8 * 4], blue[8 * 8 * 4];
    fill(red, 64, 255, 0, 0);
    fill(blue, 64, 0, 0, 255);
    const uint32_t id = 241;
    CHECK(gui2_linux_gpu_upload_image(g, id, red, sizeof(red), 8, 8) == id);
    draw_image(g, id);
    CHECK(is_red(center(g, out)));

    // Same size: same texture, view and bind group.
    SbWgpuImageSlot before = g->images[id - 1];
    CHECK(before.bg != NULL);
    reset_spy(DENY_NONE, false);
    for (int i = 0; i < 5; i++) {
        CHECK(gui2_linux_gpu_upload_image(g, id, blue, sizeof(blue), 8, 8) == id);
        draw_image(g, id);
    }
    CHECK(spy.textures == 0 && spy.bind_groups == 0 && spy.destroyed == 0);
    CHECK(g->images[id - 1].tex == before.tex && g->images[id - 1].view == before.view && g->images[id - 1].bg == before.bg);
    CHECK(is_blue(center(g, out)));

    // Without a surface and the headless wait, frames stay in flight as on a live window.
    g->headless = false;
    for (int i = 0; i < 8; i++) {
        draw_image(g, id);
        CHECK(gui2_linux_gpu_upload_image(g, id, red, sizeof(red), 8, 8) == id);
        CHECK(is_blue(center(g, out))); // the submitted frame keeps the old pixels
        draw_image(g, id);
        CHECK(is_red(center(g, out)));
        CHECK(gui2_linux_gpu_upload_image(g, id, blue, sizeof(blue), 8, 8) == id);
    }

    // A new size replaces and destroys the texture.
    draw_image(g, id);
    reset_spy(DENY_NONE, false);
    CHECK(gui2_linux_gpu_upload_image(g, id, red, sizeof(red), 4, 4) == id);
    CHECK(spy.textures == 1 && spy.destroyed == 1);
    CHECK(g->images[id - 1].w == 4 && g->images[id - 1].h == 4 && !g->images[id - 1].bg);
    CHECK(is_blue(center(g, out)));
    draw_image(g, id);
    CHECK(is_red(center(g, out)));

    // Release while a frame is in flight, and release with an unsubmitted upload.
    draw_image(g, id);
    gui2_linux_gpu_release_image(g, id);
    gui2_linux_gpu_release_image(g, id);
    CHECK(spy.destroyed == 2 && !g->images[id - 1].tex);
    CHECK(is_red(center(g, out)));
    g->headless = true;
    draw_image(g, id);
    CHECK(center(g, out)[3] == 0);

    CHECK(gui2_linux_gpu_upload_image(g, id, red, sizeof(red), 8, 8) == id);
    gui2_linux_gpu_release_image(g, id);
    gui2_linux_gpu_release_hidden(g);
    CHECK(report(g).textures.numAllocated == 0);

    // Re-upload into a slot kept across hide.
    CHECK(gui2_linux_gpu_upload_image(g, id, red, sizeof(red), 8, 8) == id);
    draw_image(g, id);
    gui2_linux_gpu_release_hidden(g);
    reset_spy(DENY_NONE, false);
    CHECK(gui2_linux_gpu_upload_image(g, id, blue, sizeof(blue), 8, 8) == id);
    CHECK(spy.textures == 0);
    draw_image(g, id);
    CHECK(is_blue(center(g, out)));
    gui2_linux_gpu_release_image(g, id);
    gui2_linux_gpu_release_hidden(g);
}

static void check_buffers(Gui2LinuxGpu *g, bool live) {
    CHECK(!!g->uni_buf == live && !!g->blur_buf == live && !!g->frost_buf == live);
    CHECK(!!g->quad_buf == live && !!g->glyph_buf == live && !!g->icon_buf == live);
    CHECK(!!g->tri_buf == live && !!g->stroke_buf == live && !!g->clip_buf == live && !!g->main_bg == live);
    CHECK(!!g->quad_scratch == live && !!g->glyph_scratch == live && !!g->icon_scratch == live);
    CHECK(!!g->clip_scratch == live && !!g->tri_scratch == live && !!g->stroke_scratch == live);
    if (!live) CHECK(report(g).buffers.numAllocated == 0 && report(g).bindGroups.numAllocated == 0);
}

static StrokeInst line(float y, uint32_t caps) {
    StrokeInst s;
    memset(&s, 0, sizeof(s));
    s.ctrl = (blood_f32x4){ 8, y, 64, y };
    s.end_w = (blood_f32x4){ 120, y, 3, 112 };
    s.arc = (blood_f16x4){ (_Float16)0, (_Float16)1, (_Float16)0, (_Float16)0 };
    s.ink = (blood_f16x4){ (_Float16)1, (_Float16)1, (_Float16)1, (_Float16)1 };
    s.meta = (blood_u32x4){ UI_NO_CLIP, 0, caps, 0 };
    return s;
}

// One frame that uses every draw buffer.
static void draw_scene(Gui2LinuxGpu *g, uint8_t *out) {
    ClipRect clip = { .rect = { 0, 0, 64, 64 } };
    QuadInst q[2];
    memset(q, 0, sizeof(q));
    q[0].rect = (blood_f32x4){ 0, 0, DIM, DIM };
    q[0].fill = (blood_f16x4){ (_Float16)0.1f, (_Float16)0.2f, (_Float16)0.3f, (_Float16)1 };
    q[0].flags = UI_FLAG_CLIP_INDEX;
    q[1].rect = (blood_f32x4){ 16, 16, 48, 48 };
    q[1].flags = 4u | GUI2_QUAD_FROST;
    q[1].border = (blood_f16x4){ (_Float16)0, (_Float16)0, (_Float16)0, (_Float16)1 };

    const char *text = "gearshape";
    TextRun tr;
    memset(&tr, 0, sizeof(tr));
    tr.rect = (blood_f32x4){ 4, 68, 120, 24 };
    tr.byte_len = (uint32_t)strlen(text);
    tr.size_milli = 16 * 16;
    memset(tr.rgba, 255, 4);
    IconRun ir;
    memset(&ir, 0, sizeof(ir));
    ir.rect = (blood_f32x4){ 80, 16, 24, 24 };
    ir.byte_len = tr.byte_len;
    ir.size_milli = 24 * 16;
    ir.kind = GUI2_ICON_SF_SYMBOL;
    memset(ir.rgba, 255, 4);
    // Overlay before base forces the repack through stroke_scratch.
    StrokeInst s[2] = { line(100, 1u | UI_STROKE_OVERLAY), line(116, 1u) };
    blood_f16x4 tg = { (_Float16)0, (_Float16)0.5f, (_Float16)0, (_Float16)0.5f };
    TriInst tri = { .a = { 70, 48 }, .b = { 118, 48 }, .c = { 70, 64 }, .ink_a = tg, .ink_b = tg, .ink_c = tg, .meta = { UI_NO_CLIP, 0, 0, 0 } };

    CHECK(gui2_linux_gpu_render(g, q, 2, &tri, 1, &ir, 1, &tr, 1, (const uint8_t *)text, strlen(text), s, 2, NULL, 0, &clip, 1, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, out, FRAME_BYTES) == FRAME_BYTES);
}

static void test_hidden(Gui2LinuxGpu *g, uint8_t *out) {
    uint8_t *again = (uint8_t *)malloc(FRAME_BYTES);
    CHECK(again != NULL);
    check_buffers(g, false);
    draw_scene(g, out);
    check_buffers(g, true);
    CHECK(g->glyph_tex_dim > 1 && g->icon_tex_w > 1);
    CHECK(out[(116 * DIM + 64) * 4 + 3] >= 250 && out[(100 * DIM + 64) * 4 + 3] >= 250);
    for (int i = 0; i < 2; i++) {
        gui2_linux_gpu_release_hidden(g);
        gui2_linux_gpu_release_hidden(g);
        check_buffers(g, false);
        draw_scene(g, again);
        check_buffers(g, true);
        CHECK(memcmp(out, again, FRAME_BYTES) == 0);
    }
    free(again);
}

// #1771: Gouraud-shaded triangles render with premultiplied alpha, clip rects, base/overlay order,
// and forwarding through blood_ui_present_frame.
static void test_triangles(Gui2LinuxGpu *g, uint8_t *out) {
    blood_f16x4 green = { (_Float16)0, (_Float16)1, (_Float16)0, (_Float16)1 };
    blood_f16x4 half_g = { (_Float16)0, (_Float16)0.5f, (_Float16)0, (_Float16)0.5f };
    blood_f16x4 clear = { (_Float16)0, (_Float16)0, (_Float16)0, (_Float16)0 };
    blood_f16x4 red = { (_Float16)1, (_Float16)0, (_Float16)0, (_Float16)1 };
    blood_f16x4 blue = { (_Float16)0, (_Float16)0, (_Float16)1, (_Float16)1 };

    ClipRect clip = { .rect = { 64, 0, 32, 64 } };
    QuadInst q;
    memset(&q, 0, sizeof(q));
    q.rect = (blood_f32x4){ 8, 8, 40, 40 };
    q.fill = red;

    TriInst tris[4];
    memset(tris, 0, sizeof(tris));
    // 0: base green triangle over the red base quad (draws after quads, before base strokes).
    tris[0] = (TriInst){ .a = { 8, 8 }, .b = { 48, 8 }, .c = { 8, 48 },
                         .ink_a = green, .ink_b = green, .ink_c = green,
                         .meta = { UI_NO_CLIP, 0, 0, 0 } };
    // 1: clipped triangle spanning x=64..120, clipped to x=64..96.
    tris[1] = (TriInst){ .a = { 64, 8 }, .b = { 120, 8 }, .c = { 64, 56 },
                         .ink_a = green, .ink_b = green, .ink_c = green,
                         .meta = { 0u, 0, 0, 0 } };
    // 2: out-of-range clip index must fail closed (never drawn).
    tris[2] = (TriInst){ .a = { 80, 80 }, .b = { 120, 80 }, .c = { 80, 120 },
                         .ink_a = red, .ink_b = red, .ink_c = red,
                         .meta = { 99u, 0, 0, 0 } };
    // 3: vertical Gouraud fade (top alpha 0.5, bottom alpha 0.0).
    tris[3] = (TriInst){ .a = { 8, 64 }, .b = { 56, 64 }, .c = { 8, 120 },
                         .ink_a = half_g, .ink_b = half_g, .ink_c = clear,
                         .meta = { UI_NO_CLIP, 0, 0, 0 } };

    StrokeInst st = line(16, 1u); // white base stroke across y=16 (draws on top of base tri)
    CHECK(gui2_linux_gpu_render(g, &q, 1, tris, 4, NULL, 0, NULL, 0, NULL, 0, &st, 1, NULL, 0, &clip, 1, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, out, FRAME_BYTES) == FRAME_BYTES);

    const uint8_t *p_tri = out + (24 * DIM + 16) * 4;
    CHECK(p_tri[1] >= 250 && p_tri[2] <= 5 && p_tri[3] >= 250); // green tri covers red quad
    const uint8_t *p_st = out + (16 * DIM + 16) * 4;
    CHECK(p_st[0] >= 250 && p_st[1] >= 250 && p_st[2] >= 250);  // base stroke covers base tri
    const uint8_t *p_in = out + (24 * DIM + 72) * 4;
    CHECK(p_in[1] >= 250 && p_in[3] >= 250);                    // inside clip
    const uint8_t *p_out = out + (12 * DIM + 104) * 4;
    CHECK(p_out[3] == 0);                                       // outside clip
    const uint8_t *p_bad = out + (90 * DIM + 90) * 4;
    CHECK(p_bad[3] == 0);                                       // invalid clip dropped
    const uint8_t *p_top = out + (70 * DIM + 12) * 4;
    const uint8_t *p_bot = out + (108 * DIM + 12) * 4;
    CHECK(p_top[3] > 80 && p_bot[3] > 0 && p_top[3] > p_bot[3] + 40);

    // Overlay triangle (meta[1] & 4) draws above the base stroke.
    TriInst ov = { .a = { 8, 8 }, .b = { 48, 8 }, .c = { 8, 48 },
                   .ink_a = blue, .ink_b = blue, .ink_c = blue,
                   .meta = { UI_NO_CLIP, 4u, 0, 0 } };
    CHECK(gui2_linux_gpu_render(g, NULL, 0, &ov, 1, NULL, 0, NULL, 0, NULL, 0, &st, 1, NULL, 0, NULL, 0, false) > 0u);
    CHECK(gui2_linux_gpu_read_pixels(g, out, FRAME_BYTES) == FRAME_BYTES);
    CHECK(is_blue(out + (16 * DIM + 16) * 4));

    // Verify blood_ui_present_frame forwards tris through shell_linux.c.
    reset_spy(DENY_NONE, false);
    uint64_t host = blood_ui_open(64, 64, (const uint8_t *)"tri", 3, UI_WINDOW_HEADLESS_DAEMON);
    CHECK(host != 0);
    TriInst ht = { .a = { 4, 4 }, .b = { 60, 4 }, .c = { 4, 60 },
                   .ink_a = green, .ink_b = green, .ink_c = green,
                   .meta = { UI_NO_CLIP, 0, 0, 0 } };
    CHECK(blood_ui_present_frame(host, NULL, 0, &ht, 1, NULL, 0, NULL, 0, NULL, 0,
                                 NULL, 0, NULL, 0, NULL, 0, UI_PRESENT_OFFSCREEN, 0) > 0u);
    uint64_t dims = blood_ui_read_pixels(host, NULL, 0);
    uint32_t hw = (uint32_t)(dims >> 32), hh = (uint32_t)(dims & 0xFFFFFFFFu);
    size_t hcap = (size_t)hw * hh * 4u;
    uint8_t *hpx = (uint8_t *)calloc(1, hcap);
    CHECK(hpx && blood_ui_read_pixels(host, hpx, hcap) == hcap);
    const uint8_t *hp = hpx + ((size_t)(hh / 4u) * hw + (hw / 4u)) * 4u;
    CHECK(hp[1] >= 250 && hp[0] <= 5 && hp[2] <= 5 && hp[3] >= 250);
    free(hpx);
    blood_ui_close(host);
}

// Uses the existing surface create/release --wrap hooks (unconfigure/configure are unwrapped, so
// keep fake surfaces unconfigured and fail recreation before surface_configure runs).
static void test_xcb_surface_hide(Gui2LinuxGpu *g) {
    int fake_conn = 0;
    Gui2LinuxSurfaceDesc xcb = {
        .kind = GUI2_LINUX_SURFACE_XCB, .display_or_conn = &fake_conn, .xcb_window = 0x1234u,
    };
    Gui2LinuxSurfaceDesc wl = {
        .kind = GUI2_LINUX_SURFACE_WAYLAND, .display_or_conn = &fake_conn, .wl_surface = &fake_conn,
    };

    CHECK(g->xcb_surface.kind == GUI2_LINUX_SURFACE_HEADLESS);
    gui2_linux_gpu_release_hidden(g);
    reset_spy(DENY_NONE, true);
    spy.last_instance = g->instance;
    g->headless = false;

    // Without a saved XCB descriptor, release_hidden leaves g->surface intact.
    g->surface = (WGPUSurface)&spy.surfaces;
    g->surface_configured = false;
    spy.live_surfaces = 1;
    gui2_linux_gpu_release_hidden(g);
    CHECK(g->surface != NULL && spy.live_surfaces == 1);

    // With a saved XCB descriptor, release_hidden drops g->surface (idempotently) and keeps the desc.
    g->xcb_surface = xcb;
    gui2_linux_gpu_release_hidden(g);
    CHECK(g->surface == NULL && !g->surface_configured && spy.live_surfaces == 0);
    gui2_linux_gpu_release_hidden(g);
    CHECK(g->surface == NULL && spy.live_surfaces == 0);
    CHECK(g->xcb_surface.kind == GUI2_LINUX_SURFACE_XCB && g->xcb_surface.xcb_window == 0x1234u);

    // Resizing while hidden (no target_tex) does not recreate the surface.
    gui2_linux_gpu_resize(g, DIM, DIM, 1.0f);
    CHECK(g->surface == NULL && spy.surfaces == 0);

    // Configuring targets attempts to recreate the XCB surface with the saved descriptor.
    spy.fail_surface_create = true;
    CHECK(!sb_wgpu_configure_targets(g));
    CHECK(spy.surfaces == 1 && spy.live_surfaces == 0 && g->surface == NULL);
    CHECK(spy.last_surface_stype == WGPUSType_SurfaceSourceXCBWindow);
    CHECK(spy.last_xcb_conn == &fake_conn && spy.last_xcb_win == 0x1234u);

    // Rebinding to NULL releases the surface and clears the saved XCB descriptor.
    g->surface = (WGPUSurface)&spy.surfaces;
    g->surface_configured = false;
    spy.live_surfaces = 1;
    CHECK(gui2_linux_gpu_rebind_surface(g, NULL, DIM, DIM, 1.0f));
    CHECK(g->surface == NULL && spy.live_surfaces == 0);
    CHECK(g->xcb_surface.kind == GUI2_LINUX_SURFACE_HEADLESS);
    CHECK(sb_wgpu_configure_targets(g));
    CHECK(spy.surfaces == 1 && g->surface == NULL);

    // A failed rebind to another surface clears any previously saved XCB descriptor.
    g->xcb_surface = xcb;
    CHECK(!gui2_linux_gpu_rebind_surface(g, &wl, DIM, DIM, 1.0f));
    CHECK(g->xcb_surface.kind == GUI2_LINUX_SURFACE_HEADLESS && g->surface == NULL);

    g->headless = true;
    gui2_linux_gpu_release_hidden(g);
    reset_spy(DENY_NONE, false);
}

int main(void) {
    Gui2LinuxGpu *g = gui2_linux_gpu_create(NULL, DIM, DIM, 1.0f, false);
    CHECK(g != NULL);
    test_backends(g);
    uint8_t *out = (uint8_t *)malloc(FRAME_BYTES);
    CHECK(out != NULL);
    test_hidden(g, out);
    gui2_linux_gpu_release_hidden(g);
    test_images(g, out);
    test_triangles(g, out);
    gui2_linux_gpu_release_hidden(g);
    check_buffers(g, false);
    test_xcb_surface_hide(g);
    free(out);
    gui2_linux_gpu_destroy(g);
    printf("wgpu_mem_linux_test: ok\n");
    return 0;
}
