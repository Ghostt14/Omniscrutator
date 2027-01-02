// Optional runtime-loaded libgdk_pixbuf-2.0 decoder for JPEG, WebP, and GIF images.
// Uses dlopen("libgdk_pixbuf-2.0.so.0", RTLD_LAZY | RTLD_LOCAL) with a size-prepared guard
// so Switchblade adds zero mandatory build-time or runtime shared-library dependencies.
#pragma once

#include "image_linux.h"
#include <cairo/cairo.h>
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static inline bool sb_image_dims_ok(int64_t w, int64_t h) {
    if (w <= 0 || h <= 0) return false;
    if ((uint64_t)w > SB_IMAGE_MAX_DIM || (uint64_t)h > SB_IMAGE_MAX_DIM) return false;
    return (uint64_t)w * (uint64_t)h <= SB_IMAGE_MAX_PIXELS;
}

// --- Preview sizing ---
typedef struct {
    uint16_t stage_w; // stage box in points
    uint16_t stage_h;
    float    scale;   // device pixels per point
} SbPreviewStage;

static inline uint16_t sb_image_px(double v, uint32_t hi) {
    long long n = llround(v);
    return (uint16_t)(n < 1 ? 1 : (n > (long long)hi ? (long long)hi : n));
}

// Cap the longest edge of w x h at max_px, keeping the aspect ratio.
static inline void sb_image_cap_dims(int w, int h, uint32_t max_px, uint16_t *out_w, uint16_t *out_h) {
    int mx = w > h ? w : h;
    double k = ((uint32_t)mx > max_px) ? ((double)max_px / (double)mx) : 1.0;
    *out_w = sb_image_px((double)w * k, max_px);
    *out_h = sb_image_px((double)h * k, max_px);
}

// Texture size for a preview of logical size lw x lh: the rect materialize_host_media
// (src/ui/ui_helpers.blood) draws it in, times the display scale, never above the logical size.
// Mirrors that code's float math so integer scales map texels 1:1 onto device pixels.
static inline void sb_preview_texture_dims(uint16_t lw, uint16_t lh, SbPreviewStage st,
                                           uint16_t *out_w, uint16_t *out_h) {
    float box_w = fmaxf((float)st.stage_w - 20.0f, 1.0f);
    float box_h = fmaxf((float)st.stage_h - 20.0f, 1.0f);
    float fit = fminf(fminf(box_w / (float)lw, box_h / (float)lh), 1.0f);
    double w = (double)fmaxf(floorf((float)lw * fit), 1.0f) * (double)st.scale;
    double h = (double)fmaxf(floorf((float)lh * fit), 1.0f) * (double)st.scale;
    bool shrink = w < (double)lw && h < (double)lh;
    *out_w = shrink ? sb_image_px(w, lw) : lw;
    *out_h = shrink ? sb_image_px(h, lh) : lh;
}

// --- Optional runtime-loaded libgdk_pixbuf-2.0 for JPEG / WebP / GIF ---
typedef void *(*SbPbLoaderNewFn)(void);
typedef int   (*SbPbLoaderWriteFn)(void *loader, const uint8_t *buf, size_t count, void **err);
typedef int   (*SbPbLoaderCloseFn)(void *loader, void **err);
typedef void *(*SbPbLoaderGetFn)(void *loader);
typedef void  (*SbPbLoaderSetSizeFn)(void *loader, int w, int h);
typedef void *(*SbPbOrientFn)(void *pb);
typedef int   (*SbPbIntFn)(const void *pb);
typedef const uint8_t *(*SbPbPixelsFn)(const void *pb);
typedef unsigned long (*SbGSignalConnectFn)(void *inst, const char *sig, void (*cb)(void),
                                            void *data, void *destroy, int flags);
typedef void  (*SbGUnrefFn)(void *obj);
typedef void  (*SbGErrFreeFn)(void *err);

typedef struct {
    bool                ready;
    SbPbLoaderNewFn     loader_new;
    SbPbLoaderWriteFn   loader_write;
    SbPbLoaderCloseFn   loader_close;
    SbPbLoaderGetFn     loader_get;
    SbPbLoaderSetSizeFn loader_set_size;
    SbPbOrientFn        apply_orient;
    SbPbIntFn           get_w;
    SbPbIntFn           get_h;
    SbPbIntFn           get_stride;
    SbPbIntFn           get_ch;
    SbPbIntFn           get_bps;
    SbPbPixelsFn        get_pixels;
    SbGSignalConnectFn  sig_connect;
    SbGUnrefFn          unref;
    SbGErrFreeFn        err_free;
} SbPixbufApi;

static pthread_once_t g_pb_once = PTHREAD_ONCE_INIT;
static SbPixbufApi    g_pb_api;

static void *dl_lookup(void *primary, const char *fallback_so, const char *sym) {
    void *p = primary ? dlsym(primary, sym) : NULL;
    if (!p && fallback_so) {
        void *fb = dlopen(fallback_so, RTLD_LAZY | RTLD_LOCAL);
        if (fb) p = dlsym(fb, sym);
    }
    return p;
}

// Handles are intentionally never dlclose'd because GObject registers static GTypes.
static void init_pixbuf_once(void) {
    const char *env = getenv("SWITCHBLADE_GDK_PIXBUF");
    if (env && (strcmp(env, "0") == 0 || strcmp(env, "false") == 0 || strcmp(env, "no") == 0)) return;
    void *dl = dlopen("libgdk_pixbuf-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!dl) return;

    void *s_new    = dlsym(dl, "gdk_pixbuf_loader_new");
    void *s_write  = dlsym(dl, "gdk_pixbuf_loader_write");
    void *s_close  = dlsym(dl, "gdk_pixbuf_loader_close");
    void *s_get    = dlsym(dl, "gdk_pixbuf_loader_get_pixbuf");
    void *s_size   = dlsym(dl, "gdk_pixbuf_loader_set_size");
    void *s_orient = dlsym(dl, "gdk_pixbuf_apply_embedded_orientation");
    void *s_w      = dlsym(dl, "gdk_pixbuf_get_width");
    void *s_h      = dlsym(dl, "gdk_pixbuf_get_height");
    void *s_stride = dlsym(dl, "gdk_pixbuf_get_rowstride");
    void *s_ch     = dlsym(dl, "gdk_pixbuf_get_n_channels");
    void *s_bps    = dlsym(dl, "gdk_pixbuf_get_bits_per_sample");
    void *s_px     = dlsym(dl, "gdk_pixbuf_get_pixels");
    void *s_sig    = dl_lookup(dl, "libgobject-2.0.so.0", "g_signal_connect_data");
    void *s_unref  = dl_lookup(dl, "libgobject-2.0.so.0", "g_object_unref");
    void *s_efree  = dl_lookup(dl, "libglib-2.0.so.0", "g_error_free");
    if (!s_new || !s_write || !s_close || !s_get || !s_size || !s_w || !s_h ||
        !s_stride || !s_ch || !s_bps || !s_px || !s_sig || !s_unref) {
        return;
    }
    memcpy(&g_pb_api.loader_new, &s_new, sizeof(s_new));
    memcpy(&g_pb_api.loader_write, &s_write, sizeof(s_write));
    memcpy(&g_pb_api.loader_close, &s_close, sizeof(s_close));
    memcpy(&g_pb_api.loader_get, &s_get, sizeof(s_get));
    memcpy(&g_pb_api.loader_set_size, &s_size, sizeof(s_size));
    if (s_orient) memcpy(&g_pb_api.apply_orient, &s_orient, sizeof(s_orient));
    memcpy(&g_pb_api.get_w, &s_w, sizeof(s_w));
    memcpy(&g_pb_api.get_h, &s_h, sizeof(s_h));
    memcpy(&g_pb_api.get_stride, &s_stride, sizeof(s_stride));
    memcpy(&g_pb_api.get_ch, &s_ch, sizeof(s_ch));
    memcpy(&g_pb_api.get_bps, &s_bps, sizeof(s_bps));
    memcpy(&g_pb_api.get_pixels, &s_px, sizeof(s_px));
    memcpy(&g_pb_api.sig_connect, &s_sig, sizeof(s_sig));
    memcpy(&g_pb_api.unref, &s_unref, sizeof(s_unref));
    if (s_efree) memcpy(&g_pb_api.err_free, &s_efree, sizeof(s_efree));
    g_pb_api.ready = true;
}

typedef struct {
    const SbPixbufApi *api;
    uint32_t           max_px;
    bool               rejected;
    const SbPreviewStage *stage; // NULL unless decoding a preview
    bool               reduced;  // asked for less than the max_px-capped size below
    uint16_t           full_w;
    uint16_t           full_h;
} PbSizeCtx;

// Shrink a preview's decode request to what its stage draws. EXIF orientation is unknown here,
// so cover both orientations. Returns true when *tw/*th were reduced.
static inline bool pb_reduce_for_stage(SbPreviewStage st, uint16_t fw, uint16_t fh, int *tw, int *th) {
    uint16_t aw, ah, bw, bh;
    sb_preview_texture_dims(fw, fh, st, &aw, &ah);
    sb_preview_texture_dims(fh, fw, st, &bh, &bw); // swapped, back in file orientation
    double k = fmax(fmax((double)aw / fw, (double)ah / fh), fmax((double)bw / fw, (double)bh / fh));
    if (k >= 1.0) return false;
    int w = (int)ceil(fw * k), h = (int)ceil(fh * k);
    // A square request would hide whether orientation swapped the axes.
    if (w >= fw || h >= fh || (w == h && fw != fh)) return false;
    *tw = w;
    *th = h;
    return true;
}

static void on_pb_size_prepared(void *loader, int w, int h, void *user_data) {
    PbSizeCtx *ctx = (PbSizeCtx *)user_data;
    if (!sb_image_dims_ok(w, h)) {
        ctx->rejected = true;
        ctx->api->loader_set_size(loader, 1, 1);
        return;
    }
    int mx = w > h ? w : h;
    sb_image_cap_dims(w, h, ctx->max_px, &ctx->full_w, &ctx->full_h);
    int tw = ctx->full_w, th = ctx->full_h;
    ctx->reduced = ctx->stage && pb_reduce_for_stage(*ctx->stage, ctx->full_w, ctx->full_h, &tw, &th);
    if (ctx->reduced || (uint32_t)mx > ctx->max_px) {
        ctx->api->loader_set_size(loader, tw, th);
    }
}

// With a non-NULL `stage`, the loader may decode below max_px. *full_w/*full_h then receive the
// upright size an unreduced decode would have produced, or stay 0 when the decode wasn't reduced.
static inline cairo_surface_t *sb_image_decode_pixbuf(const uint8_t *data, size_t len, uint32_t max_px,
                                                      const SbPreviewStage *stage,
                                                      uint16_t *full_w, uint16_t *full_h) {
    pthread_once(&g_pb_once, init_pixbuf_once);
    const SbPixbufApi *api = &g_pb_api;
    if (!api->ready) return NULL;

    void *loader = api->loader_new();
    if (!loader) return NULL;
    PbSizeCtx sctx = { .api = api, .max_px = max_px, .rejected = false, .stage = stage };
    void (*cb_raw)(void *l, int w, int h, void *ud) = on_pb_size_prepared;
    void (*cb_gen)(void) = NULL;
    memcpy(&cb_gen, &cb_raw, sizeof(cb_gen));
    api->sig_connect(loader, "size-prepared", cb_gen, &sctx, NULL, 0);

    bool ok = true;
    size_t pos = 0u;
    while (pos < len && ok && !sctx.rejected) {
        size_t chunk = len - pos;
        if (chunk > 65536u) chunk = 65536u;
        void *err = NULL;
        ok = api->loader_write(loader, data + pos, chunk, api->err_free ? &err : NULL) != 0;
        if (err && api->err_free) api->err_free(err);
        pos += chunk;
    }
    void *cerr = NULL;
    int closed = api->loader_close(loader, api->err_free ? &cerr : NULL);
    if (cerr && api->err_free) api->err_free(cerr);
    if (!ok || sctx.rejected || !closed) {
        api->unref(loader);
        return NULL;
    }

    void *pb = api->loader_get(loader);
    void *owned_pb = NULL;
    int raw_w = pb ? api->get_w(pb) : 0, raw_h = pb ? api->get_h(pb) : 0;
    if (pb && api->apply_orient) {
        owned_pb = api->apply_orient(pb);
        if (owned_pb) {
            pb = owned_pb;
            // owned_pb holds its own reference; free the unrotated original before converting.
            api->unref(loader);
            loader = NULL;
        }
    }
    cairo_surface_t *surf = NULL;
    if (pb) {
        int w = api->get_w(pb), h = api->get_h(pb);
        int stride = api->get_stride(pb), ch = api->get_ch(pb), bps = api->get_bps(pb);
        const uint8_t *px = api->get_pixels(pb);
        if (px && bps == 8 && (ch == 3 || ch == 4) && sb_image_dims_ok(w, h) &&
            stride >= w * ch) {
            surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
            if (surf && cairo_surface_status(surf) == CAIRO_STATUS_SUCCESS) {
                uint8_t *dst = cairo_image_surface_get_data(surf);
                int dstride = cairo_image_surface_get_stride(surf);
                for (int y = 0; y < h; y++) {
                    const uint8_t *sr = px + (size_t)y * (size_t)stride;
                    uint32_t *dr = (uint32_t *)(dst + (size_t)y * (size_t)dstride);
                    for (int x = 0; x < w; x++) {
                        const uint8_t *p = sr + (size_t)x * (size_t)ch;
                        uint32_t a = (ch == 4) ? p[3] : 255u;
                        uint32_t r = (a == 255u) ? p[0] : ((uint32_t)p[0] * a + 127u) / 255u;
                        uint32_t g = (a == 255u) ? p[1] : ((uint32_t)p[1] * a + 127u) / 255u;
                        uint32_t b = (a == 255u) ? p[2] : ((uint32_t)p[2] * a + 127u) / 255u;
                        dr[x] = (a << 24) | (r << 16) | (g << 8) | b;
                    }
                }
                cairo_surface_mark_dirty(surf);
                if (sctx.reduced && full_w && full_h) {
                    bool swapped = raw_w != raw_h && w == raw_h && h == raw_w;
                    *full_w = swapped ? sctx.full_h : sctx.full_w;
                    *full_h = swapped ? sctx.full_w : sctx.full_h;
                }
            } else if (surf) {
                cairo_surface_destroy(surf);
                surf = NULL;
            }
        }
    }
    if (owned_pb) api->unref(owned_pb);
    if (loader) api->unref(loader);
    return surf;
}
