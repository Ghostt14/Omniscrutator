// Linux Cairo PNG decoder, proportional scaler, and memory-backed PNG encoder.
#define _GNU_SOURCE
#include "os_linux_http.h"
#include <cairo/cairo.h>
#include <math.h>

typedef struct {
    const uint8_t *data;
    size_t         len;
    size_t         pos;
} SbHttpPngRead;

static cairo_status_t sb_http_png_read(void *closure, unsigned char *out, unsigned int length) {
    SbHttpPngRead *r = (SbHttpPngRead *)closure;
    if ((size_t)length > r->len - r->pos) return CAIRO_STATUS_READ_ERROR;
    memcpy(out, r->data + r->pos, (size_t)length);
    r->pos += (size_t)length;
    return CAIRO_STATUS_SUCCESS;
}

typedef struct {
    uint8_t *buf;
    size_t   len;
    size_t   cap;
    bool     oom;
} SbHttpPngWrite;

static cairo_status_t sb_http_png_write(void *closure, const unsigned char *in, unsigned int length) {
    SbHttpPngWrite *w = (SbHttpPngWrite *)closure;
    size_t n = (size_t)length;
    if (w->oom || n > SB_HTTP_IMG_MAX_OUT - w->len) {
        w->oom = true;
        return CAIRO_STATUS_WRITE_ERROR;
    }
    if (w->len + n > w->cap) {
        size_t ncap = w->cap ? (w->cap * 2u) : 4096u;
        while (ncap < w->len + n) {
            ncap = (ncap > SB_HTTP_IMG_MAX_OUT / 2u) ? SB_HTTP_IMG_MAX_OUT : (ncap * 2u);
        }
        uint8_t *nb = (uint8_t *)realloc(w->buf, ncap);
        if (!nb) {
            w->oom = true;
            return CAIRO_STATUS_NO_MEMORY;
        }
        w->buf = nb;
        w->cap = ncap;
    }
    memcpy(w->buf + w->len, in, n);
    w->len += n;
    return CAIRO_STATUS_SUCCESS;
}

bool sb_linux_image_encode_png(
    const uint8_t *data,
    size_t data_len,
    uint64_t max_w,
    uint64_t max_h,
    uint8_t **out_buf,
    size_t *out_len
) {
    if (!out_buf || !out_len) return false;
    *out_buf = NULL;
    *out_len = 0u;
    if (!data || data_len < 33u || data_len > SB_HTTP_IMG_MAX_IN) return false;

    static const uint8_t kPngSig[8] = { 0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au };
    if (memcmp(data, kPngSig, 8u) != 0 || memcmp(data + 12u, "IHDR", 4u) != 0) return false;
    uint32_t ihdr_len = ((uint32_t)data[8] << 24) | ((uint32_t)data[9] << 16) |
                        ((uint32_t)data[10] << 8) | (uint32_t)data[11];
    uint32_t w = ((uint32_t)data[16] << 24) | ((uint32_t)data[17] << 16) |
                 ((uint32_t)data[18] << 8) | (uint32_t)data[19];
    uint32_t h = ((uint32_t)data[20] << 24) | ((uint32_t)data[21] << 16) |
                 ((uint32_t)data[22] << 8) | (uint32_t)data[23];
    if (ihdr_len != 13u || w == 0u || w > SB_HTTP_IMG_MAX_DIM || h == 0u || h > SB_HTTP_IMG_MAX_DIM) {
        return false;
    }
    if ((uint64_t)w * (uint64_t)h > SB_HTTP_IMG_MAX_PIXELS) return false;

    SbHttpPngRead rr = { .data = data, .len = data_len, .pos = 0u };
    cairo_surface_t *src = cairo_image_surface_create_from_png_stream(sb_http_png_read, &rr);
    if (!src || cairo_surface_status(src) != CAIRO_STATUS_SUCCESS) {
        if (src) cairo_surface_destroy(src);
        return false;
    }
    int iw = cairo_image_surface_get_width(src);
    int ih = cairo_image_surface_get_height(src);
    if (iw <= 0 || ih <= 0 || (uint32_t)iw > SB_HTTP_IMG_MAX_DIM || (uint32_t)ih > SB_HTTP_IMG_MAX_DIM ||
        (uint64_t)iw * (uint64_t)ih > SB_HTTP_IMG_MAX_PIXELS) {
        cairo_surface_destroy(src);
        return false;
    }

    if (max_w > SB_HTTP_IMG_MAX_DIM) max_w = SB_HTTP_IMG_MAX_DIM;
    if (max_h > SB_HTTP_IMG_MAX_DIM) max_h = SB_HTTP_IMG_MAX_DIM;
    double scale = 1.0;
    if (max_w > 0uLL && (double)max_w / (double)iw < scale) scale = (double)max_w / (double)iw;
    if (max_h > 0uLL && (double)max_h / (double)ih < scale) scale = (double)max_h / (double)ih;
    int tw = (scale < 1.0) ? (int)llround((double)iw * scale) : iw;
    int th = (scale < 1.0) ? (int)llround((double)ih * scale) : ih;
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    if (max_w > 0uLL && (uint64_t)tw > max_w) tw = (int)max_w;
    if (max_h > 0uLL && (uint64_t)th > max_h) th = (int)max_h;

    cairo_surface_t *out_surf = src;
    if (tw != iw || th != ih) {
        cairo_surface_t *dst = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, tw, th);
        if (!dst || cairo_surface_status(dst) != CAIRO_STATUS_SUCCESS) {
            if (dst) cairo_surface_destroy(dst);
            cairo_surface_destroy(src);
            return false;
        }
        cairo_t *cr = cairo_create(dst);
        if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
            if (cr) cairo_destroy(cr);
            cairo_surface_destroy(dst);
            cairo_surface_destroy(src);
            return false;
        }
        cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
        cairo_scale(cr, (double)tw / (double)iw, (double)th / (double)ih);
        cairo_set_source_surface(cr, src, 0.0, 0.0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_paint(cr);
        bool cr_ok = (cairo_status(cr) == CAIRO_STATUS_SUCCESS);
        cairo_destroy(cr);
        cairo_surface_destroy(src);
        if (!cr_ok) {
            cairo_surface_destroy(dst);
            return false;
        }
        out_surf = dst;
    }

    SbHttpPngWrite wb = {0};
    cairo_status_t ws = cairo_surface_write_to_png_stream(out_surf, sb_http_png_write, &wb);
    cairo_surface_destroy(out_surf);
    if (ws == CAIRO_STATUS_SUCCESS && !wb.oom && wb.buf && wb.len >= 33u) {
        *out_buf = wb.buf;
        *out_len = wb.len;
        return true;
    }
    free(wb.buf);
    return false;
}
