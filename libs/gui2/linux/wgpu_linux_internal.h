// Internal shared definitions for the Linux wgpu-native renderer (libs/gui2/linux/wgpu_linux*.c).
// Non-inline internal symbols use the sb_wgpu_* prefix to avoid cross-TU collisions.
#pragma once

#include "image_linux.h"
#include "text_linux_atlas.h"
#include <webgpu/webgpu.h>
#include <webgpu/wgpu.h>

#define MAX_QUADS   8192u
#define MAX_GLYPHS  32768u
#define MAX_ICONS   4096u
// The frame owns the first slots; shaped runs use two records each.
#define MAX_CLIPS   (UI_CLIP_CAP + 2u * (MAX_ICONS + MAX_GLYPHS / 4u))
#define MAX_TRIS    4096u
#define MAX_STROKES 4096u
_Static_assert(MAX_CLIPS < 65536u, "glyph slots have 16 bits");
#define MAX_FROSTED           16u
#define GUI2_LINUX_MAX_IMAGES 256u
#define MAX_IMAGE_INSTS       1024u

typedef struct {
    WGPUTexture     tex;
    WGPUTextureView view;
    WGPUBindGroup   bg;
    uint32_t        w, h;
} SbWgpuImageSlot;

typedef struct {
    float texel_step[2];
    float _pad[2];
} BlurUni;

struct Gui2LinuxGpu {
    WGPUInstance         instance;
    WGPUSurface          surface;
    WGPUAdapter          adapter;
    WGPUDevice           device;
    WGPUQueue            queue;
    WGPUShaderModule     shader;

    WGPUBindGroupLayout  main_bgl;
    WGPUBindGroupLayout  blur_bgl;
    WGPUBindGroupLayout  frost_bgl;
    WGPUPipelineLayout   main_pl;
    WGPUPipelineLayout   blur_pl;
    WGPUPipelineLayout   frost_pl;

    WGPURenderPipeline   tri_pso;
    WGPURenderPipeline   stroke_pso;
    WGPURenderPipeline   quad_pso;
    WGPURenderPipeline   glyph_pso;
    WGPURenderPipeline   icon_pso;
    WGPURenderPipeline   blur_pso;
    WGPURenderPipeline   scroll_pso;
    WGPURenderPipeline   frost_pso;

    WGPUBuffer           uni_buf;
    WGPUBuffer           quad_buf;
    WGPUBuffer           glyph_buf;
    WGPUBuffer           icon_buf;
    WGPUBuffer           tri_buf;
    WGPUBuffer           stroke_buf;
    WGPUBuffer           clip_buf;
    WGPUBuffer           blur_buf;
    WGPUBuffer           frost_buf;

    WGPUTexture          glyph_tex;
    WGPUTextureView      glyph_view;
    uint32_t             glyph_tex_dim;
    WGPUSampler          glyph_samp;
    WGPUTexture          icon_tex;
    WGPUTextureView      icon_view;
    uint32_t             icon_tex_w, icon_tex_h;
    bool                 icon_upload_pending;
    WGPUSampler          icon_samp;
    WGPUSampler          linear_samp;
    WGPUBindGroup        main_bg;

    WGPUTexture          target_tex;
    WGPUTextureView      target_view;
    WGPUTexture          blur_tex[2];
    WGPUTextureView      blur_view[2];
    WGPUBindGroup        blur_bg[3];
    WGPUBindGroup        frost_bg;
    WGPUTexture          scroll_tex;
    WGPUTextureView      scroll_view;
    WGPUTexture          frost_base_tex;
    WGPUTextureView      frost_base_view;
    WGPUBindGroup        scroll_src_bg;
    WGPUBindGroup        scroll_frost_bg;
    WGPUBindGroup        frost_base_bg;
    uint32_t             blur_w, blur_h;

    WGPUTextureFormat    target_fmt;
    WGPUTextureFormat    target_tex_fmt;
    uint32_t             width_pt, height_pt;
    uint32_t             px_w, px_h;
    uint32_t             buffer_scale;
    float                scale;
    uint32_t             frame_ix;
    bool                 headless;
    bool                 panel_backing;
    bool                 light_bg;
    bool                 surface_configured;
    Gui2LinuxSurfaceDesc xcb_surface;

    Gui2LinuxText       *text;
    Gui2LinuxIcon       *icon;
    QuadInst            *quad_scratch;
    GlyphInst           *glyph_scratch;
    GlyphInst           *icon_scratch;
    TriInst             *tri_scratch;
    StrokeInst          *stroke_scratch;
    ClipRect            *clip_scratch;

    WGPUBindGroupLayout  image_bgl;
    WGPUPipelineLayout   image_pl;
    WGPURenderPipeline   image_pso;
    WGPUBuffer           image_buf;
    ImageInst           *image_scratch;
    SbWgpuImageSlot     *images;
    SbThumbCache        *thumbs;
    uint64_t             thumb_host;
};

WGPURenderPipeline sb_wgpu_make_pso(
    WGPUDevice dev, WGPUPipelineLayout pl, WGPUShaderModule sm,
    const char *vs, const char *fs, WGPUTextureFormat fmt, bool blend_premul);
void sb_wgpu_release_hidden_images(Gui2LinuxGpu *g);
void sb_wgpu_destroy_images(Gui2LinuxGpu *g);
void sb_wgpu_target_dims(const Gui2LinuxGpu *g, uint32_t *out_w, uint32_t *out_h);
bool sb_wgpu_configure_targets(Gui2LinuxGpu *g);
bool sb_wgpu_ensure_blur_targets(Gui2LinuxGpu *g, bool need_scroll, bool need_panel);
bool sb_wgpu_ensure_draw_buffers(Gui2LinuxGpu *g);
bool sb_wgpu_ensure_atlases(Gui2LinuxGpu *g, uint32_t glyph_dim, uint32_t icon_w, uint32_t icon_h,
                            bool *out_glyph_new, bool *out_icon_new);
void gui2_linux_gpu_release_hidden(Gui2LinuxGpu *g);
