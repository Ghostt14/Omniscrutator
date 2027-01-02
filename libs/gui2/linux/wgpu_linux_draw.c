// Per-frame Linux wgpu-native rendering: uploads, 3-pass draw, frosted blur, and present.
#define _GNU_SOURCE
#include "wgpu_linux_internal.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000uLL + (uint64_t)ts.tv_nsec / 1000uLL;
}

static void submit_and_release(WGPUQueue queue, WGPUCommandEncoder enc) {
    WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, NULL);
    wgpuQueueSubmit(queue, 1, &cb);
    wgpuCommandBufferRelease(cb);
    wgpuCommandEncoderRelease(enc);
}

static void upload_atlas_rect(WGPUQueue queue, WGPUTexture tex, const uint8_t *pixels,
                              uint32_t src_stride_px, uint32_t w, uint32_t h, uint32_t bpp) {
    if (!tex || !pixels || w == 0u || h == 0u) return;
    WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    dst.texture = tex;
    WGPUTexelCopyBufferLayout lay = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
    lay.bytesPerRow = src_stride_px * bpp;
    lay.rowsPerImage = h;
    WGPUExtent3D ext = { w, h, 1 };
    size_t data_sz = (size_t)lay.bytesPerRow * (h - 1u) + (size_t)w * bpp;
    wgpuQueueWriteTexture(queue, &dst, pixels, data_sz, &lay, &ext);
}

static void run_blur_pass(Gui2LinuxGpu *g, WGPUBindGroup bg, WGPUTextureView dst_view, float dx, float dy) {
    BlurUni bu = { .texel_step = { dx, dy } };
    wgpuQueueWriteBuffer(g->queue, g->blur_buf, 0, &bu, sizeof(bu));
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g->device, NULL);
    WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    ca.view = dst_view; ca.loadOp = WGPULoadOp_Clear; ca.storeOp = WGPUStoreOp_Store;
    WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    rpd.colorAttachmentCount = 1; rpd.colorAttachments = &ca;
    WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rpd);
    wgpuRenderPassEncoderSetPipeline(rp, g->blur_pso);
    wgpuRenderPassEncoderSetBindGroup(rp, 0, g->main_bg, 0, NULL);
    wgpuRenderPassEncoderSetBindGroup(rp, 1, bg, 0, NULL);
    wgpuRenderPassEncoderDraw(rp, 3, 1, 0, 0);
    wgpuRenderPassEncoderEnd(rp);
    wgpuRenderPassEncoderRelease(rp);
    submit_and_release(g->queue, enc);
}

static void copy_frost_rect(Gui2LinuxGpu *g, WGPUCommandEncoder enc, const FrostUniforms *f) {
    float sx = (float)g->px_w / fmaxf((float)g->width_pt, 1.0f);
    float sy = (float)g->px_h / fmaxf((float)g->height_pt, 1.0f);
    int32_t x0 = (int32_t)floorf((f->rect[0] - 2.0f) * sx);
    int32_t y0 = (int32_t)floorf((f->rect[1] - 2.0f) * sy);
    int32_t x1 = (int32_t)ceilf((f->rect[0] + f->rect[2] + 2.0f) * sx);
    int32_t y1 = (int32_t)ceilf((f->rect[1] + f->rect[3] + 2.0f) * sy);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int32_t)g->px_w) x1 = (int32_t)g->px_w;
    if (y1 > (int32_t)g->px_h) y1 = (int32_t)g->px_h;
    if (x1 <= x0 || y1 <= y0) return;
    WGPUTexelCopyTextureInfo s = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    s.texture = g->target_tex;
    s.origin = (WGPUOrigin3D){ (uint32_t)x0, (uint32_t)y0, 0 };
    WGPUTexelCopyTextureInfo d = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    d.texture = g->frost_base_tex;
    d.origin = s.origin;
    WGPUExtent3D ext = { (uint32_t)(x1 - x0), (uint32_t)(y1 - y0), 1 };
    wgpuCommandEncoderCopyTextureToTexture(enc, &s, &d, &ext);
}

static void release_image_slot(SbWgpuImageSlot *sl, bool destroy_now) {
    if (sl->bg) { wgpuBindGroupRelease(sl->bg); sl->bg = NULL; }
    if (sl->view) { wgpuTextureViewRelease(sl->view); sl->view = NULL; }
    if (sl->tex) {
        if (destroy_now) wgpuTextureDestroy(sl->tex);
        wgpuTextureRelease(sl->tex);
        sl->tex = NULL;
    }
    sl->w = 0u;
    sl->h = 0u;
}

static void write_image(WGPUQueue queue, WGPUTexture tex, const uint8_t *rgba, uint32_t w, uint32_t h) {
    WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    dst.texture = tex;
    WGPUTexelCopyBufferLayout lay = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
    lay.bytesPerRow = w * 4u;
    lay.rowsPerImage = h;
    WGPUExtent3D ext = { w, h, 1u };
    wgpuQueueWriteTexture(queue, &dst, rgba, (size_t)w * h * 4u, &lay, &ext);
}

// Let wgpu free destroyed textures whose last frame has finished, without waiting for the GPU.
static void reclaim_released(Gui2LinuxGpu *g) {
    if (g->device) wgpuDevicePoll(g->device, false, NULL);
}

uint32_t gui2_linux_gpu_upload_image(
    Gui2LinuxGpu *g, uint32_t image, const uint8_t *rgba, uint64_t len, uint32_t w, uint32_t h
) {
    if (!g || !g->device || !rgba || w == 0u || h == 0u || w > 8192u || h > 8192u) return 0u;
    if ((uint64_t)w * (uint64_t)h * 4u > len) return 0u;
    if (!g->images) {
        g->images = (SbWgpuImageSlot *)calloc(GUI2_LINUX_MAX_IMAGES, sizeof(SbWgpuImageSlot));
        if (!g->images) return 0u;
    }
    uint32_t slot = GUI2_LINUX_MAX_IMAGES;
    if (image == 0u) {
        for (uint32_t i = 0; i < GUI2_LINUX_MAX_IMAGES; i++) {
            if (!g->images[i].tex) { slot = i; break; }
        }
        if (slot == GUI2_LINUX_MAX_IMAGES) return 0u;
    } else if (image <= GUI2_LINUX_MAX_IMAGES) {
        slot = image - 1u;
    } else {
        return 0u;
    }

    // Same-size re-uploads (GIF frames) overwrite in place and keep the view and bind group. This
    // is safe: every frame is submitted before gui2_linux_gpu_render returns, and queue writes run
    // after earlier submissions and before later ones.
    SbWgpuImageSlot *sl = &g->images[slot];
    if (sl->tex && sl->w == w && sl->h == h) {
        write_image(g->queue, sl->tex, rgba, w, h);
        return slot + 1u;
    }

    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
    td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
    td.dimension = WGPUTextureDimension_2D;
    td.size = (WGPUExtent3D){ w, h, 1u };
    td.format = WGPUTextureFormat_RGBA8UnormSrgb;
    td.mipLevelCount = 1u;
    td.sampleCount = 1u;
    WGPUTexture tex = wgpuDeviceCreateTexture(g->device, &td);
    if (!tex) return 0u;
    WGPUTextureView view = wgpuTextureCreateView(tex, NULL);
    if (!view) { wgpuTextureRelease(tex); return 0u; }

    write_image(g->queue, tex, rgba, w, h);
    // Destroying is deferred by wgpu until submitted frames using the old texture finish.
    release_image_slot(sl, true);
    *sl = (SbWgpuImageSlot){ .tex = tex, .view = view, .bg = NULL, .w = w, .h = h };
    return slot + 1u;
}

void gui2_linux_gpu_release_image(Gui2LinuxGpu *g, uint32_t image) {
    if (!g || !g->images || image == 0u || image > GUI2_LINUX_MAX_IMAGES) return;
    if (!g->images[image - 1u].tex) return;
    release_image_slot(&g->images[image - 1u], true);
    reclaim_released(g);
}

static uint32_t thumb_op_upload(void *ctx, uint32_t slot, const uint8_t *rgba, uint64_t len, uint32_t w, uint32_t h) {
    return gui2_linux_gpu_upload_image((Gui2LinuxGpu *)ctx, slot, rgba, len, w, h);
}

static void thumb_op_release(void *ctx, uint32_t slot, bool destroy_now) {
    Gui2LinuxGpu *g = (Gui2LinuxGpu *)ctx;
    (void)destroy_now;
    if (!g || !g->images || slot == 0u || slot > GUI2_LINUX_MAX_IMAGES) return;
    release_image_slot(&g->images[slot - 1u], true);
}

static void thumb_op_wake(void *ctx) {
    Gui2LinuxGpu *g = (Gui2LinuxGpu *)ctx;
    if (g && g->thumb_host != 0u) {
        (void)blood_ui_post_event(g->thumb_host, SWITCHBLADE_EV_TICK, 0u, SWITCHBLADE_TICK_ANIMATION, 0);
    }
}

void gui2_linux_gpu_thumbs_sync(Gui2LinuxGpu *g) {
    if (g && g->thumbs) sb_thumb_sync(g->thumbs);
}

uint64_t gui2_linux_gpu_resolve_thumb(
    Gui2LinuxGpu *g, uint64_t host, uint64_t kind, const uint8_t *spec, uint64_t spec_len,
    uint64_t w_pt_milli, uint64_t h_pt_milli, uint64_t radius_milli, float scale
) {
    if (!g || host == 0u) return 0u;
    if (kind != SWITCHBLADE_THUMB_MINI && kind != SWITCHBLADE_THUMB_CARD &&
        kind != SWITCHBLADE_THUMB_PREVIEW) {
        return 0u;
    }
    if (!g->thumbs) {
        g->thumb_host = host;
        SbThumbOps ops = { .ctx = g, .upload = thumb_op_upload, .release = thumb_op_release, .wake = thumb_op_wake };
        g->thumbs = sb_thumb_create(&ops, g->headless, SB_THUMB_MAX_BYTES);
        if (!g->thumbs) return 0u;
    }
    return sb_thumb_resolve(g->thumbs, kind, spec, spec_len, w_pt_milli, h_pt_milli, radius_milli, scale);
}

uint64_t gui2_linux_gpu_evict_thumb(Gui2LinuxGpu *g, const uint8_t *path, uint64_t path_len) {
    uint64_t evicted = (g && g->thumbs) ? sb_thumb_evict(g->thumbs, path, path_len) : 0u;
    if (evicted > 0u) reclaim_released(g);
    return evicted;
}

void sb_wgpu_release_hidden_images(Gui2LinuxGpu *g) {
    if (!g) return;
    if (g->thumbs) sb_thumb_release_hidden(g->thumbs);
    if (g->images) {
        for (uint32_t i = 0; i < GUI2_LINUX_MAX_IMAGES; i++) {
            if (g->images[i].bg) { wgpuBindGroupRelease(g->images[i].bg); g->images[i].bg = NULL; }
        }
    }
    if (g->image_buf) {
        wgpuBufferDestroy(g->image_buf);
        wgpuBufferRelease(g->image_buf);
        g->image_buf = NULL;
    }
    free(g->image_scratch);
    g->image_scratch = NULL;
}

void sb_wgpu_destroy_images(Gui2LinuxGpu *g) {
    if (!g) return;
    if (g->thumbs) { sb_thumb_destroy(g->thumbs); g->thumbs = NULL; }
    if (g->images) {
        for (uint32_t i = 0; i < GUI2_LINUX_MAX_IMAGES; i++) release_image_slot(&g->images[i], false);
        free(g->images);
        g->images = NULL;
    }
    free(g->image_scratch); g->image_scratch = NULL;
    if (g->image_buf) { wgpuBufferRelease(g->image_buf); g->image_buf = NULL; }
    if (g->image_pso) { wgpuRenderPipelineRelease(g->image_pso); g->image_pso = NULL; }
    if (g->image_pl)  { wgpuPipelineLayoutRelease(g->image_pl); g->image_pl = NULL; }
    if (g->image_bgl) { wgpuBindGroupLayoutRelease(g->image_bgl); g->image_bgl = NULL; }
}

static bool ensure_image_resources(Gui2LinuxGpu *g) {
    if (!g->image_bgl) {
        WGPUBindGroupLayoutEntry e[3];
        memset(e, 0, sizeof(e));
        e[0].binding = 0; e[0].visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment;
        e[0].buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
        e[1].binding = 1; e[1].visibility = WGPUShaderStage_Fragment;
        e[1].texture.sampleType = WGPUTextureSampleType_Float;
        e[1].texture.viewDimension = WGPUTextureViewDimension_2D;
        e[2].binding = 2; e[2].visibility = WGPUShaderStage_Fragment;
        e[2].sampler.type = WGPUSamplerBindingType_Filtering;
        WGPUBindGroupLayoutDescriptor d = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
        d.entryCount = 3; d.entries = e;
        g->image_bgl = wgpuDeviceCreateBindGroupLayout(g->device, &d);
        if (!g->image_bgl) return false;
    }
    if (!g->image_pl) {
        WGPUBindGroupLayout layouts[2] = { g->main_bgl, g->image_bgl };
        WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
        pld.bindGroupLayoutCount = 2; pld.bindGroupLayouts = layouts;
        g->image_pl = wgpuDeviceCreatePipelineLayout(g->device, &pld);
        if (!g->image_pl) return false;
    }
    if (!g->image_pso) {
        g->image_pso = sb_wgpu_make_pso(g->device, g->image_pl, g->shader, "image_vs", "image_fs", g->target_fmt, true);
        if (!g->image_pso) return false;
    }
    if (!g->image_buf) {
        WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
        bd.usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst;
        bd.size = (uint64_t)MAX_IMAGE_INSTS * sizeof(ImageInst);
        g->image_buf = wgpuDeviceCreateBuffer(g->device, &bd);
        if (!g->image_buf) return false;
    }
    if (!g->image_scratch) {
        g->image_scratch = (ImageInst *)calloc(MAX_IMAGE_INSTS, sizeof(ImageInst));
        if (!g->image_scratch) return false;
    }
    return true;
}

static void draw_images(Gui2LinuxGpu *g, WGPURenderPassEncoder rp, uint32_t first, uint32_t count) {
    if (count == 0u || !g->images || !g->image_pso || !g->image_buf || !g->image_scratch) return;
    wgpuRenderPassEncoderSetPipeline(rp, g->image_pso);
    uint32_t i = first, end = first + count;
    while (i < end) {
        uint32_t img = g->image_scratch[i].image;
        uint32_t j = i + 1u;
        while (j < end && g->image_scratch[j].image == img) j++;
        if (img >= 1u && img <= GUI2_LINUX_MAX_IMAGES) {
            SbWgpuImageSlot *sl = &g->images[img - 1u];
            if (sl->view && !sl->bg) {
                WGPUBindGroupEntry e[3] = {
                    { .binding = 0, .buffer = g->image_buf, .size = (uint64_t)MAX_IMAGE_INSTS * sizeof(ImageInst) },
                    { .binding = 1, .textureView = sl->view },
                    { .binding = 2, .sampler = g->linear_samp },
                };
                WGPUBindGroupDescriptor bgd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
                bgd.layout = g->image_bgl; bgd.entryCount = 3; bgd.entries = e;
                sl->bg = wgpuDeviceCreateBindGroup(g->device, &bgd);
            }
            if (sl->bg) {
                wgpuRenderPassEncoderSetBindGroup(rp, 1, sl->bg, 0, NULL);
                wgpuRenderPassEncoderDraw(rp, 6, j - i, 0, i);
            }
        }
        i = j;
    }
}

// Fold the live panel's translucent glass backing (matching NSGlassEffectView on macOS) into
// the first full-panel card quad. Porter-Duff source-over is associative, so folding avoids
// double-covered corner AA, keeps kind-6 sRGB-space premultiplication intact without a wider
// kind-0 halo, and avoids an inset gap on airy presets such as Dark Mist.
static bool sb_wgpu_fold_panel_backing(QuadInst *q, uint32_t width_pt, uint32_t height_pt, const float bg[4]) {
    if ((q->kind != 6u && q->kind != 2u) || (q->flags & 12u) != 0u ||
        (q->flags & 2u) == 0u || (q->flags & 32u) != 0u) {
        return false;
    }
    if (fabsf(q->rect[0]) > 0.5f || fabsf(q->rect[1]) > 0.5f ||
        fabsf(q->rect[2] - (float)width_pt) > 1.0f ||
        fabsf(q->rect[3] - (float)height_pt) > 1.0f) {
        return false;
    }
    bool no_clip = q->clip[0] == 0.0f && q->clip[1] == 0.0f &&
                   q->clip[2] == 0.0f && q->clip[3] == 0.0f;
    if (!no_clip && (q->clip[0] > q->rect[0] || q->clip[1] > q->rect[1] ||
                     q->clip[0] + q->clip[2] < q->rect[0] + q->rect[2] ||
                     q->clip[1] + q->clip[3] < q->rect[1] + q->rect[3])) {
        return false;
    }
    float fa = fminf(fmaxf((float)q->fill[3], 0.0f), 1.0f);
    float inv = 1.0f - fa;
    q->fill = (blood_f16x4){
        (_Float16)((float)q->fill[0] + bg[0] * inv),
        (_Float16)((float)q->fill[1] + bg[1] * inv),
        (_Float16)((float)q->fill[2] + bg[2] * inv),
        (_Float16)(fa + bg[3] * inv),
    };
    return true;
}

static QuadInst sb_wgpu_make_panel_backing(uint32_t width_pt, uint32_t height_pt, const float bg[4]) {
    QuadInst q;
    memset(&q, 0, sizeof(q));
    q.rect = (blood_f32x4){ 0.0f, 0.0f, (float)width_pt, (float)height_pt };
    // kind 6 with zero bevel inks gives 1 px gradient-normalized AA and sRGB-space premultiplication.
    q.kind = 6u;
    q.flags = 2u; // PANEL_CORNER continuous curve, matching PANEL_RADIUS (22 pt) glass card
    q.radii = (blood_f16x4){ (_Float16)22.0f, (_Float16)22.0f, (_Float16)22.0f, (_Float16)22.0f };
    q.fill = (blood_f16x4){ (_Float16)bg[0], (_Float16)bg[1], (_Float16)bg[2], (_Float16)bg[3] };
    return q;
}

// Upload dirty atlas rectangles, clipped to the overlap of the CPU atlas and the GPU texture.
// Each call costs wgpu a staging buffer of just that rectangle.
static void upload_atlas_dirty(WGPUQueue queue, WGPUTexture tex, const uint8_t *pixels,
                               uint32_t src_w, uint32_t lim_w, uint32_t lim_h, uint32_t bpp,
                               const SbAtlasRect *rects, uint32_t count) {
    if (!tex || !pixels) return;
    for (uint32_t i = 0; i < count; i++) {
        SbAtlasRect r = rects[i];
        if (r.x1 > lim_w) r.x1 = lim_w;
        if (r.y1 > lim_h) r.y1 = lim_h;
        if (r.x0 >= r.x1 || r.y0 >= r.y1) continue;
        uint32_t w = r.x1 - r.x0, h = r.y1 - r.y0;
        if (r.x0 == 0u && r.y0 == 0u) {
            upload_atlas_rect(queue, tex, pixels, src_w, w, h, bpp);
            continue;
        }
        WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        dst.texture = tex;
        dst.origin = (WGPUOrigin3D){ r.x0, r.y0, 0 };
        WGPUTexelCopyBufferLayout lay = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
        lay.bytesPerRow = src_w * bpp;
        lay.rowsPerImage = h;
        WGPUExtent3D ext = { w, h, 1 };
        size_t data_sz = (size_t)lay.bytesPerRow * (h - 1u) + (size_t)w * bpp;
        wgpuQueueWriteTexture(queue, &dst, pixels + ((size_t)r.y0 * src_w + r.x0) * bpp, data_sz, &lay, &ext);
    }
}

uint64_t gui2_linux_gpu_render(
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
) {
    if (!g || !sb_wgpu_configure_targets(g) || !sb_wgpu_ensure_draw_buffers(g)) return 0;
    uint64_t t0 = now_us();

    uint32_t frame_clips = clips ? (uint32_t)(clip_count < UI_CLIP_CAP ? clip_count : UI_CLIP_CAP) : 0;
    if (frame_clips) memcpy(g->clip_scratch, clips, (size_t)frame_clips * sizeof(ClipRect));

    // Storage normally emits base strokes followed by overlays. Only repack
    // mixed layers or invalid clips; never let a frame index reach a run.
    uint32_t sn = strokes ? (uint32_t)(stroke_count < MAX_STROKES ? stroke_count : MAX_STROKES) : 0;
    uint32_t base_s_count = 0;
    if (sn && !strokes_direct(strokes, sn, stroke_count, MAX_STROKES, frame_clips, &base_s_count)) {
        uint32_t out = 0;
        for (uint32_t layer = 0; layer < 2; layer++) {
            for (uint32_t i = 0; i < sn; i++) {
                bool ov = (strokes[i].meta[2] & UI_STROKE_OVERLAY) != 0u;
                if (ov == (layer != 0) && clip_ok(strokes[i].meta[0], frame_clips)) {
                    g->stroke_scratch[out++] = strokes[i];
                }
            }
            if (layer == 0) base_s_count = out;
        }
        strokes = g->stroke_scratch;
        sn = out;
    }
    if (sn) wgpuQueueWriteBuffer(g->queue, g->stroke_buf, 0, strokes, (size_t)sn * sizeof(StrokeInst));

    // Partition triangles into base and overlay layers matching metal_mac.m, failing closed on bad clips.
    uint32_t base_t_count = 0u, ov_t_count = 0u;
    if (tris && tri_count > 0u) {
        uint32_t tn = 0u;
        for (uint64_t i = 0; i < tri_count && tn < MAX_TRIS; i++) {
            if ((tris[i].meta[1] & 4u) == 0u && clip_ok(tris[i].meta[0], frame_clips)) {
                g->tri_scratch[tn++] = tris[i];
            }
        }
        base_t_count = tn;
        for (uint64_t i = 0; i < tri_count && tn < MAX_TRIS; i++) {
            if ((tris[i].meta[1] & 4u) != 0u && clip_ok(tris[i].meta[0], frame_clips)) {
                g->tri_scratch[tn++] = tris[i];
            }
        }
        ov_t_count = tn - base_t_count;
        if (tn > 0u) wgpuQueueWriteBuffer(g->queue, g->tri_buf, 0, g->tri_scratch, (size_t)tn * sizeof(TriInst));
    }

    // Partition images into base and overlay layers matching metal_mac.m, failing closed on bad clips.
    uint32_t base_img_count = 0u, ov_img_count = 0u;
    if (images && image_count > 0u && g->images && ensure_image_resources(g)) {
        uint32_t in_n = 0u;
        for (uint64_t i = 0; i < image_count && in_n < MAX_IMAGE_INSTS; i++) {
            if ((images[i].flags & 4u) == 0u && inst_clip_ok(images[i].flags, frame_clips)) {
                g->image_scratch[in_n++] = images[i];
            }
        }
        base_img_count = in_n;
        for (uint64_t i = 0; i < image_count && in_n < MAX_IMAGE_INSTS; i++) {
            if ((images[i].flags & 4u) != 0u && inst_clip_ok(images[i].flags, frame_clips)) {
                g->image_scratch[in_n++] = images[i];
            }
        }
        ov_img_count = in_n - base_img_count;
        if (in_n > 0u) {
            wgpuQueueWriteBuffer(g->queue, g->image_buf, 0, g->image_scratch, (size_t)in_n * sizeof(ImageInst));
        }
    }

    // Partition quads into 3 exact layers matching metal_mac.m:
    //   base: (flags & 12) == 0, hud: (flags & 12) == 8, overlay: (flags & 4) != 0
    uint32_t qn = 0;
    static const float k_bg_light[4] = { 0.84f, 0.85f, 0.87f, 0.96f };
    static const float k_bg_dark[4]  = { 0.011f, 0.012f, 0.014f, 0.95f };
    const float *bg_col = g->light_bg ? k_bg_light : k_bg_dark;
    bool need_backing = g->panel_backing;
    for (uint32_t i = 0; i < quad_count && qn < MAX_QUADS; i++) {
        if (!inst_clip_ok(quads[i].flags, frame_clips)) continue;
        if ((quads[i].kind <= 6u || quads[i].kind == 8u) && (quads[i].flags & 12u) == 0u) {
            QuadInst q = quads[i];
            if (need_backing) {
                if (!sb_wgpu_fold_panel_backing(&q, g->width_pt, g->height_pt, bg_col)) {
                    g->quad_scratch[qn++] = sb_wgpu_make_panel_backing(g->width_pt, g->height_pt, bg_col);
                }
                need_backing = false;
                if (qn >= MAX_QUADS) break;
            }
            g->quad_scratch[qn++] = q;
        }
    }
    if (need_backing && qn < MAX_QUADS) {
        g->quad_scratch[qn++] = sb_wgpu_make_panel_backing(g->width_pt, g->height_pt, bg_col);
    }
    uint32_t base_q_count = qn;
    uint32_t hud_q_start = qn;
    for (uint32_t i = 0; i < quad_count && qn < MAX_QUADS; i++) {
        if (!inst_clip_ok(quads[i].flags, frame_clips)) continue;
        if ((quads[i].kind <= 6u || quads[i].kind == 8u) && (quads[i].flags & 12u) == 8u) g->quad_scratch[qn++] = quads[i];
    }
    uint32_t hud_q_count = qn - hud_q_start;
    uint32_t ov_q_start = qn;
    for (uint32_t i = 0; i < quad_count && qn < MAX_QUADS; i++) {
        if (!inst_clip_ok(quads[i].flags, frame_clips)) continue;
        if ((quads[i].flags & 4u) != 0u) g->quad_scratch[qn++] = quads[i];
    }
    uint32_t ov_q_count = qn - ov_q_start;

    FrostUniforms frost[MAX_FROSTED];
    uint32_t frost_n = 0;
    for (uint32_t i = ov_q_start; i < ov_q_start + ov_q_count && frost_n < MAX_FROSTED; i++) {
        const QuadInst *q = &g->quad_scratch[i];
        float fa = (float)q->border[3];
        if (q->kind == 1u || (q->flags & GUI2_QUAD_FROST) == 0u || fa <= 0.004f || q->rect[2] < 1.0f || q->rect[3] < 1.0f) continue;
        frost[frost_n++] = (FrostUniforms){
            .rect = q->rect,
            .viewport_pt = { (float)g->width_pt, (float)g->height_pt },
            .radius = (float)q->radii[0],
            .alpha = fminf(fa, 1.0f),
            .scale = g->scale,
            .squircle = (q->flags & 1u) | ((q->flags & 0x300u) >> 7) | ((q->flags & 2u) << 2),
        };
    }

    uint32_t clip_n = frame_clips;
    uint32_t base_i_count = 0, ov_i_start = 0, ov_i_count = 0;
    if (icon_count > 0u && icons) {
        if (!g->icon) g->icon = gui2_linux_icon_create();
        if (g->icon) {
            base_i_count = gui2_linux_icon_shape_runs(g->icon, icons, icon_count, text_bytes, text_len, false, g->scale, g->icon_scratch, 0, MAX_ICONS, g->clip_scratch, &clip_n, MAX_CLIPS, frame_clips, NULL);
            ov_i_start = base_i_count;
            ov_i_count = gui2_linux_icon_shape_runs(g->icon, icons, icon_count, text_bytes, text_len, true, g->scale, g->icon_scratch, ov_i_start, MAX_ICONS, g->clip_scratch, &clip_n, MAX_CLIPS, frame_clips, NULL);
        }
    }

    uint32_t base_g_count = gui2_linux_text_shape_runs(g->text, runs, run_count, text_bytes, text_len, false, g->scale, g->glyph_scratch, 0, MAX_GLYPHS, g->clip_scratch, &clip_n, MAX_CLIPS, frame_clips, NULL);
    uint32_t base_g_dim = sb_text_atlas_dim(g->text);
    uint32_t ov_g_start = base_g_count;
    uint32_t ov_g_count = gui2_linux_text_shape_runs(g->text, runs, run_count, text_bytes, text_len, true, g->scale, g->glyph_scratch, ov_g_start, MAX_GLYPHS, g->clip_scratch, &clip_n, MAX_CLIPS, frame_clips, NULL);
    uint32_t g_dim = sb_text_atlas_dim(g->text);
    if (base_g_dim > 0u && g_dim != base_g_dim) {
        float r = (float)base_g_dim / (float)g_dim;
        sb_atlas_rescale_uvs(g->glyph_scratch, 0u, base_g_count, r, r);
    }

    // Size the GPU icon atlas to the active power-of-two sub-rect (512x256 up to 2048x2048) and
    // rescale emitted UVs (exact binary16 exponent shift) so unused rows stay unallocated.
    uint32_t total_i = ov_i_start + ov_i_count;
    uint32_t cpu_iw = 0u, cpu_ih = 0u;
    if (g->icon) sb_icon_atlas_size(g->icon, &cpu_iw, &cpu_ih);
    uint32_t need_iw = g->icon_tex_w, need_ih = g->icon_tex_h;
    if (total_i > 0u && cpu_iw > 0u && cpu_ih > 0u) {
        // Follow a CPU atlas that shrank after a reset or compaction.
        if (need_iw > cpu_iw) need_iw = cpu_iw;
        if (need_ih > cpu_ih) need_ih = cpu_ih;
        uint32_t max_x = 0u, max_y = 0u;
        for (uint32_t i = 0; i < total_i; i++) {
            float u1 = ((float)g->icon_scratch[i].uv_pos[0] + (float)g->icon_scratch[i].uv_size[0]) * (float)GUI2_LINUX_ICON_ATLAS_DIM;
            float v1 = ((float)g->icon_scratch[i].uv_pos[1] + (float)g->icon_scratch[i].uv_size[1]) * (float)GUI2_LINUX_ICON_ATLAS_DIM;
            uint32_t rx = (uint32_t)ceilf(fmaxf(0.0f, u1)) + 2u;
            uint32_t ry = (uint32_t)ceilf(fmaxf(0.0f, v1)) + 2u;
            if (rx > max_x) max_x = rx;
            if (ry > max_y) max_y = ry;
        }
        uint32_t w = sb_atlas_next_pow2(max_x, SB_ICON_ATLAS_INIT_W, cpu_iw);
        uint32_t h = sb_atlas_next_pow2(max_y, SB_ICON_ATLAS_INIT_H, cpu_ih);
        if (w > need_iw) need_iw = w;
        if (h > need_ih) need_ih = h;
    }

    // Only changed rectangles are uploaded; a new texture gets every populated row. Rectangles
    // outside a smaller texture are dropped, since reaching them later creates a new texture.
    bool glyph_new = false, icon_new = false;
    if (!sb_wgpu_ensure_atlases(g, g_dim, need_iw, need_ih, &glyph_new, &icon_new)) {
        g->icon_upload_pending = true; // a texture may have been replaced without being filled
        return 0;
    }
    bool refill = g->icon_upload_pending;
    g->icon_upload_pending = false;

    SbAtlasRect up[SB_ATLAS_DIRTY_MAX];
    uint32_t up_n = sb_text_atlas_take_dirty(g->text, glyph_new || refill, up);
    upload_atlas_dirty(g->queue, g->glyph_tex, gui2_linux_text_atlas_pixels(g->text), g_dim, g_dim, g_dim, 1u, up, up_n);
    if (g->icon && cpu_iw > 0u && cpu_ih > 0u && g->icon_tex_w > 1u) {
        uint32_t up_w = g->icon_tex_w < cpu_iw ? g->icon_tex_w : cpu_iw;
        uint32_t up_h = g->icon_tex_h < cpu_ih ? g->icon_tex_h : cpu_ih;
        up_n = sb_icon_atlas_take_dirty(g->icon, icon_new || refill, up);
        upload_atlas_dirty(g->queue, g->icon_tex, gui2_linux_icon_atlas_pixels(g->icon), cpu_iw, up_w, up_h, 4u, up, up_n);
    }
    if (total_i > 0u && (g->icon_tex_w < GUI2_LINUX_ICON_ATLAS_DIM || g->icon_tex_h < GUI2_LINUX_ICON_ATLAS_DIM)) {
        sb_atlas_rescale_uvs(g->icon_scratch, 0u, total_i,
                             (float)GUI2_LINUX_ICON_ATLAS_DIM / (float)g->icon_tex_w,
                             (float)GUI2_LINUX_ICON_ATLAS_DIM / (float)g->icon_tex_h);
    }

    FrameUniforms u = {
        .viewport_pt = { (float)g->width_pt, (float)g->height_pt },
        .scale = g->scale,
        .frame_ix = g->frame_ix++,
    };
    wgpuQueueWriteBuffer(g->queue, g->uni_buf, 0, &u, sizeof(u));
    if (qn > 0) wgpuQueueWriteBuffer(g->queue, g->quad_buf, 0, g->quad_scratch, (size_t)qn * sizeof(QuadInst));
    if (ov_g_start + ov_g_count > 0) wgpuQueueWriteBuffer(g->queue, g->glyph_buf, 0, g->glyph_scratch, (size_t)(ov_g_start + ov_g_count) * sizeof(GlyphInst));
    if (ov_i_start + ov_i_count > 0) wgpuQueueWriteBuffer(g->queue, g->icon_buf, 0, g->icon_scratch, (size_t)(ov_i_start + ov_i_count) * sizeof(GlyphInst));
    if (clip_n > 0) wgpuQueueWriteBuffer(g->queue, g->clip_buf, 0, g->clip_scratch, (size_t)clip_n * sizeof(ClipRect));

    // Pass 1: Base + HUD layers into target_tex
    // CLI PNGs preview the glass backdrop. Raw offscreen frames preserve alpha.
    WGPUColor clear_col = !preview_backdrop
        ? (WGPUColor){ 0.0, 0.0, 0.0, 0.0 }        // transparent corners on Wayland/X11 compositors
        : (g->light_bg
            ? (WGPUColor){ 0.875, 0.882, 0.896, 1.0 }
            : (WGPUColor){ 0.011, 0.012, 0.014, 1.0 });

    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g->device, NULL);
    {
        WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
        ca.view = g->target_view; ca.loadOp = WGPULoadOp_Clear; ca.storeOp = WGPUStoreOp_Store; ca.clearValue = clear_col;
        WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
        rpd.colorAttachmentCount = 1; rpd.colorAttachments = &ca;
        WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rpd);
        wgpuRenderPassEncoderSetBindGroup(rp, 0, g->main_bg, 0, NULL);
        if (base_q_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->quad_pso);
            wgpuRenderPassEncoderDraw(rp, 6, base_q_count, 0, 0);
        }
        if (hud_q_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->quad_pso);
            wgpuRenderPassEncoderDraw(rp, 6, hud_q_count, 0, hud_q_start);
        }
        if (base_t_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->tri_pso);
            wgpuRenderPassEncoderDraw(rp, 6, base_t_count, 0, 0);
        }
        if (base_img_count > 0) {
            draw_images(g, rp, 0u, base_img_count);
        }
        if (base_s_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->stroke_pso);
            wgpuRenderPassEncoderDraw(rp, 6, base_s_count, 0, 0);
        }
        if (base_i_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->icon_pso);
            wgpuRenderPassEncoderDraw(rp, 6, base_i_count, 0, 0);
        }
        if (base_g_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->glyph_pso);
            wgpuRenderPassEncoderDraw(rp, 6, base_g_count, 0, 0);
        }
        wgpuRenderPassEncoderEnd(rp);
        wgpuRenderPassEncoderRelease(rp);
    }

    // Pass 2: QUAD_FROST overlays — native-res progressive blur for scroll bands, 6-pass Gaussian
    // blur for frosted panels, matching metal_mac.m and d3d12_win.c.
    bool has_scroll = false, has_panel = false;
    for (uint32_t fi = 0; fi < frost_n; fi++) {
        if ((frost[fi].squircle & 6u) != 0u) has_scroll = true;
        else has_panel = true;
    }
    if (frost_n > 0 && sb_wgpu_ensure_blur_targets(g, has_scroll, has_panel)) {
        submit_and_release(g->queue, enc);

        if (has_scroll) {
            bool scroll_cleared = false;
            for (uint32_t fi = 0; fi < frost_n; fi++) {
                if ((frost[fi].squircle & 6u) == 0u) continue;
                wgpuQueueWriteBuffer(g->queue, g->frost_buf, 0, &frost[fi], sizeof(FrostUniforms));
                WGPUCommandEncoder es = wgpuDeviceCreateCommandEncoder(g->device, NULL);
                WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
                ca.view = g->scroll_view;
                ca.loadOp = scroll_cleared ? WGPULoadOp_Load : WGPULoadOp_Clear;
                ca.storeOp = WGPUStoreOp_Store;
                WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
                rpd.colorAttachmentCount = 1; rpd.colorAttachments = &ca;
                WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(es, &rpd);
                wgpuRenderPassEncoderSetPipeline(rp, g->scroll_pso);
                wgpuRenderPassEncoderSetBindGroup(rp, 0, g->main_bg, 0, NULL);
                wgpuRenderPassEncoderSetBindGroup(rp, 1, g->frost_base_bg, 0, NULL);
                wgpuRenderPassEncoderSetBindGroup(rp, 2, g->scroll_src_bg, 0, NULL);
                wgpuRenderPassEncoderDraw(rp, 6, 1, 0, 0);
                wgpuRenderPassEncoderEnd(rp); wgpuRenderPassEncoderRelease(rp);
                submit_and_release(g->queue, es);
                scroll_cleared = true;
            }
        }

        if (has_panel) {
            float tx = 1.0f / (float)g->blur_w;
            float ty = 1.0f / (float)g->blur_h;
            static const float spacings[3] = { 1.0f, 2.2f, 3.8f };
            for (int p = 0; p < 3; p++) {
                run_blur_pass(g, p == 0 ? g->blur_bg[0] : g->blur_bg[2], g->blur_view[0], tx * spacings[p], 0.0f);
                run_blur_pass(g, g->blur_bg[1], g->blur_view[1], 0.0f, ty * spacings[p]);
            }
        }

        for (uint32_t fi = 0; fi < frost_n; fi++) {
            bool is_scroll = (frost[fi].squircle & 6u) != 0u;
            wgpuQueueWriteBuffer(g->queue, g->frost_buf, 0, &frost[fi], sizeof(FrostUniforms));
            WGPUCommandEncoder ef = wgpuDeviceCreateCommandEncoder(g->device, NULL);
            copy_frost_rect(g, ef, &frost[fi]);
            WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
            ca.view = g->target_view; ca.loadOp = WGPULoadOp_Load; ca.storeOp = WGPUStoreOp_Store;
            WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
            rpd.colorAttachmentCount = 1; rpd.colorAttachments = &ca;
            WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(ef, &rpd);
            wgpuRenderPassEncoderSetPipeline(rp, g->frost_pso);
            wgpuRenderPassEncoderSetBindGroup(rp, 0, g->main_bg, 0, NULL);
            wgpuRenderPassEncoderSetBindGroup(rp, 1, g->frost_base_bg, 0, NULL);
            wgpuRenderPassEncoderSetBindGroup(rp, 2, is_scroll ? g->scroll_frost_bg : g->frost_bg, 0, NULL);
            wgpuRenderPassEncoderDraw(rp, 6, 1, 0, 0);
            wgpuRenderPassEncoderEnd(rp); wgpuRenderPassEncoderRelease(rp);
            submit_and_release(g->queue, ef);
        }
        enc = wgpuDeviceCreateCommandEncoder(g->device, NULL);
    }

    // Pass 3: Overlay layer (footer keycaps, Cmd+K actions popover quads + icons + glyphs)
    if (sn > base_s_count || ov_q_count > 0 || ov_t_count > 0 || ov_img_count > 0 || ov_i_count > 0 || ov_g_count > 0) {
        WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
        ca.view = g->target_view; ca.loadOp = WGPULoadOp_Load; ca.storeOp = WGPUStoreOp_Store;
        WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
        rpd.colorAttachmentCount = 1; rpd.colorAttachments = &ca;
        WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rpd);
        wgpuRenderPassEncoderSetBindGroup(rp, 0, g->main_bg, 0, NULL);
        if (ov_q_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->quad_pso);
            wgpuRenderPassEncoderDraw(rp, 6, ov_q_count, 0, ov_q_start);
        }
        if (ov_t_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->tri_pso);
            wgpuRenderPassEncoderDraw(rp, 6, ov_t_count, 0, base_t_count);
        }
        if (ov_img_count > 0) {
            draw_images(g, rp, base_img_count, ov_img_count);
        }
        if (sn > base_s_count) {
            wgpuRenderPassEncoderSetPipeline(rp, g->stroke_pso);
            wgpuRenderPassEncoderDraw(rp, 6, sn - base_s_count, 0, base_s_count);
        }
        if (ov_i_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->icon_pso);
            wgpuRenderPassEncoderDraw(rp, 6, ov_i_count, 0, ov_i_start);
        }
        if (ov_g_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->glyph_pso);
            wgpuRenderPassEncoderDraw(rp, 6, ov_g_count, 0, ov_g_start);
        }
        wgpuRenderPassEncoderEnd(rp);
        wgpuRenderPassEncoderRelease(rp);
    }

    // Present to Wayland/XCB swapchain if live window
    if (!g->headless && g->surface) {
        WGPUSurfaceTexture stex = { 0 };
        wgpuSurfaceGetCurrentTexture(g->surface, &stex);
        if (stex.status == WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal ||
            stex.status == WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
            uint32_t sw = wgpuTextureGetWidth(stex.texture);
            uint32_t sh = wgpuTextureGetHeight(stex.texture);
            uint32_t cw = g->px_w < sw ? g->px_w : sw;
            uint32_t ch = g->px_h < sh ? g->px_h : sh;
            WGPUTexelCopyTextureInfo s = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT; s.texture = g->target_tex;
            WGPUTexelCopyTextureInfo d = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT; d.texture = stex.texture;
            WGPUExtent3D ext = { cw, ch, 1 };
            if (cw > 0 && ch > 0) wgpuCommandEncoderCopyTextureToTexture(enc, &s, &d, &ext);
            WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, NULL);
            wgpuQueueSubmit(g->queue, 1, &cb);
            wgpuSurfacePresent(g->surface);
            wgpuCommandBufferRelease(cb);
            wgpuTextureRelease(stex.texture);
        } else {
            if (stex.texture) wgpuTextureRelease(stex.texture);
            WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, NULL);
            wgpuQueueSubmit(g->queue, 1, &cb);
            wgpuCommandBufferRelease(cb);
            if (stex.status == WGPUSurfaceGetCurrentTextureStatus_Outdated ||
                stex.status == WGPUSurfaceGetCurrentTextureStatus_Lost) {
                g->surface_configured = false;
                sb_wgpu_configure_targets(g);
            }
        }
        wgpuCommandEncoderRelease(enc);
    } else {
        WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, NULL);
        wgpuQueueSubmit(g->queue, 1, &cb);
        wgpuCommandBufferRelease(cb);
        wgpuCommandEncoderRelease(enc);
        wgpuDevicePoll(g->device, true, NULL);
    }
    return now_us() - t0;
}
