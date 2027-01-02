// Linux image/thumbnail decoder and bounded LRU cache (libs/gui2/linux/image_linux.c).
// PNG decodes via Cairo; JPEG/WebP/GIF optionally decode via dlopen("libgdk_pixbuf-2.0.so.0")
// with a size-prepared guard so Switchblade adds zero mandatory shared-library dependencies.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "image_linux.h"
#include "image_linux_pixbuf.h"
#include "image_linux_png.h"
#include "switchblade_abi.h"
#include "clip_blob_mem.h"

#include <cairo/cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SB_FNV_OFFSET 14695981039346656037uLL
#define SB_FNV_PRIME  1099511628211uLL

static uint64_t fnv1a_nonzero(const uint8_t *p, size_t n) {
    uint64_t h = SB_FNV_OFFSET;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= SB_FNV_PRIME;
    }
    return h ? h : 1uLL;
}

static uint64_t thumb_cache_key(uint64_t kind, uint16_t pw, uint16_t ph, uint16_t rad_milli,
                                float scale, const uint8_t *spec, size_t len) {
    uint64_t h = fnv1a_nonzero(spec, len);
    h = (h ^ kind) * SB_FNV_PRIME;
    if (kind == SWITCHBLADE_THUMB_PREVIEW) {
        // Preview requests are in points, but their texture size depends on the scale.
        uint32_t bits;
        memcpy(&bits, &scale, sizeof(bits));
        h = (h ^ (uint64_t)bits) * SB_FNV_PRIME;
    }
    h = (h ^ (uint64_t)pw) * SB_FNV_PRIME;
    h = (h ^ (uint64_t)ph) * SB_FNV_PRIME;
    h = (h ^ (uint64_t)rad_milli) * SB_FNV_PRIME;
    return h ? h : 1uLL;
}

static uint8_t *read_regular_file_capped(const uint8_t *spec, size_t spec_len, size_t *out_len) {
    if (!spec || spec_len == 0u || spec_len > SB_IMAGE_MAX_SPEC || !out_len) return NULL;
    if (memchr(spec, '\0', spec_len) != NULL) return NULL;
    uint8_t *mem = sb_clip_blob_copy((const char *)spec, spec_len, out_len);
    if (mem) return mem;
    char path[SB_IMAGE_MAX_SPEC + 1u];
    memcpy(path, spec, spec_len);
    path[spec_len] = '\0';

    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size <= 0 || (uint64_t)st.st_size > SB_IMAGE_MAX_FILE_BYTES) {
        close(fd);
        return NULL;
    }
    size_t want = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(want);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t got = 0u;
    while (got < want) {
        ssize_t r = read(fd, buf + got, want - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            return NULL;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (got != want) {
        free(buf);
        return NULL;
    }
    *out_len = got;
    return buf;
}

static bool is_png_bytes(const uint8_t *data, size_t len) {
    static const uint8_t sig[8] = { 0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au };
    return len >= 8u && memcmp(data, sig, sizeof(sig)) == 0;
}

static bool is_pixbuf_raster_bytes(const uint8_t *data, size_t len) {
    if (len >= 3u && data[0] == 0xFFu && data[1] == 0xD8u && data[2] == 0xFFu) return true;
    if (len >= 12u && memcmp(data, "RIFF", 4u) == 0 && memcmp(data + 8u, "WEBP", 4u) == 0) return true;
    if (len >= 6u && (memcmp(data, "GIF87a", 6u) == 0 || memcmp(data, "GIF89a", 6u) == 0)) return true;
    return false;
}

static void cairo_rrect(cairo_t *cr, double x, double y, double w, double h, double r) {
    double max_r = fmin(w, h) * 0.5;
    if (r < 0.0) r = 0.0;
    if (r > max_r) r = max_r;
    cairo_new_sub_path(cr);
    if (r <= 0.01) {
        cairo_rectangle(cr, x, y, w, h);
        return;
    }
    cairo_arc(cr, x + w - r, y + r,     r, -M_PI * 0.5, 0.0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0.0,         M_PI * 0.5);
    cairo_arc(cr, x + r,     y + h - r, r, M_PI * 0.5,  M_PI);
    cairo_arc(cr, x + r,     y + r,     r, M_PI,        M_PI * 1.5);
    cairo_close_path(cr);
}

// Convert Cairo native-endian premultiplied ARGB32 into straight-alpha RGBA8 so image_fs's
// premultiply in linear space leaves zero dark fringes on antialiased rounded corners.
// Works in place on a tightly packed buffer.
static void argb_to_straight_rgba(uint8_t *buf, size_t count) {
    for (size_t i = 0; i < count; i++) {
        uint8_t *dr = buf + i * 4u;
        uint32_t p;
        memcpy(&p, dr, 4u);
        uint32_t a = (p >> 24) & 0xFFu;
        uint32_t r = (p >> 16) & 0xFFu;
        uint32_t g = (p >> 8) & 0xFFu;
        uint32_t b = p & 0xFFu;
        if (a == 0u) {
            r = g = b = 0u;
        } else if (a < 255u) {
            r = (r * 255u + (a >> 1)) / a;
            g = (g * 255u + (a >> 1)) / a;
            b = (b * 255u + (a >> 1)) / a;
            if (r > 255u) r = 255u;
            if (g > 255u) g = 255u;
            if (b > 255u) b = 255u;
        }
        dr[0] = (uint8_t)r;
        dr[1] = (uint8_t)g;
        dr[2] = (uint8_t)b;
        dr[3] = (uint8_t)a;
    }
}

typedef struct {
    uint16_t w, h;                 // raster size
    uint16_t logical_w, logical_h; // size reported in the handle
} ThumbDims;

static uint8_t *decode_thumb(
    uint64_t kind, const uint8_t *spec, size_t spec_len,
    uint16_t req_pw, uint16_t req_ph, uint16_t rad_milli, float scale, ThumbDims *dims
) {
    *dims = (ThumbDims){ 0 };
    if (kind != SWITCHBLADE_THUMB_MINI && kind != SWITCHBLADE_THUMB_CARD &&
        kind != SWITCHBLADE_THUMB_PREVIEW) {
        return NULL;
    }
    bool preview = kind == SWITCHBLADE_THUMB_PREVIEW;
    float sc_f = (isfinite(scale) && scale >= 1.0f && scale <= 8.0f) ? scale : 1.0f;
    SbPreviewStage stage = { .stage_w = req_pw, .stage_h = req_ph, .scale = sc_f };
    uint32_t max_px = preview ? SB_THUMB_PREVIEW_MAX_PX
                    : ((kind == SWITCHBLADE_THUMB_CARD) ? 512u : 128u);

    size_t file_len = 0u;
    uint8_t *file_buf = read_regular_file_capped(spec, spec_len, &file_len);
    if (!file_buf) return NULL;

    cairo_surface_t *src = NULL;
    uint16_t lw = 0u, lh = 0u;
    if (is_png_bytes(file_buf, file_len)) {
        src = sb_image_decode_png(file_buf, file_len, max_px, preview ? &stage : NULL,
                                  req_pw, req_ph, &lw, &lh);
    } else if (is_pixbuf_raster_bytes(file_buf, file_len)) {
        src = sb_image_decode_pixbuf(file_buf, file_len, max_px, preview ? &stage : NULL, &lw, &lh);
    }
    free(file_buf);
    if (!src) return NULL;

    int sw = cairo_image_surface_get_width(src);
    int sh = cairo_image_surface_get_height(src);
    if (!sb_image_dims_ok(sw, sh)) {
        cairo_surface_destroy(src);
        return NULL;
    }

    uint16_t pw = req_pw, ph = req_ph;
    if (preview) {
        if (lw == 0u || lh == 0u) sb_image_cap_dims(sw, sh, max_px, &lw, &lh);
        sb_preview_texture_dims(lw, lh, stage, &pw, &ph);
    } else {
        lw = pw;
        lh = ph;
    }
    if (pw == 0u || ph == 0u || pw > 4096u || ph > 4096u) {
        cairo_surface_destroy(src);
        return NULL;
    }

    // Draw straight into the returned buffer instead of a separate Cairo surface.
    size_t count = (size_t)pw * (size_t)ph;
    uint8_t *rgba = (uint8_t *)calloc(count, 4u);
    cairo_surface_t *dst = rgba ? cairo_image_surface_create_for_data(
        rgba, CAIRO_FORMAT_ARGB32, (int)pw, (int)ph, (int)pw * 4) : NULL;
    cairo_t *cr = (dst && cairo_surface_status(dst) == CAIRO_STATUS_SUCCESS) ? cairo_create(dst) : NULL;
    if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
        if (cr) cairo_destroy(cr);
        if (dst) cairo_surface_destroy(dst);
        cairo_surface_destroy(src);
        free(rgba);
        return NULL;
    }

    double sc = (double)sc_f;
    double clip_r = 0.0;
    double dx = 0.0, dy = 0.0, sx = (double)pw / (double)sw, sy = (double)ph / (double)sh;
    if (kind == SWITCHBLADE_THUMB_MINI) {
        clip_r = (double)pw * 0.27;
        double cov = fmax(sx, sy);
        sx = sy = cov;
        dx = ((double)pw - (double)sw * cov) * 0.5;
        dy = ((double)ph - (double)sh * cov) * 0.5;
    } else if (kind == SWITCHBLADE_THUMB_CARD) {
        double r_pt = (rad_milli > 0u) ? ((double)rad_milli / 16.0) : 8.0;
        clip_r = fmin(r_pt * sc, fmin((double)pw, (double)ph) * 0.5);
        double cov = fmax(sx, sy);
        sx = sy = cov;
        dx = ((double)pw - (double)sw * cov) * 0.5;
        dy = ((double)ph - (double)sh * cov) * 0.5;
    } else {
        // THUMB_PREVIEW: round proportionally to the target stage box so corners stay crisp.
        // The radius is worked out in logical pixels, then carried over to the texture.
        double stage_w = req_pw > 20u ? ((double)req_pw - 20.0) : 320.0;
        double stage_h = req_ph > 20u ? ((double)req_ph - 20.0) : 240.0;
        double fit = fmin(fmin(stage_w / (double)lw, stage_h / (double)lh), 1.0);
        double r_pt = (rad_milli > 0u) ? ((double)rad_milli / 16.0) : 9.0;
        clip_r = fmin(r_pt / fmax(fit, 0.05), fmin((double)lw, (double)lh) * 0.28);
        clip_r *= (double)pw / (double)lw;
    }

    cairo_save(cr);
    cairo_rrect(cr, 0.0, 0.0, (double)pw, (double)ph, clip_r);
    cairo_clip(cr);
    cairo_translate(cr, dx, dy);
    cairo_scale(cr, sx, sy);
    cairo_set_source_surface(cr, src, 0.0, 0.0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
    cairo_paint(cr);
    cairo_restore(cr);

    if (kind == SWITCHBLADE_THUMB_MINI && pw >= 4u && ph >= 4u) {
        cairo_rrect(cr, 0.75, 0.75, (double)pw - 1.5, (double)ph - 1.5, fmax(clip_r - 0.75, 1.0));
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.22);
        cairo_set_line_width(cr, 1.5);
        cairo_stroke(cr);
    }

    bool ok = (cairo_status(cr) == CAIRO_STATUS_SUCCESS);
    cairo_destroy(cr);
    cairo_surface_destroy(src);
    cairo_surface_flush(dst);
    cairo_surface_destroy(dst);
    if (!ok) {
        free(rgba);
        return NULL;
    }
    argb_to_straight_rgba(rgba, count);
    *dims = (ThumbDims){ .w = pw, .h = ph, .logical_w = lw, .logical_h = lh };
    return rgba;
}

uint8_t *sb_image_decode_thumb_rgba(
    uint64_t kind, const uint8_t *spec, size_t spec_len,
    uint16_t req_pw, uint16_t req_ph, uint16_t rad_milli, float scale,
    uint16_t *out_w, uint16_t *out_h
) {
    if (!out_w || !out_h) return NULL;
    ThumbDims d;
    uint8_t *rgba = decode_thumb(kind, spec, spec_len, req_pw, req_ph, rad_milli, scale, &d);
    *out_w = d.w;
    *out_h = d.h;
    return rgba;
}

// --- Bounded LRU thumbnail cache + lazy single background decode worker ---
typedef struct {
    bool     used;
    uint64_t key;
    uint64_t path_hash;
    uint64_t lru_seq;
    size_t   bytes;
    uint16_t w; // logical size reported in the handle
    uint16_t h;
} ThumbSlot;

typedef struct {
    uint64_t key;
    uint64_t path_hash;
    uint64_t kind;
    uint16_t pw;
    uint16_t ph;
    uint16_t rad_milli;
    float    scale;
    uint8_t *spec;
    size_t   spec_len;
} ThumbJob;

typedef struct {
    uint64_t key;
    uint64_t path_hash;
    ThumbDims d;
    uint8_t *rgba;
} ReadyThumb;

typedef struct {
    uint64_t key;
    uint64_t path_hash;
} KeyPath;

struct SbThumbCache {
    SbThumbOps      ops;
    bool            headless;
    size_t          max_bytes;
    bool            default_budget;
    size_t          used_bytes;
    uint32_t        used_count;
    uint64_t        lru_clock;
    ThumbSlot       slots[SB_THUMB_SLOT_CAP]; // index i -> blood_ui_image id (i + 1)

    pthread_mutex_t mu;
    pthread_cond_t  cv;
    pthread_t       worker;
    bool            worker_started;
    bool            shutdown;
    ThumbJob        queue[SB_THUMB_QUEUE_CAP];
    uint32_t        queue_count;
    ReadyThumb      ready[SB_THUMB_READY_CAP];
    uint32_t        ready_count;
    KeyPath         inflight[SB_THUMB_INFLIGHT_CAP];
    uint32_t        inflight_count;
    KeyPath         failed[SB_THUMB_INFLIGHT_CAP];
    uint32_t        failed_count;
    uint32_t        failed_next;
};

static bool kp_has(const KeyPath *arr, uint32_t n, uint64_t key) {
    for (uint32_t i = 0; i < n; i++) {
        if (arr[i].key == key) return true;
    }
    return false;
}

static void inflight_clear_locked(SbThumbCache *tc, uint64_t key) {
    for (uint32_t i = 0; i < tc->inflight_count; i++) {
        if (tc->inflight[i].key == key) {
            tc->inflight[i] = tc->inflight[--tc->inflight_count];
            return;
        }
    }
}

static void failed_mark_locked(SbThumbCache *tc, uint64_t key, uint64_t phash) {
    for (uint32_t i = 0; i < tc->failed_count; i++) {
        if (tc->failed[i].key == key) {
            tc->failed[i].path_hash = phash;
            return;
        }
    }
    if (tc->failed_count < SB_THUMB_INFLIGHT_CAP) {
        tc->failed[tc->failed_count++] = (KeyPath){ .key = key, .path_hash = phash };
    } else {
        uint32_t slot = tc->failed_next % SB_THUMB_INFLIGHT_CAP;
        tc->failed[slot] = (KeyPath){ .key = key, .path_hash = phash };
        tc->failed_next = (slot + 1u) % SB_THUMB_INFLIGHT_CAP;
    }
}

static void *thumb_worker_main(void *arg) {
    SbThumbCache *tc = (SbThumbCache *)arg;
    for (;;) {
        pthread_mutex_lock(&tc->mu);
        while (!tc->shutdown && tc->queue_count == 0u) {
            pthread_cond_wait(&tc->cv, &tc->mu);
        }
        if (tc->shutdown) {
            pthread_mutex_unlock(&tc->mu);
            return NULL;
        }
        // Pop newest request (LIFO) so fast scrolling prioritizes currently visible thumbnails.
        ThumbJob job = tc->queue[--tc->queue_count];
        pthread_mutex_unlock(&tc->mu);

        ThumbDims d;
        uint8_t *rgba = decode_thumb(
            job.kind, job.spec, job.spec_len, job.pw, job.ph, job.rad_milli, job.scale, &d);
        free(job.spec);

        bool wake = false;
        uint8_t *dropped = NULL;
        pthread_mutex_lock(&tc->mu);
        if (!tc->shutdown && kp_has(tc->inflight, tc->inflight_count, job.key)) {
            if (rgba && d.w > 0u && d.h > 0u) {
                if (tc->ready_count >= SB_THUMB_READY_CAP) {
                    dropped = tc->ready[0].rgba;
                    inflight_clear_locked(tc, tc->ready[0].key);
                    memmove(&tc->ready[0], &tc->ready[1], (SB_THUMB_READY_CAP - 1u) * sizeof(ReadyThumb));
                    tc->ready_count = SB_THUMB_READY_CAP - 1u;
                }
                tc->ready[tc->ready_count++] = (ReadyThumb){
                    .key = job.key, .path_hash = job.path_hash, .d = d, .rgba = rgba,
                };
                rgba = NULL;
                wake = true;
            } else {
                inflight_clear_locked(tc, job.key);
                failed_mark_locked(tc, job.key, job.path_hash);
            }
        }
        pthread_mutex_unlock(&tc->mu);
        free(dropped);
        free(rgba);
        if (wake && tc->ops.wake) tc->ops.wake(tc->ops.ctx);
    }
}

static void release_slot(SbThumbCache *tc, uint32_t ix, bool destroy_now) {
    if (!tc->slots[ix].used) return;
    if (tc->ops.release) tc->ops.release(tc->ops.ctx, ix + 1u, destroy_now);
    tc->used_bytes -= tc->slots[ix].bytes;
    tc->used_count--;
    tc->slots[ix] = (ThumbSlot){ 0 };
}

static bool evict_lru_one(SbThumbCache *tc) {
    uint32_t oldest = SB_THUMB_SLOT_CAP;
    uint64_t min_seq = UINT64_MAX;
    for (uint32_t i = 0; i < SB_THUMB_SLOT_CAP; i++) {
        if (tc->slots[i].used && (oldest == SB_THUMB_SLOT_CAP || tc->slots[i].lru_seq < min_seq)) {
            min_seq = tc->slots[i].lru_seq;
            oldest = i;
        }
    }
    if (oldest == SB_THUMB_SLOT_CAP) return false;
    release_slot(tc, oldest, false);
    return true;
}

static uint32_t upload_into_cache(SbThumbCache *tc, uint64_t key, uint64_t phash,
                                  ThumbDims d, const uint8_t *rgba) {
    if (!tc->ops.upload || !rgba || d.w == 0u || d.h == 0u) return 0u;
    size_t need = (size_t)d.w * (size_t)d.h * 4u;
    if (need > tc->max_bytes) return 0u;
    while (tc->used_count >= SB_THUMB_SLOT_CAP || tc->used_bytes > tc->max_bytes - need) {
        if (!evict_lru_one(tc)) return 0u;
    }
    uint32_t ix = SB_THUMB_SLOT_CAP;
    for (uint32_t i = 0; i < SB_THUMB_SLOT_CAP; i++) {
        if (!tc->slots[i].used) { ix = i; break; }
    }
    if (ix == SB_THUMB_SLOT_CAP) return 0u;
    uint32_t got = tc->ops.upload(tc->ops.ctx, ix + 1u, rgba, (uint64_t)need, d.w, d.h);
    if (got == 0u) return 0u;
    tc->slots[ix] = (ThumbSlot){
        .used = true, .key = key, .path_hash = phash,
        .lru_seq = ++tc->lru_clock, .bytes = need, .w = d.logical_w, .h = d.logical_h,
    };
    tc->used_bytes += need;
    tc->used_count++;
    return got;
}

SbThumbCache *sb_thumb_create(const SbThumbOps *ops, bool headless, size_t max_bytes) {
    if (!ops || !ops->upload) return NULL;
    SbThumbCache *tc = (SbThumbCache *)calloc(1, sizeof(SbThumbCache));
    if (!tc) return NULL;
    tc->ops = *ops;
    tc->headless = headless;
    tc->max_bytes = max_bytes > 0u ? max_bytes : SB_THUMB_MAX_BYTES;
    tc->default_budget = tc->max_bytes == SB_THUMB_MAX_BYTES;
    pthread_mutex_init(&tc->mu, NULL);
    pthread_cond_init(&tc->cv, NULL);
    return tc;
}

static void clear_async_locked(SbThumbCache *tc) {
    for (uint32_t i = 0; i < tc->queue_count; i++) free(tc->queue[i].spec);
    tc->queue_count = 0u;
    for (uint32_t i = 0; i < tc->ready_count; i++) free(tc->ready[i].rgba);
    tc->ready_count = 0u;
    tc->inflight_count = 0u;
    tc->failed_count = 0u;
    tc->failed_next = 0u;
}

void sb_thumb_destroy(SbThumbCache *tc) {
    if (!tc) return;
    pthread_mutex_lock(&tc->mu);
    tc->shutdown = true;
    bool join = tc->worker_started;
    pthread_cond_broadcast(&tc->cv);
    pthread_mutex_unlock(&tc->mu);
    if (join) pthread_join(tc->worker, NULL);
    pthread_mutex_lock(&tc->mu);
    clear_async_locked(tc);
    pthread_mutex_unlock(&tc->mu);
    pthread_cond_destroy(&tc->cv);
    pthread_mutex_destroy(&tc->mu);
    free(tc);
}

void sb_thumb_sync(SbThumbCache *tc) {
    if (!tc || tc->headless) return;
    for (;;) {
        ReadyThumb rt = { 0 };
        pthread_mutex_lock(&tc->mu);
        if (tc->ready_count == 0u) {
            pthread_mutex_unlock(&tc->mu);
            break;
        }
        rt = tc->ready[--tc->ready_count];
        inflight_clear_locked(tc, rt.key);
        pthread_mutex_unlock(&tc->mu);
        if (rt.rgba && rt.d.w > 0u && rt.d.h > 0u) {
            (void)upload_into_cache(tc, rt.key, rt.path_hash, rt.d, rt.rgba);
        }
        free(rt.rgba);
    }
}

_Static_assert((size_t)SB_THUMB_PREVIEW_MAX_PX * SB_THUMB_PREVIEW_MAX_PX * 4u <= SB_THUMB_MAX_BYTES,
               "one maximum-size preview must fit the thumbnail cache");

static size_t default_budget_for(float sc) {
    if (sc <= 2.0f) return SB_THUMB_MAX_BYTES;
    double grown = (double)SB_THUMB_MAX_BYTES * ((double)sc / 2.0) * ((double)sc / 2.0);
    return (size_t)fmin(grown, (double)SB_THUMB_MAX_BYTES_HIDPI);
}

uint64_t sb_thumb_resolve(
    SbThumbCache *tc, uint64_t kind, const uint8_t *spec, uint64_t spec_len,
    uint64_t w_pt_milli, uint64_t h_pt_milli, uint64_t radius_milli, float scale
) {
    if (!tc || !spec || spec_len == 0u || spec_len > SB_IMAGE_MAX_SPEC) return 0u;
    if (memchr(spec, '\0', (size_t)spec_len) != NULL) return 0u;
    float sc = (isfinite(scale) && scale >= 1.0f && scale <= 8.0f) ? scale : 1.0f;
    float w_pt = (float)w_pt_milli / 16.0f;
    float h_pt = (float)h_pt_milli / 16.0f;
    uint16_t pw = 64u, ph = 64u;
    uint16_t rad_key = (uint16_t)(radius_milli > 65535u ? 65535u : radius_milli);

    if (kind == SWITCHBLADE_THUMB_MINI) {
        pw = 64u; ph = 64u; rad_key = 0u;
    } else if (kind == SWITCHBLADE_THUMB_CARD) {
        int rw = (int)roundf(fminf(w_pt * sc, 65535.0f));
        int rh = (int)roundf(fminf(h_pt * sc, 65535.0f));
        if (rw < 8) rw = 8;
        if (rh < 8) rh = 8;
        int mx = rw > rh ? rw : rh;
        if (mx > 512) {
            float k = 512.0f / (float)mx;
            rw = (int)fmaxf(8.0f, roundf((float)rw * k));
            rh = (int)fmaxf(8.0f, roundf((float)rh * k));
        }
        pw = (uint16_t)rw;
        ph = (uint16_t)rh;
    } else if (kind == SWITCHBLADE_THUMB_PREVIEW) {
        pw = (uint16_t)fmaxf(16.0f, fminf(4096.0f, roundf(w_pt)));
        ph = (uint16_t)fmaxf(16.0f, fminf(4096.0f, roundf(h_pt)));
    } else {
        return 0u;
    }

    // Shrinking back below current use is safe: the next upload evicts down to the new budget.
    if (tc->default_budget) tc->max_bytes = default_budget_for(sc);

    uint64_t key = thumb_cache_key(kind, pw, ph, rad_key, sc, spec, (size_t)spec_len);
    for (uint32_t i = 0; i < SB_THUMB_SLOT_CAP; i++) {
        if (tc->slots[i].used && tc->slots[i].key == key) {
            tc->slots[i].lru_seq = ++tc->lru_clock;
            return (uint64_t)(i + 1u) | ((uint64_t)tc->slots[i].w << 32) | ((uint64_t)tc->slots[i].h << 48);
        }
    }

    uint64_t phash = fnv1a_nonzero(spec, (size_t)spec_len);
    if (tc->headless) {
        if (kp_has(tc->failed, tc->failed_count, key)) return 0u;
        ThumbDims d;
        uint8_t *rgba = decode_thumb(kind, spec, (size_t)spec_len, pw, ph, rad_key, sc, &d);
        if (!rgba) {
            failed_mark_locked(tc, key, phash);
            return 0u;
        }
        uint32_t slot = upload_into_cache(tc, key, phash, d, rgba);
        free(rgba);
        if (slot == 0u) return 0u;
        return (uint64_t)slot | ((uint64_t)d.logical_w << 32) | ((uint64_t)d.logical_h << 48);
    }

    uint8_t *copy = (uint8_t *)malloc((size_t)spec_len);
    if (!copy) return 0u;
    memcpy(copy, spec, (size_t)spec_len);

    uint8_t *dropped_spec = NULL;
    pthread_mutex_lock(&tc->mu);
    if (tc->shutdown || kp_has(tc->failed, tc->failed_count, key) ||
        kp_has(tc->inflight, tc->inflight_count, key) ||
        tc->inflight_count >= SB_THUMB_INFLIGHT_CAP) {
        pthread_mutex_unlock(&tc->mu);
        free(copy);
        return 0u;
    }
    if (!tc->worker_started) {
        if (pthread_create(&tc->worker, NULL, thumb_worker_main, tc) != 0) {
            pthread_mutex_unlock(&tc->mu);
            free(copy);
            return 0u;
        }
        tc->worker_started = true;
    }
    if (tc->queue_count >= SB_THUMB_QUEUE_CAP) {
        dropped_spec = tc->queue[0].spec;
        inflight_clear_locked(tc, tc->queue[0].key);
        memmove(&tc->queue[0], &tc->queue[1], (SB_THUMB_QUEUE_CAP - 1u) * sizeof(ThumbJob));
        tc->queue_count = SB_THUMB_QUEUE_CAP - 1u;
    }
    tc->inflight[tc->inflight_count++] = (KeyPath){ .key = key, .path_hash = phash };
    tc->queue[tc->queue_count++] = (ThumbJob){
        .key = key, .path_hash = phash, .kind = kind,
        .pw = pw, .ph = ph, .rad_milli = rad_key, .scale = sc,
        .spec = copy, .spec_len = (size_t)spec_len,
    };
    pthread_cond_signal(&tc->cv);
    pthread_mutex_unlock(&tc->mu);
    free(dropped_spec);
    return 0u;
}

static uint64_t evict_all(SbThumbCache *tc, bool destroy_now) {
    uint64_t evicted = 0u;
    for (uint32_t i = 0; i < SB_THUMB_SLOT_CAP; i++) {
        if (tc->slots[i].used) {
            release_slot(tc, i, destroy_now);
            evicted++;
        }
    }
    pthread_mutex_lock(&tc->mu);
    clear_async_locked(tc);
    pthread_mutex_unlock(&tc->mu);
    return evicted;
}

uint64_t sb_thumb_evict(SbThumbCache *tc, const uint8_t *path, uint64_t path_len) {
    if (!tc) return 0u;
    if (!path || path_len == 0u) return evict_all(tc, false);

    uint64_t phash = fnv1a_nonzero(path, (size_t)path_len);
    uint64_t evicted = 0u;
    for (uint32_t i = 0; i < SB_THUMB_SLOT_CAP; i++) {
        if (tc->slots[i].used && tc->slots[i].path_hash == phash) {
            release_slot(tc, i, false);
            evicted++;
        }
    }
    pthread_mutex_lock(&tc->mu);
    for (uint32_t i = 0; i < tc->queue_count; ) {
        if (tc->queue[i].path_hash == phash) {
            free(tc->queue[i].spec);
            tc->queue[i] = tc->queue[--tc->queue_count];
        } else {
            i++;
        }
    }
    for (uint32_t i = 0; i < tc->ready_count; ) {
        if (tc->ready[i].path_hash == phash) {
            free(tc->ready[i].rgba);
            tc->ready[i] = tc->ready[--tc->ready_count];
        } else {
            i++;
        }
    }
    for (uint32_t i = 0; i < tc->inflight_count; ) {
        if (tc->inflight[i].path_hash == phash) {
            tc->inflight[i] = tc->inflight[--tc->inflight_count];
        } else {
            i++;
        }
    }
    uint32_t w = 0u, next = 0u;
    for (uint32_t i = 0; i < tc->failed_count; i++) {
        if (tc->failed[i].path_hash != phash) {
            if (i < tc->failed_next) next++;
            tc->failed[w++] = tc->failed[i];
        }
    }
    tc->failed_count = w;
    tc->failed_next = (w > 0u) ? (next % w) : 0u;
    pthread_mutex_unlock(&tc->mu);
    return evicted;
}

void sb_thumb_release_hidden(SbThumbCache *tc) {
    if (!tc) return;
    (void)evict_all(tc, true);
}

size_t sb_thumb_used_bytes(const SbThumbCache *tc) { return tc ? tc->used_bytes : 0u; }
size_t sb_thumb_max_bytes(const SbThumbCache *tc) { return tc ? tc->max_bytes : 0u; }
uint32_t sb_thumb_used_slots(const SbThumbCache *tc) { return tc ? tc->used_count : 0u; }
