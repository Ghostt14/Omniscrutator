// Streamed PNG downscaler for Linux thumbnails (libs/gui2/linux/image_linux_png.h).
// For large non-interlaced PNGs reduced by >= 2x, reads one scanline at a time with libpng
// into a premultiplied integer box prefilter before handing off to Cairo, avoiding a
// full-resolution ARGB32 surface allocation (~31.6 MiB at 4K). Falls back to Cairo's PNG
// stream decoder for small, interlaced, k < 2, or unsupported/corrupt inputs.
#pragma once

#include "image_linux_pixbuf.h"

#include <cairo/cairo.h>
#include <png.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Below 512x512 a full ARGB32 decode is under 1 MiB; let Cairo handle it directly.
#define SB_PNG_STREAM_MIN_PIXELS (512uLL * 512uLL)

typedef struct {
    const uint8_t *data;
    size_t         len;
    size_t         pos;
} SbPngMemRead;

static inline uint32_t sb_png_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static cairo_status_t sb_png_cairo_read(void *closure, unsigned char *out, unsigned int length) {
    SbPngMemRead *r = (SbPngMemRead *)closure;
    if ((size_t)length > r->len - r->pos) return CAIRO_STATUS_READ_ERROR;
    memcpy(out, r->data + r->pos, (size_t)length);
    r->pos += (size_t)length;
    return CAIRO_STATUS_SUCCESS;
}

static void sb_png_read_fn(png_structp png, png_bytep out, png_size_t length) {
    SbPngMemRead *r = (SbPngMemRead *)png_get_io_ptr(png);
    if (!r || (size_t)length > r->len - r->pos) {
        png_error(png, "truncated PNG");
        return;
    }
    memcpy(out, r->data + r->pos, (size_t)length);
    r->pos += (size_t)length;
}

static void sb_png_error_fn(png_structp png, png_const_charp msg) {
    (void)msg;
    png_longjmp(png, 1);
}

static void sb_png_warn_fn(png_structp png, png_const_charp msg) {
    (void)png;
    (void)msg;
}

static inline cairo_surface_t *sb_png_decode_cairo(const uint8_t *data, size_t len) {
    SbPngMemRead rr = { .data = data, .len = len, .pos = 0u };
    cairo_surface_t *src = cairo_image_surface_create_from_png_stream(sb_png_cairo_read, &rr);
    if (!src || cairo_surface_status(src) != CAIRO_STATUS_SUCCESS) {
        if (src) cairo_surface_destroy(src);
        return NULL;
    }
    int iw = cairo_image_surface_get_width(src);
    int ih = cairo_image_surface_get_height(src);
    if (!sb_image_dims_ok(iw, ih)) {
        cairo_surface_destroy(src);
        return NULL;
    }
    return src;
}

static inline void sb_png_accum_row(
    const uint8_t *row, uint64_t *acc,
    uint32_t w, uint32_t ow, uint32_t k, bool exact_x, bool has_alpha
) {
    uint32_t x0 = 0u;
    for (uint32_t bx = 0u; bx < ow; bx++) {
        uint32_t x1 = exact_x ? (x0 + k)
                              : (uint32_t)(((uint64_t)(bx + 1u) * (uint64_t)w) / (uint64_t)ow);
        uint64_t *a = acc + (size_t)bx * 4u;
        const uint8_t *p = row + (size_t)x0 * 4u;
        const uint8_t *end = row + (size_t)x1 * 4u;
        if (!has_alpha) {
            uint64_t sr = 0u, sg = 0u, sb = 0u;
            for (; p < end; p += 4) {
                sr += p[0];
                sg += p[1];
                sb += p[2];
            }
            a[0] += sr;
            a[1] += sg;
            a[2] += sb;
        } else {
            // Accumulate premultiplied (c * a) so transparent pixels never bleed or darken edges.
            uint64_t sr = 0u, sg = 0u, sb = 0u, sa = 0u;
            for (; p < end; p += 4) {
                uint32_t pa = p[3];
                if (pa != 0u) {
                    sr += (uint64_t)p[0] * pa;
                    sg += (uint64_t)p[1] * pa;
                    sb += (uint64_t)p[2] * pa;
                    sa += pa;
                }
            }
            a[0] += sr;
            a[1] += sg;
            a[2] += sb;
            a[3] += sa;
        }
        x0 = x1;
    }
}

static inline void sb_png_emit_row(
    const uint64_t *acc, uint32_t *dr,
    uint32_t w, uint32_t ow, uint32_t k, uint32_t bh, bool exact_x, bool has_alpha
) {
    uint32_t x0 = 0u;
    for (uint32_t bx = 0u; bx < ow; bx++) {
        uint32_t x1 = exact_x ? (x0 + k)
                              : (uint32_t)(((uint64_t)(bx + 1u) * (uint64_t)w) / (uint64_t)ow);
        uint64_t area = (uint64_t)(x1 - x0) * (uint64_t)bh;
        const uint64_t *a = acc + (size_t)bx * 4u;
        if (!has_alpha) {
            uint64_t half = area >> 1;
            uint32_t r = (uint32_t)((a[0] + half) / area);
            uint32_t g = (uint32_t)((a[1] + half) / area);
            uint32_t b = (uint32_t)((a[2] + half) / area);
            dr[bx] = 0xFF000000u | (r << 16) | (g << 8) | b;
        } else {
            uint64_t denom_c = area * 255u;
            uint64_t half_c = denom_c >> 1;
            uint32_t oa = (uint32_t)((a[3] + (area >> 1)) / area);
            uint32_t r = (uint32_t)((a[0] + half_c) / denom_c);
            uint32_t g = (uint32_t)((a[1] + half_c) / denom_c);
            uint32_t b = (uint32_t)((a[2] + half_c) / denom_c);
            if (r > oa) r = oa;
            if (g > oa) g = oa;
            if (b > oa) b = oa;
            dr[bx] = (oa << 24) | (r << 16) | (g << 8) | b;
        }
        x0 = x1;
    }
}

// Stream-decode a non-interlaced PNG with a box prefilter of factor k >= 2 into a
// premultiplied native-endian CAIRO_FORMAT_ARGB32 surface. Output dimensions are rounded
// (w / k, h / k) and source pixels are partitioned evenly across bins so remainders neither
// drop edge pixels nor skew the aspect ratio. Returns NULL if the caller should fall back.
static inline cairo_surface_t *sb_png_decode_streamed(
    const uint8_t *data, size_t len, uint32_t w, uint32_t h, uint32_t k
) {
    if (k < 2u || !sb_image_dims_ok((int64_t)w, (int64_t)h)) return NULL;
    uint32_t ow = (uint32_t)(((uint64_t)w + (uint64_t)(k / 2u)) / (uint64_t)k);
    uint32_t oh = (uint32_t)(((uint64_t)h + (uint64_t)(k / 2u)) / (uint64_t)k);
    if (ow == 0u || oh == 0u || ow >= w || oh >= h ||
        !sb_image_dims_ok((int64_t)ow, (int64_t)oh)) {
        return NULL;
    }

    png_structp png = png_create_read_struct(
        PNG_LIBPNG_VER_STRING, NULL, sb_png_error_fn, sb_png_warn_fn);
    if (!png) return NULL;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_read_struct(&png, NULL, NULL);
        return NULL;
    }

    // volatile so pointers assigned after setjmp stay valid if libpng longjmps.
    uint8_t *volatile row = NULL;
    uint64_t *volatile acc = NULL;
    cairo_surface_t *volatile surf = NULL;

    if (setjmp(png_jmpbuf(png)) != 0) {
        free(row);
        free(acc);
        if (surf) cairo_surface_destroy(surf);
        png_destroy_read_struct(&png, &info, NULL);
        return NULL;
    }

    SbPngMemRead rr = { .data = data, .len = len, .pos = 0u };
    png_set_user_limits(png, SB_IMAGE_MAX_DIM, SB_IMAGE_MAX_DIM);
    png_set_read_fn(png, &rr, sb_png_read_fn);
    png_read_info(png, info);

    png_uint_32 pw = 0u, ph = 0u;
    int bit_depth = 0, color_type = 0, interlace = 0;
    png_get_IHDR(png, info, &pw, &ph, &bit_depth, &color_type, &interlace, NULL, NULL);
    if (pw != w || ph != h || interlace != PNG_INTERLACE_NONE ||
        !sb_image_dims_ok((int64_t)pw, (int64_t)ph)) {
        png_destroy_read_struct(&png, &info, NULL);
        return NULL;
    }

    // Match Cairo's PNG transforms (no gamma/ICC adjustment).
    if (color_type == PNG_COLOR_TYPE_PALETTE) {
        png_set_palette_to_rgb(png);
    }
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) {
        png_set_expand_gray_1_2_4_to_8(png);
    }
    bool has_trns = png_get_valid(png, info, PNG_INFO_tRNS) != 0u;
    if (has_trns) {
        png_set_tRNS_to_alpha(png);
    }
    if (bit_depth == 16) {
        png_set_strip_16(png);
    }
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }
    bool has_alpha = ((color_type & PNG_COLOR_MASK_ALPHA) != 0) || has_trns;
    if (!has_alpha) {
        png_set_filler(png, 0xFFu, PNG_FILLER_AFTER);
    }

    png_read_update_info(png, info);
    size_t rowbytes = png_get_rowbytes(png, info);
    if (png_get_bit_depth(png, info) != 8 || png_get_channels(png, info) != 4 ||
        rowbytes < (size_t)w * 4u || rowbytes > (size_t)SB_IMAGE_MAX_DIM * 4u) {
        png_destroy_read_struct(&png, &info, NULL);
        return NULL;
    }

    row = (uint8_t *)malloc(rowbytes);
    acc = (uint64_t *)malloc((size_t)ow * 4u * sizeof(uint64_t));
    surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)ow, (int)oh);
    if (!row || !acc || !surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        free(row);
        free(acc);
        if (surf) cairo_surface_destroy(surf);
        png_destroy_read_struct(&png, &info, NULL);
        return NULL;
    }

    uint8_t *dst = cairo_image_surface_get_data(surf);
    int dstride = cairo_image_surface_get_stride(surf);
    uint8_t *rptr = row;
    uint64_t *aptr = acc;
    bool exact_x = (w == ow * k);

    uint32_t y0 = 0u;
    for (uint32_t by = 0u; by < oh; by++) {
        uint32_t y1 = (uint32_t)(((uint64_t)(by + 1u) * (uint64_t)h) / (uint64_t)oh);
        uint32_t bh = y1 - y0;
        memset(aptr, 0, (size_t)ow * 4u * sizeof(uint64_t));
        for (uint32_t y = y0; y < y1; y++) {
            png_read_row(png, rptr, NULL);
            sb_png_accum_row(rptr, aptr, w, ow, k, exact_x, has_alpha);
        }
        uint32_t *dr = (uint32_t *)(dst + (size_t)by * (size_t)dstride);
        sb_png_emit_row(aptr, dr, w, ow, k, bh, exact_x, has_alpha);
        y0 = y1;
    }

    png_read_end(png, NULL);
    free(row);
    free(acc);
    png_destroy_read_struct(&png, &info, NULL);
    cairo_surface_mark_dirty(surf);
    return surf;
}

// Decode a PNG buffer, streaming through a box prefilter when safe and profitable.
// When `stage` is non-NULL and the decode was reduced, *full_w/*full_h receive the logical
// size computed from the original IHDR dimensions (capped at max_px).
static inline cairo_surface_t *sb_image_decode_png(
    const uint8_t *data, size_t len,
    uint32_t max_px, const SbPreviewStage *stage,
    uint16_t req_pw, uint16_t req_ph,
    uint16_t *full_w, uint16_t *full_h
) {
    if (len < 33u || memcmp(data + 12u, "IHDR", 4u) != 0) return NULL;
    uint32_t ihdr_len = sb_png_be32(data + 8u);
    uint32_t w = sb_png_be32(data + 16u);
    uint32_t h = sb_png_be32(data + 20u);
    if (ihdr_len != 13u || !sb_image_dims_ok((int64_t)w, (int64_t)h)) return NULL;

    uint16_t lw = 0u, lh = 0u, dst_w = req_pw, dst_h = req_ph;
    if (stage) {
        sb_image_cap_dims((int)w, (int)h, max_px, &lw, &lh);
        sb_preview_texture_dims(lw, lh, *stage, &dst_w, &dst_h);
    }
    if (dst_w == 0u || dst_h == 0u || dst_w > 4096u || dst_h > 4096u) return NULL;

    uint8_t interlace = data[28];
    if (interlace == 0u && (uint64_t)w * (uint64_t)h >= SB_PNG_STREAM_MIN_PIXELS) {
        // min(w / dst_w, h / dst_h) covers both aspect-fit (PREVIEW) and cover-crop
        // (MINI/CARD, where 1 / max(dst_w / w, dst_h / h) == min(w / dst_w, h / dst_h)),
        // so neither axis is ever under-sampled.
        uint32_t kw = w / (uint32_t)dst_w;
        uint32_t kh = h / (uint32_t)dst_h;
        uint32_t k = kw < kh ? kw : kh;
        if (k >= 2u) {
            cairo_surface_t *src = sb_png_decode_streamed(data, len, w, h, k);
            if (src) {
                if (stage && full_w && full_h) {
                    *full_w = lw;
                    *full_h = lh;
                }
                return src;
            }
        }
    }

    return sb_png_decode_cairo(data, len);
}
