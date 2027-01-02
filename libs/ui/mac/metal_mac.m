// Owned Metal renderer + CoreText R8 4-subpixel-bin glyph atlas for ui (libs/ui/mac/metal_mac.m).
// Zero external dependencies; renders 80-byte QuadInst, 64-byte ImageInst, 64-byte StrokeInst and
// 32-byte GlyphInst as instanced draws, with a face table (system faces plus registered families
// and font files), a table of uploaded RGBA8 images, a table of external texture slots an app
// binds live textures to, and a frosted backdrop under each QUAD_FROST overlay quad.
#if !__has_feature(objc_arc)
#error "libs/ui/mac requires -fobjc-arc"
#endif
#import <Foundation/Foundation.h>
#import <TargetConditionals.h>
#if TARGET_OS_IOS
#import <UIKit/UIKit.h>
#else
#import <AppKit/AppKit.h>
#endif
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurfaceRef.h>
#import <CoreText/CoreText.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <mach/mach_time.h>
#include <float.h>
#include <math.h>
#include "../switchblade_mark.h"
#include "../switchblade_icons.h"
#include <objc/runtime.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dispatch/dispatch.h>
#include "ui_abi.h"
#include "../ui_clips.h"

// C23 embeds the guarded types followed by the shaders as one NUL-terminated MSL string.
#include "shaders_msl.h"
#if TARGET_OS_OSX
#import <CommonCrypto/CommonDigest.h>
#include "shaders_metallib.inc"
#endif

#define RING_COUNT        3
// The longest a frame waits for the GPU to finish an earlier one (or to idle for an atlas reset)
// before dropping itself. A submitted command buffer signals a permit on completion, so a wait
// that times out means the GPU stalled, never that the caller is early.
#define FRAME_WAIT_NS     (2ull * 1000000000ull)
#define MAX_CLIPS         16384u
_Static_assert(MAX_CLIPS == UI_CLIP_CAP, "MAX_CLIPS must match ui_clips.h UI_CLIP_CAP");
#define ATLAS_SIZE        2048
#define ATLAS_INITIAL_ROWS 128
// Large glyphs keep one full-resolution coverage texture, not four atlas copies. Both limits
// are per renderer; exhaustion keeps resident glyphs and draws a box until a face/scale reset.
#define LARGE_GLYPH_CAP   128
#define LARGE_GLYPH_BYTES (64u << 20)
#define GLYPH_MAX_PX      2048
#define GLYPH_SINGLE_BIN_PX 128
#define GLYPH_FALLBACK    (LARGE_GLYPH_CAP + 1)
#define ICON_ATLAS_SIZE   2048
// Keep up to 4 MiB (2048 x 512 BGRA8) warm across hides; drop larger atlases on trim.
#define ICON_ATLAS_TRIM_ROWS 512u
#define GLYPH_HASH_SIZE   32768
#define ICON_HASH_SIZE    2048
#define ICON_READY_CAP    256
#define ICON_INFLIGHT_CAP 512
// Per ring slot: the bytes and the count of new icons one frame may stage for its atlas blit.
#define ICON_STAGE_BYTES       (2u << 20)
#define ICON_UPLOAD_CAP        256
#define GLYPH_STAGE_MAX_BYTES  (6u << 20)
#define FONT_ID_CAP            512u
#define FONT_CACHE_SIZE        256
#define WIDTH_CACHE_SIZE  4096
#define WIDTH_MAX_BYTES   96
#define CTFRAME_CACHE_SIZE 128
// Image ids are 1..MAX_IMAGES; 0 names none.
#define MAX_IMAGES       256
// 0..3 regular..bold SF Pro, 4 SF Mono, 5 light, 6 regular with tabular figures, then true italics
// (7 regular, 8 medium), Apple's New York serif (9 regular, 10 semibold, 11 italic), 12 medium and
// 13 light with tabular figures. Glyph rasters, the width cache and the face cache all key on the full slot.
#define FACE_MONO           4
#define FACE_LIGHT          5
#define FACE_TABULAR_MONO   6
#define FACE_ITALIC         7
#define FACE_ITALIC_MEDIUM  8
#define FACE_SERIF          9
#define FACE_SERIF_BOLD     10
#define FACE_SERIF_ITALIC   11
#define FACE_TABULAR_MEDIUM 12
#define FACE_TABULAR_LIGHT  13
#define FACE_USER           16
#define FACE_SLOTS        256
// Overlay quads flagged QUAD_FROST that get a frosted backdrop in one frame; the rest draw unfrosted.
#define MAX_FROSTED      8
#define QUAD_FROST       16u

typedef struct {
    uint64_t key;
    uint16_t ax, ay, w, h;
    int16_t  bx, by;
    bool     used;
    bool     evicted;
    uint16_t texture; // 0: small atlas; 1..CAP: dedicated coverage; FALLBACK: missing-glyph box.
} AtlasEntry;

typedef struct {
    uint64_t hash;
    float    width_pt;
    uint16_t size_milli;
    uint8_t  face;
    uint8_t  len;
    bool     used;
    uint8_t  bytes[WIDTH_MAX_BYTES];
} WidthCacheEntry;

// Multiline CoreText frames, keyed by text bytes and layout box. Retained frames keep their
// lines; a hit skips attributed-string, paragraph-style and framesetter construction entirely.
typedef struct {
    uint64_t hash;
    uint64_t width_milli;
    uint64_t height_milli;
    uint64_t last_use;
    uint32_t len;
    uint16_t size_milli;
    uint8_t  face;
    bool     used;
    uint8_t *text;
    CTFrameRef frame;
} CTFrameCacheEntry;

// Render-thread only. A shaped CTLine can move, recolor, realign and clip every frame without
// asking Core Text to lay the same label out again. 128 sets x 16 ways (2048 lines), keyed by
// (bytes, size, face) with a stored hash and verified byte-exactly; keys live out of line so
// labels up to LABEL_MAX_BYTES cache too. Each slot also keeps its last ellipsis cut for one
// width, so a static truncated label builds neither its token line nor its truncated line again.
#define LABEL_SETS 128
#define LABEL_WAYS 16
#define LABEL_MAX_BYTES 1024u
_Static_assert(LABEL_SETS > 0 && (LABEL_SETS & (LABEL_SETS - 1)) == 0, "LABEL_SETS must be a power of two");
typedef struct {
    CTLineRef line;
    CTLineRef trunc;      // `line` cut with "…" to `trunc_w` points, or NULL.
    double width;
    double trunc_width;
    uint64_t hash;
    uint64_t used;
    uint8_t *bytes;       // Owned key copy (`len` bytes, `cap` allocated).
    uint32_t len, cap;
    float trunc_w;
    uint16_t size;
    uint8_t face;
} Label;

static const char kExternalOwnerKey = 0;

// Retains a bound CVPixelBufferRef and increments its IOSurface's in-use count for the full
// lifetime of the wrapping MTLTexture (both while the external slot holds it and while any
// submitted MTLCommandBuffer still samples it), so releasing or pooling the CVPixelBuffer right
// after binding cannot recycle or unmap the surface under the GPU.
@interface UiExternalOwner : NSObject {
@public
    CVPixelBufferRef pixel_buffer;
    IOSurfaceRef     surface;
}
@end

@implementation UiExternalOwner
- (void)dealloc {
    if (surface) {
        IOSurfaceDecrementUseCount(surface);
        CFRelease(surface);
    }
    if (pixel_buffer) {
        CVPixelBufferRelease(pixel_buffer);
    }
}
@end

typedef struct {
    uint16_t size_milli;
    uint8_t  face;
    CTFontRef font;
    // The cache's own tick when this face was last asked for, so a full cache evicts the coldest.
    uint64_t last_use;
} CachedFont;

// Retained CTFontRef -> monotonic 32-bit generation ID table. Retaining the font while resident
// prevents malloc address reuse from aliasing a different CoreText cascade or evicted font, and
// evicting assigns strictly newer IDs so glyph_map keys never collide.
typedef struct {
    CTFontRef font;
    uint32_t  id;
    uint64_t  last_use;
} FontIdEntry;

typedef struct {
    uint16_t x;
    uint16_t y;
    uint16_t w;
    uint16_t h;
    uint32_t off;
} GlyphBlit;

// A registered face: the descriptor CoreText makes a font of at any size, or NULL for the system face.
typedef struct {
    CTFontDescriptorRef desc;
} FaceSlot;

typedef struct {
    bool            valid;
    uint32_t        ri;
    uint32_t        base_q_end;
    uint32_t        ov_q_start;
    uint32_t        ov_q_count;
    uint32_t        base_t_count;
    uint32_t        ov_t_count;
    uint32_t        base_i_count;
    uint32_t        ov_i_count;
    uint32_t        base_s_count;
    uint32_t        ov_s_start;
    uint32_t        ov_s_count;
    uint32_t        base_ic_count;
    uint32_t        ov_ic_start;
    uint32_t        ov_ic_count;
    uint32_t        base_g_count;
    uint32_t        ov_g_start;
    uint32_t        ov_g_count;
    bool            base_g_blur;
    bool            ov_g_blur;
    uint32_t        frost_n;
    FrostUniforms   frost[MAX_FROSTED];
    FrameUniforms   uniforms;
} UiLastFrame;

typedef enum {
    PIPE_QUAD, PIPE_TRI, PIPE_GLYPH, PIPE_GLYPH_BLUR, PIPE_ICON, PIPE_STROKE, PIPE_IMAGE, PIPE_BLUR, PIPE_FROST, PIPE_SCROLL, PIPE_COUNT
} UiPipeline;

// One retained snapshot per encode: a frame never mixes a reloaded shader with an old one.
typedef struct UiMetalPipelines {
    id<MTLLibrary> library;
    id<MTLRenderPipelineState> state[PIPE_COUNT];
} UiMetalPipelines;

typedef struct {
    id<MTLRenderPipelineState> state[UI_MAX_MATERIALS];
    bool any;
} UiMaterialPipelines;

// One slot per in-flight submission. Only the slot whose permit the UI thread
// holds may grow. A later screenshot can still replay the last submitted slot.
typedef struct {
    id<MTLBuffer> buffer;
    void *items;
    uint32_t capacity;
} InstanceBuffer;

typedef struct {
    InstanceBuffer quads, tris, glyphs, icons, clips, strokes, images;
} InstanceSlot;

struct UiMetal {
    id<MTLDevice>              device;
    id<MTLCommandQueue>        queue;
    UiMetalPipelines           pipelines;
    UiMaterialPipelines        materials;
    // Frosted backdrops use a separable blur ping-pong at half-point resolution.
    id<MTLTexture>             scroll_tex;
    id<MTLTexture>             blur_tex_a;
    id<MTLTexture>             blur_tex_b;
    uint32_t                   blur_w;
    uint32_t                   blur_h;
    CAMetalLayer              *layer;
    // Optional transparent overlay CAMetalLayer drawn above hosted sibling NSViews when live.
    CAMetalLayer              *overlay_layer;
    id<MTLTexture>             offscreen_tex;
    id<MTLTexture>             atlas_tex;
    id<MTLTexture>             large_glyph_tex[LARGE_GLYPH_CAP];
    id<MTLTexture>             glyph_fallback_tex;
    uint32_t                   large_glyph_count;
    size_t                     large_glyph_bytes;
    bool                       glyph_limit_reported;
#ifdef UI_METAL_TEST
    bool                       used_metallib;
    uint64_t                   instance_grows;
    uint64_t                   glyph_uploads;
    uint64_t                   txb_frame_builds;
    uint64_t                   txb_raster_grows;
    uint64_t                   label_builds;
    uint64_t                   label_trunc_builds;
    uint64_t                   atlas_direct_frames;
    uint64_t                   atlas_blit_frames;
    uint64_t                   atlas_direct_grows;
    uint64_t                   atlas_blit_grows;
    bool                       force_atlas_blit;
    bool                       force_private_glyph_atlas;
    bool                       fail_next_atlas_grow;
#endif
    id<MTLTexture>             icon_atlas_tex;
    InstanceSlot               slots[RING_COUNT];
    // images[id - 1]; a frame's command buffer retains the textures it reads, so replacing or
    // releasing one never pulls texels out from under a frame still on the GPU.
    id<MTLTexture>             images[MAX_IMAGES];
    // externals[slot - 1], retained the same way; ext_premul says its texels are premultiplied.
    id<MTLTexture>             externals[UI_MAX_EXTERNAL];
    bool                       ext_premul[UI_MAX_EXTERNAL];
    uint32_t                   ring_ix;
    uint32_t                   frame_ix;
    uint32_t                   width_pt;
    uint32_t                   height_pt;
    float                      scale;
    bool                       headless;
    atomic_bool                offscreen_fresh;
    atomic_uint                readback_depth;
    bool                       capturing_offscreen;
    UiLastFrame                last_frame;

    // One permit per frame in flight: a ring slot's CPU writes wait until the command buffer
    // that last read that slot has completed, so an upload never lands under a running GPU pass.
    dispatch_semaphore_t       inflight;
    // One reusable signal per active command. Only the UI thread owns
    // tickets. A callback holds a group, never the UiMetal allocation.
    dispatch_group_t           gpu_done[RING_COUNT];
    uint64_t                   gpu_ticket[RING_COUNT], gpu_serial;
    // Counts failed submissions, including a stalled GPU or refused staging
    // allocation. Storage failures discard the frame, never an overlay suffix.
    uint64_t                   dropped_frames;
    uint64_t                   dropped_quads;
    // Glyphs reset only on face/scale changes; icons also reset on atlas exhaustion.
    bool                       atlas_full;
    bool                       icon_atlas_full;

    // Shelf packer for R8 2048x2048 subpixel glyph atlas
    uint16_t                   shelf_x;
    uint16_t                   shelf_y;
    uint16_t                   shelf_h;
    AtlasEntry                 glyph_map[GLYPH_HASH_SIZE];
    CachedFont                 fonts[FONT_CACHE_SIZE];
    FaceSlot                   faces[FACE_SLOTS];
    Label                      labels[LABEL_SETS][LABEL_WAYS];
    uint64_t                   label_clock;
    WidthCacheEntry            width_cache[WIDTH_CACHE_SIZE];
    // Guards width_cache and width_gen: measuring and face rebinding may run on different
    // threads. calloc leaves it at OS_UNFAIR_LOCK_INIT. Never held across CoreText work.
    os_unfair_lock             width_mu;
    // Guards fonts[] and the face table lookups: render, measuring and metrics may run on
    // different threads. calloc leaves both locks at OS_UNFAIR_LOCK_INIT.
    os_unfair_lock             font_mu;
    uint64_t                   width_gen;
    CTFrameCacheEntry          txb_frames[CTFRAME_CACHE_SIZE];
    uint64_t                   txb_frame_clock;
    os_unfair_lock             txb_frame_mu;
    uint32_t                   font_count;
    uint64_t                   font_clock;
    FontIdEntry                font_ids[FONT_ID_CAP];
    uint32_t                   font_id_count;
    uint32_t                   next_font_id;
    uint64_t                   font_id_clock;
    CTFontRef                  last_font;
    uint32_t                   last_font_id;

    // Shelf packer for BGRA8_sRGB 2048x2048 icon / SF Symbol / Apple Color Emoji atlas (2 px gutter)
    uint16_t                   icon_shelf_x;
    uint16_t                   icon_shelf_y;
    uint16_t                   icon_shelf_h;
    AtlasEntry                 icon_map[ICON_HASH_SIZE];
    uint64_t                   icon_key_hashes[ICON_HASH_SIZE];

    // Async background file/bundle icon rasterizer for live windows
    dispatch_queue_t           icon_urgent_q;
    dispatch_queue_t           icon_prewarm_q;
    pthread_mutex_t            icon_mu;
    bool                       icon_mu_init;
    atomic_bool                icon_shutdown;

    // Async serial-queue shader reloader: compiles off the render thread and swaps
    // the library and all eight pipelines atomically under pso_mu. Errors keep the live set.
    pthread_mutex_t            pso_mu;
    bool                       pso_mu_init;
    dispatch_queue_t           shader_reload_q;
    atomic_bool                shader_shutdown;
    uint64_t                   shader_reload_req_seq;
    uint64_t                   shader_reload_gen;
    uint32_t                   shader_reload_state;
    uint32_t                   shader_reload_ms;
    char                       shader_reload_msg[512];
    void                     (*shader_ready_cb)(void *);
    void                      *shader_ready_ctx;
    // The post-pass hook, set from any thread: post_pass_mu is held while it is written and while
    // the render thread calls it, so once ui_metal_set_post_pass returns no call of the old one runs.
    pthread_mutex_t            post_pass_mu;
    UiMetalPostPassFn          post_pass_fn;
    void                      *post_pass_ctx;
    void                     (*icon_ready_cb)(void *);
    void                      *icon_ready_ctx;
    struct { uint64_t key; uint64_t khash; uint16_t w; uint16_t h; uint8_t *rgba; } ready_icons[ICON_READY_CAP];
    uint32_t                   ready_count;
    // A worker's result lands only while its (key, seq) is still here: an evict or reset that
    // drops the entry turns a worker already running into a no-op instead of a resurrection.
    uint32_t                   inflight_icon_count;
    uint32_t                   icon_seq;
    struct { uint64_t key; uint64_t khash; uint32_t seq; bool urgent; } inflight_icons[ICON_INFLIGHT_CAP];

    // Each frame stages new icon texels in its ring slot. On unified memory, when every other
    // in-flight permit is immediately free, they upload directly via replaceRegion before commit;
    // otherwise the frame blits them in its own command buffer ordered after earlier GPU reads.
    // icon_upload_n left over at the next frame means a dropped frame.
    id<MTLBuffer>              icon_stage[RING_COUNT];
    uint8_t                   *icon_stage_dst;
    uint32_t                   icon_stage_used;
    uint32_t                   icon_upload_n;
    bool                       icon_stage_short;
    struct { uint16_t x; uint16_t y; uint16_t w; uint16_t h; uint32_t off; } icon_uploads[ICON_UPLOAD_CAP];

    // Per-ring staging buffers for small R8 glyph uploads blitted before the frame's render pass.
    // glyph_blit_n left over at the next frame means the previous frame dropped before commit.
    id<MTLBuffer>              glyph_stage[RING_COUNT];
    uint8_t                   *glyph_stage_dst;
    uint32_t                   glyph_stage_used;
    GlyphBlit                 *glyph_blits;
    uint32_t                   glyph_blit_n;
    uint32_t                   glyph_blit_cap;

    // Reusable scratch buffers for glyph and icon rasterization
    uint8_t                    raster_buf[128 * 128];
    uint8_t                   *large_raster_buf; // Allocated once, reused even across cache resets.
    // One persistent DeviceGray bitmap context for R8 glyph rasterization; regrown only when a
    // glyph exceeds it, so steady-state misses allocate no color space, context or backing store.
    CGColorSpaceRef            txb_gray_space;
    CGContextRef               txb_raster_ctx;
    uint8_t                   *txb_raster_buf;
    uint32_t                   txb_raster_w;
    uint32_t                   txb_raster_h;
    uint8_t                    icon_raster_buf[128 * 128 * 4];
    mach_timebase_info_data_t  tb;
};

static inline uint64_t now_ns(const UiMetal *m) {
    uint64_t t = mach_absolute_time();
    // An unreadable timebase must not divide by zero: a submit latency is still a number, so a
    // ratio of 0/0 reads as nanoseconds being Mach ticks rather than crashing the frame.
    uint64_t numer = m->tb.numer ? (uint64_t)m->tb.numer : 1u;
    uint64_t denom = m->tb.denom ? (uint64_t)m->tb.denom : 1u;
    return (uint64_t)(((__uint128_t)t * (__uint128_t)numer) / (__uint128_t)denom);
}

static inline float srgb_to_lin(uint8_t c) {
    float s = (float)c / 255.0f;
    return s <= 0.04045f ? s / 12.92f : powf((s + 0.055f) / 1.055f, 2.4f);
}

static inline uint8_t lin_to_srgb_u8(float c) {
    if (!(c > 0.0f)) return 0u;
    if (c >= 1.0f) return 255u;
    float s = c <= 0.0031308f ? c * 12.92f : 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
    if (!(s > 0.0f)) return 0u;
    if (s >= 1.0f) return 255u;
    return (uint8_t)roundf(s * 255.0f);
}

static inline MTLStorageMode cpu_tex_storage_mode(id<MTLDevice> dev) {
#if TARGET_OS_IOS
    (void)dev;
    return MTLStorageModeShared;
#else
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return dev.hasUnifiedMemory ? MTLStorageModeShared : MTLStorageModeManaged;
#pragma clang diagnostic pop
#endif
}

static inline bool atlas_uses_shared_storage(id<MTLDevice> dev) {
#if TARGET_OS_IOS
    (void)dev;
    return true;
#else
    return dev && dev.hasUnifiedMemory;
#endif
}

// The CoreText weight trait of system weight w (0 regular, 1 medium, 2 semibold, 3 bold, 5 light).
static CGFloat weight_trait(uint8_t w) {
    if (w == FACE_LIGHT) return -0.40;
    return w == 0 ? 0.0 : (w == 1 ? 0.23 : (w == 2 ? 0.30 : 0.40));
}

// `base` at weight w, or `base` itself when CoreText has no such weight of it.
static CTFontRef with_weight(CTFontRef base, CGFloat pt, uint8_t w) {
    if (!base || w == 0) return base;
    CGFloat wval = weight_trait(w);
    CFNumberRef wn = CFNumberCreate(NULL, kCFNumberCGFloatType, &wval);
    CFMutableDictionaryRef traits = wn ? CFDictionaryCreateMutable(NULL, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
    if (traits) CFDictionarySetValue(traits, kCTFontWeightTrait, wn);
    CFMutableDictionaryRef attrs = traits ? CFDictionaryCreateMutable(NULL, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
    if (attrs) CFDictionarySetValue(attrs, kCTFontTraitsAttribute, traits);
    CTFontDescriptorRef desc = attrs ? CTFontDescriptorCreateWithAttributes(attrs) : NULL;
    CTFontRef weighted = desc ? CTFontCreateCopyWithAttributes(base, pt, NULL, desc) : NULL;
    if (desc) CFRelease(desc);
    if (attrs) CFRelease(attrs);
    if (traits) CFRelease(traits);
    if (wn) CFRelease(wn);
    if (weighted) { CFRelease(base); return weighted; }
    return base;
}

// Applies monospaced / tabular lining figures (kNumberSpacingType, kMonospacedNumbersSelector)
// and case-sensitive layout (kCaseSensitiveLayoutType, kCaseSensitiveLayoutOnSelector) so numeric
// counters and timers never jitter horizontally and ':' sits at digit height instead of dropping.
static CTFontRef with_tabular_digits(CTFontRef base, CGFloat pt) {
    if (!base) return NULL;
    static const int types[2] = { kNumberSpacingType, kCaseSensitiveLayoutType };
    static const int sels[2]  = { kMonospacedNumbersSelector, kCaseSensitiveLayoutOnSelector };
    CFMutableArrayRef farr = CFArrayCreateMutable(NULL, 2, &kCFTypeArrayCallBacks);
    for (int i = 0; i < 2 && farr; i++) {
        int ftype = types[i];
        int fsel = sels[i];
        CFNumberRef fn_type = CFNumberCreate(NULL, kCFNumberIntType, &ftype);
        CFNumberRef fn_sel = CFNumberCreate(NULL, kCFNumberIntType, &fsel);
        const void *fkeys[2] = { kCTFontFeatureTypeIdentifierKey, kCTFontFeatureSelectorIdentifierKey };
        const void *fvals[2] = { fn_type, fn_sel };
        CFDictionaryRef feat = (fn_type && fn_sel) ? CFDictionaryCreate(NULL, fkeys, fvals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
        if (feat) CFArrayAppendValue(farr, feat);
        if (feat) CFRelease(feat);
        if (fn_sel) CFRelease(fn_sel);
        if (fn_type) CFRelease(fn_type);
    }
    const void *akeys[1] = { kCTFontFeatureSettingsAttribute };
    const void *avals[1] = { farr };
    CFDictionaryRef attrs = farr ? CFDictionaryCreate(NULL, akeys, avals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
    CTFontDescriptorRef desc = attrs ? CTFontDescriptorCreateWithAttributes(attrs) : NULL;
    CTFontRef tab = desc ? CTFontCreateCopyWithAttributes(base, pt, NULL, desc) : NULL;
    if (desc) CFRelease(desc);
    if (attrs) CFRelease(attrs);
    if (farr) CFRelease(farr);
    if (tab) { CFRelease(base); return tab; }
    return base;
}

// Attaches kCTFontOpticalSizeAttribute = pt to a system-face font so SF switches between its
// Text and Display optical designs at the exact drawn size instead of a fixed default.
static CTFontRef with_optical_size(CTFontRef base, CGFloat pt) {
    if (!base) return NULL;
    CTFontDescriptorRef base_desc = CTFontCopyFontDescriptor(base);
    if (!base_desc) return base;
    CFNumberRef opt = CFNumberCreate(NULL, kCFNumberCGFloatType, &pt);
    const void *keys[1] = { kCTFontOpticalSizeAttribute };
    const void *vals[1] = { opt };
    CFDictionaryRef attrs = opt ? CFDictionaryCreate(NULL, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
    CTFontDescriptorRef desc = attrs ? CTFontDescriptorCreateCopyWithAttributes(base_desc, attrs) : NULL;
    CTFontRef out = desc ? CTFontCreateWithFontDescriptor(desc, pt, NULL) : NULL;
    if (desc) CFRelease(desc);
    if (attrs) CFRelease(attrs);
    if (opt) CFRelease(opt);
    CFRelease(base_desc);
    if (out) { CFRelease(base); return out; }
    return base;
}

// True when slot `face` draws slanted glyphs, whose ink overhangs their advance on both sides.
static inline bool face_is_italic(uint8_t face) {
    return face == FACE_ITALIC || face == FACE_ITALIC_MEDIUM || face == FACE_SERIF_ITALIC;
}

// `base` in its family's true italic (SF Pro and New York both ship one), or `base` slanted 12° by
// a text matrix when the family has none, so an italic slot never answers an upright face.
static CTFontRef with_italic(CTFontRef base, CGFloat pt) {
    if (!base) return NULL;
    CTFontRef it = CTFontCreateCopyWithSymbolicTraits(base, pt, NULL, kCTFontItalicTrait, kCTFontItalicTrait);
    if (!it) {
        CGAffineTransform slant = CGAffineTransformMake(1.0, 0.0, 0.2126, 1.0, 0.0, 0.0);
        it = CTFontCreateCopyWithAttributes(base, pt, &slant, NULL);
    }
    if (it) { CFRelease(base); return it; }
    return base;
}

static CTFontDescriptorRef family_desc(CFStringRef name, uint8_t w);

// `base`, a system UI face already set at its weight and slant, redrawn in Apple's New York serif
// design (the system serif keeps the weight and italic it is asked from). Without the serif design
// it falls back to Georgia at the same weight and slant, and past that keeps `base`: never NULL.
static CTFontRef with_serif_design(CTFontRef base, CGFloat pt) {
    if (!base) return NULL;
    CTFontRef serif = NULL;
    @autoreleasepool {
        CTFontDescriptorRef own = CTFontCopyFontDescriptor(base);
        if (own) {
#if TARGET_OS_IOS
            UIFontDescriptor *sys_desc = (__bridge_transfer UIFontDescriptor *)own;
            UIFontDescriptor *ser = [sys_desc fontDescriptorWithDesign:UIFontDescriptorSystemDesignSerif];
#else
            NSFontDescriptor *sys_desc = (__bridge_transfer NSFontDescriptor *)own;
            NSFontDescriptor *ser = [sys_desc fontDescriptorWithDesign:NSFontDescriptorSystemDesignSerif];
#endif
            if (ser) serif = CTFontCreateWithFontDescriptor((__bridge CTFontDescriptorRef)ser, pt, NULL);
        }
    }
    if (!serif) {
        CTFontSymbolicTraits traits = CTFontGetSymbolicTraits(base);
        CTFontDescriptorRef g = family_desc(CFSTR("Georgia"), (traits & kCTFontBoldTrait) ? 3u : 0u);
        if (g) {
            serif = CTFontCreateWithFontDescriptor(g, pt, NULL);
            CFRelease(g);
            if (serif && (traits & kCTFontItalicTrait)) serif = with_italic(serif, pt);
        }
    }
    if (serif) { CFRelease(base); return serif; }
    return base;
}

// Caller holds font_mu.
static CTFontRef get_font_locked(UiMetal *m, uint16_t size_milli, uint8_t face) {
    // A zero size is the invalid/non-positive sentinel: draw nothing, never clamp up to 6 pt.
    if (!m || size_milli == 0u) return NULL;
    for (uint32_t i = 0; i < m->font_count; i++) {
        if (m->fonts[i].size_milli == size_milli && m->fonts[i].face == face) {
            m->fonts[i].last_use = ++m->font_clock;
            return m->fonts[i].font;
        }
    }
    CGFloat pt = (CGFloat)size_milli / 16.0;
    if (pt < 6.0) pt = 6.0;
    CTFontRef base = NULL;
    bool system_face = false;
    if (m->faces[face].desc) {
        // A registered face carries its own family and weight; a slot nobody filled is the system face.
        base = CTFontCreateWithFontDescriptor(m->faces[face].desc, pt, NULL);
    }
    if (base) {
        // Registered and made: nothing more to choose.
    } else if (face == FACE_MONO) {
        // The system's fixed-pitch UI face (SF Mono): CTFontCreateWithName never answers NULL for
        // a name it lacks, it substitutes a proportional face, so a name lookup is no fallback.
        system_face = true;
        base = CTFontCreateUIFontForLanguage(kCTFontUIFontUserFixedPitch, pt, NULL);
        if (!base) base = CTFontCreateWithName(CFSTR("Menlo-Regular"), pt, NULL);
    } else if (face == FACE_LIGHT) {
        system_face = true;
        base = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, pt, NULL);
        base = with_weight(base, pt, FACE_LIGHT);
    } else if (face == FACE_TABULAR_MONO || face == FACE_TABULAR_MEDIUM || face == FACE_TABULAR_LIGHT) {
        system_face = true;
        base = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, pt, NULL);
        base = with_weight(base, pt, face == FACE_TABULAR_MEDIUM ? 1u : (face == FACE_TABULAR_LIGHT ? FACE_LIGHT : 0u));
        base = with_tabular_digits(base, pt);
        if (!base) base = CTFontCreateUIFontForLanguage(kCTFontUIFontUserFixedPitch, pt, NULL);
    } else if (face == FACE_ITALIC || face == FACE_ITALIC_MEDIUM) {
        base = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, pt, NULL);
        base = with_weight(base, pt, face == FACE_ITALIC_MEDIUM ? 1u : 0u);
        base = with_italic(base, pt);
    } else if (face == FACE_SERIF || face == FACE_SERIF_BOLD || face == FACE_SERIF_ITALIC) {
        // Weight and slant go on the SF face first: New York takes both from the face it is asked
        // from, while a weight trait set on New York itself is ignored. The heavy slot is Semibold:
        // light ink blooms on dark glass, and New York Bold's counters close up at headword sizes.
        base = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, pt, NULL);
        base = with_weight(base, pt, face == FACE_SERIF_BOLD ? 2u : 0u);
        if (face == FACE_SERIF_ITALIC) base = with_italic(base, pt);
        base = with_serif_design(base, pt);
    } else {
        system_face = true;
        base = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, pt, NULL);
        base = with_weight(base, pt, face < FACE_MONO ? face : 0);
    }
    if (!base) base = CTFontCreateWithName(CFSTR("Helvetica"), pt, NULL);
    if (!base) return NULL;
    if (system_face) base = with_optical_size(base, pt);
    // The cache always owns the face it returns: a new one takes a free slot, and a full cache
    // releases its coldest face before overwriting it, so a frame never adds an uncached +1
    // reference that nothing ever gives back. Evicting a face leaves the glyph atlas alone: each
    // CTFontRef is mapped via CFEqual to a monotonic 32-bit font_id (never a raw pointer tag), so
    // recreating the same face reuses its cached glyphs while a different face never collides.
    uint32_t slot;
    if (m->font_count < FONT_CACHE_SIZE) {
        slot = m->font_count++;
    } else {
        slot = 0;
        for (uint32_t i = 1; i < m->font_count; i++) {
            if (m->fonts[i].last_use < m->fonts[slot].last_use) slot = i;
        }
        if (m->fonts[slot].font) CFRelease(m->fonts[slot].font);
    }
    m->fonts[slot] = (CachedFont){ size_milli, face, base, ++m->font_clock };
    return base;
}

// Returns a +1 retained CTFontRef so concurrent LRU eviction or face rebinding never frees a
// borrowed font while a caller is measuring, querying metrics, or shaping a run.
static CTFontRef copy_font(UiMetal *m, uint16_t size_milli, uint8_t face) {
    if (!m || size_milli == 0u) return NULL;
    os_unfair_lock_lock(&m->font_mu);
    CTFontRef font = get_font_locked(m, size_milli, face);
    if (font) CFRetain(font);
    os_unfair_lock_unlock(&m->font_mu);
    return font;
}

// Releases every cached multiline frame and drops its text copies.
static void txb_frame_cache_clear(UiMetal *m) {
    if (!m) return;
    os_unfair_lock_lock(&m->txb_frame_mu);
    for (uint32_t i = 0; i < CTFRAME_CACHE_SIZE; i++) {
        if (m->txb_frames[i].frame) CFRelease(m->txb_frames[i].frame);
        if (m->txb_frames[i].text) free(m->txb_frames[i].text);
        m->txb_frames[i] = (CTFrameCacheEntry){ 0 };
    }
    os_unfair_lock_unlock(&m->txb_frame_mu);
}

// Atomically swaps slot `face`'s descriptor and drops every cached face made from `face` inside
// `font_mu`, then clears cached frames/widths and marks the glyph atlas for reset next frame.
static void replace_face(UiMetal *m, uint8_t face, CTFontDescriptorRef desc) {
    CTFontDescriptorRef old_desc = NULL;
    os_unfair_lock_lock(&m->font_mu);
    old_desc = m->faces[face].desc;
    m->faces[face].desc = desc;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < m->font_count; i++) {
        if (m->fonts[i].face == face) {
            if (m->fonts[i].font) CFRelease(m->fonts[i].font);
        } else {
            m->fonts[kept++] = m->fonts[i];
        }
    }
    for (uint32_t i = kept; i < m->font_count; i++) m->fonts[i] = (CachedFont){ 0 };
    m->font_count = kept;
    os_unfair_lock_unlock(&m->font_mu);
    if (old_desc) CFRelease(old_desc);
    txb_frame_cache_clear(m);
    os_unfair_lock_lock(&m->width_mu);
    memset(m->width_cache, 0, sizeof(m->width_cache));
    m->width_gen++;
    os_unfair_lock_unlock(&m->width_mu);
    m->atlas_full = true;
}

// A descriptor for the family (or PostScript name) `name` at system weight w, or NULL when no
// installed font matches.
static CTFontDescriptorRef family_desc(CFStringRef name, uint8_t w) {
    CTFontDescriptorRef found = NULL;
    CFStringRef keys[2] = { kCTFontFamilyNameAttribute, kCTFontNameAttribute };
    for (int k = 0; k < 2 && !found; k++) {
        CGFloat wval = weight_trait(w);
        CFNumberRef wn = CFNumberCreate(NULL, kCFNumberCGFloatType, &wval);
        CFMutableDictionaryRef traits = wn ? CFDictionaryCreateMutable(NULL, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
        if (traits) CFDictionarySetValue(traits, kCTFontWeightTrait, wn);
        CFMutableDictionaryRef attrs = traits ? CFDictionaryCreateMutable(NULL, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
        if (attrs) {
            CFDictionarySetValue(attrs, keys[k], name);
            if (k == 0) CFDictionarySetValue(attrs, kCTFontTraitsAttribute, traits);
        }
        CTFontDescriptorRef want = attrs ? CTFontDescriptorCreateWithAttributes(attrs) : NULL;
        if (want) {
            CFSetRef mandatory = CFSetCreate(NULL, (const void **)&keys[k], 1, &kCFTypeSetCallBacks);
            found = CTFontDescriptorCreateMatchingFontDescriptor(want, mandatory);
            if (mandatory) CFRelease(mandatory);
            CFRelease(want);
        }
        if (attrs) CFRelease(attrs);
        if (traits) CFRelease(traits);
        if (wn) CFRelease(wn);
    }
    return found;
}

// The first face in the font file at `path` (.ttf, .otf, .ttc), or NULL when it is not one.
static CTFontDescriptorRef file_desc(const uint8_t *path, uint64_t len) {
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, path, (CFIndex)len, false);
    if (!url) return NULL;
    CFArrayRef all = CTFontManagerCreateFontDescriptorsFromURL(url);
    CFRelease(url);
    if (!all) return NULL;
    CTFontDescriptorRef first = NULL;
    if (CFArrayGetCount(all) > 0) {
        first = (CTFontDescriptorRef)CFArrayGetValueAtIndex(all, 0);
        if (first) CFRetain(first);
    }
    CFRelease(all);
    return first;
}

bool ui_metal_register_face(UiMetal *m, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    if (!m || face < FACE_USER || face >= FACE_SLOTS || !spec || spec_len == 0 || spec_len > 4096) return false;
    if (memchr(spec, 0, (size_t)spec_len) != NULL) return false;
    // A spec with a slash is a font file; any other is a family or PostScript name.
    bool is_path = memchr(spec, '/', (size_t)spec_len) != NULL;
    CTFontDescriptorRef desc = NULL;
    if (is_path) {
        desc = file_desc(spec, spec_len);
    } else {
        CFStringRef name = CFStringCreateWithBytes(NULL, spec, (CFIndex)spec_len, kCFStringEncodingUTF8, false);
        if (name) {
            desc = family_desc(name, (uint8_t)(weight > 3 ? 3 : weight));
            CFRelease(name);
        }
    }
    replace_face(m, (uint8_t)face, desc);
    return desc != NULL;
}

// Exact size quantization (INTERFACE §1.4): floor(size_pt * 16 + 0.5), clamped to 1..65535,
// matching ui.size_pt_to_milli in libs/ui/gpu_abi.blood bit-for-bit. Invalid sizes return 0.
static uint16_t txb_size_milli(float size_pt) {
    if (!(size_pt > 0.0f) || !isfinite(size_pt)) return 0u;
    if (size_pt >= 4095.9375f) return 65535u;
    long long sm = llround((double)size_pt * 16.0);
    if (sm < 1) sm = 1;
    return (uint16_t)sm;
}

// CoreText ascent, descent (positive), leading and cap height in points of slot `face` at
// exactly `size_pt`, from the same CTFont TextRun drawing uses. No Objective-C objects.
bool ui_metal_font_metrics(UiMetal *m, float size_pt, uint32_t face, float out[4]) {
    if (!m || !out) return false;
    uint16_t sm = txb_size_milli(size_pt);
    if (sm == 0u) return false;
    uint8_t slot = face < FACE_SLOTS ? (uint8_t)face : 0u;
    CTFontRef font = copy_font(m, sm, slot);
    if (!font) return false;
    out[0] = (float)CTFontGetAscent(font);
    out[1] = (float)CTFontGetDescent(font);
    out[2] = (float)CTFontGetLeading(font);
    out[3] = (float)CTFontGetCapHeight(font);
    CFRelease(font);
    return true;
}

static inline uint64_t fnv1a_bytes(const uint8_t *bytes, uint32_t len) {
    uint64_t h = 14695981039346656037uLL;
    for (uint32_t i = 0; i < len; i++) {
        h = (h ^ bytes[i]) * 1099511628211uLL;
    }
    return h == 0 ? 1uLL : h;
}

static uint64_t txb_frame_hash(const uint8_t *text, uint32_t len, uint16_t size_milli,
                               uint8_t face, uint64_t width_milli, uint64_t height_milli) {
    uint64_t h = fnv1a_bytes(text, len);
    h = (h ^ (uint64_t)len) * 1099511628211uLL;
    h = (h ^ size_milli) * 1099511628211uLL;
    h = (h ^ face) * 1099511628211uLL;
    h = (h ^ width_milli) * 1099511628211uLL;
    h = (h ^ height_milli) * 1099511628211uLL;
    return h;
}

// Returns a retained cached frame for the exact key, or NULL. Four-slot linear probing keeps
// lookups bounded while avoiding direct-map thrash between two nearby labels.
static CTFrameRef txb_frame_cache_lookup(UiMetal *m, const uint8_t *text, uint32_t len,
                                         uint16_t size_milli, uint8_t face,
                                         uint64_t width_milli, uint64_t height_milli) {
    if (!m || !text || len == 0) return NULL;
    uint64_t h = txb_frame_hash(text, len, size_milli, face, width_milli, height_milli);
    uint32_t base = (uint32_t)(h & (CTFRAME_CACHE_SIZE - 1));
    CTFrameRef found = NULL;
    os_unfair_lock_lock(&m->txb_frame_mu);
    for (uint32_t i = 0; i < 4; i++) {
        CTFrameCacheEntry *e = &m->txb_frames[(base + i) & (CTFRAME_CACHE_SIZE - 1)];
        if (!e->used) break;
        if (e->hash == h && e->len == len && e->size_milli == size_milli && e->face == face &&
            e->width_milli == width_milli && e->height_milli == height_milli &&
            e->frame && e->text && memcmp(e->text, text, len) == 0) {
            e->last_use = ++m->txb_frame_clock;
            found = (CTFrameRef)CFRetain(e->frame);
            break;
        }
    }
    os_unfair_lock_unlock(&m->txb_frame_mu);
    return found;
}

// Stores a retained frame and a full copy of its text, evicting the coldest probed entry when
// the four-slot window is full. Copy failure simply skips caching; rendering still proceeds.
static void txb_frame_cache_store(UiMetal *m, const uint8_t *text, uint32_t len,
                                  uint16_t size_milli, uint8_t face,
                                  uint64_t width_milli, uint64_t height_milli,
                                  CTFrameRef frame) {
    if (!m || !text || len == 0 || !frame) return;
    uint8_t *copy = malloc(len);
    if (!copy) return;
    memcpy(copy, text, len);
    uint64_t h = txb_frame_hash(text, len, size_milli, face, width_milli, height_milli);
    uint32_t base = (uint32_t)(h & (CTFRAME_CACHE_SIZE - 1));
    os_unfair_lock_lock(&m->txb_frame_mu);
    uint32_t slot = base;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t at = (base + i) & (CTFRAME_CACHE_SIZE - 1);
        CTFrameCacheEntry *e = &m->txb_frames[at];
        if (!e->used) { slot = at; break; }
        if (e->last_use < oldest) { oldest = e->last_use; slot = at; }
    }
    CTFrameCacheEntry *dst = &m->txb_frames[slot];
    if (dst->frame) CFRelease(dst->frame);
    if (dst->text) free(dst->text);
    CFRetain(frame);
    *dst = (CTFrameCacheEntry){
        .hash = h, .width_milli = width_milli, .height_milli = height_milli,
        .last_use = ++m->txb_frame_clock, .len = len, .size_milli = size_milli,
        .face = face, .used = true, .text = copy, .frame = frame,
    };
    os_unfair_lock_unlock(&m->txb_frame_mu);
}

/// One shaped line for hit testing, caret placement, selection and reveal. Each
/// offset names a UTF-8 grapheme boundary, including the end of the line.
uint64_t ui_metal_field_offsets(UiMetal *m, const uint8_t *text, uint64_t len, float size,
                                uint64_t face, const uint64_t *bytes, uint64_t count,
                                float *out, uint64_t cap) {
    if (!m || !text || !len || len > 1048576 || !bytes || !out || !count || count > cap ||
        !isfinite(size) || size <= 0 || face >= FACE_SLOTS) return 0;
    uint16_t sm = txb_size_milli(size);
    if (sm == 0u) return 0;
    CTFontRef font = copy_font(m, sm, (uint8_t)face);
    if (!font) return 0;
    NSString *string = [[NSString alloc] initWithBytes:text length:len encoding:NSUTF8StringEncoding];
    if (!string) { CFRelease(font); return 0; }
    NSAttributedString *attr = [[NSAttributedString alloc] initWithString:string
        attributes:@{ (__bridge NSString *)kCTFontAttributeName: (__bridge id)font }];
    CFRelease(font);
    CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)attr);
    if (!line) return 0;
    // Core Text exposes *two* carets at a direction change. Its primary
    // alone can put both ends of a digit run at the same x. Use the edge
    // facing the enclosing run, as the portable field layout does.
    CFArrayRef runs = CTLineGetGlyphRuns(line);
    CFIndex nruns = CFArrayGetCount(runs);
    bool has_ltr = false, has_rtl = false;
    for (CFIndex k = 0; k < nruns; ++k) {
        CTRunRef run = CFArrayGetValueAtIndex(runs, k);
        if (CTRunGetStatus(run) & kCTRunStatusRightToLeft) has_rtl = true;
        else has_ltr = true;
    }
    NSUInteger length = string.length;
    uint8_t local[512];
    uint8_t *edges = NULL;
    bool rtl = false;
    CGFloat width = 0;
    if (has_ltr && has_rtl) {
        // Visual runs are in left-to-right order. A leading number can
        // itself be LTR even when the paragraph starts on the right.
        CTRunRef left = CFArrayGetValueAtIndex(runs, 0);
        CTRunRef right = CFArrayGetValueAtIndex(runs, nruns - 1);
        rtl = CTRunGetStringRange(left).location > CTRunGetStringRange(right).location;
        width = CTLineGetTypographicBounds(line, NULL, NULL, NULL);
        edges = length <= sizeof(local) ? local : malloc(length);
        if (!edges) { CFRelease(line); return 0; }
        memset(edges, 0, length);
        for (CFIndex k = 0; k < nruns; ++k) {
            CTRunRef run = CFArrayGetValueAtIndex(runs, k);
            CFIndex start = CTRunGetStringRange(run).location;
            if ((NSUInteger)start < length) {
                edges[start] = (CTRunGetStatus(run) & kCTRunStatusRightToLeft) ? 1 : 2;
            }
        }
    }
    uint64_t pos = 0;
    CFIndex units = 0;
    for (uint64_t i = 0; i < count; ++i) {
        if (bytes[i] > len || (i && bytes[i] <= pos) || (bytes[i] < len && (text[bytes[i]] & 0xC0u) == 0x80u)) {
            count = 0;
            break;
        }
        while (pos < bytes[i]) {
            uint8_t b = text[pos++];
            if ((b & 0xC0u) != 0x80u) units += b >= 0xF0u ? 2 : 1;
        }
        CGFloat other = 0;
        CGFloat x = CTLineGetOffsetForStringIndex(line, units, &other);
        if (edges) {
            if (pos == 0) x = rtl ? width : 0;
            else if (pos == len) x = rtl ? 0 : width;
            else if (edges[units] == 1) x = fmin(x, other);
            else if (edges[units] == 2) x = fmax(x, other);
        }
        out[i] = (float)x;
    }
    if (edges != local) free(edges);
    CFRelease(line);
    return count;
}

static uint64_t text_hash(const uint8_t *text, uint32_t len, uint16_t size_milli, uint8_t face) {
    uint64_t h = fnv1a_bytes(text, len);
    h = (h ^ size_milli) * 1099511628211uLL;
    h = (h ^ face) * 1099511628211uLL;
    return h;
}

// Probe a few neighbors: otherwise two stable labels sharing a slot force
// each other through CoreText on every frame. Forgetting a face clears all
// slots, so the first unused one always ends the search. Callers hold width_mu.
typedef struct {
    WidthCacheEntry *entry;
    uint64_t hash;
    bool hit;
} WidthLookup;

static WidthLookup width_lookup(UiMetal *m, const uint8_t *text, uint32_t len,
                                uint16_t size_milli, uint8_t face) {
    uint64_t h = text_hash(text, len, size_milli, face);
    uint32_t start = (uint32_t)(h ^ (h >> 32));
    for (uint32_t i = 0; i < 4; ++i) {
        WidthCacheEntry *we = &m->width_cache[(start + i) & (WIDTH_CACHE_SIZE - 1u)];
        if (!we->used) return (WidthLookup){ we, h, false };
        if (we->hash == h && we->size_milli == size_milli && we->face == face &&
            we->len == len && memcmp(we->bytes, text, len) == 0) {
            return (WidthLookup){ we, h, true };
        }
    }
    return (WidthLookup){ &m->width_cache[start & (WIDTH_CACHE_SIZE - 1u)], h, false };
}

// Slot faces only. No Objective-C objects or autoreleases on this path.
bool ui_metal_measure_text_cached(UiMetal *m, const uint8_t *text, uint64_t text_len,
                                  float size_pt, uint32_t weight, float *width) {
    if (!m || !text || !text_len || text_len > WIDTH_MAX_BYTES || !width ||
        !(size_pt > 0.0f) || !isfinite(size_pt)) return false;
    uint8_t face = weight < FACE_SLOTS ? (uint8_t)weight : 0;
    uint16_t size_milli = txb_size_milli(size_pt);
    os_unfair_lock_lock(&m->width_mu);
    WidthLookup found = width_lookup(m, text, (uint32_t)text_len, size_milli, face);
    if (found.hit) *width = found.entry->width_pt;
    os_unfair_lock_unlock(&m->width_mu);
    return found.hit;
}

float ui_metal_measure_text(
    UiMetal *m,
    const uint8_t *text, uint64_t text_len,
    float size_pt,
    uint32_t weight,
    const uint8_t *family, uint64_t family_len
) {
    if (!m || !text || text_len == 0 || text_len > 1048576u || !(size_pt > 0.0f) || isnan(size_pt) || isinf(size_pt)) return 0.0f;
    uint16_t size_milli = txb_size_milli(size_pt);
    bool custom_family = family != NULL && family_len > 0 && family_len <= 4096u;
    uint8_t face = (uint8_t)(weight < FACE_SLOTS ? weight : 0u);

    bool cacheable = !custom_family && text_len <= WIDTH_MAX_BYTES;
    uint64_t gen = 0;
    if (cacheable) {
        os_unfair_lock_lock(&m->width_mu);
        WidthLookup found = width_lookup(m, text, (uint32_t)text_len, size_milli, face);
        float hit_pt = found.hit ? found.entry->width_pt : 0.0f;
        gen = m->width_gen;
        os_unfair_lock_unlock(&m->width_mu);
        if (found.hit) return hit_pt;
    }

    CTFontRef font = NULL;
    if (custom_family) {
        CGFloat pt = (CGFloat)size_milli / 16.0;
        if (pt < 6.0) pt = 6.0;
        CTFontDescriptorRef desc = NULL;
        if (memchr(family, '/', (size_t)family_len) != NULL) {
            desc = file_desc(family, family_len);
        } else {
            CFStringRef fname = CFStringCreateWithBytes(NULL, family, (CFIndex)family_len, kCFStringEncodingUTF8, false);
            if (fname) {
                desc = family_desc(fname, (uint8_t)(weight > 3u ? 3u : weight));
                CFRelease(fname);
            }
        }
        if (desc) {
            font = CTFontCreateWithFontDescriptor(desc, pt, NULL);
            CFRelease(desc);
            if (font && memchr(family, '/', (size_t)family_len) != NULL && weight > 0u) {
                font = with_weight(font, pt, (uint8_t)(weight > 3u ? 3u : weight));
            }
        }
        if (!font) font = copy_font(m, size_milli, (uint8_t)(weight <= FACE_MONO ? weight : 0u));
    } else {
        font = copy_font(m, size_milli, face);
    }
    if (!font) return 0.0f;

    CFStringRef str = CFStringCreateWithBytesNoCopy(NULL, text, (CFIndex)text_len, kCFStringEncodingUTF8, false, kCFAllocatorNull);
    if (!str) {
        CFRelease(font);
        return 0.0f;
    }
    const void *keys[1] = { kCTFontAttributeName };
    const void *vals[1] = { font };
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef astr = attrs ? CFAttributedStringCreate(NULL, str, attrs) : NULL;
    CTLineRef line = astr ? CTLineCreateWithAttributedString(astr) : NULL;
    double tw = line ? CTLineGetTypographicBounds(line, NULL, NULL, NULL) : 0.0;
    if (line) CFRelease(line);
    if (astr) CFRelease(astr);
    if (attrs) CFRelease(attrs);
    CFRelease(str);
    CFRelease(font);
    float out_pt = tw > 0.0 ? (float)tw : 0.0f;

    if (cacheable) {
        // Look the slot up again under the lock; a face rebound meanwhile (new width_gen)
        // means this width came from the old binding and must not be cached.
        os_unfair_lock_lock(&m->width_mu);
        if (m->width_gen == gen) {
            WidthLookup found = width_lookup(m, text, (uint32_t)text_len, size_milli, face);
            WidthCacheEntry *we = found.entry;
            we->hash = found.hash;
            we->width_pt = out_pt;
            we->size_milli = size_milli;
            we->face = face;
            we->len = (uint8_t)text_len;
            memcpy(we->bytes, text, (size_t)text_len);
            we->used = true;
        }
        os_unfair_lock_unlock(&m->width_mu);
    }
    return out_pt;
}

uint32_t ui_metal_upload_image(UiMetal *m, uint32_t image, const uint8_t *rgba, uint64_t len, uint32_t w, uint32_t h) {
    if (!m || !m->device || !rgba || w == 0 || h == 0 || w > 16384 || h > 16384) return 0;
    if ((uint64_t)w * (uint64_t)h * 4u > len) return 0;
    uint32_t slot;
    if (image == 0) {
        slot = MAX_IMAGES;
        for (uint32_t i = 0; i < MAX_IMAGES; i++) {
            if (!m->images[i]) { slot = i; break; }
        }
        if (slot == MAX_IMAGES) return 0;
    } else if (image <= MAX_IMAGES) {
        slot = image - 1;
    } else {
        return 0;
    }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = cpu_tex_storage_mode(m->device);
    id<MTLTexture> tex = [m->device newTextureWithDescriptor:td];
    if (!tex) return 0;
    // A new texture every upload: the one a submitted frame still reads is never written.
    [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:rgba bytesPerRow:(NSUInteger)w * 4u];
    m->images[slot] = tex;
    return slot + 1;
}

void ui_metal_release_image(UiMetal *m, uint32_t image) {
    if (!m || image == 0 || image > MAX_IMAGES) return;
    m->images[image - 1] = nil;
}

// A texture over the IOSurface `surf`, or nil when it is not one 8-bit BGRA or RGBA plane. The
// texture retains the surface, so the slot keeps it alive for as long as it is bound.
static id<MTLTexture> surface_texture(UiMetal *m, IOSurfaceRef surf, bool linear) {
    if (!surf || IOSurfaceGetPlaneCount(surf) > 1) return nil;
    OSType fourcc = IOSurfaceGetPixelFormat(surf);
    MTLPixelFormat fmt;
    if (fourcc == kCVPixelFormatType_32BGRA) fmt = linear ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatBGRA8Unorm_sRGB;
    else if (fourcc == kCVPixelFormatType_32RGBA) fmt = linear ? MTLPixelFormatRGBA8Unorm : MTLPixelFormatRGBA8Unorm_sRGB;
    else return nil;
    size_t w = IOSurfaceGetWidth(surf);
    size_t h = IOSurfaceGetHeight(surf);
    if (w == 0 || h == 0 || w > 16384 || h > 16384) return nil;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = cpu_tex_storage_mode(m->device);
    return [m->device newTextureWithDescriptor:td iosurface:surf plane:0];
}

bool ui_metal_set_external(UiMetal *m, uint32_t slot, uint32_t kind, void *object, uint32_t flags) {
    if (!m || !m->device || slot == 0 || slot > UI_MAX_EXTERNAL || !object) return false;
    bool linear = (flags & UI_EXT_LINEAR) != 0;
    id<MTLTexture> tex = nil;
    if (kind == ExternalSource_MetalTexture) {
        id obj = (__bridge id)object;
        if (![obj conformsToProtocol:@protocol(MTLTexture)]) return false;
        id<MTLTexture> given = (id<MTLTexture>)obj;
        // A texture another device made, or one no shader may read, cannot be sampled here.
        if (given.device != m->device || (given.usage & MTLTextureUsageShaderRead) == 0 || given.textureType != MTLTextureType2D) return false;
        tex = given;
    } else if (kind == ExternalSource_PixelBuffer) {
        CVPixelBufferRef pb = (CVPixelBufferRef)object;
        if (CFGetTypeID(pb) != CVPixelBufferGetTypeID()) return false;
        IOSurfaceRef surf = CVPixelBufferGetIOSurface(pb);
        tex = surface_texture(m, surf, linear);
        if (tex && surf) {
            UiExternalOwner *owner = [[UiExternalOwner alloc] init];
            if (!owner) return false;
            owner->pixel_buffer = CVPixelBufferRetain(pb);
            owner->surface = (IOSurfaceRef)CFRetain(surf);
            IOSurfaceIncrementUseCount(surf);
            objc_setAssociatedObject(tex, &kExternalOwnerKey, owner, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
    } else if (kind == ExternalSource_Surface) {
        IOSurfaceRef surf = (IOSurfaceRef)object;
        if (CFGetTypeID(surf) != IOSurfaceGetTypeID()) return false;
        tex = surface_texture(m, surf, linear);
        if (tex) {
            UiExternalOwner *owner = [[UiExternalOwner alloc] init];
            if (!owner) return false;
            owner->surface = (IOSurfaceRef)CFRetain(surf);
            IOSurfaceIncrementUseCount(surf);
            objc_setAssociatedObject(tex, &kExternalOwnerKey, owner, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
    }
    if (!tex) return false;
    m->externals[slot - 1] = tex;
    m->ext_premul[slot - 1] = (flags & UI_EXT_PREMULTIPLIED) != 0;
    return true;
}

bool ui_metal_upload_external(UiMetal *m, uint32_t slot, const uint8_t *px, uint64_t len, uint32_t w, uint32_t h, uint64_t row_bytes, uint32_t order) {
    if (!m || !m->device || slot == 0 || slot > UI_MAX_EXTERNAL || !px || w == 0 || h == 0 || w > 16384 || h > 16384) return false;
    if (order != PixelOrder_Rgba8 && order != PixelOrder_Bgra8) return false;
    uint64_t min_row = (uint64_t)w * 4u;
    uint64_t total_stride = 0, prev_rows = 0, need = 0;
    if (row_bytes < min_row || row_bytes > (1uLL << 28) ||
        __builtin_mul_overflow((uint64_t)h, row_bytes, &total_stride) ||
        __builtin_mul_overflow((uint64_t)(h - 1u), row_bytes, &prev_rows) ||
        __builtin_add_overflow(prev_rows, min_row, &need) ||
        need > len) {
        return false;
    }
    MTLPixelFormat fmt = order == PixelOrder_Bgra8 ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm_sRGB;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = cpu_tex_storage_mode(m->device);
    id<MTLTexture> tex = [m->device newTextureWithDescriptor:td];
    if (!tex) return false;
    // A new texture every upload, as for images: a frame still on the GPU keeps the pixels it had.
    [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:px bytesPerRow:(NSUInteger)row_bytes];
    m->externals[slot - 1] = tex;
    m->ext_premul[slot - 1] = false;
    return true;
}

bool ui_metal_clear_external(UiMetal *m, uint32_t slot) {
    if (!m || slot == 0 || slot > UI_MAX_EXTERNAL) return false;
    bool had = m->externals[slot - 1] != nil;
    m->externals[slot - 1] = nil;
    m->ext_premul[slot - 1] = false;
    return had;
}

// A reserved coverage texture makes every capacity/allocation failure visible, even when the
// small atlas and hash table are full. Whitespace still has an honestly empty entry.
static const AtlasEntry *glyph_fallback(UiMetal *m) {
    static const AtlasEntry box = { .w = 16, .h = 24, .by = -24, .used = true, .texture = GLYPH_FALLBACK };
    if (!m->glyph_limit_reported) {
        fprintf(stderr, "ui metal: glyph cache or raster limit reached; drawing missing-glyph boxes until face/scale reset\n");
        m->glyph_limit_reported = true;
    }
    return &box;
}

static id<MTLTexture> glyph_texture(UiMetal *m, uint16_t texture) {
    if (texture == 0) return m->atlas_tex;
    if (texture == GLYPH_FALLBACK) return m->glyph_fallback_tex;
    return m->large_glyph_tex[texture - 1];
}

// Empty streams need no buffer. This replaces storage, so reserve before
// writing a stream, or move its prefix as grow_glyphs does below.
static bool reserve_instances(UiMetal *m, InstanceBuffer *b, uint64_t need, size_t stride, uint32_t initial) {
    if (need <= b->capacity) return true;
    uint64_t limit = MIN((uint64_t)UINT32_MAX, m->device.maxBufferLength / stride);
    if (need > limit) return false;
    uint64_t cap = b->capacity ? b->capacity : initial;
    while (cap < need) cap *= 2;
    if (cap > limit) cap = limit;
    id<MTLBuffer> next = [m->device newBufferWithLength:cap * stride options:MTLResourceStorageModeShared];
    void *items = next.contents;
    if (!items) return false;
    *b = (InstanceBuffer){ next, items, (uint32_t)cap };
#ifdef UI_METAL_TEST
    m->instance_grows++;
#endif
    return true;
}

// CoreText decides how many glyphs a string emits. Keep their CPU-only texture
// selectors at the end of the same allocation, after the tightly packed GPU
// instances. Copy both prefixes before releasing the old buffer.
static uint16_t *glyph_textures(const InstanceBuffer *b) {
    return (uint16_t *)((GlyphInst *)b->items + b->capacity);
}

static bool grow_glyphs(UiMetal *m, InstanceBuffer *b) {
    InstanceBuffer next = {0};
    if (!reserve_instances(m, &next, (uint64_t)b->capacity + 1, sizeof(GlyphInst) + sizeof(uint16_t), 1024)) return false;
    if (b->capacity) {
        memcpy(next.items, b->items, (size_t)b->capacity * sizeof(GlyphInst));
        memcpy(glyph_textures(&next), glyph_textures(b), (size_t)b->capacity * sizeof(uint16_t));
    }
    *b = next;
    return true;
}

// Preserve painter order across small/large glyphs and overlays; only adjacent texture runs
// coalesce. The per-ring selectors also survive screenshot replays of the last submitted frame.
static void draw_glyphs(UiMetal *m, id<MTLRenderCommandEncoder> enc, uint32_t ri, uint32_t start, uint32_t count) {
    const uint16_t *textures = glyph_textures(&m->slots[ri].glyphs);
    uint32_t end = start + count;
    while (start < end) {
        uint16_t texture = textures[start];
        uint32_t next = start + 1;
        while (next < end && textures[next] == texture) next++;
        [enc setFragmentTexture:glyph_texture(m, texture) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:next - start baseInstance:start];
        start = next;
    }
}

#ifdef UI_METAL_TEST
uint64_t ui_metal_test_device_id(UiMetal *m) { return m->device.registryID; }
uint64_t ui_metal_test_instance_grows(UiMetal *m) { return m->instance_grows; }
bool ui_metal_test_used_metallib(UiMetal *m) { return m->used_metallib; }
uint32_t ui_metal_test_pipeline_count(UiMetal *m) {
    uint32_t count = 0;
    pthread_mutex_lock(&m->pso_mu);
    for (UiPipeline i = 0; i < PIPE_COUNT; i++) if (m->pipelines.state[i]) count++;
    pthread_mutex_unlock(&m->pso_mu);
    return count;
}
bool ui_metal_test_has_glyph_pipeline(UiMetal *m, bool reel_blur) {
    pthread_mutex_lock(&m->pso_mu);
    bool has = m->pipelines.state[reel_blur ? PIPE_GLYPH_BLUR : PIPE_GLYPH] != nil;
    pthread_mutex_unlock(&m->pso_mu);
    return has;
}
uint64_t ui_metal_test_glyph_uploads(UiMetal *m) { return m->glyph_uploads; }
uint32_t ui_metal_test_large_glyph_count(UiMetal *m) { return m->large_glyph_count; }
uint64_t ui_metal_test_frame_builds(UiMetal *m) { return m->txb_frame_builds; }
uint64_t ui_metal_test_label_builds(UiMetal *m) { return m->label_builds; }
uint64_t ui_metal_test_label_trunc_builds(UiMetal *m) { return m->label_trunc_builds; }
uint64_t ui_metal_test_raster_grows(UiMetal *m) { return m->txb_raster_grows; }
uint32_t ui_metal_test_icon_atlas_height(UiMetal *m) { return (m && m->icon_atlas_tex) ? (uint32_t)m->icon_atlas_tex.height : 0u; }
uint32_t ui_metal_test_glyph_atlas_height(UiMetal *m) { return (m && m->atlas_tex) ? (uint32_t)m->atlas_tex.height : 0u; }
uint32_t ui_metal_test_glyph_atlas_storage_mode(UiMetal *m) { return (m && m->atlas_tex) ? (uint32_t)m->atlas_tex.storageMode : UINT32_MAX; }
uint32_t ui_metal_test_icon_atlas_storage_mode(UiMetal *m) { return (m && m->icon_atlas_tex) ? (uint32_t)m->icon_atlas_tex.storageMode : UINT32_MAX; }
uintptr_t ui_metal_test_glyph_atlas_ptr(UiMetal *m) { return (m && m->atlas_tex) ? (uintptr_t)(__bridge void *)m->atlas_tex : 0u; }
uintptr_t ui_metal_test_icon_atlas_ptr(UiMetal *m) { return (m && m->icon_atlas_tex) ? (uintptr_t)(__bridge void *)m->icon_atlas_tex : 0u; }
uint64_t ui_metal_test_atlas_direct_frames(UiMetal *m) { return m ? m->atlas_direct_frames : 0u; }
uint64_t ui_metal_test_atlas_blit_frames(UiMetal *m) { return m ? m->atlas_blit_frames : 0u; }
uint64_t ui_metal_test_atlas_direct_grows(UiMetal *m) { return m ? m->atlas_direct_grows : 0u; }
uint64_t ui_metal_test_atlas_blit_grows(UiMetal *m) { return m ? m->atlas_blit_grows : 0u; }
void ui_metal_test_set_force_atlas_blit(UiMetal *m, bool on) { if (m) m->force_atlas_blit = on; }
void ui_metal_test_set_force_private_glyph_atlas(UiMetal *m, bool on) { if (m) m->force_private_glyph_atlas = on; }
void ui_metal_test_fail_next_atlas_grow(UiMetal *m) { if (m) m->fail_next_atlas_grow = true; }
dispatch_semaphore_t ui_metal_test_inflight(UiMetal *m) { return m ? m->inflight : nil; }
bool ui_metal_test_cached_frame_probe(UiMetal *m, double *out_trunc_w) {
    if (!m || !out_trunc_w) return false;
    *out_trunc_w = 0.0;
    CTFrameRef frame = NULL;
    os_unfair_lock_lock(&m->txb_frame_mu);
    for (uint32_t i = 0; i < CTFRAME_CACHE_SIZE; i++) {
        if (m->txb_frames[i].used && m->txb_frames[i].frame) {
            frame = (CTFrameRef)CFRetain(m->txb_frames[i].frame);
            break;
        }
    }
    os_unfair_lock_unlock(&m->txb_frame_mu);
    if (!frame) return false;
    bool ok = false;
    CFArrayRef lines = CTFrameGetLines(frame);
    if (lines && CFArrayGetCount(lines) > 0) {
        CTLineRef ln = (CTLineRef)CFArrayGetValueAtIndex(lines, 0);
        CTLineRef trunc = CTLineCreateTruncatedLine(ln, 12.0, kCTLineTruncationEnd, NULL);
        if (trunc) {
            *out_trunc_w = CTLineGetTypographicBounds(trunc, NULL, NULL, NULL);
            CFRelease(trunc);
            ok = *out_trunc_w > 0.0;
        }
    }
    CFRelease(frame);
    return ok;
}
uint32_t ui_metal_test_size_milli(float size_pt) { return (uint32_t)txb_size_milli(size_pt); }

// Vertical bounds centres (points relative to baseline) of the shaped colon and digit zero of
// `0:` in FACE_TABULAR_MONO at `size_pt`, for the rolling-timer alignment smoke assert.
bool ui_metal_test_tabular_colon(UiMetal *m, float size_pt, float *colon_center, float *zero_center) {
    if (!m || !colon_center || !zero_center) return false;
    uint16_t sm = txb_size_milli(size_pt);
    if (sm == 0u) return false;
    CTFontRef font = copy_font(m, sm, FACE_TABULAR_MONO);
    if (!font) return false;
    CFStringRef str = CFStringCreateWithCString(NULL, "0:", kCFStringEncodingUTF8);
    if (!str) { CFRelease(font); return false; }
    const void *keys[1] = { kCTFontAttributeName };
    const void *vals[1] = { font };
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef astr = attrs ? CFAttributedStringCreate(NULL, str, attrs) : NULL;
    if (attrs) CFRelease(attrs);
    CFRelease(str);
    CTLineRef line = astr ? CTLineCreateWithAttributedString(astr) : NULL;
    if (astr) CFRelease(astr);
    if (!line) { CFRelease(font); return false; }
    CFArrayRef runs = CTLineGetGlyphRuns(line);
    CFIndex nruns = runs ? CFArrayGetCount(runs) : 0;
    CGGlyph glyphs[8];
    CGPoint positions[8];
    CGRect rects[8];
    float ys[8];
    CFIndex total = 0;
    for (CFIndex r = 0; r < nruns && total < 8; r++) {
        CTRunRef run = (CTRunRef)CFArrayGetValueAtIndex(runs, r);
        CFIndex gn = CTRunGetGlyphCount(run);
        if (gn <= 0) continue;
        if (total + gn > 8) gn = 8 - total;
        CFRange range = CFRangeMake(0, gn);
        CTRunGetGlyphs(run, range, glyphs + total);
        CTRunGetPositions(run, range, positions + total);
        CTFontRef rf = (CTFontRef)CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
        if (!rf) rf = font;
        CTFontGetBoundingRectsForGlyphs(rf, kCTFontOrientationHorizontal, glyphs + total, rects + total, gn);
        for (CFIndex i = 0; i < gn; i++) {
            ys[total + i] = (float)(positions[total + i].y + rects[i].origin.y + rects[i].size.height * 0.5);
        }
        total += gn;
    }
    CFRelease(line);
    CFRelease(font);
    if (total < 2) return false;
    *zero_center = ys[0];
    *colon_center = ys[1];
    return true;
}
#endif

static void clear_font_ids(UiMetal *m) {
    // This is the render-thread reset after a face rebind or scale change,
    // and also runs on teardown. No line may outlive its font generation.
    for (size_t s = 0; s < LABEL_SETS; s++) {
        for (size_t i = 0; i < LABEL_WAYS; i++) {
            Label *l = &m->labels[s][i];
            if (l->line) CFRelease(l->line);
            if (l->trunc) CFRelease(l->trunc);
            free(l->bytes);
        }
    }
    memset(m->labels, 0, sizeof(m->labels));
    for (uint32_t i = 0; i < m->font_id_count; i++) {
        if (m->font_ids[i].font) CFRelease(m->font_ids[i].font);
        m->font_ids[i] = (FontIdEntry){ 0 };
    }
    m->font_id_count = 0;
    m->last_font = NULL;
    m->last_font_id = 0;
    if (m->next_font_id > (UINT32_MAX / 2u)) m->next_font_id = 0;
}

// Assigns a collision-free monotonic 32-bit generation ID to `font` (including transient CoreText
// cascade fallback fonts). While resident, the font is CFRetained so malloc cannot reuse its address.
static uint32_t font_id_for_ctfont(UiMetal *m, CTFontRef font) {
    if (!m || !font) return 0u;
    if (m->last_font == font && m->last_font_id != 0u) return m->last_font_id;
    uint32_t cold = 0u;
    for (uint32_t i = 0; i < m->font_id_count; i++) {
        if (m->font_ids[i].font == font) {
            m->font_ids[i].last_use = ++m->font_id_clock;
            m->last_font = font;
            m->last_font_id = m->font_ids[i].id;
            return m->last_font_id;
        }
        if (m->font_ids[i].last_use < m->font_ids[cold].last_use) cold = i;
    }
    for (uint32_t i = 0; i < m->font_id_count; i++) {
        if (CFEqual(m->font_ids[i].font, font)) {
            m->font_ids[i].last_use = ++m->font_id_clock;
            return m->font_ids[i].id;
        }
    }
    if (m->next_font_id == UINT32_MAX) {
        m->atlas_full = true;
        return 0u;
    }
    uint32_t new_id = ++m->next_font_id;
    uint32_t slot;
    if (m->font_id_count < FONT_ID_CAP) {
        slot = m->font_id_count++;
    } else {
        slot = cold;
        if (m->font_ids[slot].font == m->last_font) {
            m->last_font = NULL;
            m->last_font_id = 0u;
        }
        if (m->font_ids[slot].font) CFRelease(m->font_ids[slot].font);
    }
    CFRetain(font);
    m->font_ids[slot] = (FontIdEntry){ .font = font, .id = new_id, .last_use = ++m->font_id_clock };
    m->last_font = font;
    m->last_font_id = new_id;
    return new_id;
}

// No atlas allocation in windows without text. Every resident tile, including
// its padding, is fully rasterized before use. glyph_fs clamps and masks out-of-tile taps,
// so neither creation nor a face/scale reset must clear unused texels.
static bool ensure_glyph_atlas(UiMetal *m) {
    if (m->atlas_tex) return true;
    MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:ATLAS_SIZE height:ATLAS_INITIAL_ROWS mipmapped:NO];
    ad.usage = MTLTextureUsageShaderRead;
    bool shared = atlas_uses_shared_storage(m->device);
#ifdef UI_METAL_TEST
    if (m->force_private_glyph_atlas) shared = false;
#endif
    ad.storageMode = shared ? MTLStorageModeShared : MTLStorageModePrivate;
    id<MTLTexture> atlas = [m->device newTextureWithDescriptor:ad];
    MTLTextureDescriptor *fd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:16 height:24 mipmapped:NO];
    fd.usage = MTLTextureUsageShaderRead;
    fd.storageMode = cpu_tex_storage_mode(m->device);
    id<MTLTexture> fallback = [m->device newTextureWithDescriptor:fd];
    if (!atlas || !fallback) return false;
    uint8_t box[16 * 24] = {0};
    for (uint32_t y = 1; y < 23; y++) for (uint32_t x = 1; x < 15; x++)
        if (x == 1 || x == 14 || y == 1 || y == 22 || x == 1 + y / 2) box[y * 16 + x] = 255;
    [fallback replaceRegion:MTLRegionMake2D(0, 0, 16, 24) mipmapLevel:0 withBytes:box bytesPerRow:16];
    m->atlas_tex = atlas;
    m->glyph_fallback_tex = fallback;
    return true;
}

// A ring slot is GPU-idle while we shape a frame. Grow only the staging buffers
// that receive new tiles, preserving bytes referenced by earlier blits this frame.
static bool reserve_upload(UiMetal *m, id<MTLBuffer> __strong *buffer, uint8_t **dst,
                           size_t used, size_t need, size_t limit) {
    if (need > limit) return false;
    if (*dst && (*buffer).length >= need) return true;
    size_t cap = 64u << 10;
    while (cap < need) cap *= 2u;
    id<MTLBuffer> grown = [m->device newBufferWithLength:MIN(cap, limit) options:MTLResourceStorageModeShared];
    if (!grown.contents) return false;
    if (used) memcpy(grown.contents, *dst, used);
    *buffer = grown;
    *dst = grown.contents;
    return true;
}

// Reserves 4-byte-aligned staging bytes in the current (GPU-idle) ring slot's glyph_stage buffer.
static bool glyph_stage_reserve(UiMetal *m, uint16_t w, uint16_t h, uint32_t *out_off) {
    uint32_t ri = m->ring_ix;
    uint32_t off = (m->glyph_stage_used + 3u) & ~3u;
    size_t bytes = (size_t)w * (size_t)h;
    if (bytes > GLYPH_STAGE_MAX_BYTES || off > GLYPH_STAGE_MAX_BYTES - bytes) return false;
    size_t need = (size_t)off + bytes;
    if (!reserve_upload(m, &m->glyph_stage[ri], &m->glyph_stage_dst, m->glyph_stage_used,
                        need, GLYPH_STAGE_MAX_BYTES)) return false;
    if (m->glyph_blit_n == m->glyph_blit_cap) {
        uint32_t ncap = m->glyph_blit_cap ? m->glyph_blit_cap * 2u : 512u;
        if (ncap > GLYPH_HASH_SIZE) ncap = GLYPH_HASH_SIZE;
        if (ncap <= m->glyph_blit_cap) return false;
        GlyphBlit *grown = realloc(m->glyph_blits, (size_t)ncap * sizeof(GlyphBlit));
        if (!grown) return false;
        m->glyph_blits = grown;
        m->glyph_blit_cap = ncap;
    }
    *out_off = off;
    return true;
}

// Ensures the persistent DeviceGray bitmap context can hold a gw x gh glyph. Allocates its
// color space, context and backing store once; a larger glyph regrows them, smaller glyphs reuse.
static bool txb_ensure_raster_scratch(UiMetal *m, uint32_t gw, uint32_t gh) {
    if (m->txb_raster_ctx && m->txb_raster_buf && m->txb_raster_w >= gw && m->txb_raster_h >= gh) return true;
    if (!m->txb_gray_space) {
        m->txb_gray_space = CGColorSpaceCreateDeviceGray();
        if (!m->txb_gray_space) return false;
    }
    uint32_t nw = m->txb_raster_w > gw ? m->txb_raster_w : gw;
    uint32_t nh = m->txb_raster_h > gh ? m->txb_raster_h : gh;
    if (nw == 0 || nh == 0) return false;
    uint8_t *buf = malloc((size_t)nw * (size_t)nh);
    if (!buf) return false;
    CGContextRef ctx = CGBitmapContextCreate(buf, (size_t)nw, (size_t)nh, 8, (size_t)nw, m->txb_gray_space, (CGBitmapInfo)kCGImageAlphaNone);
    if (!ctx) { free(buf); return false; }
    if (m->txb_raster_ctx) CGContextRelease(m->txb_raster_ctx);
    free(m->txb_raster_buf);
    m->txb_raster_ctx = ctx;
    m->txb_raster_buf = buf;
    m->txb_raster_w = nw;
    m->txb_raster_h = nh;
#ifdef UI_METAL_TEST
    m->txb_raster_grows++;
#endif
    return true;
}

static const AtlasEntry *atlas_lookup_or_raster(
    UiMetal *m, CTFontRef font, uint32_t font_id, CGGlyph glyph, uint8_t subbin, bool invert_color
) {
    if (!m->atlas_tex) return NULL;
    if (font_id == 0u) return glyph_fallback(m);
    // Exact collision-free 51-bit key: dark-ink color-glyph bit (1) | font_id (32) | CGGlyph (16) | subpixel bin (2).
    uint64_t key = ((uint64_t)(invert_color ? 1u : 0u) << 50)
                 | ((uint64_t)font_id << 18)
                 | ((uint64_t)glyph << 2)
                 | (uint64_t)(subbin & 3u);
    uint64_t h = key;
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9uLL;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebuLL;
    h ^= h >> 31;
    uint32_t mask = GLYPH_HASH_SIZE - 1;
    uint32_t idx = (uint32_t)(h & mask);
    for (uint32_t probe = 0; probe < 64; probe++) {
        uint32_t slot = (idx + probe) & mask;
        if (!m->glyph_map[slot].used) {
            idx = slot;
            goto miss;
        }
        if (m->glyph_map[slot].key == key) return &m->glyph_map[slot];
    }
    // Never reset on pressure: a working set larger than the cache would thrash every frame.
    return glyph_fallback(m);

miss:;
    CGRect bb = CTFontGetBoundingRectsForGlyphs(font, kCTFontOrientationHorizontal, &glyph, NULL, 1);
    float sc = m->scale;
    float sub_off = (float)(subbin & 3u) * 0.25f;
    // Check before float-to-int conversion, including pathological font metrics.
    if (!isfinite(bb.origin.x) || !isfinite(bb.origin.y) ||
        !isfinite(bb.size.width) || !isfinite(bb.size.height) ||
        fabs(bb.origin.x * sc) > INT16_MAX || fabs(bb.origin.y * sc) > INT16_MAX ||
        bb.size.width * sc > GLYPH_MAX_PX - 3 || bb.size.height * sc > GLYPH_MAX_PX - 3) goto fallback;
    int px0 = (int)floorf((float)bb.origin.x * sc + sub_off) - 1;
    int py0 = (int)floorf((float)bb.origin.y * sc) - 1;
    int px1 = (int)ceilf((float)(bb.origin.x + bb.size.width) * sc + sub_off) + 1;
    int py1 = (int)ceilf((float)(bb.origin.y + bb.size.height) * sc) + 1;
    if (px0 < INT16_MIN || px0 > INT16_MAX || py1 < -INT16_MAX || py1 > INT16_MAX) goto fallback;
    int gw = px1 - px0;
    int gh = py1 - py0;
    if (gw <= 0 || gh <= 0 || bb.size.width <= 0.0 || bb.size.height <= 0.0) {
        m->glyph_map[idx] = (AtlasEntry){ .key = key, .used = true };
        return &m->glyph_map[idx];
    }
    if (gw > GLYPH_MAX_PX || gh > GLYPH_MAX_PX) goto fallback;

    bool dedicated = gw > 124 || gh > 124;
    uint16_t ax = 0, ay = 0, texture = 0;
    uint16_t next_sx = m->shelf_x, next_sy = m->shelf_y, next_sh = m->shelf_h;
    if (!dedicated) {
        // Compute candidate shelf position; commit only after rasterization & staging succeed.
        // Overflow spills to the bounded dedicated cache instead of wiping live glyphs mid-frame.
        uint32_t x = m->shelf_x, y = m->shelf_y, sh = m->shelf_h;
        if (x + (uint32_t)gw + 1 >= ATLAS_SIZE) { x = 1; y += sh + 1; sh = 0; }
        if (y + (uint32_t)gh + 1 >= ATLAS_SIZE) dedicated = true;
        else {
            ax = (uint16_t)x; ay = (uint16_t)y;
            next_sx = (uint16_t)(x + (uint32_t)gw + 1);
            next_sy = (uint16_t)y;
            next_sh = (uint16_t)MAX(sh, (uint32_t)gh);
        }
    }
    size_t bytes = (size_t)gw * (size_t)gh;
    uint8_t *raster = m->raster_buf;
    if (dedicated) {
        if (m->large_glyph_count == LARGE_GLYPH_CAP ||
            bytes > LARGE_GLYPH_BYTES - m->large_glyph_bytes) goto fallback;
        if (!m->large_raster_buf) m->large_raster_buf = malloc(GLYPH_MAX_PX * GLYPH_MAX_PX);
        if (!m->large_raster_buf) goto fallback;
        raster = m->large_raster_buf;
    }
    if (!txb_ensure_raster_scratch(m, (uint32_t)gw, (uint32_t)gh)) goto fallback;
    CGContextRef ctx = m->txb_raster_ctx;
    uint8_t *scratch = (uint8_t *)CGBitmapContextGetData(ctx);
    size_t scratch_stride = CGBitmapContextGetBytesPerRow(ctx);
    if (!scratch || scratch_stride < (size_t)gw) goto fallback;
    uint8_t bg = invert_color ? 0xFFu : 0x00u;
    for (int y = 0; y < gh; y++) memset(scratch + (size_t)y * scratch_stride, bg, (size_t)gw);
    CGContextSaveGState(ctx);
    CGContextSetAllowsAntialiasing(ctx, true);
    CGContextSetShouldAntialias(ctx, true);
    CGContextSetAllowsFontSmoothing(ctx, false);
    // The atlas keys 4 explicit quarter-pixel bins (sub_off); disable CoreGraphics' own subpixel
    // quantization so it does not collapse distinct bins at 2x and fractional Retina scales.
    CGContextSetAllowsFontSubpixelPositioning(ctx, true);
    CGContextSetShouldSubpixelPositionFonts(ctx, true);
    CGContextSetAllowsFontSubpixelQuantization(ctx, false);
    CGContextSetShouldSubpixelQuantizeFonts(ctx, false);
    CGContextSetGrayFillColor(ctx, 1.0, 1.0);
    // The persistent bitmap can be taller than this glyph. Translate the glyph into its top
    // gh rows so packed rows match the old per-glyph context bit-for-bit.
    CGContextTranslateCTM(ctx, 0.0, (CGFloat)(m->txb_raster_h - (uint32_t)gh));
    CGContextScaleCTM(ctx, sc, sc);
    CGPoint pos = CGPointMake((-(double)px0 + (double)sub_off) / sc, (-(double)py0) / sc);
    CTFontDrawGlyphs(font, &glyph, &pos, 1, ctx);
    CGContextRestoreGState(ctx);
    if (invert_color) {
        // Color glyphs ignore the fill color; compositing over white gives 1 - A*(1 - L), so
        // inverting yields A*(1 - L) for dark-ink coverage while keeping A == 0 transparent.
        for (int y = 0; y < gh; y++) {
            const uint8_t *src = scratch + (size_t)y * scratch_stride;
            uint8_t *dst = raster + (size_t)y * (size_t)gw;
            for (int x = 0; x < gw; x++) dst[x] = (uint8_t)(255u - src[x]);
        }
    } else {
        for (int y = 0; y < gh; y++) memcpy(raster + (size_t)y * (size_t)gw, scratch + (size_t)y * scratch_stride, (size_t)gw);
    }

    if (dedicated) {
        // Freshly allocated texture has never been sampled by any in-flight command buffer.
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:(NSUInteger)gw height:(NSUInteger)gh mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = cpu_tex_storage_mode(m->device);
        id<MTLTexture> tex = [m->device newTextureWithDescriptor:td];
        if (!tex) goto fallback;
        [tex replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)gw, (NSUInteger)gh) mipmapLevel:0 withBytes:raster bytesPerRow:(NSUInteger)gw];
        m->large_glyph_tex[m->large_glyph_count++] = tex;
        m->large_glyph_bytes += bytes;
        texture = (uint16_t)m->large_glyph_count;
    } else {
        // Stage into this frame's GPU-idle ring buffer and blit before the render pass so we
        // never CPU-write atlas_tex tiles while earlier command buffers are still sampling them.
        uint32_t stage_off = 0u;
        if (!glyph_stage_reserve(m, (uint16_t)gw, (uint16_t)gh, &stage_off)) goto fallback;
        memcpy(m->glyph_stage_dst + stage_off, raster, bytes);
        m->glyph_blits[m->glyph_blit_n++] = (GlyphBlit){
            .x = ax, .y = ay, .w = (uint16_t)gw, .h = (uint16_t)gh, .off = stage_off,
        };
        m->glyph_stage_used = stage_off + (uint32_t)bytes;
        m->shelf_x = next_sx;
        m->shelf_y = next_sy;
        m->shelf_h = next_sh;
    }
#ifdef UI_METAL_TEST
    m->glyph_uploads++;
#endif

    // CoreGraphics bitmap origin is bottom-left; top-left Y offset from baseline in screen-down px is -py1.
    m->glyph_map[idx] = (AtlasEntry){
        .key = key,
        .ax = ax, .ay = ay, .w = (uint16_t)gw, .h = (uint16_t)gh,
        .bx = (int16_t)px0, .by = (int16_t)(-py1),
        .used = true, .texture = texture,
    };
    return &m->glyph_map[idx];

fallback:
    m->glyph_map[idx] = *glyph_fallback(m);
    m->glyph_map[idx].key = key;
    return &m->glyph_map[idx];
}

static bool glyph_run_uses_dark_ink(uint32_t clip_ix, const _Float16 col[4]) {
    uint32_t pol = clip_ix >> 30;
    if (pol == 1u) return true;
    if (pol == 2u) return false;
    float a = (float)col[3];
    if (!(a > 1e-6f)) return false;
    float lum = (0.2126f * (float)col[0] + 0.7152f * (float)col[1] + 0.0722f * (float)col[2]) / a;
    return lum < 0.214f; // linear midpoint (~0.5 sRGB), matching txb_text_coverage
}

static bool emit_ct_line_glyphs(
    UiMetal *m,
    CTLineRef line,
    uint16_t size_milli,
    uint8_t face,
    float origin_x_pt,
    float baseline_y_pt,
    const float shift_px[2],
    float loose,
    const _Float16 col[4],
    uint32_t clip_ix,
    InstanceBuffer *out_glyphs,
    uint32_t *out_count
) {
    CFArrayRef runs = CTLineGetGlyphRuns(line);
    CFIndex nruns = runs ? CFArrayGetCount(runs) : 0;
    float sc = m->scale;
    float inv_atlas = 1.0f / (float)ATLAS_SIZE;
    float inv_height = 1.0f / (float)m->atlas_tex.height;
    bool dark_ink = glyph_run_uses_dark_ink(clip_ix, col);

    for (CFIndex r = 0; r < nruns; r++) {
        CTRunRef run = (CTRunRef)CFArrayGetValueAtIndex(runs, r);
        CFIndex gn = CTRunGetGlyphCount(run);
        if (gn <= 0) continue;
        CTFontRef rf = (CTFontRef)CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
        CTFontRef owned_rf = NULL;
        if (!rf) {
            owned_rf = copy_font(m, size_milli, face);
            rf = owned_rf;
        }
        // No run font and no fallback face: nothing can be measured or rasterized for this run.
        if (!rf) continue;
        uint32_t font_id = font_id_for_ctfont(m, rf);
        bool single_bin = CTFontGetSize(rf) * sc > GLYPH_SINGLE_BIN_PX;
        bool invert_color = dark_ink && (CTFontGetSymbolicTraits(rf) & kCTFontTraitColorGlyphs) != 0;

        // Long runs use the same fixed scratch as short labels. Count actual
        // rasterized glyphs, not UTF-8 bytes, when growing the destination.
        enum { BATCH = 256 };
        CGGlyph gbuf[BATCH];
        CGPoint pbuf[BATCH];
        for (CFIndex i = 0; i < gn; i++) {
            CFIndex j = i % BATCH;
            if (j == 0) {
                CFRange range = CFRangeMake(i, MIN(gn - i, BATCH));
                CTRunGetGlyphs(run, range, gbuf);
                CTRunGetPositions(run, range, pbuf);
            }
            float gx_px = (origin_x_pt + (float)pbuf[j].x) * sc;
            float gy_px = (baseline_y_pt - (float)pbuf[j].y) * sc;
            if (!isfinite(gx_px) || !isfinite(gy_px)) continue;
            float floor_x;
            uint8_t subbin;
            if (single_bin) {
                floor_x = roundf(gx_px); // Integer placement matches the unshifted raster.
                subbin = 0u;
            } else {
                // Round the [0, 1] fractional offset to the nearest quarter pixel (ties toward +inf
                // for translation invariance) without multiplying huge finite gx_px by 4.
                floor_x = floorf(gx_px);
                uint32_t q = (uint32_t)floorf((gx_px - floor_x) * 4.0f + 0.5f);
                if (q >= 4u) {
                    floor_x += 1.0f;
                    q = 0u;
                }
                subbin = (uint8_t)q;
            }
            const AtlasEntry *e = atlas_lookup_or_raster(m, rf, font_id, gbuf[j], subbin, invert_color);
            if (!e || e->w == 0 || e->h == 0) continue;

            // At rest a glyph is the raster of its quarter-pixel bin on a whole pixel, and its
            // baseline is on a whole pixel: that rounding is what keeps resting text sharp.
            float snap_y = roundf(gy_px);
            if (*out_count == out_glyphs->capacity && !grow_glyphs(m, out_glyphs)) {
                if (owned_rf) CFRelease(owned_rf);
                return false;
            }
            glyph_textures(out_glyphs)[*out_count] = e->texture;
            GlyphInst *gi = &((GlyphInst *)out_glyphs->items)[(*out_count)++];
            gi->pos[0] = floor_x + (float)e->bx;
            gi->pos[1] = snap_y + (float)e->by;
            if (shift_px[0] != 0.0f || shift_px[1] != 0.0f || loose != 0.0f) {
                // A run in motion (TextRun.shift) is that same raster moved by the shift, between
                // pixels (glyph_fs), plus the share of the rest's rounding it has let go of
                // (TextRun.loose). Holding all of it, the run arrives exactly on its rest as the
                // shift reaches zero; letting all of it go, it is exactly at rect plus shift.
                gi->pos[0] += shift_px[0] + loose * (gx_px - floor_x - 0.25f * (float)subbin);
                gi->pos[1] += shift_px[1] + loose * (gy_px - snap_y);
            }
            gi->size[0] = (_Float16)e->w;
            gi->size[1] = (_Float16)e->h;
            gi->uv_pos[0] = (_Float16)((float)e->ax * inv_atlas);
            gi->uv_pos[1] = (_Float16)((float)e->ay * inv_height);
            gi->uv_size[0] = (_Float16)((float)e->w * inv_atlas);
            gi->uv_size[1] = (_Float16)((float)e->h * inv_height);
            if (e->texture) {
                gi->uv_pos[0] = 0; gi->uv_pos[1] = 0;
                gi->uv_size[0] = 1; gi->uv_size[1] = 1;
            }
            memcpy(&gi->color, col, sizeof(gi->color));
            gi->clip_ix = clip_ix;
        }
        if (owned_rf) CFRelease(owned_rf);
    }
    return true;
}

// Return an owned, full-width line and, when it is cacheable, the slot that keeps it. Layout and
// truncation stay separate: two views with different widths share this line, never its ellipsis.
static CTLineRef copy_label(UiMetal *m, CTFontRef font, const TextRun *run,
                            const uint8_t *text, double *width, Label **out_slot) {
    uint32_t len = run->byte_len;
    uint64_t h = 0;
    Label *slot = NULL;
    *out_slot = NULL;
    if (len <= LABEL_MAX_BYTES) {
        h = text_hash(text, len, run->size_milli, run->face);
        Label *set = m->labels[(h ^ (h >> 32)) & (LABEL_SETS - 1)];
        slot = set;
        for (uint32_t i = 0; i < LABEL_WAYS; i++) {
            Label *item = &set[i];
            if (!item->line) { slot = item; break; }
            if (item->hash == h && item->face == run->face && item->size == run->size_milli &&
                item->len == len && memcmp(item->bytes, text, len) == 0) {
                item->used = ++m->label_clock;
                *width = item->width;
                *out_slot = item;
                return (CTLineRef)CFRetain(item->line);
            }
            if (item->used < slot->used) slot = item;
        }
        // Own the key before touching CoreText: an allocation failure just skips the cache.
        if (slot->cap < len) {
            uint32_t cap = len < 32u ? 32u : len;
            uint8_t *grown = (uint8_t *)realloc(slot->bytes, cap);
            if (grown) { slot->bytes = grown; slot->cap = cap; } else { slot = NULL; }
        }
    }

    // The caller lends its text only until present returns. A cached CTLine
    // may keep its attributed string, so it needs a copy even on ASCII input.
    CFStringRef str = slot
        ? CFStringCreateWithBytes(NULL, text, len, kCFStringEncodingUTF8, false)
        : CFStringCreateWithBytesNoCopy(NULL, text, len, kCFStringEncodingUTF8, false, kCFAllocatorNull);
    if (!str) return NULL;
    const void *keys[] = { kCTFontAttributeName };
    const void *vals[] = { font };
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef astr = attrs ? CFAttributedStringCreate(NULL, str, attrs) : NULL;
    CTLineRef line = astr ? CTLineCreateWithAttributedString(astr) : NULL;
#ifdef UI_METAL_TEST
    if (line) m->label_builds++;
#endif
    if (astr) CFRelease(astr);
    if (attrs) CFRelease(attrs);
    CFRelease(str);
    if (!line) return NULL;
    *width = CTLineGetTypographicBounds(line, NULL, NULL, NULL);
    if (slot) {
        if (slot->line) CFRelease(slot->line);
        if (slot->trunc) CFRelease(slot->trunc);
        slot->line = (CTLineRef)CFRetain(line);
        slot->trunc = NULL;
        slot->trunc_w = 0.0f;
        slot->trunc_width = 0.0;
        slot->width = *width;
        slot->hash = h;
        slot->used = ++m->label_clock;
        slot->size = run->size_milli;
        slot->face = run->face;
        slot->len = len;
        memcpy(slot->bytes, text, len);
        *out_slot = slot;
    }
    return line;
}

// `line` cut with a trailing "…" to `max_w` points: an owned line, or NULL to draw it whole. A
// cached slot keeps the cut for its last width, so a static label never re-truncates.
static CTLineRef copy_truncated(UiMetal *m, Label *slot, CTLineRef line, CTFontRef font,
                                float max_w, double *width) {
    if (slot && slot->trunc && slot->trunc_w == max_w) {
        *width = slot->trunc_width;
        return (CTLineRef)CFRetain(slot->trunc);
    }
    CFStringRef ell_s = CFStringCreateWithCString(NULL, "\xE2\x80\xA6", kCFStringEncodingUTF8);
    const void *ek[1] = { kCTFontAttributeName };
    const void *ev[1] = { font };
    CFDictionaryRef ea = ell_s ? CFDictionaryCreate(NULL, ek, ev, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
    CFAttributedStringRef eas = ea ? CFAttributedStringCreate(NULL, ell_s, ea) : NULL;
    CTLineRef tok = eas ? CTLineCreateWithAttributedString(eas) : NULL;
    CTLineRef trunc = tok ? CTLineCreateTruncatedLine(line, max_w, kCTLineTruncationEnd, tok) : NULL;
    if (tok) CFRelease(tok);
    if (eas) CFRelease(eas);
    if (ea) CFRelease(ea);
    if (ell_s) CFRelease(ell_s);
    if (!trunc) return NULL;
#ifdef UI_METAL_TEST
    m->label_trunc_builds++;
#else
    (void)m;
#endif
    *width = CTLineGetTypographicBounds(trunc, NULL, NULL, NULL);
    if (slot) {
        if (slot->trunc) CFRelease(slot->trunc);
        slot->trunc = (CTLineRef)CFRetain(trunc);
        slot->trunc_w = max_w;
        slot->trunc_width = *width;
    }
    return trunc;
}

// Matches glyph_fs's exact reel-blur gate: drum bit set (slot < 16384) and non-zero sigma.
static inline bool glyph_needs_reel_blur(uint32_t clip_ix) {
    return (clip_ix & 0xC000u) == 0x4000u && ((clip_ix >> 16) & 0x3FFFu) != 0u;
}

static bool shape_runs_to_glyphs(
    UiMetal *m,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool want_overlay,
    InstanceBuffer *out_glyphs, uint32_t *out_glyph_count, bool *out_reel_blur,
    ClipRect *out_clips, uint32_t *out_clip_count, uint32_t fb_cn
) {
    for (uint32_t i = 0; i < run_count; i++) {
        const TextRun *tr = &runs[i];
        bool is_ov = (tr->align & 0x80u) != 0;
        if (is_ov != want_overlay) continue;
        // size_milli == 0 encodes a non-positive/NaN/Inf point size: draw zero pixels.
        if (tr->size_milli == 0u) continue;
        if (!text_bytes || tr->byte_len == 0 || (uint64_t)tr->byte_off + (uint64_t)tr->byte_len > text_len) continue;
        if (!isfinite(tr->rect[0]) || !isfinite(tr->rect[1]) || !isfinite(tr->rect[2]) || !isfinite(tr->rect[3])) continue;
        if (!(tr->rect[2] > 1.0f) || !(tr->rect[3] > 1.0f) || tr->rgba[3] == 0) continue;

        // A run in motion is drawn TextRun.shift points from its rect, and its rect clips it there.
        float shift_x = isfinite(tr->shift[0]) ? tr->shift[0] : 0.0f;
        float shift_y = isfinite(tr->shift[1]) ? tr->shift[1] : 0.0f;
        float shift_px[2] = { shift_x * m->scale, shift_y * m->scale };
        float loose = isfinite(tr->loose) ? fminf(fmaxf(tr->loose, 0.0f), 1.0f) : 0.0f;

        bool clip_indexed = (tr->align & UI_RUN_CLIP_INDEX) != 0u;
        ClipRect ref_clip = { { 0.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f, 0.0f } };
        float rclip[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        bool has_clip = false;
        if (clip_indexed) {
            uint32_t ref_ix = 0u;
            memcpy(&ref_ix, &tr->clip, sizeof(ref_ix));
            if (!out_clips || ref_ix >= fb_cn || ref_ix >= MAX_CLIPS) continue;
            ref_clip = out_clips[ref_ix];
            if (!isfinite(ref_clip.rect[0]) || !isfinite(ref_clip.rect[1]) ||
                !isfinite(ref_clip.rect[2]) || !isfinite(ref_clip.rect[3])) continue;
            rclip[0] = ref_clip.rect[0]; rclip[1] = ref_clip.rect[1];
            rclip[2] = ref_clip.rect[2]; rclip[3] = ref_clip.rect[3];
            has_clip = (rclip[0] != 0.0f || rclip[1] != 0.0f || rclip[2] != 0.0f || rclip[3] != 0.0f);
        } else if (tr->clip[0] != 0.0f || tr->clip[1] != 0.0f || tr->clip[2] != 0.0f || tr->clip[3] != 0.0f) {
            if (!isfinite(tr->clip[0]) || !isfinite(tr->clip[1]) ||
                !isfinite(tr->clip[2]) || !isfinite(tr->clip[3])) continue;
            rclip[0] = tr->clip[0]; rclip[1] = tr->clip[1];
            rclip[2] = tr->clip[2]; rclip[3] = tr->clip[3];
            has_clip = true;
        }
        bool self_clipped_scroll = shift_x < 0.0f && has_clip && rclip[2] > 0.0f && rclip[3] > 0.0f &&
            rclip[0] >= tr->rect[0] - 0.5f &&
            (rclip[0] + rclip[2]) <= (tr->rect[0] + tr->rect[2] + 0.5f);
        float reach_w = self_clipped_scroll ? (tr->rect[2] - shift_x) : tr->rect[2];
        float cx = tr->rect[0] + shift_x, cy = tr->rect[1] + shift_y, cw = reach_w, ch = tr->rect[3];
        if (face_is_italic(tr->face)) {
            // Slanted ink overhangs the advance (New York italic f: 0.09 em left, 0.18 em right), so
            // an italic run's clip grows by a quarter em on each side; the view clip still bounds it.
            float pad = (float)tr->size_milli / 16.0f * 0.25f;
            cx -= pad;
            cw += pad * 2.0f;
        }
        if (has_clip) {
            float x0 = fmaxf(cx, rclip[0]);
            float y0 = fmaxf(cy, rclip[1]);
            float x1 = fminf(cx + cw, rclip[0] + rclip[2]);
            float y1 = fminf(cy + ch, rclip[1] + rclip[3]);
            cx = x0; cy = y0; cw = fmaxf(0.0f, x1 - x0); ch = fmaxf(0.0f, y1 - y0);
        }
        if (!isfinite(cx) || !isfinite(cy) || !(cw > 0.5f) || !(ch > 0.5f)) continue;
        // Every text run requires a clip slot; fail closed (drop) when the clip table is full.
        if (!out_clips || !out_clip_count || *out_clip_count >= MAX_CLIPS) continue;
        uint32_t clip_ix = (*out_clip_count)++;
        float out_y = cy, out_h = ch;
        uint32_t feather_bits = 0u;
        // The soft edge stays on the stationary mask, not on the
        // translating face. Keep ordinary clip indices byte-identical.
        // Storage reels opt in with bit 2 of align. The host's 16K clip
        // limit leaves bit 14 of the glyph index free; polarity stays intact.
        if ((tr->align & 4u) && (!clip_indexed || ref_clip.radii[3] == -1.0f) && has_clip && isfinite(tr->fade_y)) {
            const float sigma = fminf(fmaxf(0.0f, tr->fade_y * m->scale), 5.0f);
            feather_bits = 0x4000u | ((uint32_t)lrintf(sigma * 256.0f) << 16);
            out_y = rclip[1];
            out_h = rclip[3];
        } else if (isfinite(tr->fade_y) && tr->fade_y > 0.0f && has_clip && rclip[2] > 0.0f && rclip[3] > 0.0f) {
            uint32_t feather = (uint32_t)lrintf(fminf(255.0f, tr->fade_y) * 64.0f) & 0x3FFFu;
            feather_bits = feather << 16;
            out_y = rclip[1];
            out_h = rclip[3];
        }
        if (clip_indexed && has_clip && ref_clip.radii[3] == -1.0f) {
            // Intersect the ink, keeping the page mask in its original coordinates.
            out_clips[clip_ix] = (ClipRect){ .rect = { cx, out_y, cw, out_h }, .radii = ref_clip.radii };
        } else if (clip_indexed && has_clip) {
            out_clips[clip_ix] = ui_clip_intersect_aabb(ref_clip, cx, out_y, cw, out_h);
        } else {
            out_clips[clip_ix] = (ClipRect){
                .rect = { cx, out_y, cw, out_h },
                .radii = { 0.0f, 0.0f, 0.0f, 0.0f },
            };
        }
        uint32_t pol = (tr->align & UI_RUN_ON_LIGHT) ? 1u : ((tr->align & UI_RUN_ON_DARK) ? 2u : 0u);
        clip_ix |= feather_bits | (pol << 30);

        float a = (float)tr->rgba[3] / 255.0f;
        _Float16 col[4] = {
            (_Float16)(srgb_to_lin(tr->rgba[0]) * a),
            (_Float16)(srgb_to_lin(tr->rgba[1]) * a),
            (_Float16)(srgb_to_lin(tr->rgba[2]) * a),
            (_Float16)a,
        };

        CTFontRef font = copy_font(m, tr->size_milli, tr->face);
        if (!font) continue;
        float size_pt = (float)tr->size_milli / 16.0f;
        uint32_t glyph_start = *out_glyph_count;
        bool ok = true;
        if (tr->rect[3] > size_pt * 2.2f) {
            const uint8_t *run_text = text_bytes + tr->byte_off;
            uint32_t run_len = tr->byte_len;
            double w_milli_d = round((double)tr->rect[2] * 1000.0);
            double h_milli_d = round((double)tr->rect[3] * 1000.0);
            uint64_t width_milli = w_milli_d > 1e13 ? 10000000000000ull : (uint64_t)w_milli_d;
            uint64_t height_milli = h_milli_d > 1e13 ? 10000000000000ull : (uint64_t)h_milli_d;
            CTFrameRef frame = txb_frame_cache_lookup(m, run_text, run_len, tr->size_milli, tr->face, width_milli, height_milli);
            if (!frame) {
                // The caller lends its text only until present returns. A cached CTFrame
                // keeps its attributed string, so it needs an owning copy even on ASCII input.
                CFStringRef str = CFStringCreateWithBytes(NULL, run_text, run_len,
                                                          kCFStringEncodingUTF8, false);
                if (!str) { CFRelease(font); continue; }
                // Match Blood layout's line box: ascent + descent + leading (1.0x metric
                // height) with no paragraph spacing. CoreText's natural line height rounds up,
                // which would drop trailing lines from an N-line box.
                CGFloat line_h = CTFontGetAscent(font) + CTFontGetDescent(font) + CTFontGetLeading(font);
                if (!(line_h > 0.0) || !isfinite(line_h)) line_h = (CGFloat)tr->size_milli / 16.0;
                CGFloat line_mult = 1.0;
                CGFloat para_space = 0.0;
                CTParagraphStyleSetting psettings[4] = {
                    { kCTParagraphStyleSpecifierLineHeightMultiple, sizeof(CGFloat), &line_mult },
                    { kCTParagraphStyleSpecifierParagraphSpacing, sizeof(CGFloat), &para_space },
                    { kCTParagraphStyleSpecifierMinimumLineHeight, sizeof(CGFloat), &line_h },
                    { kCTParagraphStyleSpecifierMaximumLineHeight, sizeof(CGFloat), &line_h },
                };
                CTParagraphStyleRef pstyle = CTParagraphStyleCreate(psettings, 4);
                const void *mkeys[2] = { kCTFontAttributeName, kCTParagraphStyleAttributeName };
                const void *mvals[2] = { font, pstyle };
                CFDictionaryRef attrs = pstyle ? CFDictionaryCreate(NULL, mkeys, mvals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
                CFAttributedStringRef astr = attrs ? CFAttributedStringCreate(NULL, str, attrs) : NULL;
                if (attrs) CFRelease(attrs);
                if (pstyle) CFRelease(pstyle);
                CFRelease(str);
                if (!astr) { CFRelease(font); continue; }
                CTFramesetterRef fs = CTFramesetterCreateWithAttributedString(astr);
#ifdef UI_METAL_TEST
                if (fs) m->txb_frame_builds++;
#endif
                CGMutablePathRef path = fs ? CGPathCreateMutable() : NULL;
                if (path) CGPathAddRect(path, NULL, CGRectMake(0, 0, tr->rect[2], tr->rect[3]));
                frame = (fs && path) ? CTFramesetterCreateFrame(fs, CFRangeMake(0, 0), path, NULL) : NULL;
                if (frame) txb_frame_cache_store(m, run_text, run_len, tr->size_milli, tr->face, width_milli, height_milli, frame);
                if (path) CGPathRelease(path);
                if (fs) CFRelease(fs);
                CFRelease(astr);
            }
            if (frame) {
                CFArrayRef lines = CTFrameGetLines(frame);
                CFIndex nlines = lines ? CFArrayGetCount(lines) : 0;
                // Every line the frame holds draws: origins come in 64-line chunks of stack
                // scratch, so a long paragraph is never cut at an arbitrary line count.
                CGPoint origins[64];
                uint8_t al = tr->align & 0x03u;
                for (CFIndex first = 0; ok && first < nlines; first += 64) {
                    CFIndex chunk = nlines - first < 64 ? nlines - first : 64;
                    CTFrameGetLineOrigins(frame, CFRangeMake(first, chunk), origins);
                    for (CFIndex li = 0; li < chunk; li++) {
                        CTLineRef ln = (CTLineRef)CFArrayGetValueAtIndex(lines, first + li);
                        float bx = tr->rect[0] + (float)origins[li].x;
                        if (al == 1u || al == 2u) {
                            bx += (float)CTLineGetPenOffsetForFlush(ln, al == 1u ? 0.5 : 1.0, (double)tr->rect[2]);
                        }
                        float by = tr->rect[1] + tr->rect[3] - (float)origins[li].y;
                        ok = emit_ct_line_glyphs(m, ln, tr->size_milli, tr->face, bx, by, shift_px, loose, col, clip_ix, out_glyphs, out_glyph_count);
                        if (!ok) break;
                    }
                }
                CFRelease(frame);
            }
        } else {
            double tw = 0;
            Label *slot = NULL;
            CTLineRef line = copy_label(m, font, tr, text_bytes + tr->byte_off, &tw, &slot);
            if (line) {
                CTLineRef draw_line = line;
                if (!self_clipped_scroll && tw > tr->rect[2] + 1.0 && tr->rect[2] > 20.0) {
                    double cut_w = tw;
                    CTLineRef trunc = copy_truncated(m, slot, line, font, tr->rect[2], &cut_w);
                    if (trunc) { draw_line = trunc; tw = cut_w; }
                }
                float ox = tr->rect[0];
                uint8_t al = tr->align & 0x03u;
                if (al == 1 && tw < tr->rect[2]) ox += (float)(tr->rect[2] - tw) * 0.5f;
                else if (al == 2 && tw < tr->rect[2]) ox += (float)(tr->rect[2] - tw);
                // A stable baseline for the whole line (including highlights and
                // completions). Center capitals across each line.
                float cap = (float)CTFontGetCapHeight(font);
                if (!(cap > 0)) cap = (float)(CTFontGetAscent(font) - CTFontGetDescent(font));
                float by = tr->rect[1] + (tr->rect[3] + cap) * 0.5f;
                if (loose <= 0.0f) by = roundf(by * m->scale) / m->scale;
                ok = emit_ct_line_glyphs(m, draw_line, tr->size_milli, tr->face, ox, by, shift_px, loose, col, clip_ix, out_glyphs, out_glyph_count);
                if (draw_line != line) CFRelease(draw_line);
                CFRelease(line);
            }
        }
        CFRelease(font);
        if (!ok) return false;
        if (out_reel_blur && *out_glyph_count > glyph_start && glyph_needs_reel_blur(clip_ix)) {
            *out_reel_blur = true;
        }
    }
    return true;
}

static uint64_t fnv1a_icon_key(uint8_t kind, uint8_t weight, uint16_t size_milli, uint16_t pw, uint16_t ph, const uint8_t *bytes, uint32_t len) {
    uint64_t h = 14695981039346656037uLL;
    h = (h ^ kind) * 1099511628211uLL;
    h = (h ^ weight) * 1099511628211uLL;
    h = (h ^ size_milli) * 1099511628211uLL;
    h = (h ^ pw) * 1099511628211uLL;
    h = (h ^ ph) * 1099511628211uLL;
    for (uint32_t i = 0; i < len; i++) {
        h = (h ^ bytes[i]) * 1099511628211uLL;
    }
    return h == 0 ? 1uLL : h;
}

// Align icon shelf origins to even texels with a 4 px zeroed gutter: _Float16 has 10 mantissa
// bits, so 2k / 2048 = k / 1024 is bit-exact across 0..2048 whereas odd texels >= 1024 round +/-1 px.
static bool icon_shelf_alloc(UiMetal *m, uint16_t w, uint16_t h, uint16_t *out_x, uint16_t *out_y) {
    uint16_t sx = (uint16_t)((m->icon_shelf_x + 1u) & ~1u);
    uint16_t sy = (uint16_t)((m->icon_shelf_y + 1u) & ~1u);
    uint16_t sh = m->icon_shelf_h;
    if ((uint32_t)sx + (uint32_t)w + 4u > ICON_ATLAS_SIZE) {
        sx = 2;
        sy = (uint16_t)(((uint32_t)sy + (uint32_t)sh + 4u + 1u) & ~1u);
        sh = 0;
    }
    if ((uint32_t)sy + (uint32_t)h + 4u > ICON_ATLAS_SIZE) return false;
    *out_x = sx;
    *out_y = sy;
    m->icon_shelf_x = (uint16_t)(((uint32_t)sx + (uint32_t)w + 4u + 1u) & ~1u);
    m->icon_shelf_y = sy;
    m->icon_shelf_h = h > sh ? h : sh;
    return true;
}

_Static_assert(sizeof(((UiMetal *)0)->icon_raster_buf) >= ICON_ATLAS_SIZE * 4u &&
               sizeof(((UiMetal *)0)->icon_raster_buf) >= ATLAS_SIZE,
               "icon_raster_buf must hold at least one full atlas row");

static void clear_icon_atlas_from(UiMetal *m, id<MTLTexture> tex, uint32_t start_row) {
    if (!tex) return;
    const uint32_t row_bytes = ICON_ATLAS_SIZE * 4u;
    const uint32_t chunk_rows = (uint32_t)(sizeof(m->icon_raster_buf) / row_bytes);
    memset(m->icon_raster_buf, 0, (size_t)chunk_rows * row_bytes);
    uint32_t height = (uint32_t)tex.height;
    for (uint32_t row = start_row; row < height; row += chunk_rows) {
        uint32_t rows = MIN(chunk_rows, height - row);
        [tex replaceRegion:MTLRegionMake2D(0, row, ICON_ATLAS_SIZE, rows)
               mipmapLevel:0
                 withBytes:m->icon_raster_buf
               bytesPerRow:row_bytes];
    }
}

static void clear_icon_atlas(UiMetal *m) {
    clear_icon_atlas_from(m, m->icon_atlas_tex, 0u);
}

// Copies existing rows between two MTLStorageModeShared atlases in bounded 64 KiB
// row bands using the existing raster scratch buffer (no full-atlas copy buffer).
// Caller must hold all RING_COUNT in-flight permits so the GPU is idle.
static void copy_shared_atlas_rows(UiMetal *m, id<MTLTexture> src, id<MTLTexture> dst) {
    NSUInteger bpp = src.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB ? 4u : 1u;
    NSUInteger row_bytes = src.width * bpp;
    NSUInteger chunk_rows = sizeof(m->icon_raster_buf) / row_bytes;
    for (NSUInteger row = 0; row < src.height; row += chunk_rows) {
        NSUInteger rows = MIN(chunk_rows, src.height - row);
        MTLRegion region = MTLRegionMake2D(0, row, src.width, rows);
        [src getBytes:m->icon_raster_buf bytesPerRow:row_bytes fromRegion:region mipmapLevel:0];
        [dst replaceRegion:region mipmapLevel:0 withBytes:m->icon_raster_buf bytesPerRow:row_bytes];
    }
}

// Shelves keep their full width and stable pixel coordinates. Once shaping
// finishes, grow to fit all new rows before the tile uploads: via `blit` when
// non-nil (earlier frames retain the old texture through their own command
// buffers), or directly on the CPU in bounded row bands when `blit` is nil and
// the caller holds all RING_COUNT permits for a shared atlas.
static bool fit_atlas(UiMetal *m, id<MTLBlitCommandEncoder> blit, id<MTLTexture> __strong *atlas,
                      NSUInteger rows, GlyphInst *instances, uint32_t count, const uint16_t *textures) {
    id<MTLTexture> old = *atlas;
    if (!old) return false;
    if (rows <= old.height) return true;
    NSUInteger height = old.height;
    while (height < rows) height *= 2;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:old.pixelFormat
                                                                                 width:old.width height:height mipmapped:NO];
    td.storageMode = old.storageMode;
    td.usage = old.usage;
    id<MTLTexture> next = nil;
#ifdef UI_METAL_TEST
    if (m->fail_next_atlas_grow) {
        m->fail_next_atlas_grow = false;
    } else {
        next = [m->device newTextureWithDescriptor:td];
    }
#else
    next = [m->device newTextureWithDescriptor:td];
#endif
    if (!next) return false;
    if (blit) {
        *atlas = next;
        if (old.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB) clear_icon_atlas(m);
        [blit copyFromTexture:old sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(old.width, old.height, 1) toTexture:next destinationSlice:0
             destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
#ifdef UI_METAL_TEST
        m->atlas_blit_grows++;
#endif
    } else {
        copy_shared_atlas_rows(m, old, next);
        if (old.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB) {
            clear_icon_atlas_from(m, next, (uint32_t)old.height);
        }
        *atlas = next;
#ifdef UI_METAL_TEST
        m->atlas_direct_grows++;
#endif
    }
    // Only this frame used the old height. Dedicated glyphs occupy a whole texture.
    float scale = (float)old.height / (float)height;
    for (uint32_t i = 0; i < count; i++) {
        if (textures && textures[i]) continue;
        instances[i].uv_pos[1] *= scale;
        instances[i].uv_size[1] *= scale;
    }
    m->last_frame.valid = false;
    return true;
}

// Caller already holds one permit from `sem`. Tries to acquire the remaining
// RING_COUNT - 1 permits without waiting; on any busy permit, immediately
// returns the subset acquired and yields false.
static bool try_acquire_idle_permits(dispatch_semaphore_t sem) {
    const uint32_t need = RING_COUNT - 1u;
    uint32_t held = 0u;
    while (held < need && dispatch_semaphore_wait(sem, DISPATCH_TIME_NOW) == 0) held++;
    if (held == need) return true;
    for (uint32_t i = 0u; i < held; i++) dispatch_semaphore_signal(sem);
    return false;
}

static void release_idle_permits(dispatch_semaphore_t sem) {
    for (uint32_t i = 0u; i < RING_COUNT - 1u; i++) dispatch_semaphore_signal(sem);
}

static bool can_direct_upload_atlases(const UiMetal *m) {
    if (!atlas_uses_shared_storage(m->device)) return false;
#ifdef UI_METAL_TEST
    if (m->force_atlas_blit) return false;
#endif
    if (m->icon_upload_n > 0 && (!m->icon_atlas_tex || m->icon_atlas_tex.storageMode != MTLStorageModeShared))
        return false;
    if (m->glyph_blit_n > 0 && (!m->atlas_tex || m->atlas_tex.storageMode != MTLStorageModeShared))
        return false;
    return true;
}

// Grows and uploads pending icon/glyph atlas tiles for the current frame.
// On unified memory, skips creating an MTLBlitCommandEncoder when all other
// in-flight permits are immediately available; never waits for the fast path.
static bool upload_atlases(UiMetal *m, id<MTLCommandBuffer> cb, uint32_t ri,
                           GlyphInst *icdst, uint32_t ic_n,
                           GlyphInst *gdst, uint32_t gn, const uint16_t *gtex) {
    NSUInteger icon_rows = (NSUInteger)m->icon_shelf_y + m->icon_shelf_h + 4u;
    NSUInteger glyph_rows = (NSUInteger)m->shelf_y + m->shelf_h + 1u;
    if (can_direct_upload_atlases(m) && try_acquire_idle_permits(m->inflight)) {
        bool ok = (!m->icon_upload_n || fit_atlas(m, nil, &m->icon_atlas_tex, icon_rows, icdst, ic_n, NULL)) &&
                  (!m->glyph_blit_n || fit_atlas(m, nil, &m->atlas_tex, glyph_rows, gdst, gn, gtex));
        if (ok) {
            if (m->icon_upload_n && m->icon_atlas_tex && m->icon_stage[ri]) {
                const uint8_t *src = (const uint8_t *)m->icon_stage[ri].contents;
                for (uint32_t i = 0; i < m->icon_upload_n; i++) {
                    NSUInteger w = m->icon_uploads[i].w, h = m->icon_uploads[i].h;
                    [m->icon_atlas_tex replaceRegion:MTLRegionMake2D(m->icon_uploads[i].x, m->icon_uploads[i].y, w, h)
                                         mipmapLevel:0
                                           withBytes:src + m->icon_uploads[i].off
                                         bytesPerRow:w * 4u];
                }
            }
            if (m->glyph_blit_n && m->atlas_tex && m->glyph_stage[ri]) {
                const uint8_t *src = (const uint8_t *)m->glyph_stage[ri].contents;
                for (uint32_t i = 0; i < m->glyph_blit_n; i++) {
                    NSUInteger w = m->glyph_blits[i].w, h = m->glyph_blits[i].h;
                    [m->atlas_tex replaceRegion:MTLRegionMake2D(m->glyph_blits[i].x, m->glyph_blits[i].y, w, h)
                                    mipmapLevel:0
                                      withBytes:src + m->glyph_blits[i].off
                                    bytesPerRow:w];
                }
            }
#ifdef UI_METAL_TEST
            m->atlas_direct_frames++;
#endif
        }
        release_idle_permits(m->inflight);
        return ok;
    }
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    if (!blit) return false;
    if ((m->icon_upload_n && !fit_atlas(m, blit, &m->icon_atlas_tex, icon_rows, icdst, ic_n, NULL)) ||
        (m->glyph_blit_n && !fit_atlas(m, blit, &m->atlas_tex, glyph_rows, gdst, gn, gtex))) {
        [blit endEncoding];
        return false;
    }
    if (m->icon_atlas_tex && m->icon_stage[ri]) {
        for (uint32_t i = 0; i < m->icon_upload_n; i++) {
            NSUInteger w = m->icon_uploads[i].w, h = m->icon_uploads[i].h;
            [blit copyFromBuffer:m->icon_stage[ri] sourceOffset:m->icon_uploads[i].off sourceBytesPerRow:w * 4u
                 sourceBytesPerImage:w * h * 4u sourceSize:MTLSizeMake(w, h, 1) toTexture:m->icon_atlas_tex
                    destinationSlice:0 destinationLevel:0
                   destinationOrigin:MTLOriginMake(m->icon_uploads[i].x, m->icon_uploads[i].y, 0)];
        }
    }
    for (uint32_t i = 0; i < m->glyph_blit_n; i++) {
        NSUInteger w = m->glyph_blits[i].w, h = m->glyph_blits[i].h;
        [blit copyFromBuffer:m->glyph_stage[ri] sourceOffset:m->glyph_blits[i].off sourceBytesPerRow:w
             sourceBytesPerImage:w * h sourceSize:MTLSizeMake(w, h, 1) toTexture:m->atlas_tex
                destinationSlice:0 destinationLevel:0
               destinationOrigin:MTLOriginMake(m->glyph_blits[i].x, m->glyph_blits[i].y, 0)];
    }
    [blit endEncoding];
#ifdef UI_METAL_TEST
    m->atlas_blit_frames++;
#endif
    return true;
}

static bool ensure_icon_atlas(UiMetal *m) {
    if (!m || !m->device) return false;
    if (m->icon_atlas_tex) return true;
    MTLTextureDescriptor *iad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB
                                                                                   width:ICON_ATLAS_SIZE
                                                                                  height:ATLAS_INITIAL_ROWS
                                                                               mipmapped:NO];
    iad.usage = MTLTextureUsageShaderRead;
    iad.storageMode = cpu_tex_storage_mode(m->device);
    id<MTLTexture> tex = [m->device newTextureWithDescriptor:iad];
    if (!tex) {
        fprintf(stderr, "ui metal: no icon atlas texture\n");
        return false;
    }
    m->icon_atlas_tex = tex;
    m->icon_shelf_x = 2;
    m->icon_shelf_y = 2;
    m->icon_shelf_h = 0;
    clear_icon_atlas(m);
    if (!m->headless && !atomic_load(&m->icon_shutdown)) {
        if (!m->icon_urgent_q) {
            dispatch_queue_attr_t uattr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
            m->icon_urgent_q = dispatch_queue_create("blood.ui.icons.urgent", uattr);
        }
        if (!m->icon_prewarm_q) {
            dispatch_queue_attr_t pattr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
            m->icon_prewarm_q = dispatch_queue_create("blood.ui.icons.prewarm", pattr);
        }
    }
    return true;
}

#if TARGET_OS_IOS
static bool raster_file_icon_bgra(NSString *spec, uint16_t pw, uint16_t ph, uint8_t *dst) {
    (void)spec; (void)pw; (void)ph; (void)dst;
    return false;
}
#else
static NSImage *icon_for_spec(NSString *spec) {
    if (@available(macOS 11.0, *)) {
        if (!spec || spec.length == 0) return [[NSWorkspace sharedWorkspace] iconForContentType:UTTypeData];
        if ([spec containsString:@"/"]) {
            NSString *target = spec;
            bool is_app = [[spec lowercaseString] hasSuffix:@".app"];
            if (is_app) {
                NSString *resolved = [[NSURL fileURLWithPath:spec] URLByResolvingSymlinksInPath].path;
                if (resolved.length > 0) target = resolved;
            }
            BOOL is_dir = NO;
            if ([[NSFileManager defaultManager] fileExistsAtPath:target isDirectory:&is_dir]) {
                return [[NSWorkspace sharedWorkspace] iconForFile:target];
            }
            return is_app ? [[NSWorkspace sharedWorkspace] iconForContentType:UTTypeApplicationBundle]
                          : [[NSWorkspace sharedWorkspace] iconForContentType:UTTypeData];
        }
        if ([spec isEqualToString:@"folder"]) return [[NSWorkspace sharedWorkspace] iconForContentType:UTTypeFolder];
        UTType *ut = [UTType typeWithFilenameExtension:spec];
        return [[NSWorkspace sharedWorkspace] iconForContentType:(ut ? ut : UTTypeData)];
    }
    if (spec && [spec containsString:@"/"] && [[NSFileManager defaultManager] fileExistsAtPath:spec]) {
        return [[NSWorkspace sharedWorkspace] iconForFile:spec];
    }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return [[NSWorkspace sharedWorkspace] iconForFileType:(spec && spec.length > 0 ? spec : @"public.data")];
#pragma clang diagnostic pop
}

// NSWorkspace's icon calls are safe from any thread, but the NSImages it hands out are shared
// and cache their reps when rasterized: every file-icon raster, render thread or worker, holds this.
static os_unfair_lock icon_appkit_lock = OS_UNFAIR_LOCK_INIT;

// Some IconServices representations on Tahoe contain only a faint shadow,
// even for a system app. Prefer Finder's art whenever it has visible ink.
static bool icon_has_ink(const uint8_t *bgra, size_t pixels) {
    for (size_t i = 0; i < pixels; ++i) {
        if (bgra[i * 4u + 3u] >= 64u) return true;
    }
    return false;
}

static NSImage *bundle_file_icon(NSString *path) {
    NSString *contents = [path stringByAppendingPathComponent:@"Contents"];
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[contents stringByAppendingPathComponent:@"Info.plist"]];
    NSString *file = info[@"CFBundleIconFile"];
    if (![file isKindOfClass:NSString.class] || !file.length) file = @"AppIcon";
    if (file.pathExtension.length == 0) file = [file stringByAppendingPathExtension:@"icns"];
    if (![file.pathExtension.lowercaseString isEqualToString:@"icns"]) return nil;
    NSString *dir = [contents stringByAppendingPathComponent:@"Resources"];
    return [[NSImage alloc] initWithContentsOfFile:[dir stringByAppendingPathComponent:file.lastPathComponent]];
}

static bool draw_file_icon(NSImage *image, uint16_t pw, uint16_t ph, uint8_t *dst) {
    NSRect prop = NSMakeRect(0, 0, (CGFloat)pw, (CGFloat)ph);
    CGImageRef cg = image ? [image CGImageForProposedRect:&prop context:nil hints:nil] : NULL;
    if (!cg) return false;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
    if (!cs) return false;
    CGContextRef ctx = CGBitmapContextCreate(dst, pw, ph, 8, (size_t)pw * 4u, cs,
        (CGBitmapInfo)(kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst));
    CGColorSpaceRelease(cs);
    if (!ctx) return false;
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGContextSetBlendMode(ctx, kCGBlendModeCopy);
    CGContextDrawImage(ctx, prop, cg);
    CGContextRelease(ctx);
    return true;
}

// The caller zeroes dst. Live app paths resolve on the existing icon worker.
static bool raster_file_icon_bgra(NSString *spec, uint16_t pw, uint16_t ph, uint8_t *dst) {
    os_unfair_lock_lock(&icon_appkit_lock);
    bool drew;
    @autoreleasepool {
        drew = draw_file_icon(icon_for_spec(spec), pw, ph, dst);
        if (spec.isAbsolutePath && [spec.pathExtension.lowercaseString isEqualToString:@"app"] &&
            (!drew || !icon_has_ink(dst, (size_t)pw * ph))) {
            drew = draw_file_icon(bundle_file_icon(spec), pw, ph, dst) || drew;
        }
    }
    os_unfair_lock_unlock(&icon_appkit_lock);
    return drew;
}

#ifdef UI_METAL_TEST
bool ui_metal_test_app_icon(void) {
    uint8_t bgra[64 * 64 * 4] = {0};
    if (!raster_file_icon_bgra(@"/System/Applications/Notes.app", 64, 64, bgra)) return false;
    unsigned opaque = 0;
    for (size_t i = 3; i < sizeof(bgra); i += 4) opaque += bgra[i] > 192;
    return opaque > 512;
}
#endif

#endif

// The inflight slot for key, or inflight_icon_count when none.
static uint32_t icon_inflight_ix_locked(UiMetal *m, uint64_t key) {
    uint32_t i = 0;
    while (i < m->inflight_icon_count && m->inflight_icons[i].key != key) i++;
    return i;
}

// A fresh worker's seq (never 0), or 0 when key is already on its way; an urgent ask then marks
// the running worker urgent, so a prewarm a window is now waiting on wakes it when it lands.
static uint32_t icon_mark_inflight_locked(UiMetal *m, uint64_t key, uint64_t khash, bool urgent) {
    uint32_t i = icon_inflight_ix_locked(m, key);
    if (i < m->inflight_icon_count) { m->inflight_icons[i].urgent |= urgent; return 0; }
    if (i >= ICON_INFLIGHT_CAP) return 0;
    if (++m->icon_seq == 0) m->icon_seq = 1;
    m->inflight_icons[i] = (__typeof__(m->inflight_icons[0])){ .key = key, .khash = khash, .seq = m->icon_seq, .urgent = urgent };
    m->inflight_icon_count++;
    return m->icon_seq;
}

static void icon_drop_inflight_at_locked(UiMetal *m, uint32_t i) {
    m->inflight_icons[i] = m->inflight_icons[--m->inflight_icon_count];
}

static void icon_clear_inflight_locked(UiMetal *m, uint64_t key) {
    uint32_t i = icon_inflight_ix_locked(m, key);
    if (i < m->inflight_icon_count) icon_drop_inflight_at_locked(m, i);
}

// Room in this frame's staging slot for one w x h icon; a frame that runs out asks for another.
static bool icon_stage_fits(UiMetal *m, uint16_t w, uint16_t h) {
    size_t need = (size_t)m->icon_stage_used + (size_t)w * h * 4u;
    bool fits = m->icon_upload_n < ICON_UPLOAD_CAP &&
                reserve_upload(m, &m->icon_stage[m->ring_ix], &m->icon_stage_dst,
                               m->icon_stage_used, need, ICON_STAGE_BYTES);
    if (!fits) m->icon_stage_short = true;
    return fits;
}

// Places a w x h BGRA icon on the atlas shelf and stages its texels for this frame's blit; the
// caller checked icon_stage_fits, so only a full atlas refuses it.
static bool icon_upload(UiMetal *m, uint16_t w, uint16_t h, const uint8_t *bgra, uint16_t *ax, uint16_t *ay) {
    if (!icon_stage_fits(m, w, h)) return false;
    if (!icon_shelf_alloc(m, w, h, ax, ay)) { m->icon_atlas_full = true; return false; }
    memcpy(m->icon_stage_dst + m->icon_stage_used, bgra, (size_t)w * h * 4u);
    m->icon_uploads[m->icon_upload_n++] = (__typeof__(m->icon_uploads[0])){ *ax, *ay, w, h, m->icon_stage_used };
    m->icon_stage_used += (uint32_t)w * h * 4u;
    return true;
}

// The live icon_map entry for key, else NULL with *insert_ix the slot a new one takes: the first
// tombstone on the probe path, else the first free slot, else ICON_HASH_SIZE.
static AtlasEntry *icon_map_find(UiMetal *m, uint64_t key, uint32_t *insert_ix) {
    uint32_t mask = ICON_HASH_SIZE - 1u;
    uint32_t home = (uint32_t)(key ^ (key >> 32)) & mask;
    int32_t first_tomb = -1;
    *insert_ix = ICON_HASH_SIZE;
    for (uint32_t p = 0; p < 64u; p++) {
        uint32_t ix = (home + p) & mask;
        AtlasEntry *e = &m->icon_map[ix];
        if (!e->used) { *insert_ix = ix; break; }
        if (e->evicted) { if (first_tomb < 0) first_tomb = (int32_t)ix; continue; }
        if (e->key == key) return e;
    }
    if (first_tomb >= 0) *insert_ix = (uint32_t)first_tomb;
    return NULL;
}

static void enqueue_async_file_icon(UiMetal *m, uint64_t key, uint64_t khash, NSString *spec, uint16_t pw, uint16_t ph, bool urgent) {
    if (!m || m->headless || !m->icon_mu_init || atomic_load(&m->icon_shutdown) || spec.length == 0) return;
    dispatch_queue_t q = urgent ? m->icon_urgent_q : m->icon_prewarm_q;
    if (!q) return;
    pthread_mutex_lock(&m->icon_mu);
    uint32_t seq = icon_mark_inflight_locked(m, key, khash, urgent);
    pthread_mutex_unlock(&m->icon_mu);
    if (seq == 0) return;
    NSString *spec_copy = [spec copy];
    dispatch_async(q, ^{
        if (atomic_load(&m->icon_shutdown)) return;
        uint8_t *rgba = calloc((size_t)ph, (size_t)pw * 4u);
        if (rgba && !raster_file_icon_bgra(spec_copy, pw, ph, rgba)) { free(rgba); rgba = NULL; }
        void (*cb)(void *) = NULL;
        void *ctx = NULL;
        pthread_mutex_lock(&m->icon_mu);
        uint32_t ix = icon_inflight_ix_locked(m, key);
        bool live = ix < m->inflight_icon_count && m->inflight_icons[ix].seq == seq;
        if (live && rgba && !atomic_load(&m->icon_shutdown) && m->ready_count < ICON_READY_CAP) {
            m->ready_icons[m->ready_count].key = key;
            m->ready_icons[m->ready_count].khash = khash;
            m->ready_icons[m->ready_count].w = pw;
            m->ready_icons[m->ready_count].h = ph;
            m->ready_icons[m->ready_count].rgba = rgba;
            m->ready_count++;
            if (m->inflight_icons[ix].urgent) { cb = m->icon_ready_cb; ctx = m->icon_ready_ctx; }
            rgba = NULL;
        } else if (live) {
            icon_drop_inflight_at_locked(m, ix);
        }
        pthread_mutex_unlock(&m->icon_mu);
        if (rgba) free(rgba);
        if (cb) cb(ctx);
    });
}

static void flush_ready_icons(UiMetal *m) {
    if (!m || m->headless || !m->icon_mu_init || !m->icon_atlas_tex) return;
    for (;;) {
        uint64_t key = 0, khash = 0;
        uint16_t pw = 0, ph = 0;
        uint8_t *rgba = NULL;
        pthread_mutex_lock(&m->icon_mu);
        // An icon this frame's staging cannot take waits in the ready list for the next frame.
        if (m->ready_count > 0 && icon_stage_fits(m, m->ready_icons[m->ready_count - 1].w, m->ready_icons[m->ready_count - 1].h)) {
            m->ready_count--;
            key = m->ready_icons[m->ready_count].key;
            khash = m->ready_icons[m->ready_count].khash;
            pw = m->ready_icons[m->ready_count].w;
            ph = m->ready_icons[m->ready_count].h;
            rgba = m->ready_icons[m->ready_count].rgba;
            m->ready_icons[m->ready_count].rgba = NULL;
            icon_clear_inflight_locked(m, key);
        }
        pthread_mutex_unlock(&m->icon_mu);
        if (!rgba) break;

        uint32_t insert_ix = ICON_HASH_SIZE;
        if (!icon_map_find(m, key, &insert_ix) && insert_ix < ICON_HASH_SIZE) {
            uint16_t ax = 0, ay = 0;
            if (icon_upload(m, pw, ph, rgba, &ax, &ay)) {
                m->icon_map[insert_ix] = (AtlasEntry){
                    .key = key, .ax = ax, .ay = ay, .w = pw, .h = ph, .used = true, .evicted = false,
                };
                m->icon_key_hashes[insert_ix] = khash;
            }
        }
        free(rgba);
    }
}

uint64_t ui_metal_evict_icon(UiMetal *m, const uint8_t *key, uint64_t key_len) {
    if (!m || key_len > 4096u) return 0;
    uint64_t evicted = 0;
    if (key_len == 0) {
        for (uint32_t i = 0; i < ICON_HASH_SIZE; i++) {
            if (m->icon_map[i].used && !m->icon_map[i].evicted) {
                m->icon_map[i].evicted = true;
                m->icon_key_hashes[i] = 0;
                evicted++;
            }
        }
        if (m->icon_atlas_tex) m->icon_atlas_full = true;
        if (m->icon_mu_init) {
            pthread_mutex_lock(&m->icon_mu);
            for (uint32_t i = 0; i < m->ready_count; i++) {
                free(m->ready_icons[i].rgba);
                m->ready_icons[i].rgba = NULL;
                evicted++;
            }
            m->ready_count = 0;
            m->inflight_icon_count = 0;
            pthread_mutex_unlock(&m->icon_mu);
        }
        return evicted;
    }
    if (!key) return 0;
    uint64_t khash = fnv1a_bytes(key, (uint32_t)key_len);
    for (uint32_t i = 0; i < ICON_HASH_SIZE; i++) {
        if (m->icon_map[i].used && !m->icon_map[i].evicted && m->icon_key_hashes[i] == khash) {
            m->icon_map[i].evicted = true;
            m->icon_key_hashes[i] = 0;
            evicted++;
        }
    }
    if (m->icon_mu_init) {
        pthread_mutex_lock(&m->icon_mu);
        for (uint32_t i = 0; i < m->ready_count; ) {
            if (m->ready_icons[i].khash == khash) {
                free(m->ready_icons[i].rgba);
                m->ready_count--;
                m->ready_icons[i] = m->ready_icons[m->ready_count];
                m->ready_icons[m->ready_count].rgba = NULL;
                evicted++;
            } else {
                i++;
            }
        }
        for (uint32_t i = 0; i < m->inflight_icon_count; ) {
            if (m->inflight_icons[i].khash == khash) icon_drop_inflight_at_locked(m, i);
            else i++;
        }
        pthread_mutex_unlock(&m->icon_mu);
    }
    return evicted;
}

void ui_metal_set_icon_ready_cb(UiMetal *m, void (*cb)(void *), void *ctx) {
    if (!m || !m->icon_mu_init) return;
    pthread_mutex_lock(&m->icon_mu);
    m->icon_ready_cb = cb;
    m->icon_ready_ctx = ctx;
    pthread_mutex_unlock(&m->icon_mu);
}

void ui_metal_set_shader_ready_cb(UiMetal *m, void (*cb)(void *), void *ctx) {
    if (!m || !m->pso_mu_init) return;
    pthread_mutex_lock(&m->pso_mu);
    m->shader_ready_cb = cb;
    m->shader_ready_ctx = ctx;
    pthread_mutex_unlock(&m->pso_mu);
}

// Must not be called from inside the hook itself: the render thread holds post_pass_mu around it.
void ui_metal_set_post_pass(UiMetal *m, UiMetalPostPassFn fn, void *ctx) {
    if (!m) return;
    pthread_mutex_lock(&m->post_pass_mu);
    m->post_pass_fn = fn;
    m->post_pass_ctx = fn ? ctx : NULL;
    pthread_mutex_unlock(&m->post_pass_mu);
}

static bool raster_emoji_bgra(NSString *str, uint16_t pw, uint16_t ph, uint8_t *dst) {
    if (!str || str.length == 0) return false;
    size_t bpr = (size_t)pw * 4u;
    memset(dst, 0, bpr * (size_t)ph);
    CGFloat pt = (CGFloat)ph * 0.75;
    CTFontRef ef = CTFontCreateWithName(CFSTR("AppleColorEmoji"), pt, NULL);
    if (!ef) ef = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, pt, NULL);
    if (!ef) return false;

    const void *keys[1] = { kCTFontAttributeName };
    const void *vals[1] = { ef };
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef astr = attrs ? CFAttributedStringCreate(NULL, (__bridge CFStringRef)str, attrs) : NULL;
    CTLineRef line = astr ? CTLineCreateWithAttributedString(astr) : NULL;
    if (!line) {
        if (astr) CFRelease(astr);
        if (attrs) CFRelease(attrs);
        CFRelease(ef);
        return false;
    }

    CGRect gb = CTLineGetBoundsWithOptions(line, kCTLineBoundsUseGlyphPathBounds);
    CGFloat max_dim = (CGFloat)(pw < ph ? pw : ph) - 4.0;
    if (max_dim > 4.0 && (gb.size.width > max_dim || gb.size.height > max_dim)) {
        CGFloat fit = (CGFloat)fmin(max_dim / fmax(gb.size.width, 1.0), max_dim / fmax(gb.size.height, 1.0));
        CTFontRef scaled = CTFontCreateWithName(CFSTR("AppleColorEmoji"), floor(pt * fit), NULL);
        if (scaled) {
            CFRelease(line);
            CFRelease(astr);
            CFRelease(attrs);
            CFRelease(ef);
            ef = scaled;
            vals[0] = ef;
            attrs = CFDictionaryCreate(NULL, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            astr = attrs ? CFAttributedStringCreate(NULL, (__bridge CFStringRef)str, attrs) : NULL;
            line = astr ? CTLineCreateWithAttributedString(astr) : NULL;
            if (line) gb = CTLineGetBoundsWithOptions(line, kCTLineBoundsUseGlyphPathBounds);
        }
    }

    bool drew = false;
    if (line && gb.size.width > 0.0 && gb.size.height > 0.0) {
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
        CGContextRef ctx = cs ? CGBitmapContextCreate(
            dst, pw, ph, 8, bpr, cs,
            (CGBitmapInfo)(kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst)
        ) : NULL;
        if (ctx) {
            CGContextSetAllowsAntialiasing(ctx, true);
            CGContextSetShouldAntialias(ctx, true);
            CGContextSetTextMatrix(ctx, CGAffineTransformIdentity);
            CGFloat dx = ((CGFloat)pw - gb.size.width) * 0.5 - gb.origin.x;
            CGFloat dy = ((CGFloat)ph - gb.size.height) * 0.5 - gb.origin.y;
            CGContextSetTextPosition(ctx, dx, dy);
            CTLineDraw(line, ctx);
            CGContextRelease(ctx);
            drew = true;
        }
        if (cs) CGColorSpaceRelease(cs);
    }
    if (line) CFRelease(line);
    if (astr) CFRelease(astr);
    if (attrs) CFRelease(attrs);
    CFRelease(ef);
    return drew;
}

static const AtlasEntry *lookup_or_raster_icon(
    UiMetal *m,
    uint8_t kind,
    uint8_t weight,
    uint16_t size_milli,
    uint16_t pw,
    uint16_t ph,
    const uint8_t *bytes,
    uint32_t len
) {
    if (!m->icon_atlas_tex || !bytes || len == 0) return NULL;
    uint8_t key_w = weight;
    uint16_t key_sm = size_milli;
    if (kind == UI_ICON_EMOJI) {
        uint16_t side = (pw > 80u || ph > 80u) ? 128u : 80u;
        pw = side; ph = side; key_w = 0u; key_sm = 0u;
    } else if (kind == UI_ICON_FILE) {
        uint16_t side = (pw > 64u || ph > 64u) ? 128u : 64u;
        pw = side; ph = side; key_w = 0u; key_sm = 0u;
    } else {
        if (pw < 8u) pw = 8u;
        if (ph < 8u) ph = 8u;
        if (pw > 128u) pw = 128u;
        if (ph > 128u) ph = 128u;
    }

    uint64_t key = fnv1a_icon_key(kind, key_w, key_sm, pw, ph, bytes, len);
    uint64_t khash = fnv1a_bytes(bytes, len);
    uint32_t insert_ix = ICON_HASH_SIZE;
    AtlasEntry *hit = icon_map_find(m, key, &insert_ix);
    if (hit) return hit;
    if (insert_ix == ICON_HASH_SIZE) {
        m->icon_atlas_full = true;
        return NULL;
    }
    if (m->icon_atlas_full) return NULL;

    NSString *str = [[NSString alloc] initWithBytes:bytes length:(NSUInteger)len encoding:NSUTF8StringEncoding];
    if (!str || str.length == 0) return NULL;

    // Live windows rasterize filesystem iconForFile: paths on a background queue and show a generic
    // content-type placeholder until ready, so 120 Hz frames never block on disk I/O.
    if (kind == UI_ICON_FILE && !m->headless && !m->capturing_offscreen && [str containsString:@"/"]) {
        enqueue_async_file_icon(m, key, khash, str, pw, ph, true);
        const char *ext = [[str lowercaseString] hasSuffix:@".app"] ? "app" : "dat";
        return lookup_or_raster_icon(m, UI_ICON_FILE, 0u, 0u, pw, ph, (const uint8_t *)ext, 3u);
    }

    if (!icon_stage_fits(m, pw, ph)) return NULL;
    size_t bpr = (size_t)pw * 4u;
    memset(m->icon_raster_buf, 0, bpr * (size_t)ph);

    if (kind == UI_ICON_EMOJI) {
        if (!raster_emoji_bgra(str, pw, ph, m->icon_raster_buf)) return NULL;
    } else if (kind == UI_ICON_SYMBOL && ([str isEqualToString:@"switchblade.mark"] || [str hasPrefix:@"sb."])) {
        // Exact-size alpha masks: app badges need the whole slot, without SF Symbol padding.
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
        if (!cs) return NULL;
        CGContextRef ctx = CGBitmapContextCreate(
            m->icon_raster_buf, pw, ph, 8, bpr, cs,
            (CGBitmapInfo)(kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst)
        );
        if (!ctx) { CGColorSpaceRelease(cs); return NULL; }
        CGContextSetAllowsAntialiasing(ctx, true);
        CGContextSetShouldAntialias(ctx, true);
        CGContextSetRGBFillColor(ctx, 1.0, 1.0, 1.0, 1.0);
        if ([str hasPrefix:@"sb."]) {
            if (!switchblade_draw_custom_icon(str.UTF8String, ctx, pw, ph)) {
                CGContextRelease(ctx);
                CGColorSpaceRelease(cs);
                return NULL;
            }
        } else {
            switchblade_mark(ctx, pw, ph);
        }
        CGContextRelease(ctx);
        CGColorSpaceRelease(cs);
    } else if (kind == UI_ICON_SYMBOL) {
#if TARGET_OS_IOS
        UIImageSymbolWeight weights[] = { UIImageSymbolWeightRegular, UIImageSymbolWeightMedium,
                                         UIImageSymbolWeightSemibold, UIImageSymbolWeightBold };
        CGFloat pt = size_milli ? (CGFloat)size_milli / 16.0 : ph / m->scale * 0.82;
        UIImageSymbolConfiguration *cfg = [UIImageSymbolConfiguration configurationWithPointSize:pt
            weight:weights[MIN(weight & 7u, 3u)]];
        if (weight & UI_ICON_MULTICOLOR) {
            cfg = [cfg configurationByApplyingConfiguration:UIImageSymbolConfiguration.configurationPreferringMulticolor];
        }
        UIImage *img = [UIImage systemImageNamed:str withConfiguration:cfg];
#else
        NSImage *img = nil;
        if (@available(macOS 11.0, *)) {
            NSImage *base = [NSImage imageWithSystemSymbolName:str accessibilityDescription:nil];
            if (!base) return NULL;
            bool multicolor = (weight & UI_ICON_MULTICOLOR) != 0u;
            uint8_t bw = weight & 7u;
            CGFloat pt = size_milli > 0u ? ((CGFloat)size_milli / 16.0) : ((CGFloat)ph / (CGFloat)m->scale * 0.82);
            NSFontWeight nw = bw == 1u ? NSFontWeightMedium : (bw == 2u ? NSFontWeightSemibold : (bw >= 3u ? NSFontWeightBold : NSFontWeightRegular));
            NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:pt weight:nw];
            if (multicolor) {
                if (@available(macOS 12.0, *)) {
                    cfg = [cfg configurationByApplyingConfiguration:[NSImageSymbolConfiguration configurationPreferringMulticolor]];
                }
            }
            img = [base imageWithSymbolConfiguration:cfg];
            if (!img) img = base;
        }
#endif
        if (!img) return NULL;

        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
        CGContextRef ctx = cs ? CGBitmapContextCreate(
            m->icon_raster_buf, pw, ph, 8, bpr, cs,
            (CGBitmapInfo)(kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst)
        ) : NULL;
        if (cs) CGColorSpaceRelease(cs);
        if (!ctx) return NULL;
        CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
#if TARGET_OS_IOS
        CGContextTranslateCTM(ctx, 0, ph);
        CGContextScaleCTM(ctx, 1, -1);
        UIGraphicsPushContext(ctx);
#else
        NSGraphicsContext *prev = [NSGraphicsContext currentContext];
        [NSGraphicsContext setCurrentContext:[NSGraphicsContext graphicsContextWithCGContext:ctx flipped:NO]];
#endif
        CGSize isz = img.size;
        CGFloat dw = (CGFloat)pw, dh = (CGFloat)ph, dx = 0.0, dy = 0.0;
        if (isz.width > 0.0 && isz.height > 0.0) {
            CGFloat sc = (CGFloat)fmin(((double)pw * 0.92) / isz.width, ((double)ph * 0.92) / isz.height);
            dw = isz.width * sc;
            dh = isz.height * sc;
            dx = ((CGFloat)pw - dw) * 0.5;
            dy = ((CGFloat)ph - dh) * 0.5;
        }
#if TARGET_OS_IOS
        [img drawInRect:CGRectMake(dx, dy, dw, dh)];
        UIGraphicsPopContext();
#else
        [img drawInRect:NSMakeRect(dx, dy, dw, dh) fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0];
        [NSGraphicsContext setCurrentContext:prev];
#endif
        CGContextRelease(ctx);

        // Optically center SF Symbols by inked alpha bounds so baseline bearings never shift icons off-center.
        int min_x = (int)pw, min_y = (int)ph, max_x = -1, max_y = -1;
        for (int y = 0; y < (int)ph; y++) {
            const uint8_t *row = m->icon_raster_buf + (size_t)y * bpr;
            for (int x = 0; x < (int)pw; x++) {
                if (row[x * 4 + 3] > 16u) {
                    if (x < min_x) min_x = x;
                    if (x > max_x) max_x = x;
                    if (y < min_y) min_y = y;
                    if (y > max_y) max_y = y;
                }
            }
        }
        if (max_x >= min_x && max_y >= min_y) {
            int sx = (((int)pw - 1) - (min_x + max_x)) / 2;
            int sy = (((int)ph - 1) - (min_y + max_y)) / 2;
            if (sx != 0 || sy != 0) {
                uint8_t *tmp = calloc((size_t)ph, bpr);
                if (tmp) {
                    for (int y = min_y; y <= max_y; y++) {
                        int dy_i = y + sy;
                        if (dy_i < 0 || dy_i >= (int)ph) continue;
                        const uint8_t *src = m->icon_raster_buf + (size_t)y * bpr;
                        uint8_t *dst = tmp + (size_t)dy_i * bpr;
                        for (int x = min_x; x <= max_x; x++) {
                            int dx_i = x + sx;
                            if (dx_i < 0 || dx_i >= (int)pw) continue;
                            memcpy(dst + (size_t)dx_i * 4u, src + (size_t)x * 4u, 4u);
                        }
                    }
                    memcpy(m->icon_raster_buf, tmp, (size_t)ph * bpr);
                    free(tmp);
                }
            }
        }
    } else if (kind == UI_ICON_FILE) {
        if (!raster_file_icon_bgra(str, pw, ph, m->icon_raster_buf)) return NULL;
    } else {
        return NULL;
    }

    uint16_t ax = 0, ay = 0;
    if (!icon_upload(m, pw, ph, m->icon_raster_buf, &ax, &ay)) return NULL;
    m->icon_map[insert_ix] = (AtlasEntry){
        .key = key, .ax = ax, .ay = ay, .w = pw, .h = ph, .used = true, .evicted = false,
    };
    m->icon_key_hashes[insert_ix] = khash;
    return &m->icon_map[insert_ix];
}

static void shape_icons_to_insts(
    UiMetal *m,
    const IconRun *icons, uint32_t icon_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool want_overlay,
    GlyphInst *out_insts, uint32_t *out_count,
    ClipRect *out_clips, uint32_t *out_clip_count, uint32_t fb_cn
) {
    float inv_atlas = 1.0f / (float)ICON_ATLAS_SIZE;
    float inv_height = 1.0f / (float)m->icon_atlas_tex.height;
    for (uint32_t i = 0; i < icon_count; i++) {
        const IconRun *ir = &icons[i];
        bool is_ov = (ir->kind & UI_ICON_OVERLAY) != 0u;
        bool clip_indexed = (ir->kind & UI_ICON_CLIP_INDEX) != 0u;
        uint8_t base_kind = ir->kind & (uint8_t)~(UI_ICON_OVERLAY | UI_ICON_CLIP_INDEX);
        if (ir->byte_len == 0 || ir->byte_len > 4096u || !text_bytes ||
            (uint64_t)ir->byte_off > text_len || (uint64_t)ir->byte_len > text_len - (uint64_t)ir->byte_off) {
            continue;
        }
        const uint8_t *ptr = text_bytes + ir->byte_off;
        uint32_t len = ir->byte_len;

#if TARGET_OS_IOS
        if (base_kind == UI_ICON_FILE || base_kind == UI_ICON_PREWARM) continue;
#endif
        if (base_kind == UI_ICON_PREWARM) {
            if (!want_overlay) {
                if (m->headless) {
                    (void)lookup_or_raster_icon(m, UI_ICON_FILE, 0u, 0u, 64u, 64u, ptr, len);
                } else {
                    uint64_t key = fnv1a_icon_key(UI_ICON_FILE, 0u, 0u, 64u, 64u, ptr, len);
                    uint64_t khash = fnv1a_bytes(ptr, len);
                    // Re-asked every frame: one the atlas already holds goes back to disk never.
                    uint32_t unused_ix;
                    if (icon_map_find(m, key, &unused_ix)) continue;
                    NSString *str = [[NSString alloc] initWithBytes:ptr length:(NSUInteger)len encoding:NSUTF8StringEncoding];
                    if (str.length > 0) enqueue_async_file_icon(m, key, khash, str, 64u, 64u, false);
                }
            }
            continue;
        }

        if (is_ov != want_overlay) continue;
        if (!(ir->rect[2] > 0.5f) || !(ir->rect[3] > 0.5f)) continue;
        bool monochrome_symbol = (base_kind == UI_ICON_SYMBOL) && ((ir->weight & UI_ICON_MULTICOLOR) == 0u);
        // Alpha 0 is faded out for every kind; a full-color color of all zeros would draw it opaque.
        if (ir->rgba[3] == 0u) continue;

        uint32_t clip_ix = UI_NO_CLIP;
        if (clip_indexed) {
            uint32_t ref_ix = 0u;
            memcpy(&ref_ix, &ir->clip, sizeof(ref_ix));
            if (!out_clips || !clip_ok(ref_ix, fb_cn) || ref_ix == UI_NO_CLIP) continue;
            const ClipRect *ref = &out_clips[ref_ix];
            if (!isfinite(ref->rect[0]) || !isfinite(ref->rect[1]) ||
                !isfinite(ref->rect[2]) || !isfinite(ref->rect[3]) ||
                !(ref->rect[2] > 0.0f) || !(ref->rect[3] > 0.0f)) continue;
            clip_ix = ref_ix;
        } else if (ir->clip[0] != 0.0f || ir->clip[1] != 0.0f || ir->clip[2] != 0.0f || ir->clip[3] != 0.0f) {
            if (!isfinite(ir->clip[0]) || !isfinite(ir->clip[1]) ||
                !isfinite(ir->clip[2]) || !isfinite(ir->clip[3]) ||
                !(ir->clip[2] > 0.0f) || !(ir->clip[3] > 0.0f)) continue;
            // A clipped icon requires a clip slot; fail closed (drop) when the clip table is full.
            if (!out_clips || !out_clip_count || *out_clip_count >= MAX_CLIPS) continue;
            clip_ix = (*out_clip_count)++;
            out_clips[clip_ix] = (ClipRect){
                .rect = { ir->clip[0], ir->clip[1], ir->clip[2], ir->clip[3] },
                .radii = { 0.0f, 0.0f, 0.0f, 0.0f },
            };
        }

        uint16_t pw = (uint16_t)fminf(128.0f, fmaxf(8.0f, roundf(ir->rect[2] * m->scale)));
        uint16_t ph = (uint16_t)fminf(128.0f, fmaxf(8.0f, roundf(ir->rect[3] * m->scale)));
        const AtlasEntry *e = lookup_or_raster_icon(m, base_kind, ir->weight, ir->size_milli, pw, ph, ptr, len);
        if (!e || e->w == 0u || e->h == 0u) continue;

        GlyphInst *inst = &out_insts[(*out_count)++];
        inst->pos[0] = roundf(ir->rect[0] * m->scale);
        inst->pos[1] = roundf(ir->rect[1] * m->scale);
        inst->size[0] = (_Float16)(ir->rect[2] * m->scale);
        inst->size[1] = (_Float16)(ir->rect[3] * m->scale);
        inst->uv_pos[0] = (_Float16)((float)e->ax * inv_atlas);
        inst->uv_pos[1] = (_Float16)((float)e->ay * inv_height);
        inst->uv_size[0] = (_Float16)((float)e->w * inv_atlas);
        inst->uv_size[1] = (_Float16)((float)e->h * inv_height);
        if (monochrome_symbol) {
            float a = (float)ir->rgba[3] / 255.0f;
            inst->color = (blood_f16x4){
                (_Float16)(srgb_to_lin(ir->rgba[0]) * a),
                (_Float16)(srgb_to_lin(ir->rgba[1]) * a),
                (_Float16)(srgb_to_lin(ir->rgba[2]) * a),
                (_Float16)a,
            };
        } else if (ir->rgba[3] > 0u && ir->rgba[3] < 255u) {
            inst->color = (blood_f16x4){ 0, 0, 0, (_Float16)(-((float)ir->rgba[3] / 255.0f)) };
        } else {
            inst->color = (blood_f16x4){ 0, 0, 0, 0 };
        }
        inst->clip_ix = clip_ix;
    }
}

#define OFFSCREEN_MAX_TEX_DIM 16384u

static uint32_t clamp_tex_dim(uint32_t pt, float scale) {
    if (!isfinite(scale) || scale <= 0.0f) return 1u;
    double px = round((double)pt * (double)scale);
    if (!(px >= 1.0)) return 1u;
    if (px > (double)OFFSCREEN_MAX_TEX_DIM) return OFFSCREEN_MAX_TEX_DIM;
    return (uint32_t)px;
}

// Per-axis projection extent (in pixels) for glyph_vs. Uses the active render target's pixel size
// so glyph atlas texels stay 1:1 across integer-point rounding in sync_metal_scale (for example,
// 750 pt at 115% on 2x gives a 1724 px drawable vs 1725 px viewport_pt * scale). Falls back to
// viewport_pt * scale when clamp_tex_dim caps the axis or target_px diverges beyond rounding (such
// as a stale mid-resize drawable), keeping glyphs and icons aligned with quads and clips.
static inline float glyph_proj_dim(float target_px, float vp_pt, float scale) {
    if (!isfinite(vp_pt) || !isfinite(scale) || scale <= 0.0f) return target_px;
    double sc = (double)scale;
    double vp_px = (double)fmaxf(vp_pt, 1.0f) * sc;
    double tol = fmax(2.0, ceil(sc) + 1.0);
    if (round(vp_px) > (double)OFFSCREEN_MAX_TEX_DIM || fabs((double)target_px - vp_px) > tol) {
        return (float)fmin(fmax(vp_px, 1.0), (double)FLT_MAX);
    }
    return target_px;
}

static inline void bind_glyph_proj_px(id<MTLRenderCommandEncoder> enc, id<MTLTexture> tex,
                                      const FrameUniforms *u) {
    float tw = (float)(tex ? tex.width : 1u);
    float th = (float)(tex ? tex.height : 1u);
    float proj_px[2] = {
        u ? glyph_proj_dim(tw, u->viewport_pt[0], u->scale) : tw,
        u ? glyph_proj_dim(th, u->viewport_pt[1], u->scale) : th,
    };
    [enc setVertexBytes:proj_px length:sizeof(proj_px) atIndex:4];
}

static void create_offscreen_texture(UiMetal *m) {
    uint32_t pw = clamp_tex_dim(m->width_pt, m->scale);
    uint32_t ph = clamp_tex_dim(m->height_pt, m->scale);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB width:pw height:ph mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = cpu_tex_storage_mode(m->device);
    m->offscreen_tex = [m->device newTextureWithDescriptor:td];
}

static bool ensure_offscreen_texture(UiMetal *m) {
    uint32_t pw = clamp_tex_dim(m->width_pt, m->scale);
    uint32_t ph = clamp_tex_dim(m->height_pt, m->scale);
    if (m->offscreen_tex && m->offscreen_tex.width == pw && m->offscreen_tex.height == ph) return true;
    create_offscreen_texture(m);
    atomic_store(&m->offscreen_fresh, false);
    return m->offscreen_tex != nil;
}

// The blur ping-pong targets at half-point resolution (a quarter of a Retina display's pixels).
static bool ensure_blur_textures(UiMetal *m) {
    uint32_t w = m->width_pt > 1 ? (m->width_pt / 2u) : 1u;
    uint32_t h = m->height_pt > 1 ? (m->height_pt / 2u) : 1u;
    if (m->blur_tex_a && m->blur_tex_b && m->blur_w == w && m->blur_h == h) return true;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    m->blur_tex_a = [m->device newTextureWithDescriptor:td];
    m->blur_tex_b = [m->device newTextureWithDescriptor:td];
    m->blur_w = w;
    m->blur_h = h;
    return m->blur_tex_a && m->blur_tex_b;
}

static void copy_shader_diag(const char *raw, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    if (!raw || !raw[0]) {
        strlcpy(dst, "unknown shader compile error", cap);
        return;
    }
    const char *hit = strstr(raw, ": error:");
    const char *start = raw;
    if (hit) {
        const char *ls = hit;
        while (ls > raw && ls[-1] != '\n' && ls[-1] != '\r') ls--;
        start = ls;
    }
    size_t w = 0;
    for (const char *p = start; *p && w + 1 < cap; p++) {
        if (*p == '\n' || *p == '\r') {
            if (hit) break;
            if (w > 0 && dst[w - 1] != ' ') dst[w++] = ' ';
        } else if (*p == '\t') {
            dst[w++] = ' ';
        } else {
            dst[w++] = *p;
        }
    }
    dst[w] = '\0';
}

static id<MTLLibrary> source_library(id<MTLDevice> dev, const char *msl_src, size_t len, char *err_buf, size_t err_cap) {
    if (!msl_src || len == 0) {
        copy_shader_diag("empty shader source", err_buf, err_cap);
        return nil;
    }
    NSString *src = [[NSString alloc] initWithBytes:msl_src length:len encoding:NSUTF8StringEncoding];
    if (!src) {
        copy_shader_diag("invalid UTF-8 shader source", err_buf, err_cap);
        return nil;
    }
    NSError *err = nil;
    MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
    if (@available(macOS 15.0, iOS 18.0, *)) {
        opts.mathMode = MTLMathModeSafe;
    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        opts.fastMathEnabled = NO;
#pragma clang diagnostic pop
    }
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&err];
    if (!lib) copy_shader_diag(err.localizedDescription.UTF8String, err_buf, err_cap);
    return lib;
}

// Startup, first use and live reload share the same entry points and blend contracts.
static bool build_pipeline(UiMetalPipelines *p, UiPipeline pass, char *diag, size_t cap) {
    static NSString *const names[PIPE_COUNT][2] = {
        [PIPE_QUAD]       = { @"quad_vs", @"quad_fs" },
        [PIPE_TRI]        = { @"tri_vs", @"tri_fs" },
        [PIPE_GLYPH]      = { @"glyph_vs", @"glyph_fs_plain" },
        [PIPE_GLYPH_BLUR] = { @"glyph_vs", @"glyph_fs" },
        [PIPE_ICON]       = { @"glyph_vs", @"icon_fs" },
        [PIPE_STROKE]     = { @"stroke_vs", @"stroke_fs" },
        [PIPE_IMAGE]      = { @"image_vs", @"image_fs" },
        [PIPE_SCROLL]     = { @"vs_frosted", @"fs_scroll_vertical" },
        [PIPE_BLUR]       = { @"vs_fullscreen", @"fs_blur" },
        [PIPE_FROST]      = { @"vs_frosted", @"fs_frosted" },
    };
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [p->library newFunctionWithName:names[pass][0]];
    pd.fragmentFunction = [p->library newFunctionWithName:names[pass][1]];
    bool used_plain_glyph = (pass == PIPE_GLYPH && pd.fragmentFunction != nil);
    if (!pd.fragmentFunction && pass == PIPE_GLYPH) {
        // Allow reloaded custom shaders that only supply glyph_fs to keep working.
        pd.fragmentFunction = [p->library newFunctionWithName:@"glyph_fs"];
    }
    if (!pd.vertexFunction || !pd.fragmentFunction) {
        copy_shader_diag("missing required Metal shader entrypoint", diag, cap);
        return false;
    }

    MTLRenderPipelineColorAttachmentDescriptor *color = pd.colorAttachments[0];
    color.pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
    if (pass != PIPE_BLUR && pass != PIPE_SCROLL) {
        // Premultiplied source-over except for the dual-source mask of vibrancy
        // quads (punch a hole) and the alpha of a frosted composite.
        MTLBlendFactor dst = pass == PIPE_QUAD ? MTLBlendFactorOneMinusSource1Alpha : MTLBlendFactorOneMinusSourceAlpha;
        color.blendingEnabled = YES;
        color.sourceRGBBlendFactor = MTLBlendFactorOne;
        color.sourceAlphaBlendFactor = pass == PIPE_FROST ? MTLBlendFactorSource1Alpha : MTLBlendFactorOne;
        color.destinationRGBBlendFactor = dst;
        color.destinationAlphaBlendFactor = dst;
    }
    NSError *err = nil;
    p->state[pass] = [p->library.device newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!p->state[pass] && used_plain_glyph) {
        // Fall back to the full glyph_fs pipeline if the plain specialization fails.
        id<MTLFunction> fallback = [p->library newFunctionWithName:@"glyph_fs"];
        if (fallback) {
            pd.fragmentFunction = fallback;
            err = nil;
            p->state[pass] = [p->library.device newRenderPipelineStateWithDescriptor:pd error:&err];
        }
    }
    if (!p->state[pass]) copy_shader_diag(err.localizedDescription.UTF8String, diag, cap);
    return p->state[pass] != nil;
}

// No file or driver-cache prerequisite. A source edit made before regeneration, or
// a device that rejects the offline library, takes the same MSL path as live reload.
static bool open_ui_pipelines(UiMetal *m, char *diag, size_t cap) {
    UiMetalPipelines *p = &m->pipelines;
#if TARGET_OS_OSX
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    _Static_assert(sizeof(ui_metallib_source_hash) == sizeof(digest) + 1, "Metal source digest size");
    CC_SHA256(ui_shaders_msl, sizeof(ui_shaders_msl) - 1, digest);
    if (memcmp(digest, ui_metallib_source_hash, sizeof(digest)) == 0) {
        // Static bytes outlive the library; the empty destructor avoids a copy.
        dispatch_data_t data = dispatch_data_create(ui_metallib, sizeof(ui_metallib), NULL, ^{});
        if (data) p->library = [m->device newLibraryWithData:data error:NULL];
        if (p->library && build_pipeline(p, PIPE_QUAD, diag, cap)) {
#ifdef UI_METAL_TEST
            m->used_metallib = true;
#endif
            return true;
        }
    }
#endif
    p->library = source_library(m->device, ui_shaders_msl, sizeof(ui_shaders_msl) - 1, diag, cap);
    return p->library && build_pipeline(p, PIPE_QUAD, diag, cap);
}

// Reload validates all stages, including effects the current window hasn't used.
static bool build_ui_pipelines(id<MTLDevice> dev, const char *src, size_t len,
                               UiMetalPipelines *out, char *diag, size_t cap) {
    out->library = source_library(dev, src, len, diag, cap);
    if (!out->library) return false;
    for (UiPipeline i = 0; i < PIPE_COUNT; i++) {
        if (!build_pipeline(out, i, diag, cap)) return false;
    }
    return true;
}

static bool frame_pipelines(UiMetal *m, const UiLastFrame *f, bool frost, UiMetalPipelines *out) {
    const bool needed[PIPE_COUNT] = {
        [PIPE_TRI] = f->base_t_count || f->ov_t_count,
        [PIPE_GLYPH] = (f->base_g_count && !f->base_g_blur) || (f->ov_g_count && !f->ov_g_blur),
        [PIPE_GLYPH_BLUR] = (f->base_g_count && f->base_g_blur) || (f->ov_g_count && f->ov_g_blur),
        [PIPE_ICON] = f->base_ic_count || f->ov_ic_count,
        [PIPE_STROKE] = f->base_s_count || f->ov_s_count,
        [PIPE_IMAGE] = f->base_i_count || f->ov_i_count,
        [PIPE_SCROLL] = frost,
        [PIPE_BLUR] = frost,
        [PIPE_FROST] = frost,
    };
    pthread_mutex_lock(&m->pso_mu);
    *out = m->pipelines;
    uint64_t generation = m->shader_reload_gen;
    pthread_mutex_unlock(&m->pso_mu);

    bool added = false;
    for (UiPipeline i = 0; i < PIPE_COUNT; i++) {
        if (!needed[i] || out->state[i]) continue;
        char diag[512];
        if (!build_pipeline(out, i, diag, sizeof(diag))) {
            fprintf(stderr, "ui metal PSO error: %s\n", diag);
            return false;
        }
        added = true;
    }
    if (added) {
        // The UI thread is the only lazy builder. A reload that finished while
        // Metal compiled owns the next frame; never publish over that library.
        pthread_mutex_lock(&m->pso_mu);
        if (m->shader_reload_gen == generation) m->pipelines = *out;
        pthread_mutex_unlock(&m->pso_mu);
    }
    return true;
}

static void apply_compiled_ui_pipelines_locked(
    UiMetal *m,
    bool ok,
    const UiMetalPipelines *cand,
    uint32_t elapsed_ms,
    const char *err_msg
) {
    if (ok && cand) {
        m->pipelines = *cand;
        atomic_store(&m->offscreen_fresh, false);
        m->shader_reload_state = 2u;
        m->shader_reload_ms = elapsed_ms;
        snprintf(m->shader_reload_msg, sizeof(m->shader_reload_msg), "Shaders reloaded (%u ms)", elapsed_ms);
    } else {
        m->shader_reload_state = 3u;
        m->shader_reload_ms = elapsed_ms;
        strlcpy(m->shader_reload_msg, err_msg && err_msg[0] ? err_msg : "shader compile error", sizeof(m->shader_reload_msg));
    }
    m->shader_reload_gen++;
}

void ui_metal_set_overlay_layer(UiMetal *m, void *ca_metal_layer_or_null) {
    if (!m || m->headless) return;
    CAMetalLayer *ov = ca_metal_layer_or_null ? (__bridge CAMetalLayer *)ca_metal_layer_or_null : nil;
    if (ov == m->overlay_layer) return;
    m->overlay_layer = ov;
    if (ov) {
        ov.device = m->device;
        ov.pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
        ov.framebufferOnly = YES;
        ov.opaque = NO;
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
        if (srgb) { ov.colorspace = srgb; CGColorSpaceRelease(srgb); }
        ov.contentsScale = m->scale;
        ov.drawableSize = m->layer ? m->layer.drawableSize : CGSizeMake(m->width_pt * m->scale, m->height_pt * m->scale);
        ov.maximumDrawableCount = 3;
    }
}

bool ui_metal_register_material(
    UiMetal *m, uint32_t slot,
    const char *msl_src, size_t msl_len,
    const char *fn_name, size_t fn_len,
    char *err_buf, size_t err_cap
) {
    if (err_buf && err_cap > 0) err_buf[0] = '\0';
    if (!m || !m->device || !m->pso_mu_init || slot == 0u || slot > UI_MAX_MATERIALS) {
        copy_shader_diag("invalid material slot or renderer unavailable", err_buf, err_cap);
        return false;
    }
    if (!msl_src || msl_len == 0) {
        pthread_mutex_lock(&m->pso_mu);
        m->materials.state[slot - 1u] = nil;
        bool any = false;
        for (uint32_t i = 0; i < UI_MAX_MATERIALS; i++) {
            if (m->materials.state[i]) { any = true; break; }
        }
        m->materials.any = any;
        atomic_store(&m->offscreen_fresh, false);
        pthread_mutex_unlock(&m->pso_mu);
        return true;
    }
    if (msl_len > (8u << 20)) {
        copy_shader_diag("material shader source exceeds 8 MiB limit", err_buf, err_cap);
        return false;
    }
    if (!fn_name || fn_len == 0 || fn_len > 1024u) {
        copy_shader_diag("invalid material fragment function name", err_buf, err_cap);
        return false;
    }
    @autoreleasepool {
        NSString *entry = [[NSString alloc] initWithBytes:fn_name length:fn_len encoding:NSUTF8StringEncoding];
        if (!entry) {
            copy_shader_diag("invalid UTF-8 material function name", err_buf, err_cap);
            return false;
        }
        bool standalone = memmem(msl_src, msl_len, "struct QuadInst", 15) != NULL;
        id<MTLLibrary> lib = nil;
        if (standalone) {
            lib = source_library(m->device, msl_src, msl_len, err_buf, err_cap);
        } else {
            size_t base_len = sizeof(ui_shaders_msl) - 1;
            size_t total = base_len + 1 + msl_len;
            char *joined = malloc(total);
            if (!joined) {
                copy_shader_diag("out of memory compiling material shader", err_buf, err_cap);
                return false;
            }
            memcpy(joined, ui_shaders_msl, base_len);
            joined[base_len] = '\n';
            memcpy(joined + base_len + 1, msl_src, msl_len);
            lib = source_library(m->device, joined, total, err_buf, err_cap);
            free(joined);
        }
        if (!lib) return false;

        id<MTLFunction> frag = [lib newFunctionWithName:entry];
        if (!frag) {
            copy_shader_diag("material fragment entrypoint not found", err_buf, err_cap);
            return false;
        }
        id<MTLFunction> vert = [lib newFunctionWithName:@"quad_vs"];
        if (!vert) {
            pthread_mutex_lock(&m->pso_mu);
            id<MTLLibrary> base_lib = m->pipelines.library;
            pthread_mutex_unlock(&m->pso_mu);
            if (base_lib) vert = [base_lib newFunctionWithName:@"quad_vs"];
        }
        if (!vert) {
            copy_shader_diag("missing quad_vs vertex entrypoint for material", err_buf, err_cap);
            return false;
        }
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vert;
        pd.fragmentFunction = frag;
        MTLRenderPipelineColorAttachmentDescriptor *color = pd.colorAttachments[0];
        color.pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
        color.blendingEnabled = YES;
        color.sourceRGBBlendFactor = MTLBlendFactorOne;
        color.sourceAlphaBlendFactor = MTLBlendFactorOne;
        color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSource1Alpha;
        color.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSource1Alpha;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [m->device newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!pso) {
            copy_shader_diag(err.localizedDescription.UTF8String, err_buf, err_cap);
            return false;
        }
        pthread_mutex_lock(&m->pso_mu);
        m->materials.state[slot - 1u] = pso;
        m->materials.any = true;
        atomic_store(&m->offscreen_fresh, false);
        pthread_mutex_unlock(&m->pso_mu);
        return true;
    }
}

static inline uint32_t quad_material_slot(uint32_t kind) {
    if (kind > UI_QUAD_MATERIAL_BASE && kind <= UI_QUAD_MATERIAL_BASE + UI_MAX_MATERIALS) {
        return kind - UI_QUAD_MATERIAL_BASE;
    }
    return 0u;
}

static void draw_quads_range(
    id<MTLRenderCommandEncoder> enc,
    const QuadInst *quads,
    id<MTLBuffer> quad_buf,
    id<MTLBuffer> clip_buf,
    const FrameUniforms *u,
    id<MTLRenderPipelineState> default_pso,
    const UiMaterialPipelines *mats,
    uint32_t start,
    uint32_t count
) {
    if (count == 0u) return;
    [enc setVertexBuffer:quad_buf offset:0 atIndex:0];
    [enc setVertexBytes:u length:sizeof(*u) atIndex:1];
    [enc setFragmentBuffer:quad_buf offset:0 atIndex:0];
    [enc setFragmentBytes:u length:sizeof(*u) atIndex:1];
    [enc setFragmentBuffer:clip_buf offset:0 atIndex:2];
    if (!mats || !mats->any) {
        [enc setRenderPipelineState:default_pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:count baseInstance:start];
        return;
    }
    id<MTLRenderPipelineState> bound = nil;
    uint32_t run_start = start;
    uint32_t limit = start + count;
    while (run_start < limit) {
        uint32_t s0 = quad_material_slot(quads[run_start].kind);
        id<MTLRenderPipelineState> pso = (s0 > 0u && mats->state[s0 - 1u]) ? mats->state[s0 - 1u] : default_pso;
        uint32_t run_end = run_start + 1u;
        while (run_end < limit) {
            uint32_t sn = quad_material_slot(quads[run_end].kind);
            id<MTLRenderPipelineState> npso = (sn > 0u && mats->state[sn - 1u]) ? mats->state[sn - 1u] : default_pso;
            if (npso != pso) break;
            run_end++;
        }
        if (pso != bound) {
            [enc setRenderPipelineState:pso];
            bound = pso;
        }
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:run_end - run_start baseInstance:run_start];
        run_start = run_end;
    }
}
bool ui_metal_reload_shaders_from_source(UiMetal *m, const char *msl_src, size_t len, char *err_buf, size_t err_cap) {
    if (err_buf && err_cap > 0) err_buf[0] = '\0';
    if (!m || !m->device || !m->pso_mu_init) {
        copy_shader_diag("renderer unavailable", err_buf, err_cap);
        return false;
    }
    pthread_mutex_lock(&m->pso_mu);
    uint64_t my_seq = ++m->shader_reload_req_seq;
    m->shader_reload_state = 1u;
    pthread_mutex_unlock(&m->pso_mu);
    char diag[512] = { 0 };
    UiMetalPipelines cand = {0};
    uint64_t t0 = now_ns(m);
    bool ok = false;
    @autoreleasepool {
        ok = build_ui_pipelines(m->device, msl_src, len, &cand, diag, sizeof(diag));
    }
    uint32_t elapsed_ms = (uint32_t)((now_ns(m) - t0) / 1000000uLL);
    if (!ok && err_buf && err_cap > 0) strlcpy(err_buf, diag, err_cap);
    void (*cb)(void *) = NULL;
    void *ctx = NULL;
    pthread_mutex_lock(&m->pso_mu);
    if (!atomic_load(&m->shader_shutdown) && my_seq == m->shader_reload_req_seq) {
        apply_compiled_ui_pipelines_locked(m, ok, &cand, elapsed_ms, diag);
        cb = m->shader_ready_cb;
        ctx = m->shader_ready_ctx;
    }
    pthread_mutex_unlock(&m->pso_mu);
    if (cb) cb(ctx);
    return ok;
}

bool ui_metal_reload_shaders_async(UiMetal *m, const uint8_t *msl_src, uint64_t len) {
    if (!m || !m->device || !m->pso_mu_init || !msl_src || len == 0 || len > (8u << 20)) return false;
    if (atomic_load(&m->shader_shutdown)) return false;
    NSData *payload = [NSData dataWithBytes:msl_src length:(NSUInteger)len];
    if (!payload) return false;

    pthread_mutex_lock(&m->pso_mu);
    if (atomic_load(&m->shader_shutdown)) {
        pthread_mutex_unlock(&m->pso_mu);
        return false;
    }
    if (!m->shader_reload_q) {
        dispatch_queue_attr_t qattr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
        m->shader_reload_q = dispatch_queue_create("blood.ui.shader-reload", qattr);
    }
    dispatch_queue_t rq = m->shader_reload_q;
    uint64_t my_seq = ++m->shader_reload_req_seq;
    m->shader_reload_state = 1u;
    pthread_mutex_unlock(&m->pso_mu);
    if (!rq) return false;

    id<MTLDevice> dev = m->device;
    dispatch_async(rq, ^{
        @autoreleasepool {
            if (atomic_load(&m->shader_shutdown)) return;
            pthread_mutex_lock(&m->pso_mu);
            bool superseded = (my_seq < m->shader_reload_req_seq);
            pthread_mutex_unlock(&m->pso_mu);
            if (superseded) return;

            char diag[512] = { 0 };
            UiMetalPipelines cand = {0};
            uint64_t t0 = now_ns(m);
            bool ok = build_ui_pipelines(dev, (const char *)payload.bytes, payload.length, &cand, diag, sizeof(diag));
            uint32_t elapsed_ms = (uint32_t)((now_ns(m) - t0) / 1000000uLL);

            void (*cb)(void *) = NULL;
            void *ctx = NULL;
            pthread_mutex_lock(&m->pso_mu);
            if (!atomic_load(&m->shader_shutdown) && my_seq == m->shader_reload_req_seq) {
                apply_compiled_ui_pipelines_locked(m, ok, &cand, elapsed_ms, diag);
                cb = m->shader_ready_cb;
                ctx = m->shader_ready_ctx;
            }
            pthread_mutex_unlock(&m->pso_mu);
            if (cb) cb(ctx);
        }
    });
    return true;
}

uint64_t ui_metal_shader_reload_status(UiMetal *m, uint8_t *msg_out, uint64_t msg_cap) {
    if (!m || !m->pso_mu_init) return 0;
    pthread_mutex_lock(&m->pso_mu);
    uint32_t gen = (uint32_t)(m->shader_reload_gen & 0xFFFFFFFFuLL);
    uint64_t st  = (uint64_t)(m->shader_reload_state & 0xFu);
    uint64_t ms  = (uint64_t)(m->shader_reload_ms > 0xFFFFu ? 0xFFFFu : m->shader_reload_ms);
    size_t n = strlen(m->shader_reload_msg);
    if (n > 0xFFFu) n = 0xFFFu;
    if (msg_out && msg_cap > 0) {
        if (n > (size_t)msg_cap) n = (size_t)msg_cap;
        if (n > 0) memcpy(msg_out, m->shader_reload_msg, n);
    } else {
        n = 0;
    }
    pthread_mutex_unlock(&m->pso_mu);
    return (uint64_t)gen | (st << 32) | (ms << 36) | ((uint64_t)n << 52);
}

// One separable blur direction: src into dst with taps step apart (in uv units).
static bool encode_blur_pass(id<MTLRenderPipelineState> blur_pso, id<MTLCommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> dst, float step_x, float step_y) {
    MTLRenderPassDescriptor *bp = [MTLRenderPassDescriptor renderPassDescriptor];
    bp.colorAttachments[0].texture = dst;
    bp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    bp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> be = [cb renderCommandEncoderWithDescriptor:bp];
    if (!be) return false;
    float step[2] = { step_x, step_y };
    [be setRenderPipelineState:blur_pso];
    [be setFragmentTexture:src atIndex:0];
    [be setFragmentBytes:step length:sizeof(step) atIndex:0];
    [be drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [be endEncoding];
    return true;
}

// On an Apple Silicon Mac with one built-in GPU, enumeration avoids the cost
// of default device selection. Keep the OS choice on multi-GPU machines,
// for headless/external devices, and on platforms without MTLCopyAllDevices.
static id<MTLDevice> ui_default_device(void) {
#if TARGET_OS_OSX && defined(__arm64__)
    @autoreleasepool {
        NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
        if (devices.count == 1) {
            id<MTLDevice> only = devices.firstObject;
            if (!only.isHeadless && !only.isRemovable) return only;
        }
    }
#endif
    return MTLCreateSystemDefaultDevice();
}

UiMetal *ui_metal_create(void *ca_metal_layer_or_null, uint32_t width_pt, uint32_t height_pt, float scale, bool headless) {
    UiMetal *m = calloc(1, sizeof(UiMetal));
    if (!m) return NULL;
    if (mach_timebase_info(&m->tb) != KERN_SUCCESS || m->tb.numer == 0 || m->tb.denom == 0) {
        m->tb.numer = 1;
        m->tb.denom = 1;
    }
    m->width_pt = width_pt;
    m->height_pt = height_pt;
    m->scale = (isfinite(scale) && scale > 0.0f) ? scale : 2.0f;
    m->headless = headless;
    m->shelf_x = 1; m->shelf_y = 1; m->shelf_h = 0;
    m->icon_shelf_x = 2; m->icon_shelf_y = 2; m->icon_shelf_h = 0;
    atomic_init(&m->offscreen_fresh, false);
    atomic_init(&m->readback_depth, 0u);
    atomic_init(&m->icon_shutdown, false);
    atomic_init(&m->shader_shutdown, false);
    if (pthread_mutex_init(&m->icon_mu, NULL) != 0) { free(m); return NULL; }
    if (pthread_mutex_init(&m->post_pass_mu, NULL) != 0) { pthread_mutex_destroy(&m->icon_mu); free(m); return NULL; }
    if (pthread_mutex_init(&m->pso_mu, NULL) != 0) {
        pthread_mutex_destroy(&m->post_pass_mu);
        pthread_mutex_destroy(&m->icon_mu);
        free(m);
        return NULL;
    }
    m->icon_mu_init = true;
    m->pso_mu_init = true;

    m->device = ui_default_device();
    if (!m->device) { ui_metal_destroy(m); return NULL; }
    m->queue = [m->device newCommandQueue];
    m->inflight = dispatch_semaphore_create(RING_COUNT);
    if (!m->queue || !m->inflight) {
        fprintf(stderr, "ui metal: no command queue or frame semaphore\n");
        ui_metal_destroy(m);
        return NULL;
    }

    for (uint32_t i = 0; i < RING_COUNT; i++) {
        m->gpu_done[i] = dispatch_group_create();
        if (!m->gpu_done[i]) { ui_metal_destroy(m); return NULL; }
    }
    char init_diag[512] = { 0 };
    if (!open_ui_pipelines(m, init_diag, sizeof(init_diag))) {
        fprintf(stderr, "ui metal PSO error: %s\n", init_diag[0] ? init_diag : "unknown");
        ui_metal_destroy(m);
        return NULL;
    }

    if (headless) {
        create_offscreen_texture(m);
        if (!m->offscreen_tex) {
            fprintf(stderr, "ui metal: no offscreen render target\n");
            ui_metal_destroy(m);
            return NULL;
        }
    } else if (ca_metal_layer_or_null) {
        m->layer = (__bridge CAMetalLayer *)ca_metal_layer_or_null;
        m->layer.device = m->device;
        m->layer.pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
        // Framebuffer-only until a frame first frosts: the blur reads the drawable, and a drawable
        // still framebuffer-only skips its frost (ui_metal_render) rather than fault.
        m->layer.framebufferOnly = YES;
        m->layer.opaque = NO;
        // Match the launcher palette, icon rasters and offscreen PNG color space.
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
        if (srgb) { m->layer.colorspace = srgb; CGColorSpaceRelease(srgb); }
        m->layer.contentsScale = m->scale;
        m->layer.drawableSize = CGSizeMake(width_pt * m->scale, height_pt * m->scale);
        m->layer.maximumDrawableCount = 3;
    } else {
        // A windowed renderer without a drawable layer can never present a frame.
        fprintf(stderr, "ui metal: windowed renderer without a CAMetalLayer\n");
        ui_metal_destroy(m);
        return NULL;
    }
    return m;
}

void ui_metal_resize(UiMetal *m, uint32_t width_pt, uint32_t height_pt, float scale) {
    if (!m) return;
    float next_scale = (isfinite(scale) && scale > 0.0f) ? scale : m->scale;
    if (width_pt == m->width_pt && height_pt == m->height_pt && next_scale == m->scale) return;
    if (next_scale != m->scale) {
        // A glyph raster is keyed by size, weight, glyph and subpixel bin, never by the backing
        // scale, so 1x texels would be drawn half size on a 2x display: rebuild the atlas on the
        // next frame, through the same GPU-idle gate an exhausted atlas uses.
        m->atlas_full = true;
        if (m->icon_atlas_tex) m->icon_atlas_full = true;
        m->scale = next_scale;
        txb_frame_cache_clear(m);
    }
    m->width_pt = width_pt;
    m->height_pt = height_pt;
    atomic_store(&m->offscreen_fresh, false);
    m->last_frame.valid = false;
    if (m->headless) {
        create_offscreen_texture(m);
    } else {
        m->offscreen_tex = nil;
        if (m->layer) {
            m->layer.contentsScale = m->scale;
            m->layer.drawableSize = CGSizeMake(width_pt * m->scale, height_pt * m->scale);
        }
        if (m->overlay_layer) {
            m->overlay_layer.contentsScale = m->scale;
            m->overlay_layer.drawableSize = CGSizeMake(width_pt * m->scale, height_pt * m->scale);
        }
    }
}

// The texture image id `img` names: an uploaded image, or IMAGE_EXTERNAL and a bound external slot.
static id<MTLTexture> image_texture(UiMetal *m, uint32_t img, uint32_t *texels) {
    *texels = 0u;
    if ((img & UI_IMAGE_EXTERNAL) != 0u) {
        uint32_t slot = img & ~UI_IMAGE_EXTERNAL;
        if (slot < 1 || slot > UI_MAX_EXTERNAL) return nil;
        *texels = m->ext_premul[slot - 1] ? 1u : 0u;
        return m->externals[slot - 1];
    }
    if (img < 1 || img > MAX_IMAGES) return nil;
    // blood_ui_image uploads straight-alpha sRGB RGBA8; image_fs converts to Display P3.
    *texels = 2u;
    return m->images[img - 1];
}

// Draws `count` image instances from `first` in `buf`, one draw per run of instances naming the
// same image; an instance whose image is not uploaded, or whose external slot is unbound, draws nothing.
static void draw_images(UiMetal *m, id<MTLRenderPipelineState> image_pso, id<MTLRenderCommandEncoder> enc, id<MTLBuffer> buf, const ImageInst *insts, uint32_t first, uint32_t count, id<MTLBuffer> clips_buf, const FrameUniforms *u) {
    if (count == 0) return;
    [enc setRenderPipelineState:image_pso];
    [enc setVertexBuffer:buf offset:0 atIndex:0];
    [enc setVertexBytes:u length:sizeof(*u) atIndex:1];
    [enc setFragmentBuffer:buf offset:0 atIndex:0];
    [enc setFragmentBuffer:clips_buf offset:0 atIndex:2];
    [enc setFragmentBytes:u length:sizeof(*u) atIndex:3];
    uint32_t i = first;
    uint32_t end = first + count;
    while (i < end) {
        uint32_t img = insts[i].image;
        uint32_t j = i + 1;
        while (j < end && insts[j].image == img) j++;
        uint32_t premul = 0u;
        id<MTLTexture> tex = image_texture(m, img, &premul);
        if (tex) {
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentBytes:&premul length:sizeof(premul) atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:j - i baseInstance:i];
        }
        i = j;
    }
}

static void draw_tris(UiMetal *m, id<MTLRenderPipelineState> tri_pso, id<MTLRenderCommandEncoder> enc, uint32_t ri, uint32_t start, uint32_t count, const FrameUniforms *u) {
    if (count == 0) return;
    [enc setRenderPipelineState:tri_pso];
    [enc setVertexBuffer:m->slots[ri].tris.buffer offset:0 atIndex:0];
    [enc setVertexBytes:u length:sizeof(*u) atIndex:1];
    [enc setFragmentBuffer:m->slots[ri].tris.buffer offset:0 atIndex:0];
    [enc setFragmentBytes:u length:sizeof(*u) atIndex:1];
    [enc setFragmentBuffer:m->slots[ri].clips.buffer offset:0 atIndex:2];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:count baseInstance:start];
}

static void draw_strokes(UiMetal *m, id<MTLRenderPipelineState> stroke_pso, id<MTLRenderCommandEncoder> enc, uint32_t ri, uint32_t start, uint32_t count, const FrameUniforms *u) {
    if (count == 0) return;
    [enc setRenderPipelineState:stroke_pso];
    [enc setVertexBuffer:m->slots[ri].strokes.buffer offset:0 atIndex:0];
    [enc setVertexBytes:u length:sizeof(*u) atIndex:1];
    [enc setFragmentBuffer:m->slots[ri].strokes.buffer offset:0 atIndex:0];
    [enc setFragmentBytes:u length:sizeof(*u) atIndex:1];
    [enc setFragmentBuffer:m->slots[ri].clips.buffer offset:0 atIndex:2];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:count baseInstance:start];
}

uint64_t ui_metal_render(
    UiMetal *m,
    const QuadInst *quads, uint32_t quad_count,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint32_t stroke_count,
    const ImageInst *images, uint32_t image_count,
    bool sync_transaction,
    float sidebar_w_pt
) {
    return ui_metal_render_frame(
        m, quads, quad_count, NULL, 0, NULL, 0, runs, run_count, text_bytes, text_len,
        strokes, stroke_count, images, image_count, NULL, 0, sync_transaction, sidebar_w_pt, UI_METAL_WINDOW
    );
}

static bool rect_encloses(const blood_f32x4 r, float x0, float y0, float x1, float y1) {
    const float eps = 1e-3f;
    return r[2] > 0.0f && r[3] > 0.0f &&
           r[0] <= x0 + eps && r[1] <= y0 + eps &&
           r[0] + r[2] >= x1 - eps && r[1] + r[3] >= y1 - eps;
}

static bool quad_encloses_unclipped(const QuadInst *q, float x0, float y0, float x1, float y1) {
    if ((q->flags & 32u) != 0u) return false;
    if (!rect_encloses(q->rect, x0, y0, x1, y1)) return false;
    const blood_f32x4 c = q->clip;
    if (c[0] != 0.0f || c[1] != 0.0f || c[2] != 0.0f || c[3] != 0.0f) {
        if (!rect_encloses(c, x0, y0, x1, y1)) return false;
    }
    return true;
}

static float quad_max_radius(const QuadInst *q) {
    return fmaxf(fmaxf((float)q->radii[0], (float)q->radii[1]),
                 fmaxf((float)q->radii[2], (float)q->radii[3]));
}

static bool quad_hits_strip(const QuadInst *q, float x0, float y0, float x1, float y1) {
    if (q->kind == 0u && (float)q->fill[3] <= 0.0005f &&
        ((float)q->border[0] <= 0.01f || (float)q->second_ink[3] <= 0.001f) &&
        ((float)q->shadow[0] <= 0.01f || (float)q->shadow[3] <= 0.001f)) {
        return false;
    }
    if ((q->flags & 32u) == 0u) {
        const blood_f32x4 c = q->clip;
        if (c[0] != 0.0f || c[1] != 0.0f || c[2] != 0.0f || c[3] != 0.0f) {
            if (!(c[2] > 0.0f) || !(c[3] > 0.0f) ||
                c[0] + c[2] < x0 || c[0] > x1 || c[1] + c[3] < y0 || c[1] > y1) {
                return false;
            }
        }
    }
    float pad = 0.0f;
    if (q->kind == 0u && (float)q->shadow[0] > 0.01f && (float)q->shadow[3] > 0.001f) {
        pad = (float)q->shadow[0] * 2.4f + fabsf((float)q->shadow[1]) + 2.0f;
    }
    return q->rect[0] + q->rect[2] + pad >= x0 && q->rect[0] - pad <= x1 &&
           q->rect[1] + q->rect[3] + pad >= y0 && q->rect[1] - pad <= y1;
}

// Locate the enclosing base-layer QUAD_GLASS with active edge glow for a scroll-edge frost band.
// Sets *out_under to the exact premultiplied backing color under it when the band's left gutter
// contains only that glass quad (and plain full-coverage backing rects), or w = -1 so fs_frosted
// un-composites the glow from the sampled gutter texel instead.
static void frost_panel_glass(
    const QuadInst *qdst, uint32_t base_q_end,
    const ImageInst *idst, uint32_t base_i_count,
    const TriInst *tdst, uint32_t base_t_count,
    const FrostUniforms *band,
    QuadInst *out_q, blood_f32x4 *out_under
) {
    memset(out_q, 0, sizeof(*out_q));
    *out_under = (blood_f32x4){ 0.0f, 0.0f, 0.0f, -1.0f };
    if (!qdst || base_q_end == 0u) return;

    float bx0 = fmaxf(band->rect[0], 0.0f);
    float by0 = fmaxf(band->rect[1], 0.0f);
    float bx1 = fminf(band->rect[0] + band->rect[2], band->viewport_pt[0]);
    float by1 = fminf(band->rect[1] + band->rect[3], band->viewport_pt[1]);
    if (!(bx1 > bx0) || !(by1 > by0)) return;

    int32_t gi = -1;
    for (uint32_t i = 0; i < base_q_end; i++) {
        const QuadInst *q = &qdst[i];
        if (q->kind == 2u && quad_encloses_unclipped(q, bx0, by0, bx1, by1)) {
            if ((float)q->border[2] > 0.0005f || (float)q->fill[3] >= 0.995f) {
                gi = (int32_t)i;
            }
        } else if (q->kind == 0u && (float)q->fill[3] >= 0.995f &&
                   quad_max_radius(q) <= 0.01f &&
                   quad_encloses_unclipped(q, bx0, by0, bx1, by1)) {
            gi = -1;
        }
    }
    if (gi < 0 || !((float)qdst[gi].border[2] > 0.0005f)) return;

    const QuadInst *gq = &qdst[gi];
    *out_q = *gq;

    float gx = band->rect[0] + fminf(5.0f, band->rect[2] * 0.5f);
    float gx0 = gx - 0.5f, gx1 = gx + 0.5f;
    float g_rad = quad_max_radius(gq);
    blood_f32x4 under = { 0.0f, 0.0f, 0.0f, 0.0f };
    bool exact = true;
    for (uint32_t i = 0; i < (uint32_t)gi; i++) {
        const QuadInst *q = &qdst[i];
        if (!quad_hits_strip(q, gx0, by0, gx1, by1)) continue;
        bool no_border = (float)q->border[0] <= 0.01f || (float)q->second_ink[3] <= 0.001f;
        float qr = quad_max_radius(q);
        bool covers = (qr <= 0.01f && quad_encloses_unclipped(q, bx0, by0, bx1, by1)) ||
                      (qr <= g_rad + 0.5f && quad_encloses_unclipped(q, gq->rect[0], gq->rect[1],
                                                                     gq->rect[0] + gq->rect[2],
                                                                     gq->rect[1] + gq->rect[3]));
        if (q->kind == 0u && no_border && covers) {
            float fr = (float)q->fill[0], fg = (float)q->fill[1];
            float fb = (float)q->fill[2], fa = fminf(fmaxf((float)q->fill[3], 0.0f), 1.0f);
            float inv = 1.0f - fa;
            under = (blood_f32x4){ fr + under[0] * inv, fg + under[1] * inv,
                                   fb + under[2] * inv, fa + under[3] * inv };
        } else {
            exact = false;
            break;
        }
    }
    float glow_scale = 1.0f;
    for (uint32_t i = (uint32_t)gi + 1u; i < base_q_end; i++) {
        const QuadInst *q = &qdst[i];
        if (!quad_hits_strip(q, gx0, by0, gx1, by1)) continue;
        exact = false;
        if (q->kind == 0u && quad_max_radius(q) <= 0.01f &&
            quad_encloses_unclipped(q, bx0, by0, bx1, by1)) {
            float fa = fminf(fmaxf((float)q->fill[3], 0.0f), 1.0f);
            glow_scale *= (1.0f - fa);
        }
    }
    if (!exact && glow_scale < 1.0f) {
        out_q->border[2] = (_Float16)((float)out_q->border[2] * glow_scale);
    }
    if (exact && idst) {
        for (uint32_t i = 0; i < base_i_count; i++) {
            const blood_f32x4 r = idst[i].rect;
            if (r[0] + r[2] >= gx0 && r[0] <= gx1 && r[1] + r[3] >= by0 && r[1] <= by1) {
                exact = false;
                break;
            }
        }
    }
    if (exact && tdst) {
        for (uint32_t i = 0; i < base_t_count; i++) {
            const TriInst *t = &tdst[i];
            float tx0 = fminf(t->a[0], fminf(t->b[0], t->c[0]));
            float tx1 = fmaxf(t->a[0], fmaxf(t->b[0], t->c[0]));
            float ty0 = fminf(t->a[1], fminf(t->b[1], t->c[1]));
            float ty1 = fmaxf(t->a[1], fmaxf(t->b[1], t->c[1]));
            if (tx1 >= gx0 && tx0 <= gx1 && ty1 >= by0 && ty0 <= by1) {
                exact = false;
                break;
            }
        }
    }
    if (exact) *out_under = under;
}

static bool encode_frame_passes(
    UiMetal *m,
    id<MTLCommandBuffer> cb,
    id<MTLTexture> target_tex,
    id<MTLTexture> overlay_tex,
    bool skip_overlay,
    const UiLastFrame *f,
    bool post_pass_on
) {
    uint32_t ri = f->ri;
    const QuadInst *qdst = m->slots[ri].quads.items;
    const ImageInst *idst = m->slots[ri].images.items;
    if (!target_tex) return false;
    FrameUniforms u = f->uniforms;

    UiMetalPipelines psos = {0};
    UiMaterialPipelines mats = {0};
    bool split_overlay = overlay_tex != nil;
    // Skip cross-view blur when the overlay renders into its own transparent layer above sibling NSViews.
    bool frost = !split_overlay && !skip_overlay && f->frost_n && !target_tex.framebufferOnly;
    if (!frame_pipelines(m, f, frost, &psos)) return false;
    if (m->pso_mu_init) {
        pthread_mutex_lock(&m->pso_mu);
        mats = m->materials;
        pthread_mutex_unlock(&m->pso_mu);
    }

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = target_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    // Clear to alpha=0 so macOS NSVisualEffectView vibrancy shines through sidebar!
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) return false;
    bind_glyph_proj_px(enc, target_tex, &u);

    draw_quads_range(enc, qdst, m->slots[ri].quads.buffer, m->slots[ri].clips.buffer, &u, psos.state[PIPE_QUAD], &mats, 0u, f->base_q_end);
    draw_tris(m, psos.state[PIPE_TRI], enc, ri, 0, f->base_t_count, &u);
    draw_images(m, psos.state[PIPE_IMAGE], enc, m->slots[ri].images.buffer, idst, 0, f->base_i_count, m->slots[ri].clips.buffer, &u);
    draw_strokes(m, psos.state[PIPE_STROKE], enc, ri, 0, f->base_s_count, &u);
    if (f->base_ic_count > 0 && m->icon_atlas_tex) {
        [enc setRenderPipelineState:psos.state[PIPE_ICON]];
        [enc setVertexBuffer:m->slots[ri].icons.buffer offset:0 atIndex:0];
        [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
        [enc setFragmentBytes:&u length:sizeof(u) atIndex:1];
        [enc setFragmentTexture:m->icon_atlas_tex atIndex:0];
        [enc setFragmentBuffer:m->slots[ri].clips.buffer offset:0 atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:f->base_ic_count baseInstance:0];
    }
    if (f->base_g_count > 0 && m->atlas_tex) {
        [enc setRenderPipelineState:psos.state[f->base_g_blur ? PIPE_GLYPH_BLUR : PIPE_GLYPH]];
        [enc setVertexBuffer:m->slots[ri].glyphs.buffer offset:0 atIndex:0];
        [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
        [enc setFragmentBytes:&u length:sizeof(u) atIndex:1];
        [enc setFragmentBuffer:m->slots[ri].clips.buffer offset:0 atIndex:2];
        draw_glyphs(m, enc, ri, 0, f->base_g_count);
    }
    if (frost) {
        [enc endEncoding];
        enc = nil;
        // Scroll bands sample the base at native resolution. The first pass
        // writes only those bands; the return pass reads within the same x span.
        bool has_panel = false, has_scroll = false;
        for (uint32_t i = 0; i < f->frost_n; i++) {
            if (f->frost[i].squircle & 6u) has_scroll = true;
            else has_panel = true;
        }
        bool painted = false;
        if (has_scroll) {
            if (!m->scroll_tex || m->scroll_tex.width != target_tex.width || m->scroll_tex.height != target_tex.height) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:target_tex.pixelFormat
                    width:target_tex.width height:target_tex.height mipmapped:NO];
                td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                td.storageMode = MTLStorageModePrivate;
                m->scroll_tex = [m->device newTextureWithDescriptor:td];
            }
            if (m->scroll_tex) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = m->scroll_tex;
                rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> edge = [cb renderCommandEncoderWithDescriptor:rp];
                if (edge) {
                    [edge setRenderPipelineState:psos.state[PIPE_SCROLL]];
                    [edge setFragmentTexture:target_tex atIndex:0];
                    for (uint32_t i = 0; i < f->frost_n; i++) {
                        const FrostUniforms *band = &f->frost[i];
                        if (!(band->squircle & 6u)) continue;
                        [edge setVertexBytes:band length:sizeof(*band) atIndex:0];
                        [edge setFragmentBytes:band length:sizeof(*band) atIndex:0];
                        [edge drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    }
                    [edge endEncoding];
                    painted = true;
                }
            }
        }
        bool blurred = false;
        if (has_panel && ensure_blur_textures(m)) {
            float sx = 1.0f / (float)m->blur_w;
            float sy = 1.0f / (float)m->blur_h;
            blurred = encode_blur_pass(psos.state[PIPE_BLUR], cb, target_tex, m->blur_tex_a, 1.5f * sx, 0.0f)
                && encode_blur_pass(psos.state[PIPE_BLUR], cb, m->blur_tex_a, m->blur_tex_b, 0.0f, 1.5f * sy)
                && encode_blur_pass(psos.state[PIPE_BLUR], cb, m->blur_tex_b, m->blur_tex_a, 3.2f * sx, 0.0f)
                && encode_blur_pass(psos.state[PIPE_BLUR], cb, m->blur_tex_a, m->blur_tex_b, 0.0f, 3.2f * sy)
                && encode_blur_pass(psos.state[PIPE_BLUR], cb, m->blur_tex_b, m->blur_tex_a, 6.0f * sx, 0.0f)
                && encode_blur_pass(psos.state[PIPE_BLUR], cb, m->blur_tex_a, m->blur_tex_b, 0.0f, 6.0f * sy);
        }
        MTLRenderPassDescriptor *op = [MTLRenderPassDescriptor renderPassDescriptor];
        op.colorAttachments[0].texture = target_tex;
        op.colorAttachments[0].loadAction = MTLLoadActionLoad;
        op.colorAttachments[0].storeAction = MTLStoreActionStore;
        enc = [cb renderCommandEncoderWithDescriptor:op];
        if (!enc) return false;
        bind_glyph_proj_px(enc, target_tex, &u);
        if (blurred || painted) {
            const TriInst *tdst = m->slots[ri].tris.items;
            [enc setRenderPipelineState:psos.state[PIPE_FROST]];
            for (uint32_t i = 0; i < f->frost_n; i++) {
                const bool scroll = (f->frost[i].squircle & 6u) != 0;
                if (scroll ? !painted : !blurred) continue;
                QuadInst glow_q;
                blood_f32x4 glow_under = { 0.0f, 0.0f, 0.0f, -1.0f };
                if (scroll) {
                    frost_panel_glass(qdst, f->base_q_end, idst, f->base_i_count,
                                      tdst, f->base_t_count, &f->frost[i], &glow_q, &glow_under);
                } else {
                    memset(&glow_q, 0, sizeof(glow_q));
                }
                [enc setFragmentTexture:(scroll ? m->scroll_tex : m->blur_tex_b) atIndex:0];
                [enc setVertexBytes:&f->frost[i] length:sizeof(f->frost[i]) atIndex:0];
                [enc setFragmentBytes:&f->frost[i] length:sizeof(f->frost[i]) atIndex:0];
                [enc setFragmentBytes:&glow_q length:sizeof(glow_q) atIndex:1];
                [enc setFragmentBytes:&glow_under length:sizeof(glow_under) atIndex:2];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
        }
    }
    if (split_overlay) {
        [enc endEncoding];
        enc = nil;
        MTLRenderPassDescriptor *orpd = [MTLRenderPassDescriptor renderPassDescriptor];
        orpd.colorAttachments[0].texture = overlay_tex;
        orpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        orpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        orpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
        enc = [cb renderCommandEncoderWithDescriptor:orpd];
        if (!enc) return false;
        bind_glyph_proj_px(enc, overlay_tex, &u);
    }
    if (!skip_overlay) {
        draw_quads_range(enc, qdst, m->slots[ri].quads.buffer, m->slots[ri].clips.buffer, &u, psos.state[PIPE_QUAD], &mats, f->ov_q_start, f->ov_q_count);
        draw_tris(m, psos.state[PIPE_TRI], enc, ri, f->base_t_count, f->ov_t_count, &u);
        draw_images(m, psos.state[PIPE_IMAGE], enc, m->slots[ri].images.buffer, idst, f->base_i_count, f->ov_i_count, m->slots[ri].clips.buffer, &u);
        draw_strokes(m, psos.state[PIPE_STROKE], enc, ri, f->ov_s_start, f->ov_s_count, &u);
        if (f->ov_ic_count > 0 && m->icon_atlas_tex) {
            [enc setRenderPipelineState:psos.state[PIPE_ICON]];
            [enc setVertexBuffer:m->slots[ri].icons.buffer offset:0 atIndex:0];
            [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
            [enc setFragmentBytes:&u length:sizeof(u) atIndex:1];
            [enc setFragmentTexture:m->icon_atlas_tex atIndex:0];
            [enc setFragmentBuffer:m->slots[ri].clips.buffer offset:0 atIndex:2];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:f->ov_ic_count baseInstance:f->ov_ic_start];
        }
        if (f->ov_g_count > 0 && m->atlas_tex) {
            [enc setRenderPipelineState:psos.state[f->ov_g_blur ? PIPE_GLYPH_BLUR : PIPE_GLYPH]];
            [enc setVertexBuffer:m->slots[ri].glyphs.buffer offset:0 atIndex:0];
            [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
            [enc setFragmentBytes:&u length:sizeof(u) atIndex:1];
            [enc setFragmentBuffer:m->slots[ri].clips.buffer offset:0 atIndex:2];
            draw_glyphs(m, enc, ri, f->ov_g_start, f->ov_g_count);
        }
    }
    [enc endEncoding];

    pthread_mutex_lock(&m->post_pass_mu);
    if (post_pass_on && m->post_pass_fn && target_tex) {
        m->post_pass_fn(
            m->post_pass_ctx,
            (__bridge void *)m->device,
            (__bridge void *)cb,
            (__bridge void *)target_tex,
            m->width_pt,
            m->height_pt,
            m->scale
        );
    }
    pthread_mutex_unlock(&m->post_pass_mu);
#if !TARGET_OS_IOS
    if (target_tex == m->offscreen_tex && !m->device.hasUnifiedMemory) {
        id<MTLBlitCommandEncoder> sblit = [cb blitCommandEncoder];
        if (sblit) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            [sblit synchronizeResource:target_tex];
#pragma clang diagnostic pop
            [sblit endEncoding];
        }
    }
#endif
    return true;
}

// Zero selects the latest submission. A reused slot is proof its previous
// ticket finished: a group is never entered until the prior leave.
uint64_t ui_metal_gpu_fence(UiMetal *m, uint64_t ticket) {
    if (!m) return 0;
    if (!ticket) ticket = m->gpu_serial;
    for (uint32_t i = 0; i < RING_COUNT; i++) {
        if (m->gpu_ticket[i] == ticket)
            return dispatch_group_wait(m->gpu_done[i], DISPATCH_TIME_NOW) == 0 ? 0 : ticket;
    }
    return 0;
}

// Only after taking an in-flight permit. A failed encode keeps the slot free;
// pending blits still mark the atlas for reset before its next use.
static uint64_t drop_frame(UiMetal *m) {
    m->icon_stage_dst = NULL;
    m->glyph_stage_dst = NULL;
    m->dropped_frames++;
    dispatch_semaphore_signal(m->inflight);
    return 0;
}

// The host only borrows the input slices. Every submitted instance belongs
// to this frame's ring slot.
uint64_t ui_metal_render_frame(
    UiMetal *m,
    const QuadInst *quads, uint32_t quad_count,
    const TriInst *tris, uint32_t tri_count,
    const IconRun *icons, uint32_t icon_count,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint32_t stroke_count,
    const ImageInst *images, uint32_t image_count,
    const ClipRect *clips, uint32_t clip_count,
    bool sync_transaction,
    float sidebar_w_pt,
    UiMetalTarget target
) {
    if (!m) return 0;
    bool prewarm = target == UI_METAL_PREWARM;
    bool offscreen_only = target == UI_METAL_OFFSCREEN;
    // Without a queue and its permits every frame would wait forever for a signal nothing sends.
    if (!m->queue || !m->inflight) return 0;
    @autoreleasepool {
        // Icons or glyphs staged by a frame that never committed name unwritten atlas texels: start over.
        if (m->icon_upload_n > 0) m->icon_atlas_full = true;
        if (m->glyph_blit_n > 0) m->atlas_full = true;
        if (m->atlas_full || m->icon_atlas_full) {
            // Start an exhausted atlas over only with the GPU idle: take every permit, so no
            // submitted frame is still reading the texels this frame is about to overwrite. If the
            // GPU does not idle within FRAME_WAIT_NS, leave the atlas exhausted and drop this frame
            // rather than overwrite texels a live frame still samples.
            dispatch_time_t idle_by = dispatch_time(DISPATCH_TIME_NOW, (int64_t)FRAME_WAIT_NS);
            uint32_t held = 0;
            while (held < RING_COUNT && dispatch_semaphore_wait(m->inflight, idle_by) == 0) held++;
            for (uint32_t i = 0; i < held; i++) dispatch_semaphore_signal(m->inflight);
            if (held < RING_COUNT) {
                m->dropped_frames++;
                return 0;
            }
            if (m->atlas_full) {
                memset(m->glyph_map, 0, sizeof(m->glyph_map));
                m->shelf_x = 1; m->shelf_y = 1; m->shelf_h = 0;
                clear_font_ids(m);
                m->glyph_blit_n = 0;
                m->glyph_stage_used = 0;
                for (uint32_t i = 0; i < m->large_glyph_count; i++) m->large_glyph_tex[i] = nil;
                m->large_glyph_count = 0;
                m->large_glyph_bytes = 0;
                m->glyph_limit_reported = false;
                m->atlas_full = false;
                m->last_frame.valid = false;
                atomic_store(&m->offscreen_fresh, false);
            }
            if (m->icon_atlas_full) {
                memset(m->icon_map, 0, sizeof(m->icon_map));
                memset(m->icon_key_hashes, 0, sizeof(m->icon_key_hashes));
                m->icon_shelf_x = 2; m->icon_shelf_y = 2; m->icon_shelf_h = 0;
                clear_icon_atlas(m);
                m->icon_upload_n = 0;
                m->icon_stage_used = 0;
                if (m->icon_mu_init) {
                    pthread_mutex_lock(&m->icon_mu);
                    for (uint32_t i = 0; i < m->ready_count; i++) {
                        free(m->ready_icons[i].rgba);
                        m->ready_icons[i].rgba = NULL;
                    }
                    m->ready_count = 0;
                    m->inflight_icon_count = 0;
                    pthread_mutex_unlock(&m->icon_mu);
                }
                m->icon_atlas_full = false;
                m->last_frame.valid = false;
                atomic_store(&m->offscreen_fresh, false);
            }
        }
        // Three frames may be in flight; the fourth upload waits here for one to finish, but only
        // for FRAME_WAIT_NS: a GPU that has not completed a frame since then must not wedge the
        // render thread, so the frame is dropped and counted instead.
        if (dispatch_semaphore_wait(m->inflight, dispatch_time(DISPATCH_TIME_NOW, (int64_t)FRAME_WAIT_NS)) != 0) {
            m->dropped_frames++;
            return 0;
        }
        // The slot advances only after this frame's command buffer is committed: a frame that bails
        // out below hands its permit back, so its slot is free again, while advancing here wrapped a
        // fourth frame onto a slot the GPU was still reading.
        uint32_t ri = m->ring_ix;
        InstanceSlot *slot = &m->slots[ri];
        bool use_offscreen = !prewarm && (m->headless || offscreen_only);
        bool sidebar = use_offscreen && isfinite(sidebar_w_pt) && sidebar_w_pt > 0.0f;
        uint32_t sn = strokes ? stroke_count : 0u;
        uint32_t fb_cn = clips ? MIN(clip_count, MAX_CLIPS) : 0u;
        // Each shaped run appends at most one clip. Even unclipped strokes
        // and triangles require a bound clip buffer for their fragment shader.
        uint64_t clip_slots = (uint64_t)fb_cn + icon_count + run_count;
        if (!clip_slots && (quad_count || sidebar || image_count || tri_count || sn)) clip_slots = 1;
        if (!reserve_instances(m, &slot->quads, (uint64_t)quad_count + sidebar, sizeof(QuadInst), 1024) ||
            !reserve_instances(m, &slot->tris, tri_count, sizeof(TriInst), 256) ||
            !reserve_instances(m, &slot->icons, icon_count, sizeof(GlyphInst), 64) ||
            !reserve_instances(m, &slot->clips, MIN(clip_slots, MAX_CLIPS), sizeof(ClipRect), 64) ||
            !reserve_instances(m, &slot->strokes, sn, sizeof(StrokeInst), 256) ||
            !reserve_instances(m, &slot->images, image_count, sizeof(ImageInst), 64) ||
            (runs && run_count && !ensure_glyph_atlas(m))) {
            fprintf(stderr, "ui metal: could not allocate frame storage\n");
            m->dropped_quads += quad_count;
            return drop_frame(m);
        }
        if (icon_count > 0 && icons && !m->icon_atlas_tex) {
            (void)ensure_icon_atlas(m);
        }
        m->icon_stage_dst = (m->icon_atlas_tex && m->icon_stage[ri]) ? (uint8_t *)m->icon_stage[ri].contents : NULL;
        m->icon_stage_used = 0;
        m->icon_upload_n = 0;
        m->icon_stage_short = false;
        m->glyph_stage_dst = m->glyph_stage[ri] ? (uint8_t *)m->glyph_stage[ri].contents : NULL;
        m->glyph_stage_used = 0;
        m->glyph_blit_n = 0;
        flush_ready_icons(m);

        QuadInst *qdst = slot->quads.items;
        TriInst *tdst = slot->tris.items;
        GlyphInst *icdst = slot->icons.items;
        ClipRect *cdst = slot->clips.items;
        if (fb_cn == 0u && clip_slots > 0u && cdst) memset(cdst, 0, sizeof(ClipRect));
        StrokeInst *sdst = slot->strokes.items;
        ImageInst *idst = slot->images.items;
        uint32_t qn = 0;
        if (sidebar) {
            // In headless offscreen PNG mode, emulate dark frosted NSVisualEffectView behind sidebar.
            QuadInst bg;
            memset(&bg, 0, sizeof(bg));
            bg.rect[0] = 0.0f; bg.rect[1] = 0.0f; bg.rect[2] = sidebar_w_pt; bg.rect[3] = (float)m->height_pt;
            bg.fill[0] = (_Float16)srgb_to_lin(24);
            bg.fill[1] = (_Float16)srgb_to_lin(24);
            bg.fill[2] = (_Float16)srgb_to_lin(26);
            bg.fill[3] = (_Float16)1.0f;
            qdst[qn++] = bg;
        }
        // Partition quads into layer 0 (base window) and layer 1 (modal overlay/sheet).
        if (quads) {
            for (uint32_t i = 0; i < quad_count; i++) {
                if ((quads[i].flags & 4u) == 0u && inst_clip_ok(quads[i].flags, fb_cn)) qdst[qn++] = quads[i];
            }
        }
        uint32_t base_q_end = qn;
        uint32_t ov_q_start = qn;
        if (quads) {
            for (uint32_t i = 0; i < quad_count; i++) {
                if ((quads[i].flags & 4u) != 0u && inst_clip_ok(quads[i].flags, fb_cn)) qdst[qn++] = quads[i];
            }
        }
        uint32_t ov_q_count = qn - ov_q_start;

        // Overlay quads flagged QUAD_FROST frost what the base layer drew under them (border.w the opacity).
        FrostUniforms frost[MAX_FROSTED];
        uint32_t frost_n = 0;
        for (uint32_t i = ov_q_start; i < ov_q_start + ov_q_count && frost_n < MAX_FROSTED; i++) {
            const QuadInst *q = &qdst[i];
            float fa = (float)q->border[3];
            if ((q->flags & QUAD_FROST) == 0u || q->kind == 1u || !(fa > 0.004f) || !(q->rect[2] >= 1.0f) || !(q->rect[3] >= 1.0f)) continue;
            frost[frost_n++] = (FrostUniforms){
                .rect = { q->rect[0], q->rect[1], q->rect[2], q->rect[3] },
                .viewport_pt = { (float)m->width_pt, (float)m->height_pt },
                .radius = (float)q->radii[0],
                .alpha = fminf(fa, 1.0f),
                .scale = m->scale,
                .squircle = (q->flags & 1u) | ((q->flags & 0x300u) >> 7) | ((q->flags & 2u) << 2),
                .pad = { 0.0f, 0.0f },
            };
        }
        // The blur or a custom post-pass may read the drawable back, so ensure a shader may read it. A
        // hook set after this check waits for the next frame, whose drawable is readable.
        pthread_mutex_lock(&m->post_pass_mu);
        bool post_pass_on = m->post_pass_fn != NULL;
        pthread_mutex_unlock(&m->post_pass_mu);
        if (((frost_n > 0 && !m->overlay_layer) || post_pass_on) && !use_offscreen && m->layer.framebufferOnly) m->layer.framebufferOnly = NO;

        // The frame's own clips take slots 0..fb_cn, the ones StrokeInst/TriInst meta[0] name; the
        // clips shaped below for IconRuns and TextRuns follow them, so neither overwrites the other.
        if (fb_cn > 0u) memcpy(cdst, clips, (size_t)fb_cn * sizeof(ClipRect));

        // Shape IconRuns + TextRuns into 32-byte GlyphInst instances: base layer first, overlay second.
        uint32_t ic_n = 0, gn = 0, cn = fb_cn;
        m->capturing_offscreen = offscreen_only;
        if (icon_count > 0 && icons && m->icon_atlas_tex) {
            shape_icons_to_insts(m, icons, icon_count, text_bytes, text_len, false, icdst, &ic_n, cdst, &cn, fb_cn);
        }
        uint32_t base_ic_count = ic_n;
        uint32_t ov_ic_start = ic_n;
        if (icon_count > 0 && icons && m->icon_atlas_tex) {
            shape_icons_to_insts(m, icons, icon_count, text_bytes, text_len, true, icdst, &ic_n, cdst, &cn, fb_cn);
        }
        m->capturing_offscreen = false;
        uint32_t ov_ic_count = ic_n - ov_ic_start;

        bool base_g_blur = false, ov_g_blur = false;
        if (runs && run_count && !shape_runs_to_glyphs(m, runs, run_count, text_bytes, text_len, false,
                                                      &slot->glyphs, &gn, &base_g_blur, cdst, &cn, fb_cn)) {
            return drop_frame(m);
        }
        uint32_t base_g_count = gn;
        uint32_t ov_g_start = gn;
        if (runs && run_count && !shape_runs_to_glyphs(m, runs, run_count, text_bytes, text_len, true,
                                                      &slot->glyphs, &gn, &ov_g_blur, cdst, &cn, fb_cn)) {
            return drop_frame(m);
        }
        uint32_t ov_g_count = gn - ov_g_start;

        // Images in the same two layers: the base window, then the modal overlay.
        uint32_t in_n = 0;
        if (images) {
            for (uint32_t i = 0; i < image_count; i++) {
                if ((images[i].flags & 4u) == 0u && inst_clip_ok(images[i].flags, fb_cn)) idst[in_n++] = images[i];
            }
        }
        uint32_t base_i_count = in_n;
        if (images) {
            for (uint32_t i = 0; i < image_count; i++) {
                if ((images[i].flags & 4u) != 0u && inst_clip_ok(images[i].flags, fb_cn)) idst[in_n++] = images[i];
            }
        }
        uint32_t ov_i_count = in_n - base_i_count;

        // Partition triangles into base layer (between quads and images/strokes) and modal overlay.
        uint32_t tn = 0;
        if (tris) {
            for (uint32_t i = 0; i < tri_count; i++) {
                if ((tris[i].meta[1] & 4u) == 0u && clip_ok(tris[i].meta[0], fb_cn)) tdst[tn++] = tris[i];
            }
        }
        uint32_t base_t_count = tn;
        if (tris) {
            for (uint32_t i = 0; i < tri_count; i++) {
                if ((tris[i].meta[1] & 4u) != 0u && clip_ok(tris[i].meta[0], fb_cn)) tdst[tn++] = tris[i];
            }
        }
        uint32_t ov_t_count = tn - base_t_count;

        // Partition canvas strokes into base layer and modal overlay (meta[2] & UI_STROKE_OVERLAY).
        // paint_live already emits base strokes before overlay strokes, each naming one of the
        // frame's clips, so the common case copies in one memcpy; interleaved direct callers, or a
        // stroke naming a slot past the frame's clips, fall back to a two-pass split.
        uint32_t base_s_count = 0, ov_s_start = 0, ov_s_count = 0;
        if (sn > 0) {
            bool sorted = strokes_direct(strokes, sn, stroke_count, slot->strokes.capacity, fb_cn, &base_s_count);
            if (sorted) {
                memcpy(sdst, strokes, (size_t)sn * sizeof(StrokeInst));
                ov_s_start = base_s_count;
                ov_s_count = sn - base_s_count;
            } else {
                uint32_t out_n = 0;
                for (uint32_t i = 0; i < sn; i++) {
                    if ((strokes[i].meta[2] & UI_STROKE_OVERLAY) == 0u && clip_ok(strokes[i].meta[0], fb_cn)) sdst[out_n++] = strokes[i];
                }
                base_s_count = out_n;
                ov_s_start = out_n;
                for (uint32_t i = 0; i < sn; i++) {
                    if ((strokes[i].meta[2] & UI_STROKE_OVERLAY) != 0u && clip_ok(strokes[i].meta[0], fb_cn)) sdst[out_n++] = strokes[i];
                }
                ov_s_count = out_n - ov_s_start;
            }
        }

        // Measure pure Metal encode + submit latency (matches ui target <= 50 us).
        uint64_t t_sub0 = now_ns(m);
        id<CAMetalDrawable> drawable = nil;
        id<CAMetalDrawable> ov_drawable = nil;
        id<MTLTexture> target_tex = nil;
        id<MTLTexture> overlay_tex = nil;
        bool skip_overlay_on_base = false;
        if (use_offscreen) {
            if (!ensure_offscreen_texture(m)) {
                return drop_frame(m);
            }
            target_tex = m->offscreen_tex;
        } else if (!prewarm) {
            m->layer.presentsWithTransaction = sync_transaction ? YES : NO;
            drawable = [m->layer nextDrawable];
            if (!drawable) {
                return drop_frame(m);
            }
            target_tex = drawable.texture;
            if (m->overlay_layer) {
                // Always acquire and clear the overlay layer while attached so stale pixels never
                // freeze if all overlay primitives were clipped away; never fall back to the base
                // layer underneath sibling NSViews when nextDrawable returns nil.
                m->overlay_layer.presentsWithTransaction = sync_transaction ? YES : NO;
                ov_drawable = [m->overlay_layer nextDrawable];
                if (ov_drawable) {
                    overlay_tex = ov_drawable.texture;
                } else {
                    skip_overlay_on_base = true;
                }
            }
        }

        FrameUniforms u = { { (float)m->width_pt, (float)m->height_pt }, m->scale, m->frame_ix++ };

        id<MTLCommandBuffer> cb = [m->queue commandBuffer];
        if (!cb) {
            // Nothing will run this frame, so no completion handler will ever fire: return the
            // permit here or the fourth frame waits forever on a semaphore nothing signals.
            return drop_frame(m);
        }
        if ((m->icon_upload_n > 0 || m->glyph_blit_n > 0) &&
            !upload_atlases(m, cb, ri, icdst, ic_n, slot->glyphs.items, gn, glyph_textures(&slot->glyphs))) {
            return drop_frame(m);
        }
        m->icon_stage_dst = NULL;
        m->glyph_stage_dst = NULL;
        UiLastFrame lf = {
            .valid = true,
            .ri = ri,
            .base_q_end = base_q_end,
            .ov_q_start = ov_q_start,
            .ov_q_count = ov_q_count,
            .base_t_count = base_t_count,
            .ov_t_count = ov_t_count,
            .base_i_count = base_i_count,
            .ov_i_count = ov_i_count,
            .base_s_count = base_s_count,
            .ov_s_start = ov_s_start,
            .ov_s_count = ov_s_count,
            .base_ic_count = base_ic_count,
            .ov_ic_start = ov_ic_start,
            .ov_ic_count = ov_ic_count,
            .base_g_count = base_g_count,
            .ov_g_start = ov_g_start,
            .ov_g_count = ov_g_count,
            .base_g_blur = base_g_blur,
            .ov_g_blur = ov_g_blur,
            .frost_n = frost_n,
            .uniforms = u,
        };
        if (frost_n > 0) memcpy(lf.frost, frost, (size_t)frost_n * sizeof(FrostUniforms));
        if (!prewarm && !encode_frame_passes(m, cb, target_tex, overlay_tex, skip_overlay_on_base, &lf, post_pass_on)) {
            return drop_frame(m);
        }
        // Holding an inflight permit guarantees one unused group. Don't
        // assume callbacks arrive in ring order, even on a single queue.
        dispatch_group_t gpu_done = nil;
        for (uint32_t i = 0; i < RING_COUNT; i++) {
            if (dispatch_group_wait(m->gpu_done[i], DISPATCH_TIME_NOW) != 0) continue;
            gpu_done = m->gpu_done[i];
            m->gpu_ticket[i] = ++m->gpu_serial;
            dispatch_group_enter(gpu_done);
            break;
        }
        if (!gpu_done) {
            return drop_frame(m);
        }
        // This command buffer commits below, and its icon + glyph blits with it.
        m->icon_upload_n = 0;
        m->glyph_blit_n = 0;
        // A hidden launch only needs the uploads. The first summon submits
        // a fresh frame synchronously before ordering the panel front.
        lf.valid = !prewarm;
        m->last_frame = lf;

        // The permit this frame took comes back exactly when the GPU finishes the command buffer.
        // The block holds only signals, never m: a destroy racing the GPU may free m before
        // this handler runs.
        dispatch_semaphore_t sem = m->inflight;
        dispatch_semaphore_t done_sem = use_offscreen ? dispatch_semaphore_create(0) : nil;
        [cb addCompletedHandler:^(id<MTLCommandBuffer> _Nonnull done) {
            if (done.status != MTLCommandBufferStatusCompleted) {
                NSError *cerr = done.error;
                fprintf(stderr, "ui metal: command buffer failed (status=%lu): %s\n",
                        (unsigned long)done.status, cerr ? cerr.localizedDescription.UTF8String : "unknown");
            }
            dispatch_group_leave(gpu_done);
            dispatch_semaphore_signal(sem);
            if (done_sem) dispatch_semaphore_signal(done_sem);
        }];

        if (!use_offscreen) atomic_store(&m->offscreen_fresh, false);
        if (!use_offscreen && !prewarm) {
            if (sync_transaction) {
                [cb commit];
                [cb waitUntilScheduled];
                [drawable present];
                if (ov_drawable) [ov_drawable present];
            } else {
                [cb presentDrawable:drawable];
                if (ov_drawable) [cb presentDrawable:ov_drawable];
                [cb commit];
            }
        } else {
            [cb commit];
        }
        m->ring_ix = (ri + 1) % RING_COUNT;
        uint64_t t_sub1 = now_ns(m);
        if (use_offscreen) {
            bool completed = false;
            if (done_sem) {
                if (dispatch_semaphore_wait(done_sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)FRAME_WAIT_NS)) == 0) {
                    completed = cb.status == MTLCommandBufferStatusCompleted;
                } else {
                    fprintf(stderr, "ui metal: offscreen frame timed out waiting for GPU\n");
                }
            } else {
                [cb waitUntilCompleted];
                completed = cb.status == MTLCommandBufferStatusCompleted;
            }
            atomic_store(&m->offscreen_fresh, completed);
            // The completion handler still owns the in-flight permit. A caller
            // timing a headless frame must not count a timeout as a receipt.
            if (!completed) { m->dropped_frames++; return 0; }
        } else if (m->icon_stage_short && m->icon_mu_init) {
            // Icons this frame had no staging room for draw next frame: make sure an idle window has one.
            pthread_mutex_lock(&m->icon_mu);
            void (*wake)(void *) = m->icon_ready_cb;
            void *wake_ctx = m->icon_ready_ctx;
            pthread_mutex_unlock(&m->icon_mu);
            if (wake) wake(wake_ctx);
        }
        return (t_sub1 - t_sub0) / 1000uLL;
    }
}

uint64_t ui_metal_dropped_frames(UiMetal *m) { return m ? m->dropped_frames : 0; }
uint64_t ui_metal_dropped_quads(UiMetal *m) { return m ? m->dropped_quads : 0; }

// Flat fills and text compress faster and smaller without PNG row prediction.
// Let ImageIO choose its usual filters for images and shaded surfaces.
static bool flat_ui_frame(const UiMetal *m) {
    const UiLastFrame *f = &m->last_frame;
    if (!f->valid || f->base_i_count || f->ov_i_count || f->base_ic_count || f->ov_ic_count || f->frost_n) return false;
    const QuadInst *quads = m->slots[f->ri].quads.items;
    for (uint32_t i = 0; i < f->base_q_end + f->ov_q_count; i++) {
        if (quads[i].kind != 0 || quads[i].shadow[3] > 0) return false;
    }
    return true;
}

bool ui_metal_save_png(UiMetal *m, const char *path) {
    if (!m || !m->offscreen_tex || !path) return false;
    @autoreleasepool {
        NSUInteger w = m->offscreen_tex.width;
        NSUInteger h = m->offscreen_tex.height;
        if (w == 0 || h == 0 || (size_t)w > SIZE_MAX / 4u) return false;
        size_t bpr = (size_t)w * 4u;
        if ((size_t)h > SIZE_MAX / bpr) return false;
        size_t total = bpr * (size_t)h;
        uint8_t *px = malloc(total);
        if (!px) return false;
        [m->offscreen_tex getBytes:px bytesPerRow:bpr fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];

        // Metal writes linear-premultiplied texels into BGRA8Unorm_sRGB (srgb(C_lin * a), a).
        // Un-premultiply in linear space and encode to straight-alpha RGBA8 gamma-sRGB for PNG.
        for (size_t i = 0; i < total; i += 4u) {
            uint8_t bl = px[i + 0u];
            uint8_t gr = px[i + 1u];
            uint8_t r  = px[i + 2u];
            uint8_t al = px[i + 3u];
            if (al == 0u) {
                px[i + 0u] = 0u; px[i + 1u] = 0u; px[i + 2u] = 0u; px[i + 3u] = 0u;
            } else if (al == 255u) {
                px[i + 0u] = r; px[i + 1u] = gr; px[i + 2u] = bl; px[i + 3u] = 255u;
            } else {
                float af = (float)al / 255.0f;
                px[i + 0u] = lin_to_srgb_u8(srgb_to_lin(r)  / af);
                px[i + 1u] = lin_to_srgb_u8(srgb_to_lin(gr) / af);
                px[i + 2u] = lin_to_srgb_u8(srgb_to_lin(bl) / af);
                px[i + 3u] = al;
            }
        }

        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
        CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, px, total, NULL);
        CGImageRef img = (cs && prov) ? CGImageCreate(
            w, h, 8, 32, bpr, cs,
            (CGBitmapInfo)(kCGBitmapByteOrder32Big | kCGImageAlphaLast),
            prov, NULL, false, kCGRenderingIntentDefault
        ) : NULL;
        CFStringRef png_uti = CFSTR("public.png");
        if (@available(macOS 11.0, *)) {
            png_uti = (__bridge CFStringRef)UTTypePNG.identifier;
        }
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
        CGImageDestinationRef dst = url ? CGImageDestinationCreateWithURL(url, png_uti, 1, NULL) : NULL;
        bool ok = false;
        if (dst && img) {
            NSDictionary *props = flat_ui_frame(m) ? @{
                (__bridge NSString *)kCGImagePropertyPNGDictionary: @{
                    (__bridge NSString *)kCGImagePropertyPNGCompressionFilter: @(IMAGEIO_PNG_FILTER_NONE)
                }
            } : nil;
            CGImageDestinationAddImage(dst, img, (__bridge CFDictionaryRef)props);
            ok = CGImageDestinationFinalize(dst);
        }
        if (dst) CFRelease(dst);
        if (url) CFRelease(url);
        if (img) CGImageRelease(img);
        if (prov) CGDataProviderRelease(prov);
        if (cs) CGColorSpaceRelease(cs);
        free(px);
        return ok;
    }
}

static bool ensure_offscreen_rendered(UiMetal *m) {
    if (!m) return false;
    if (atomic_load(&m->offscreen_fresh)) return m->offscreen_tex != nil;
    if (!m->last_frame.valid || !m->queue || !m->inflight) return false;
    dispatch_time_t idle_by = dispatch_time(DISPATCH_TIME_NOW, (int64_t)FRAME_WAIT_NS);
    uint32_t held = 0;
    while (held < RING_COUNT && dispatch_semaphore_wait(m->inflight, idle_by) == 0) held++;
    if (held < RING_COUNT) {
        for (uint32_t i = 0; i < held; i++) dispatch_semaphore_signal(m->inflight);
        fprintf(stderr, "ui metal: offscreen replay timed out waiting for GPU idle\n");
        return false;
    }
    bool handed_permit_to_cb = false;
    @autoreleasepool {
        if (m->last_frame.valid && ensure_offscreen_texture(m)) {
            id<MTLCommandBuffer> cb = [m->queue commandBuffer];
            pthread_mutex_lock(&m->post_pass_mu);
            bool post_on = m->post_pass_fn != NULL;
            pthread_mutex_unlock(&m->post_pass_mu);
            if (cb && encode_frame_passes(m, cb, m->offscreen_tex, nil, false, &m->last_frame, post_on)) {
                // Hand one permit to cb's completion handler so if it times out, the ring slot stays
                // accounted for until the GPU finishes. Advance ring_ix past last_frame.ri as well.
                dispatch_semaphore_t sem = m->inflight;
                dispatch_semaphore_t done_sem = dispatch_semaphore_create(0);
                handed_permit_to_cb = true;
                [cb addCompletedHandler:^(id<MTLCommandBuffer> _Nonnull done) {
                    if (done.status != MTLCommandBufferStatusCompleted) {
                        NSError *cerr = done.error;
                        fprintf(stderr, "ui metal: offscreen replay failed (status=%lu): %s\n",
                                (unsigned long)done.status, cerr ? cerr.localizedDescription.UTF8String : "unknown");
                    }
                    dispatch_semaphore_signal(sem);
                    if (done_sem) dispatch_semaphore_signal(done_sem);
                }];
                [cb commit];
                bool completed = false;
                if (done_sem) {
                    if (dispatch_semaphore_wait(done_sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)FRAME_WAIT_NS)) == 0) {
                        completed = cb.status == MTLCommandBufferStatusCompleted;
                    } else {
                        fprintf(stderr, "ui metal: offscreen replay command buffer timed out\n");
                        if (m->ring_ix == m->last_frame.ri) {
                            m->ring_ix = (m->last_frame.ri + 1u) % RING_COUNT;
                        }
                    }
                } else {
                    [cb waitUntilCompleted];
                    completed = cb.status == MTLCommandBufferStatusCompleted;
                }
                atomic_store(&m->offscreen_fresh, completed);
            }
        }
    }
    uint32_t ret = handed_permit_to_cb ? (RING_COUNT - 1u) : RING_COUNT;
    for (uint32_t i = 0; i < ret; i++) dispatch_semaphore_signal(m->inflight);
    return atomic_load(&m->offscreen_fresh) && m->offscreen_tex != nil;
}

bool ui_metal_screenshot(UiMetal *m, const char *path) {
    if (!m || !path || !path[0]) return false;
    atomic_fetch_add_explicit(&m->readback_depth, 1u, memory_order_acq_rel);
    bool ok = ensure_offscreen_rendered(m) ? ui_metal_save_png(m, path) : false;
    atomic_fetch_sub_explicit(&m->readback_depth, 1u, memory_order_acq_rel);
    return ok;
}

uint64_t ui_metal_read_pixels(UiMetal *m, uint8_t *dst, uint64_t dst_cap) {
    if (!m) return 0uLL;
    if (dst_cap == 0uLL) {
        uint32_t pw = m->offscreen_tex ? (uint32_t)m->offscreen_tex.width : clamp_tex_dim(m->width_pt, m->scale);
        uint32_t ph = m->offscreen_tex ? (uint32_t)m->offscreen_tex.height : clamp_tex_dim(m->height_pt, m->scale);
        return ((uint64_t)pw << 32) | (uint64_t)ph;
    }
    if (!dst) return 0uLL;
    atomic_fetch_add_explicit(&m->readback_depth, 1u, memory_order_acq_rel);
    uint64_t out = 0uLL;
    if (ensure_offscreen_rendered(m)) {
        NSUInteger w = m->offscreen_tex.width;
        NSUInteger h = m->offscreen_tex.height;
        if (w > 0 && h > 0 && (uint64_t)w <= UINT64_MAX / 4uLL) {
            uint64_t bpr = (uint64_t)w * 4uLL;
            if ((uint64_t)h <= UINT64_MAX / bpr) {
                uint64_t total = bpr * (uint64_t)h;
                if (dst_cap >= total && total <= (uint64_t)SIZE_MAX) {
                    [m->offscreen_tex getBytes:dst bytesPerRow:(NSUInteger)bpr fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
                    out = total;
                }
            }
        }
    }
    atomic_fetch_sub_explicit(&m->readback_depth, 1u, memory_order_acq_rel);
    return out;
}

// Release lazily recreated transient textures, per-ring upload staging buffers, and an icon atlas
// that grew past ICON_ATLAS_TRIM_ROWS once a non-headless window has stayed hidden and the GPU is
// already idle. Never blocks on in-flight GPU work; returns false when skipped.
bool ui_metal_trim(UiMetal *m) {
    if (!m || m->headless || !m->inflight || m->capturing_offscreen) return false;
    if (atomic_load_explicit(&m->readback_depth, memory_order_acquire) != 0u) return false;
    uint32_t held = 0;
    while (held < RING_COUNT && dispatch_semaphore_wait(m->inflight, DISPATCH_TIME_NOW) == 0) held++;
    if (held < RING_COUNT) {
        for (uint32_t i = 0; i < held; i++) dispatch_semaphore_signal(m->inflight);
        return false;
    }
    bool trimmed = false;
    if (atomic_load_explicit(&m->readback_depth, memory_order_acquire) == 0u && !m->capturing_offscreen) {
        trimmed = true;
        @autoreleasepool {
            m->scroll_tex = nil;
            m->blur_tex_a = nil;
            m->blur_tex_b = nil;
            m->blur_w = 0;
            m->blur_h = 0;
            atomic_store(&m->offscreen_fresh, false);
            m->offscreen_tex = nil;
            for (uint32_t i = 0; i < RING_COUNT; i++) {
                m->icon_stage[i] = nil;
                m->glyph_stage[i] = nil;
            }
            m->icon_stage_dst = NULL;
            m->icon_stage_used = 0;
            m->glyph_stage_dst = NULL;
            m->glyph_stage_used = 0;
            // Leave icon_upload_n and glyph_blit_n intact unless the atlas resets below: a non-zero
            // count marks a prior frame that dropped before commit and triggers a reset next frame.
            if (m->icon_atlas_tex && m->icon_atlas_tex.height > (NSUInteger)ICON_ATLAS_TRIM_ROWS) {
                m->icon_atlas_tex = nil;
                memset(m->icon_map, 0, sizeof(m->icon_map));
                memset(m->icon_key_hashes, 0, sizeof(m->icon_key_hashes));
                m->icon_shelf_x = 2;
                m->icon_shelf_y = 2;
                m->icon_shelf_h = 0;
                m->icon_upload_n = 0;
                m->icon_stage_short = false;
                if (m->icon_mu_init) {
                    pthread_mutex_lock(&m->icon_mu);
                    for (uint32_t i = 0; i < m->ready_count; i++) {
                        free(m->ready_icons[i].rgba);
                        m->ready_icons[i].rgba = NULL;
                    }
                    m->ready_count = 0;
                    m->inflight_icon_count = 0;
                    pthread_mutex_unlock(&m->icon_mu);
                }
                m->icon_atlas_full = false;
                m->last_frame.valid = false;
            }
        }
    }
    for (uint32_t i = 0; i < RING_COUNT; i++) dispatch_semaphore_signal(m->inflight);
    return trimmed;
}

void ui_metal_destroy(UiMetal *m) {
    if (!m) return;
    ui_metal_set_post_pass(m, NULL, NULL);
    atomic_store(&m->icon_shutdown, true);
    atomic_store(&m->shader_shutdown, true);
    if (m->pso_mu_init) {
        pthread_mutex_lock(&m->pso_mu);
        m->shader_ready_cb = NULL;
        m->shader_ready_ctx = NULL;
        dispatch_queue_t rq = m->shader_reload_q;
        m->shader_reload_q = nil;
        pthread_mutex_unlock(&m->pso_mu);
        if (rq) dispatch_sync(rq, ^{});
    }
    if (m->icon_mu_init) {
        pthread_mutex_lock(&m->icon_mu);
        m->icon_ready_cb = NULL;
        m->icon_ready_ctx = NULL;
        pthread_mutex_unlock(&m->icon_mu);
    }
    if (m->icon_urgent_q) { dispatch_sync(m->icon_urgent_q, ^{}); m->icon_urgent_q = nil; }
    if (m->icon_prewarm_q) { dispatch_sync(m->icon_prewarm_q, ^{}); m->icon_prewarm_q = nil; }
    // Drain in-flight GPU work up to FRAME_WAIT_NS, returning only the permits we actually acquired.
    // Completion blocks retain only the semaphore (never m), so if a stalled GPU leaves permits out,
    // libdispatch keeps the semaphore alive until those late blocks signal it back to RING_COUNT.
    if (m->inflight) {
        dispatch_time_t drain_by = dispatch_time(DISPATCH_TIME_NOW, (int64_t)FRAME_WAIT_NS);
        uint32_t held = 0;
        for (uint32_t i = 0; i < RING_COUNT; i++) dispatch_semaphore_wait(m->inflight, drain_by) == 0 ? (void)(held++) : (void)(i = RING_COUNT);
        for (uint32_t i = 0; i < held; i++) dispatch_semaphore_signal(m->inflight);
        if (held < RING_COUNT) {
            fprintf(stderr, "ui metal: destroy timed out with %u GPU frame(s) still in flight\n", RING_COUNT - held);
        }
    }
    // Every permit is back, so no frame is on the GPU and no completion handler can take the
    // post-pass lock: only now is destroying it safe.
    pthread_mutex_destroy(&m->post_pass_mu);
    if (m->pso_mu_init) {
        pthread_mutex_destroy(&m->pso_mu);
        m->pso_mu_init = false;
    }
    if (m->icon_mu_init) {
        pthread_mutex_lock(&m->icon_mu);
        for (uint32_t i = 0; i < m->ready_count; i++) {
            free(m->ready_icons[i].rgba);
            m->ready_icons[i].rgba = NULL;
        }
        m->ready_count = 0;
        m->inflight_icon_count = 0;
        pthread_mutex_unlock(&m->icon_mu);
        pthread_mutex_destroy(&m->icon_mu);
        m->icon_mu_init = false;
    }
    clear_font_ids(m);
    for (uint32_t i = 0; i < m->font_count; i++) {
        if (m->fonts[i].font) CFRelease(m->fonts[i].font);
    }
    for (uint32_t i = 0; i < FACE_SLOTS; i++) {
        if (m->faces[i].desc) CFRelease(m->faces[i].desc);
        m->faces[i].desc = NULL;
    }
    for (uint32_t i = 0; i < MAX_IMAGES; i++) m->images[i] = nil;
    // Drop every pointer before the bytes go away, so a late handler or a double destroy can
    // never dereference this struct's fields through a second, stale owner.
    m->device = nil;
    m->queue = nil;
    for (uint32_t i = 0; i < RING_COUNT; i++) m->gpu_done[i] = nil;
    m->pipelines = (UiMetalPipelines){0};
    for (uint32_t i = 0; i < UI_MAX_MATERIALS; i++) m->materials.state[i] = nil;
    m->materials.any = false;
    m->scroll_tex = nil;
    m->blur_tex_a = nil;
    m->blur_tex_b = nil;
    for (uint32_t i = 0; i < UI_MAX_EXTERNAL; i++) m->externals[i] = nil;
    m->overlay_layer = nil;
    m->layer = nil;
    m->offscreen_tex = nil;
    m->atlas_tex = nil;
    for (uint32_t i = 0; i < LARGE_GLYPH_CAP; i++) m->large_glyph_tex[i] = nil;
    m->glyph_fallback_tex = nil;
    free(m->large_raster_buf);
    free(m->glyph_blits);
    m->glyph_blits = NULL;
    txb_frame_cache_clear(m);
    if (m->txb_raster_ctx) {
        CGContextRelease(m->txb_raster_ctx);
        m->txb_raster_ctx = NULL;
    }
    free(m->txb_raster_buf);
    m->txb_raster_buf = NULL;
    if (m->txb_gray_space) {
        CGColorSpaceRelease(m->txb_gray_space);
        m->txb_gray_space = NULL;
    }
    m->icon_atlas_tex = nil;
    m->inflight = nil;
    for (uint32_t i = 0; i < RING_COUNT; i++) {
        m->slots[i] = (InstanceSlot){0};
        m->icon_stage[i] = nil;
        m->glyph_stage[i] = nil;
    }
    free(m);
}
