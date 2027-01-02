// Pure C23 helpers for Windows HTTP transport and WIC image-to-PNG transcoding (http_win.c).
// No Win32 headers, so unit tests can compile and run on any host.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

// Computes the raw (pre-rotation) scale target (*raw_w, *raw_h) and final oriented output size
// (*out_w, *out_h) for a frame of size (w, h) with EXIF orientation 1..8 fitted into (max_w, max_h).
// Zero max_w or max_h leaves that axis unbounded. Out-of-range orientations behave as 1.
static inline void sb_http_oriented_dims(uint32_t w, uint32_t h, uint16_t orient,
                                         uint64_t max_w, uint64_t max_h,
                                         uint32_t *raw_w, uint32_t *raw_h,
                                         uint32_t *out_w, uint32_t *out_h) {
    bool swap = (orient >= 5u && orient <= 8u);
    uint32_t ew = swap ? h : w;
    uint32_t eh = swap ? w : h;
    uint32_t ow = ew;
    uint32_t oh = eh;
    if (ew > 0u && eh > 0u && ((max_w > 0u && ow > max_w) || (max_h > 0u && oh > max_h))) {
        double sx = max_w > 0u ? (double)max_w / (double)ew : 1.0;
        double sy = max_h > 0u ? (double)max_h / (double)eh : 1.0;
        double s = sx < sy ? sx : sy;
        ow = (uint32_t)((double)ew * s + 0.5);
        oh = (uint32_t)((double)eh * s + 0.5);
        if (ow == 0u) ow = 1u;
        if (oh == 0u) oh = 1u;
        if (max_w > 0u && ow > max_w) ow = (uint32_t)max_w;
        if (max_h > 0u && oh > max_h) oh = (uint32_t)max_h;
    }
    if (raw_w) *raw_w = swap ? oh : ow;
    if (raw_h) *raw_h = swap ? ow : oh;
    if (out_w) *out_w = ow;
    if (out_h) *out_h = oh;
}

// Applies EXIF orientation 2..8 to a tightly packed 32-bit-per-pixel buffer (sw x sh) and returns
// a newly allocated upright buffer, writing its dimensions to (*ow, *oh). Returns NULL for
// orientation 1, out-of-range orientations, invalid inputs, or allocation failure.
static inline uint8_t *sb_http_apply_orientation_bgra(const uint8_t *src, uint32_t sw, uint32_t sh,
                                                      uint16_t orient, uint32_t *ow, uint32_t *oh) {
    if (ow) *ow = sw;
    if (oh) *oh = sh;
    if (!src || sw == 0u || sh == 0u || orient < 2u || orient > 8u) return NULL;
    bool swap = (orient >= 5u);
    uint32_t dw = swap ? sh : sw;
    uint32_t dh = swap ? sw : sh;
    if ((size_t)dw > SIZE_MAX / 4u || (size_t)dh > SIZE_MAX / ((size_t)dw * 4u)) return NULL;
    uint8_t *dst = (uint8_t *)malloc((size_t)dw * (size_t)dh * 4u);
    if (!dst) return NULL;
    for (uint32_t y = 0u; y < dh; y++) {
        for (uint32_t x = 0u; x < dw; x++) {
            uint32_t sx = x;
            uint32_t sy = y;
            switch (orient) {
                case 2u: sx = sw - 1u - x; sy = y; break;
                case 3u: sx = sw - 1u - x; sy = sh - 1u - y; break;
                case 4u: sx = x; sy = sh - 1u - y; break;
                case 5u: sx = y; sy = x; break;
                case 6u: sx = y; sy = sh - 1u - x; break;
                case 7u: sx = sw - 1u - y; sy = sh - 1u - x; break;
                default: sx = sw - 1u - y; sy = x; break; // 8
            }
            memcpy(dst + ((size_t)y * dw + x) * 4u, src + ((size_t)sy * sw + sx) * 4u, 4u);
        }
    }
    if (ow) *ow = dw;
    if (oh) *oh = dh;
    return dst;
}

// Builds the WinHttpOpenRequest object name (origin-form request target) from cracked URL path and
// extra-info strings, stripping any RFC 3986 #fragment so WinHTTP does not escape '#' as %23 and
// send it to the server. Percent-encoded %23 in the input is preserved. Caller frees with free().
static inline wchar_t *sb_http_build_request_target_w(const wchar_t *wpath, const wchar_t *wextra) {
    size_t plen = 0u;
    bool path_had_frag = false;
    if (wpath) {
        while (wpath[plen] != L'\0') {
            if (wpath[plen] == L'#') {
                path_had_frag = true;
                break;
            }
            plen++;
        }
    }
    size_t elen = 0u;
    if (!path_had_frag && wextra) {
        while (wextra[elen] != L'\0' && wextra[elen] != L'#') elen++;
    }
    size_t head = plen == 0u ? 1u : plen;
    if (head >= SIZE_MAX / sizeof(wchar_t) || elen > SIZE_MAX / sizeof(wchar_t) - head - 1u) {
        return NULL;
    }
    wchar_t *wobj = (wchar_t *)malloc((head + elen + 1u) * sizeof(wchar_t));
    if (!wobj) return NULL;
    if (plen == 0u) {
        wobj[0] = L'/';
    } else {
        memcpy(wobj, wpath, plen * sizeof(wchar_t));
    }
    if (elen > 0u) memcpy(wobj + head, wextra, elen * sizeof(wchar_t));
    wobj[head + elen] = L'\0';
    return wobj;
}
