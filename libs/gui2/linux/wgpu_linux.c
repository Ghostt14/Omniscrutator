#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include "wgpu_linux_internal.h"
#include "wgpu_linux_backend.h"
#include "shaders_wgsl.h"
#include <math.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static WGPUStringView sv(const char *s) {
    return (WGPUStringView){ .data = s, .length = s ? strlen(s) : 0 };
}

typedef struct { WGPUDevice device; bool done; } DeviceWait;
static void on_device(WGPURequestDeviceStatus st, WGPUDevice d, WGPUStringView msg, void *u1, void *u2) {
    (void)u2; DeviceWait *w = (DeviceWait *)u1;
    if (st == WGPURequestDeviceStatus_Success) w->device = d;
    else fprintf(stderr, "wgpu device err (%d): %.*s\n", (int)st, (int)msg.length, msg.data ? msg.data : "");
    w->done = true;
}

typedef struct { WGPUMapAsyncStatus status; bool done; } MapWait;
static void on_map(WGPUMapAsyncStatus st, WGPUStringView msg, void *u1, void *u2) {
    (void)msg; (void)u2; MapWait *w = (MapWait *)u1;
    w->status = st; w->done = true;
}

WGPURenderPipeline sb_wgpu_make_pso(
    WGPUDevice dev, WGPUPipelineLayout pl, WGPUShaderModule sm,
    const char *vs, const char *fs, WGPUTextureFormat fmt, bool blend_premul
) {
    WGPUBlendState blend = WGPU_BLEND_STATE_INIT;
    blend.color.operation = WGPUBlendOperation_Add;
    blend.color.srcFactor = WGPUBlendFactor_One;
    blend.color.dstFactor = WGPUBlendFactor_OneMinusSrcAlpha;
    blend.alpha.operation = WGPUBlendOperation_Add;
    blend.alpha.srcFactor = WGPUBlendFactor_One;
    blend.alpha.dstFactor = WGPUBlendFactor_OneMinusSrcAlpha;

    WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
    target.format = fmt;
    target.blend = blend_premul ? &blend : NULL;
    target.writeMask = WGPUColorWriteMask_All;

    WGPUFragmentState frag = WGPU_FRAGMENT_STATE_INIT;
    frag.module = sm;
    frag.entryPoint = sv(fs);
    frag.targetCount = 1;
    frag.targets = &target;

    WGPURenderPipelineDescriptor desc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    desc.layout = pl;
    desc.vertex.module = sm;
    desc.vertex.entryPoint = sv(vs);
    desc.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    desc.primitive.frontFace = WGPUFrontFace_CCW;
    desc.primitive.cullMode = WGPUCullMode_None;
    desc.multisample.count = 1;
    desc.multisample.mask = 0xFFFFFFFFu;
    desc.fragment = &frag;
    return wgpuDeviceCreateRenderPipeline(dev, &desc);
}

static void surface_pick_caps(
    WGPUSurface surface, WGPUAdapter adapter,
    WGPUTextureFormat *io_fmt, WGPUCompositeAlphaMode *out_alpha
) {
    WGPUSurfaceCapabilities caps = WGPU_SURFACE_CAPABILITIES_INIT;
    wgpuSurfaceGetCapabilities(surface, adapter, &caps);
    WGPUCompositeAlphaMode amode = WGPUCompositeAlphaMode_Auto;
    for (size_t i = 0; i < caps.alphaModeCount; i++) {
        if (caps.alphaModes[i] == WGPUCompositeAlphaMode_Premultiplied) {
            amode = WGPUCompositeAlphaMode_Premultiplied;
            break;
        }
    }
    if (io_fmt && caps.formatCount > 0) {
        bool keep = false;
        for (size_t i = 0; i < caps.formatCount; i++) {
            if (caps.formats[i] == *io_fmt) { keep = true; break; }
        }
        if (!keep) {
            for (size_t i = 0; i < caps.formatCount; i++) {
                if (caps.formats[i] == WGPUTextureFormat_BGRA8UnormSrgb ||
                    caps.formats[i] == WGPUTextureFormat_RGBA8UnormSrgb) {
                    *io_fmt = caps.formats[i];
                    keep = true;
                    break;
                }
            }
            if (!keep) *io_fmt = caps.formats[0];
        }
    }
    wgpuSurfaceCapabilitiesFreeMembers(caps);
    if (out_alpha) *out_alpha = amode;
}

static void save_xcb_surface(Gui2LinuxGpu *g, const Gui2LinuxSurfaceDesc *sd) {
    if (sd && sd->kind == GUI2_LINUX_SURFACE_XCB) g->xcb_surface = *sd;
    else memset(&g->xcb_surface, 0, sizeof(g->xcb_surface));
}

static void drop_surface(Gui2LinuxGpu *g) {
    if (g->surface) {
        if (g->surface_configured) wgpuSurfaceUnconfigure(g->surface);
        wgpuSurfaceRelease(g->surface);
        g->surface = NULL;
    }
    g->surface_configured = false;
}

static void surface_configure(Gui2LinuxGpu *g, uint32_t pw, uint32_t ph) {
    if (g->headless || !g->surface) return;
    WGPUCompositeAlphaMode amode = WGPUCompositeAlphaMode_Auto;
    surface_pick_caps(g->surface, g->adapter, &g->target_fmt, &amode);
    WGPUSurfaceConfiguration cfg = WGPU_SURFACE_CONFIGURATION_INIT;
    cfg.device = g->device;
    cfg.format = g->target_fmt;
    cfg.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopyDst;
    cfg.width = pw;
    cfg.height = ph;
    cfg.presentMode = WGPUPresentMode_Fifo;
    cfg.alphaMode = amode;
    wgpuSurfaceConfigure(g->surface, &cfg);
    g->surface_configured = true;
}

static WGPUBindGroup make_filter_bg(
    WGPUDevice dev, WGPUBindGroupLayout layout,
    WGPUBuffer buf, uint64_t buf_size, WGPUTextureView view, WGPUSampler samp
) {
    if (!view) return NULL;
    WGPUBindGroupEntry e[3] = {
        { .binding = 0, .buffer = buf, .size = buf_size },
        { .binding = 1, .textureView = view },
        { .binding = 2, .sampler = samp },
    };
    WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bgd.layout = layout;
    bgd.entryCount = 3;
    bgd.entries = e;
    return wgpuDeviceCreateBindGroup(dev, &bgd);
}

static void drop_tex(WGPUTexture *tex, WGPUTextureView *view, bool destroy_now) {
    if (view && *view) { wgpuTextureViewRelease(*view); *view = NULL; }
    if (tex && *tex) {
        if (destroy_now) wgpuTextureDestroy(*tex);
        wgpuTextureRelease(*tex);
        *tex = NULL;
    }
}

static void release_blur_resources(Gui2LinuxGpu *g, bool destroy_now) {
    if (g->frost_bg) { wgpuBindGroupRelease(g->frost_bg); g->frost_bg = NULL; }
    if (g->frost_base_bg) { wgpuBindGroupRelease(g->frost_base_bg); g->frost_base_bg = NULL; }
    if (g->scroll_src_bg) { wgpuBindGroupRelease(g->scroll_src_bg); g->scroll_src_bg = NULL; }
    if (g->scroll_frost_bg) { wgpuBindGroupRelease(g->scroll_frost_bg); g->scroll_frost_bg = NULL; }
    for (int i = 0; i < 3; i++) {
        if (g->blur_bg[i]) { wgpuBindGroupRelease(g->blur_bg[i]); g->blur_bg[i] = NULL; }
    }
    for (int i = 0; i < 2; i++) drop_tex(&g->blur_tex[i], &g->blur_view[i], destroy_now);
    drop_tex(&g->scroll_tex, &g->scroll_view, destroy_now);
    drop_tex(&g->frost_base_tex, &g->frost_base_view, destroy_now);
    g->blur_w = 0;
    g->blur_h = 0;
}

static void release_target_resources(Gui2LinuxGpu *g, bool destroy_now) {
    release_blur_resources(g, destroy_now);
    drop_tex(&g->target_tex, &g->target_view, destroy_now);
    g->px_w = 0;
    g->px_h = 0;
}

static void release_atlas_resources(Gui2LinuxGpu *g, bool destroy_now) {
    if (g->main_bg) { wgpuBindGroupRelease(g->main_bg); g->main_bg = NULL; }
    drop_tex(&g->glyph_tex, &g->glyph_view, destroy_now);
    drop_tex(&g->icon_tex, &g->icon_view, destroy_now);
    g->glyph_tex_dim = 0;
    g->icon_tex_w = 0;
    g->icon_tex_h = 0;
}

static float valid_scale(float scale, float fallback) {
    return (isfinite(scale) && scale >= 0.25f && scale <= 8.0f) ? scale : fallback;
}

void sb_wgpu_target_dims(const Gui2LinuxGpu *g, uint32_t *out_w, uint32_t *out_h) {
    // Wayland requires buffer dimensions to be exact multiples of wl_surface buffer_scale.
    uint32_t bs = (!g->headless && g->buffer_scale > 1u) ? g->buffer_scale : 1u;
    float log_scale = g->scale / (float)bs;
    if (out_w) *out_w = (uint32_t)fmaxf(1.0f, roundf((float)g->width_pt * log_scale)) * bs;
    if (out_h) *out_h = (uint32_t)fmaxf(1.0f, roundf((float)g->height_pt * log_scale)) * bs;
}

bool sb_wgpu_configure_targets(Gui2LinuxGpu *g) {
    uint32_t pw = 0, ph = 0;
    sb_wgpu_target_dims(g, &pw, &ph);

    if (!g->headless && !g->surface && g->xcb_surface.kind == GUI2_LINUX_SURFACE_XCB) {
        g->surface = create_surface(g->instance, &g->xcb_surface);
        if (!g->surface) return false;
        g->surface_configured = false;
    }
    if (!g->headless && g->surface && (!g->surface_configured || g->px_w != pw || g->px_h != ph)) {
        surface_configure(g, pw, ph);
    }

    if (g->target_tex && g->target_tex_fmt == g->target_fmt && g->px_w == pw && g->px_h == ph) return true;
    release_target_resources(g, false);

    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
    td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc | WGPUTextureUsage_TextureBinding;
    td.dimension = WGPUTextureDimension_2D;
    td.size = (WGPUExtent3D){ pw, ph, 1 };
    td.format = g->target_fmt;
    td.mipLevelCount = 1;
    td.sampleCount = 1;
    g->target_tex = wgpuDeviceCreateTexture(g->device, &td);
    if (!g->target_tex) return false;
    g->target_view = wgpuTextureCreateView(g->target_tex, NULL);
    if (!g->target_view) { release_target_resources(g, false); return false; }

    g->px_w = pw;
    g->px_h = ph;
    g->target_tex_fmt = g->target_fmt;
    return true;
}

static bool make_aux_tex(WGPUDevice dev, uint32_t w, uint32_t h, WGPUTextureFormat fmt,
                         WGPUTextureUsage usage, WGPUTexture *out_tex, WGPUTextureView *out_view) {
    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
    td.dimension = WGPUTextureDimension_2D;
    td.size = (WGPUExtent3D){ w, h, 1 };
    td.format = fmt;
    td.mipLevelCount = 1;
    td.sampleCount = 1;
    td.usage = usage;
    *out_tex = wgpuDeviceCreateTexture(dev, &td);
    *out_view = *out_tex ? wgpuTextureCreateView(*out_tex, NULL) : NULL;
    return *out_view != NULL;
}

bool sb_wgpu_ensure_blur_targets(Gui2LinuxGpu *g, bool need_scroll, bool need_panel) {
    if (!g || !g->target_view || g->px_w == 0 || g->px_h == 0) return false;
    const WGPUTextureUsage rt_use = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding;
    const WGPUTextureUsage cp_use = WGPUTextureUsage_CopyDst | WGPUTextureUsage_TextureBinding;
    if (!g->frost_base_bg) {
        if (!make_aux_tex(g->device, g->px_w, g->px_h, g->target_tex_fmt, cp_use, &g->frost_base_tex, &g->frost_base_view)) goto fail;
        g->frost_base_bg = make_filter_bg(g->device, g->blur_bgl, g->blur_buf, sizeof(BlurUni), g->frost_base_view, g->linear_samp);
        if (!g->frost_base_bg) goto fail;
    }
    if (need_scroll && (!g->scroll_src_bg || !g->scroll_frost_bg)) {
        if (!make_aux_tex(g->device, g->px_w, g->px_h, g->target_tex_fmt, rt_use, &g->scroll_tex, &g->scroll_view)) goto fail;
        g->scroll_src_bg   = make_filter_bg(g->device, g->frost_bgl, g->frost_buf, sizeof(FrostUniforms), g->target_view, g->linear_samp);
        g->scroll_frost_bg = make_filter_bg(g->device, g->frost_bgl, g->frost_buf, sizeof(FrostUniforms), g->scroll_view, g->linear_samp);
        if (!g->scroll_src_bg || !g->scroll_frost_bg) goto fail;
    }
    if (need_panel && !g->frost_bg) {
        // Quarter-Retina (point-resolution) ping-pong textures for 6-pass separable Gaussian blur.
        g->blur_w = g->px_w / 2u > 1u ? g->px_w / 2u : 1u;
        g->blur_h = g->px_h / 2u > 1u ? g->px_h / 2u : 1u;
        for (int i = 0; i < 2; i++) {
            if (!make_aux_tex(g->device, g->blur_w, g->blur_h, g->target_tex_fmt, rt_use, &g->blur_tex[i], &g->blur_view[i])) goto fail;
        }
        g->blur_bg[0] = make_filter_bg(g->device, g->blur_bgl,  g->blur_buf,  sizeof(BlurUni),       g->target_view,  g->linear_samp);
        g->blur_bg[1] = make_filter_bg(g->device, g->blur_bgl,  g->blur_buf,  sizeof(BlurUni),       g->blur_view[0], g->linear_samp);
        g->blur_bg[2] = make_filter_bg(g->device, g->blur_bgl,  g->blur_buf,  sizeof(BlurUni),       g->blur_view[1], g->linear_samp);
        g->frost_bg   = make_filter_bg(g->device, g->frost_bgl, g->frost_buf, sizeof(FrostUniforms), g->blur_view[1], g->linear_samp);
        if (!g->blur_bg[0] || !g->blur_bg[1] || !g->blur_bg[2] || !g->frost_bg) goto fail;
    }
    return true;
fail:
    release_blur_resources(g, false);
    return false;
}

static void ensure_buf(WGPUDevice dev, WGPUBuffer *buf, WGPUBufferUsage usage, uint64_t size) {
    if (*buf) return;
    WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
    bd.usage = usage | WGPUBufferUsage_CopyDst;
    bd.size = size;
    *buf = wgpuDeviceCreateBuffer(dev, &bd);
}

static void drop_buf(WGPUBuffer *buf) {
    if (!*buf) return;
    wgpuBufferDestroy(*buf);
    wgpuBufferRelease(*buf);
    *buf = NULL;
}

// Every frame rewrites what it reads, so these hold nothing worth keeping while hidden. Even the
// small uniform buffers go: one live allocation pins a whole block of wgpu's memory pool.
static void release_draw_buffers(Gui2LinuxGpu *g) {
    if (g->main_bg) { wgpuBindGroupRelease(g->main_bg); g->main_bg = NULL; }
    WGPUBuffer *bufs[] = {
        &g->uni_buf, &g->blur_buf, &g->frost_buf,
        &g->quad_buf, &g->tri_buf, &g->glyph_buf, &g->icon_buf, &g->stroke_buf, &g->clip_buf,
    };
    for (size_t i = 0; i < sizeof(bufs) / sizeof(bufs[0]); i++) drop_buf(bufs[i]);
    free(g->quad_scratch);   g->quad_scratch = NULL;
    free(g->glyph_scratch);  g->glyph_scratch = NULL;
    free(g->icon_scratch);   g->icon_scratch = NULL;
    free(g->clip_scratch);   g->clip_scratch = NULL;
    free(g->tri_scratch);    g->tri_scratch = NULL;
    free(g->stroke_scratch); g->stroke_scratch = NULL;
}

bool sb_wgpu_ensure_draw_buffers(Gui2LinuxGpu *g) {
    if (g->uni_buf && g->blur_buf && g->frost_buf &&
        g->quad_buf && g->tri_buf && g->glyph_buf && g->icon_buf && g->stroke_buf && g->clip_buf &&
        g->quad_scratch && g->tri_scratch && g->glyph_scratch && g->icon_scratch && g->clip_scratch && g->stroke_scratch) {
        return true;
    }
    const WGPUBufferUsage uni = WGPUBufferUsage_Uniform, sto = WGPUBufferUsage_Storage;
    ensure_buf(g->device, &g->uni_buf,    uni, sizeof(FrameUniforms));
    ensure_buf(g->device, &g->blur_buf,   uni, sizeof(BlurUni));
    ensure_buf(g->device, &g->frost_buf,  uni, sizeof(FrostUniforms));
    ensure_buf(g->device, &g->quad_buf,   sto, (uint64_t)MAX_QUADS * sizeof(QuadInst));
    ensure_buf(g->device, &g->glyph_buf,  sto, (uint64_t)MAX_GLYPHS * sizeof(GlyphInst));
    ensure_buf(g->device, &g->icon_buf,   sto, (uint64_t)MAX_ICONS * sizeof(GlyphInst));
    ensure_buf(g->device, &g->tri_buf,    sto, (uint64_t)MAX_TRIS * sizeof(TriInst));
    ensure_buf(g->device, &g->stroke_buf, sto, (uint64_t)MAX_STROKES * sizeof(StrokeInst));
    ensure_buf(g->device, &g->clip_buf,   sto, (uint64_t)MAX_CLIPS * sizeof(ClipRect));
    if (!g->quad_scratch)   g->quad_scratch   = (QuadInst *)calloc(MAX_QUADS, sizeof(QuadInst));
    if (!g->glyph_scratch)  g->glyph_scratch  = (GlyphInst *)calloc(MAX_GLYPHS, sizeof(GlyphInst));
    if (!g->icon_scratch)   g->icon_scratch   = (GlyphInst *)calloc(MAX_ICONS, sizeof(GlyphInst));
    if (!g->clip_scratch)   g->clip_scratch   = (ClipRect *)calloc(MAX_CLIPS, sizeof(ClipRect));
    if (!g->tri_scratch)    g->tri_scratch    = (TriInst *)calloc(MAX_TRIS, sizeof(TriInst));
    if (!g->stroke_scratch) g->stroke_scratch = (StrokeInst *)calloc(MAX_STROKES, sizeof(StrokeInst));
    return g->uni_buf && g->blur_buf && g->frost_buf &&
           g->quad_buf && g->tri_buf && g->glyph_buf && g->icon_buf && g->stroke_buf && g->clip_buf &&
           g->quad_scratch && g->tri_scratch && g->glyph_scratch && g->icon_scratch && g->clip_scratch && g->stroke_scratch;
}

static bool make_atlas_tex(WGPUDevice dev, uint32_t w, uint32_t h, WGPUTextureFormat fmt,
                           WGPUTexture *out_tex, WGPUTextureView *out_view) {
    WGPUTextureDescriptor atd = WGPU_TEXTURE_DESCRIPTOR_INIT;
    atd.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    atd.dimension = WGPUTextureDimension_2D;
    atd.size = (WGPUExtent3D){ w, h, 1 };
    atd.format = fmt;
    atd.mipLevelCount = 1;
    atd.sampleCount = 1;
    WGPUTexture tex = wgpuDeviceCreateTexture(dev, &atd);
    if (!tex) return false;
    WGPUTextureView view = wgpuTextureCreateView(tex, NULL);
    if (!view) { wgpuTextureRelease(tex); return false; }
    drop_tex(out_tex, out_view, false);
    *out_tex = tex;
    *out_view = view;
    return true;
}

bool sb_wgpu_ensure_atlases(Gui2LinuxGpu *g, uint32_t glyph_dim, uint32_t icon_w, uint32_t icon_h,
                            bool *out_glyph_new, bool *out_icon_new) {
    bool g_new = false, i_new = false;
    uint32_t want_gd = glyph_dim > 0u ? glyph_dim : (g->glyph_tex_dim > 0u ? g->glyph_tex_dim : 1u);
    uint32_t want_iw = icon_w > 0u ? icon_w : (g->icon_tex_w > 0u ? g->icon_tex_w : 1u);
    uint32_t want_ih = icon_h > 0u ? icon_h : (g->icon_tex_h > 0u ? g->icon_tex_h : 1u);
    if (!g->glyph_tex || g->glyph_tex_dim != want_gd) {
        if (!make_atlas_tex(g->device, want_gd, want_gd, WGPUTextureFormat_R8Unorm, &g->glyph_tex, &g->glyph_view)) return false;
        g->glyph_tex_dim = want_gd;
        g_new = true;
    }
    if (!g->icon_tex || g->icon_tex_w != want_iw || g->icon_tex_h != want_ih) {
        if (!make_atlas_tex(g->device, want_iw, want_ih, WGPUTextureFormat_BGRA8UnormSrgb, &g->icon_tex, &g->icon_view)) return false;
        g->icon_tex_w = want_iw;
        g->icon_tex_h = want_ih;
        i_new = true;
    }
    if (g_new || i_new || !g->main_bg) {
        WGPUBindGroupEntry bge[11];
        memset(bge, 0, sizeof(bge));
        bge[0].binding = 0; bge[0].buffer = g->uni_buf;    bge[0].size = sizeof(FrameUniforms);
        bge[1].binding = 1; bge[1].buffer = g->quad_buf;   bge[1].size = (uint64_t)MAX_QUADS * sizeof(QuadInst);
        bge[2].binding = 2; bge[2].buffer = g->glyph_buf;  bge[2].size = (uint64_t)MAX_GLYPHS * sizeof(GlyphInst);
        bge[3].binding = 3; bge[3].buffer = g->icon_buf;   bge[3].size = (uint64_t)MAX_ICONS * sizeof(GlyphInst);
        bge[4].binding = 4; bge[4].buffer = g->clip_buf;   bge[4].size = (uint64_t)MAX_CLIPS * sizeof(ClipRect);
        bge[5].binding = 5; bge[5].textureView = g->glyph_view;
        bge[6].binding = 6; bge[6].sampler = g->glyph_samp;
        bge[7].binding = 7; bge[7].textureView = g->icon_view;
        bge[8].binding = 8; bge[8].sampler = g->icon_samp;
        bge[9].binding = 9; bge[9].buffer = g->stroke_buf; bge[9].size = (uint64_t)MAX_STROKES * sizeof(StrokeInst);
        bge[10].binding = 10; bge[10].buffer = g->tri_buf; bge[10].size = (uint64_t)MAX_TRIS * sizeof(TriInst);
        WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        bgd.layout = g->main_bgl; bgd.entryCount = 11; bgd.entries = bge;
        WGPUBindGroup bg = wgpuDeviceCreateBindGroup(g->device, &bgd);
        if (!bg) return false;
        if (g->main_bg) wgpuBindGroupRelease(g->main_bg);
        g->main_bg = bg;
    }
    if (out_glyph_new) *out_glyph_new = g_new;
    if (out_icon_new) *out_icon_new = i_new;
    return true;
}

void gui2_linux_gpu_release_hidden(Gui2LinuxGpu *g) {
    if (!g) return;
    // Uploads queued since the last frame pin their textures until a submit flushes them.
    if (g->queue) wgpuQueueSubmit(g->queue, 0, NULL);
    if (g->device) wgpuDevicePoll(g->device, true, NULL);
    if (!g->headless && g->surface) {
        if (g->xcb_surface.kind == GUI2_LINUX_SURFACE_XCB) {
            // wgpuSurfaceUnconfigure alone keeps the Vulkan swapchain alive in wgpu-native v29;
            // release the XCB surface while hidden and recreate it on the next configure.
            drop_surface(g);
        } else if (g->surface_configured) {
            wgpuSurfaceUnconfigure(g->surface);
            g->surface_configured = false;
        }
    }
    release_target_resources(g, true);
    release_draw_buffers(g);
    release_atlas_resources(g, true);
    sb_icon_atlas_trim(g->icon);
    sb_wgpu_release_hidden_images(g);
    if (g->device) wgpuDevicePoll(g->device, true, NULL);
}

Gui2LinuxGpu *gui2_linux_gpu_create(const Gui2LinuxSurfaceDesc *surf, uint32_t width_pt, uint32_t height_pt, float scale, bool light_bg) {
    Gui2LinuxGpu *g = (Gui2LinuxGpu *)calloc(1, sizeof(Gui2LinuxGpu));
    if (!g) return NULL;
    g->width_pt = width_pt > 0 ? width_pt : 750;
    g->height_pt = height_pt > 0 ? height_pt : 460;
    g->scale = valid_scale(scale, 2.0f);
    g->headless = (!surf || surf->kind == GUI2_LINUX_SURFACE_HEADLESS);
    g->panel_backing = !g->headless;
    g->buffer_scale = (!g->headless && surf && surf->buffer_scale > 1u) ? surf->buffer_scale : 1u;
    save_xcb_surface(g, surf);
    g->light_bg = light_bg;
    g->target_fmt = WGPUTextureFormat_BGRA8UnormSrgb;

    if (!open_backend(g, surf)) { gui2_linux_gpu_destroy(g); return NULL; }
    if (!g->headless && g->surface) surface_pick_caps(g->surface, g->adapter, &g->target_fmt, NULL);

    WGPUDeviceDescriptor ddesc = WGPU_DEVICE_DESCRIPTOR_INIT;
    DeviceWait dw = { 0 };
    WGPURequestDeviceCallbackInfo dci = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    dci.mode = WGPUCallbackMode_AllowSpontaneous;
    dci.callback = on_device; dci.userdata1 = &dw;
    wgpuAdapterRequestDevice(g->adapter, &ddesc, dci);
    if (!dw.device) { gui2_linux_gpu_destroy(g); return NULL; }
    g->device = dw.device;
    g->queue = wgpuDeviceGetQueue(g->device);

    WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
    wgsl.chain.sType = WGPUSType_ShaderSourceWGSL;
    wgsl.code = sv(gui2_shaders_wgsl);
    WGPUShaderModuleDescriptor smd = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    smd.nextInChain = &wgsl.chain;
    g->shader = wgpuDeviceCreateShaderModule(g->device, &smd);
    if (!g->shader) { gui2_linux_gpu_destroy(g); return NULL; }

    // Group 0: main UI bindings
    WGPUBindGroupLayoutEntry e0[11];
    memset(e0, 0, sizeof(e0));
    e0[0].binding = 0; e0[0].visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment; e0[0].buffer.type = WGPUBufferBindingType_Uniform;
    for (uint32_t b = 1; b <= 4; b++) {
        e0[b].binding = b; e0[b].visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment; e0[b].buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
    }
    e0[5].binding = 5; e0[5].visibility = WGPUShaderStage_Fragment; e0[5].texture.sampleType = WGPUTextureSampleType_Float; e0[5].texture.viewDimension = WGPUTextureViewDimension_2D;
    e0[6].binding = 6; e0[6].visibility = WGPUShaderStage_Fragment; e0[6].sampler.type = WGPUSamplerBindingType_Filtering;
    e0[7].binding = 7; e0[7].visibility = WGPUShaderStage_Fragment; e0[7].texture.sampleType = WGPUTextureSampleType_Float; e0[7].texture.viewDimension = WGPUTextureViewDimension_2D;
    e0[8].binding = 8; e0[8].visibility = WGPUShaderStage_Fragment; e0[8].sampler.type = WGPUSamplerBindingType_Filtering;

    e0[9] = e0[1]; e0[9].binding = 9;
    e0[10] = e0[1]; e0[10].binding = 10;

    WGPUBindGroupLayoutDescriptor b0 = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    b0.entryCount = 11; b0.entries = e0;
    g->main_bgl = wgpuDeviceCreateBindGroupLayout(g->device, &b0);

    // Group 1 & 2: blur / frosted (uniform + texture + sampler)
    WGPUBindGroupLayoutEntry eb[3];
    memset(eb, 0, sizeof(eb));
    eb[0].binding = 0; eb[0].visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment; eb[0].buffer.type = WGPUBufferBindingType_Uniform;
    eb[1].binding = 1; eb[1].visibility = WGPUShaderStage_Fragment; eb[1].texture.sampleType = WGPUTextureSampleType_Float; eb[1].texture.viewDimension = WGPUTextureViewDimension_2D;
    eb[2].binding = 2; eb[2].visibility = WGPUShaderStage_Fragment; eb[2].sampler.type = WGPUSamplerBindingType_Filtering;
    WGPUBindGroupLayoutDescriptor bb = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    bb.entryCount = 3; bb.entries = eb;
    g->blur_bgl = wgpuDeviceCreateBindGroupLayout(g->device, &bb);
    g->frost_bgl = wgpuDeviceCreateBindGroupLayout(g->device, &bb);

    WGPUBindGroupLayout layouts_all[3] = { g->main_bgl, g->blur_bgl, g->frost_bgl };
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1; pld.bindGroupLayouts = &g->main_bgl;
    g->main_pl = wgpuDeviceCreatePipelineLayout(g->device, &pld);
    pld.bindGroupLayoutCount = 2; pld.bindGroupLayouts = layouts_all;
    g->blur_pl = wgpuDeviceCreatePipelineLayout(g->device, &pld);
    pld.bindGroupLayoutCount = 3; pld.bindGroupLayouts = layouts_all;
    g->frost_pl = wgpuDeviceCreatePipelineLayout(g->device, &pld);

    g->tri_pso    = sb_wgpu_make_pso(g->device, g->main_pl, g->shader, "tri_vs",    "tri_fs",    g->target_fmt, true);
    g->stroke_pso = sb_wgpu_make_pso(g->device, g->main_pl, g->shader, "stroke_vs", "stroke_fs", g->target_fmt, true);
    g->quad_pso  = sb_wgpu_make_pso(g->device, g->main_pl,  g->shader, "quad_vs",       "quad_fs",    g->target_fmt, true);
    g->glyph_pso = sb_wgpu_make_pso(g->device, g->main_pl,  g->shader, "glyph_vs",      "glyph_fs",   g->target_fmt, true);
    g->icon_pso  = sb_wgpu_make_pso(g->device, g->main_pl,  g->shader, "icon_vs",       "icon_fs",    g->target_fmt, true);
    g->blur_pso  = sb_wgpu_make_pso(g->device, g->blur_pl,  g->shader, "vs_fullscreen", "fs_blur",    g->target_fmt, false);
    g->scroll_pso = sb_wgpu_make_pso(g->device, g->frost_pl, g->shader, "vs_frosted",   "fs_scroll_vertical", g->target_fmt, false);
    g->frost_pso  = sb_wgpu_make_pso(g->device, g->frost_pl, g->shader, "vs_frosted",   "fs_frosted",         g->target_fmt, false);
    if (!g->tri_pso || !g->stroke_pso || !g->quad_pso || !g->glyph_pso || !g->icon_pso || !g->blur_pso || !g->scroll_pso || !g->frost_pso) {
        gui2_linux_gpu_destroy(g); return NULL;
    }

    WGPUSamplerDescriptor sd = WGPU_SAMPLER_DESCRIPTOR_INIT;
    sd.magFilter = WGPUFilterMode_Nearest; sd.minFilter = WGPUFilterMode_Nearest;
    sd.addressModeU = WGPUAddressMode_ClampToEdge; sd.addressModeV = WGPUAddressMode_ClampToEdge;
    g->glyph_samp = wgpuDeviceCreateSampler(g->device, &sd);

    sd.magFilter = WGPUFilterMode_Linear; sd.minFilter = WGPUFilterMode_Linear;
    g->icon_samp = wgpuDeviceCreateSampler(g->device, &sd);
    g->linear_samp = wgpuDeviceCreateSampler(g->device, &sd);

    // Defer render targets, swapchain, draw buffers, GPU atlases, and icon cache until
    // the first draw so --background startup and hidden panels hold zero transient textures.
    g->text = gui2_linux_text_create();
    if (!g->text) { gui2_linux_gpu_destroy(g); return NULL; }
    return g;
}

bool gui2_linux_gpu_rebind_surface(Gui2LinuxGpu *g, const Gui2LinuxSurfaceDesc *sd, uint32_t width_pt, uint32_t height_pt, float scale) {
    if (!g || g->headless) return false;
    drop_surface(g);
    save_xcb_surface(g, NULL);
    if (width_pt > 0) g->width_pt = width_pt;
    if (height_pt > 0) g->height_pt = height_pt;
    g->scale = valid_scale(scale, g->scale);
    if (!sd || sd->kind == GUI2_LINUX_SURFACE_HEADLESS) {
        gui2_linux_gpu_release_hidden(g);
        return true;
    }
    g->buffer_scale = sd->buffer_scale > 1u ? sd->buffer_scale : 1u;
    g->surface = create_surface(g->instance, sd);
    if (!g->surface) return false;
    save_xcb_surface(g, sd);
    return sb_wgpu_configure_targets(g);
}

void gui2_linux_gpu_evict_icon_path(Gui2LinuxGpu *g, const uint8_t *path, uint32_t len) {
    if (!g || !g->icon) return;
    gui2_linux_icon_evict_path(g->icon, path, len);
}

void gui2_linux_gpu_invalidate_all_icons(Gui2LinuxGpu *g) {
    if (!g || !g->icon) return;
    gui2_linux_icon_invalidate_all(g->icon);
}

void gui2_linux_gpu_resize(Gui2LinuxGpu *g, uint32_t width_pt, uint32_t height_pt, float scale) {
    if (!g) return;
    g->width_pt = width_pt > 0 ? width_pt : g->width_pt;
    g->height_pt = height_pt > 0 ? height_pt : g->height_pt;
    g->scale = valid_scale(scale, g->scale);
    if (g->target_tex) sb_wgpu_configure_targets(g);
}

void gui2_linux_gpu_set_light_bg(Gui2LinuxGpu *g, bool light_bg) {
    if (g) g->light_bg = light_bg;
}

void gui2_linux_gpu_set_panel_backing(Gui2LinuxGpu *g, bool enabled) {
    if (g) g->panel_backing = enabled;
}

bool gui2_linux_gpu_metrics(Gui2LinuxGpu *g, uint16_t size_milli, uint8_t face, float out[4]) {
    return g && gui2_linux_text_metrics(g->text, size_milli, face, g->scale, out);
}

uint64_t gui2_linux_gpu_measure_milli(Gui2LinuxGpu *g, const uint8_t *utf8, uint32_t len, uint16_t size_milli, uint8_t weight) {
    if (!g || !g->text) return 0;
    return gui2_linux_text_measure_milli(g->text, utf8, len, size_milli, weight, g->scale);
}

uint64_t gui2_linux_gpu_field_offsets(
    Gui2LinuxGpu *g, const uint8_t *utf8, uint32_t len, uint16_t size_milli,
    uint8_t weight, const uint64_t *bytes, uint64_t count, float *out, uint64_t cap
) {
    if (!g || !g->text) return 0;
    return gui2_linux_text_field_offsets(g->text, utf8, len, size_milli, weight, g->scale, bytes, count, out, cap);
}

static bool write_rgba_png(const char *path, const uint8_t *mapped, uint32_t bpr, uint32_t w, uint32_t h, bool bgra) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) { fclose(fp); return false; }

    png_infop info = png_create_info_struct(png);
    uint8_t *row = (uint8_t *)malloc((size_t)w * 4u);
    if (!info || !row) {
        free(row);
        png_destroy_write_struct(&png, info ? &info : NULL);
        fclose(fp);
        return false;
    }

    if (setjmp(png_jmpbuf(png)) != 0) {
        free(row);
        png_destroy_write_struct(&png, &info);
        fclose(fp);
        return false;
    }

    png_init_io(png, fp);
    png_set_IHDR(png, info, w, h, 8, PNG_COLOR_TYPE_RGBA,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *sp = mapped + (size_t)y * bpr;
        for (uint32_t x = 0; x < w; x++) {
            uint8_t r = sp[x * 4u + (bgra ? 2u : 0u)];
            uint8_t gr = sp[x * 4u + 1u];
            uint8_t b = sp[x * 4u + (bgra ? 0u : 2u)];
            uint8_t a = sp[x * 4u + 3u];
            if (a > 0 && a < 255) {
                r = (uint8_t)fminf(255.0f, roundf((float)r * 255.0f / (float)a));
                gr = (uint8_t)fminf(255.0f, roundf((float)gr * 255.0f / (float)a));
                b = (uint8_t)fminf(255.0f, roundf((float)b * 255.0f / (float)a));
            }
            row[x * 4u + 0u] = r; row[x * 4u + 1u] = gr; row[x * 4u + 2u] = b; row[x * 4u + 3u] = a;
        }
        png_write_row(png, row);
    }
    png_write_end(png, NULL);
    free(row);
    png_destroy_write_struct(&png, &info);
    return fclose(fp) == 0;
}

static bool readback(Gui2LinuxGpu *g, const char *path, uint8_t *pixels) {
    if (!g || !g->target_tex || g->px_w == 0 || g->px_h == 0) return false;
    uint32_t bpr = ((g->px_w * 4u + 255u) / 256u) * 256u;
    uint64_t total = (uint64_t)bpr * g->px_h;

    WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
    bd.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
    bd.size = total;
    WGPUBuffer rb = wgpuDeviceCreateBuffer(g->device, &bd);
    if (!rb) return false;

    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g->device, NULL);
    if (!enc) { wgpuBufferRelease(rb); return false; }
    WGPUTexelCopyTextureInfo src = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT; src.texture = g->target_tex;
    WGPUTexelCopyBufferInfo dst = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
    dst.buffer = rb; dst.layout.bytesPerRow = bpr; dst.layout.rowsPerImage = g->px_h;
    WGPUExtent3D ext = { g->px_w, g->px_h, 1 };
    wgpuCommandEncoderCopyTextureToBuffer(enc, &src, &dst, &ext);
    WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, NULL);
    wgpuQueueSubmit(g->queue, 1, &cb);
    wgpuCommandBufferRelease(cb); wgpuCommandEncoderRelease(enc);

    MapWait mw = { 0 };
    WGPUBufferMapCallbackInfo mci = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    mci.mode = WGPUCallbackMode_AllowSpontaneous; mci.callback = on_map; mci.userdata1 = &mw;
    wgpuBufferMapAsync(rb, WGPUMapMode_Read, 0, total, mci);
    wgpuDevicePoll(g->device, true, NULL);
    if (!mw.done || mw.status != WGPUMapAsyncStatus_Success) { wgpuBufferRelease(rb); return false; }

    const uint8_t *mapped = (const uint8_t *)wgpuBufferGetConstMappedRange(rb, 0, total);
    bool bgra = (g->target_fmt == WGPUTextureFormat_BGRA8UnormSrgb ||
                 g->target_fmt == WGPUTextureFormat_BGRA8Unorm);
    bool ok = mapped != NULL;
    if (mapped && path) {
        ok = write_rgba_png(path, mapped, bpr, g->px_w, g->px_h, bgra);
    } else if (mapped) {
        // WindowHost.read_pixels is tightly packed BGRA8 even for an RGBA texture.
        for (uint32_t y = 0; y < g->px_h; y++) {
            const uint8_t *row = mapped + (size_t)y * bpr;
            uint8_t *out = pixels + (size_t)y * g->px_w * 4;
            memcpy(out, row, (size_t)g->px_w * 4);
            if (!bgra) {
                for (uint32_t x = 0; x < g->px_w; x++) {
                    out[x * 4] = row[x * 4 + 2];
                    out[x * 4 + 2] = row[x * 4];
                }
            }
        }
    }
    wgpuBufferUnmap(rb);
    drop_buf(&rb);
    return ok;
}

bool gui2_linux_gpu_save_png(Gui2LinuxGpu *g, const char *path) {
    return path && readback(g, path, NULL);
}

uint64_t gui2_linux_gpu_read_pixels(Gui2LinuxGpu *g, uint8_t *dst, uint64_t dst_cap) {
    if (!g) return 0;
    if (dst_cap == 0) {
        uint32_t pw = g->px_w, ph = g->px_h;
        if (pw == 0 || ph == 0) sb_wgpu_target_dims(g, &pw, &ph);
        return ((uint64_t)pw << 32) | ph;
    }
    if (!dst) return 0;
    uint64_t n = (uint64_t)g->px_w * g->px_h * 4;
    return n && n <= dst_cap && readback(g, NULL, dst) ? n : 0;
}

void gui2_linux_gpu_destroy(Gui2LinuxGpu *g) {
    if (!g) return;
    if (g->text) gui2_linux_text_destroy(g->text);
    if (g->icon) gui2_linux_icon_destroy(g->icon);
    sb_wgpu_destroy_images(g);
    release_target_resources(g, false);
    release_atlas_resources(g, false);
    release_draw_buffers(g);
    if (g->linear_samp) wgpuSamplerRelease(g->linear_samp);
    if (g->icon_samp)   wgpuSamplerRelease(g->icon_samp);
    if (g->glyph_samp)  wgpuSamplerRelease(g->glyph_samp);
    if (g->frost_pso)   wgpuRenderPipelineRelease(g->frost_pso);
    if (g->scroll_pso)  wgpuRenderPipelineRelease(g->scroll_pso);
    if (g->blur_pso)    wgpuRenderPipelineRelease(g->blur_pso);
    if (g->icon_pso)    wgpuRenderPipelineRelease(g->icon_pso);
    if (g->glyph_pso)   wgpuRenderPipelineRelease(g->glyph_pso);
    if (g->tri_pso)     wgpuRenderPipelineRelease(g->tri_pso);
    if (g->stroke_pso)  wgpuRenderPipelineRelease(g->stroke_pso);
    if (g->quad_pso)    wgpuRenderPipelineRelease(g->quad_pso);
    if (g->frost_pl)    wgpuPipelineLayoutRelease(g->frost_pl);
    if (g->blur_pl)     wgpuPipelineLayoutRelease(g->blur_pl);
    if (g->main_pl)     wgpuPipelineLayoutRelease(g->main_pl);
    if (g->frost_bgl)   wgpuBindGroupLayoutRelease(g->frost_bgl);
    if (g->blur_bgl)    wgpuBindGroupLayoutRelease(g->blur_bgl);
    if (g->main_bgl)    wgpuBindGroupLayoutRelease(g->main_bgl);
    if (g->shader)      wgpuShaderModuleRelease(g->shader);
    if (g->queue)       wgpuQueueRelease(g->queue);
    if (g->device)      wgpuDeviceRelease(g->device);
    if (g->adapter)     wgpuAdapterRelease(g->adapter);
    if (g->surface)     wgpuSurfaceRelease(g->surface);
    if (g->instance)    wgpuInstanceRelease(g->instance);
    free(g);
}
