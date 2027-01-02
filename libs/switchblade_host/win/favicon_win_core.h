// Pure C23 helpers for Windows website favicon fetching, caching, and rasterization.
// Mirrors the security, privacy, and UX contract of libs/switchblade_host/mac/thumb_mac.m.
// No Win32 headers, so unit tests compile and run on any host.
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SBW_FAV_RAW_MAX_UTF16    180u
#define SBW_FAV_HOST_MIN         4u
#define SBW_FAV_HOST_MAX         240u
#define SBW_FAV_LABEL_MAX        63u
#define SBW_FAV_MIN_BYTES        32u
#define SBW_FAV_MAX_BYTES        262144u
#define SBW_FAV_MIN_DIM          8u
#define SBW_FAV_MAX_DIM          1024u
#define SBW_FAV_DECODE_MAX_DIM   128u
#define SBW_FAV_REQ_TIMEOUT_MS   4000
#define SBW_FAV_TOTAL_TIMEOUT_MS 6000uLL
#define SBW_FAV_RETRY_MS         30000uLL
#define SBW_FAV_MAX_REDIRECTS    3u
#define SBW_FAV_URL_MAX          2048u
#define SBW_FAV_INFLIGHT_CAP     128u
#define SBW_FAV_FAILED_CAP       256u

static inline bool sbw_fav_is_ascii_host_char(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '.' || c == '-';
}

static inline char sbw_fav_ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

// Validates raw UTF-8 hostname input before optional IDN-to-ASCII conversion.
// Rejects empty input, embedded NUL, malformed UTF-8, > 180 UTF-16 code units,
// and any ASCII byte outside [A-Za-z0-9.-] (never strips invalid bytes).
static inline bool sbw_fav_precheck_utf8(const uint8_t *raw, size_t len, bool *out_has_non_ascii) {
    if (out_has_non_ascii) *out_has_non_ascii = false;
    if (!raw || len == 0u || len > SBW_FAV_RAW_MAX_UTF16 * 3u) return false;
    bool non_ascii = false;
    size_t u16_len = 0u;
    size_t i = 0u;
    while (i < len) {
        uint8_t b0 = raw[i];
        if (b0 < 0x80u) {
            if (!sbw_fav_is_ascii_host_char(b0)) return false;
            i += 1u;
            u16_len += 1u;
        } else if ((b0 & 0xE0u) == 0xC0u) {
            if (i + 1u >= len) return false;
            uint8_t b1 = raw[i + 1u];
            if ((b1 & 0xC0u) != 0x80u) return false;
            uint32_t cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(b1 & 0x3Fu);
            if (cp < 0x80u) return false;
            non_ascii = true;
            i += 2u;
            u16_len += 1u;
        } else if ((b0 & 0xF0u) == 0xE0u) {
            if (i + 2u >= len) return false;
            uint8_t b1 = raw[i + 1u], b2 = raw[i + 2u];
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
            uint32_t cp = ((uint32_t)(b0 & 0x0Fu) << 12) |
                          ((uint32_t)(b1 & 0x3Fu) << 6) |
                          (uint32_t)(b2 & 0x3Fu);
            if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
            non_ascii = true;
            i += 3u;
            u16_len += 1u;
        } else if ((b0 & 0xF8u) == 0xF0u) {
            if (i + 3u >= len) return false;
            uint8_t b1 = raw[i + 1u], b2 = raw[i + 2u], b3 = raw[i + 3u];
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return false;
            uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) |
                          ((uint32_t)(b1 & 0x3Fu) << 12) |
                          ((uint32_t)(b2 & 0x3Fu) << 6) |
                          (uint32_t)(b3 & 0x3Fu);
            if (cp < 0x10000u || cp > 0x10FFFFu) return false;
            non_ascii = true;
            i += 4u;
            u16_len += 2u;
        } else {
            return false;
        }
        if (u16_len > SBW_FAV_RAW_MAX_UTF16) return false;
    }
    if (out_has_non_ascii) *out_has_non_ascii = non_ascii;
    return true;
}

static inline bool sbw_fav_has_suffix(const char *s, size_t slen, const char *suf) {
    size_t n = strlen(suf);
    return slen >= n && memcmp(s + (slen - n), suf, n) == 0;
}

// Validates and lowercases an ASCII (or already Punycode-encoded) hostname,
// matching favicon_sanitize_host in thumb_mac.m.
static inline bool sbw_fav_validate_ascii_host(const char *ascii, size_t len,
                                               char *out, size_t out_cap) {
    if (out && out_cap > 0u) out[0] = '\0';
    if (!ascii || !out || len < SBW_FAV_HOST_MIN || len > SBW_FAV_HOST_MAX || out_cap <= len) {
        return false;
    }
    char tmp[SBW_FAV_HOST_MAX + 1u];
    bool saw_dot = false;
    size_t last_dot = 0u;
    size_t label_start = 0u;
    for (size_t i = 0u; i <= len; i++) {
        char c = '.';
        if (i < len) {
            uint8_t b = (uint8_t)ascii[i];
            if (b >= 0x80u) return false;
            c = sbw_fav_ascii_lower((char)b);
            tmp[i] = c;
        }
        if (c == '.') {
            size_t label_len = i - label_start;
            if (label_len == 0u || label_len > SBW_FAV_LABEL_MAX) return false;
            if (tmp[label_start] == '-' || tmp[i - 1u] == '-') return false;
            if (i < len) {
                saw_dot = true;
                last_dot = i;
            }
            label_start = i + 1u;
        } else if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return false;
        }
    }
    if (!saw_dot) return false;
    tmp[len] = '\0';

    const char *tld = tmp + last_dot + 1u;
    size_t tld_len = len - (last_dot + 1u);
    if (tld_len < 2u) return false;
    if (tld_len >= 4u && memcmp(tld, "xn--", 4u) == 0) {
        if (tld_len < 5u || tld[4] == '-') return false;
    } else {
        for (size_t i = 0u; i < tld_len; i++) {
            if (tld[i] < 'a' || tld[i] > 'z') return false;
        }
    }

    static const char *const bad_suffixes[] = {
        ".local", ".localhost", ".localdomain", ".internal", ".intranet",
        ".lan", ".home", ".corp", ".private", ".onion", ".ts.net", ".nip.io", ".sslip.io",
    };
    for (size_t i = 0u; i < sizeof(bad_suffixes) / sizeof(bad_suffixes[0]); i++) {
        if (sbw_fav_has_suffix(tmp, len, bad_suffixes[i])) return false;
    }

    memcpy(out, tmp, len + 1u);
    return true;
}

// True when a lowercase hostname's first label is a legacy Windows DOS device name
// (Win32 treats CON.foo, AUX.foo, NUL.foo, PRN.foo, COM1..9.foo, LPT1..9.foo specially).
static inline bool sbw_fav_is_dos_device_label(const char *label, size_t len) {
    if (!label) return false;
    if (len == 3u) {
        return memcmp(label, "con", 3u) == 0 || memcmp(label, "prn", 3u) == 0 ||
               memcmp(label, "aux", 3u) == 0 || memcmp(label, "nul", 3u) == 0;
    }
    if (len == 4u && label[3] >= '1' && label[3] <= '9') {
        return memcmp(label, "com", 3u) == 0 || memcmp(label, "lpt", 3u) == 0;
    }
    return false;
}

// Builds the flat cache filename inside favicons-v2/: "<host>.img", or "_<host>.img"
// when the first label is a reserved DOS device name ('_' cannot appear in valid hosts).
static inline bool sbw_fav_cache_filename(const char *host, char *out, size_t out_cap) {
    if (out && out_cap > 0u) out[0] = '\0';
    if (!host || !out) return false;
    char clean[SBW_FAV_HOST_MAX + 1u];
    if (!sbw_fav_validate_ascii_host(host, strlen(host), clean, sizeof(clean))) return false;
    const char *dot = strchr(clean, '.');
    size_t first_len = dot ? (size_t)(dot - clean) : strlen(clean);
    const char *prefix = sbw_fav_is_dos_device_label(clean, first_len) ? "_" : "";
    int n = snprintf(out, out_cap, "%s%s.img", prefix, clean);
    if (n <= 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

static inline bool sbw_fav_build_ddg_url(const char *host, char *out, size_t out_cap) {
    if (out && out_cap > 0u) out[0] = '\0';
    if (!host || !out) return false;
    char clean[SBW_FAV_HOST_MAX + 1u];
    if (!sbw_fav_validate_ascii_host(host, strlen(host), clean, sizeof(clean))) return false;
    int n = snprintf(out, out_cap, "https://icons.duckduckgo.com/ip3/%s.ico", clean);
    if (n <= 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

static inline bool sbw_fav_build_google_url(const char *host, char *out, size_t out_cap) {
    if (out && out_cap > 0u) out[0] = '\0';
    if (!host || !out) return false;
    char clean[SBW_FAV_HOST_MAX + 1u];
    if (!sbw_fav_validate_ascii_host(host, strlen(host), clean, sizeof(clean))) return false;
    int n = snprintf(out, out_cap, "https://www.google.com/s2/favicons?domain=%s&sz=64", clean);
    if (n <= 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

static inline bool sbw_fav_status_ok(uint32_t status) {
    return status >= 200u && status < 300u;
}

static inline bool sbw_fav_is_redirect_status(uint32_t status) {
    return status == 301u || status == 302u || status == 303u || status == 307u || status == 308u;
}

static inline bool sbw_fav_size_ok(uint64_t len) {
    return len >= SBW_FAV_MIN_BYTES && len <= SBW_FAV_MAX_BYTES;
}

// Allows absent/empty Content-Type, raster image/* (excluding SVG), and application/octet-stream.
static inline bool sbw_fav_content_type_allowed(const char *ct) {
    if (!ct) return true;
    while (*ct == ' ' || *ct == '\t') ct++;
    size_t len = 0u;
    while (ct[len] != '\0' && ct[len] != ';' && ct[len] != '\r' && ct[len] != '\n') len++;
    while (len > 0u && (ct[len - 1u] == ' ' || ct[len - 1u] == '\t')) len--;
    if (len == 0u) return true;
    if (len >= 64u) return false;
    char low[64];
    for (size_t i = 0u; i < len; i++) {
        uint8_t b = (uint8_t)ct[i];
        if (b < 0x20u || b >= 0x7Fu) return false;
        low[i] = sbw_fav_ascii_lower((char)b);
    }
    low[len] = '\0';
    if (strcmp(low, "application/octet-stream") == 0) return true;
    if (len > 6u && memcmp(low, "image/", 6u) == 0) {
        if (strcmp(low, "image/svg+xml") == 0 || strcmp(low, "image/svg") == 0) return false;
        return true;
    }
    return false;
}

// Restricts initial and redirected favicon fetches to HTTPS port 443 on the two
// configured favicon providers and their static image CDNs (e.g. t0.gstatic.com).
static inline bool sbw_fav_redirect_target_allowed(bool is_https, const char *host,
                                                   size_t host_len, uint16_t port) {
    if (!is_https || (port != 0u && port != 443u)) return false;
    char clean[SBW_FAV_HOST_MAX + 1u];
    if (!sbw_fav_validate_ascii_host(host, host_len, clean, sizeof(clean))) return false;
    size_t clen = strlen(clean);
    static const char *const allowed[] = {
        "duckduckgo.com", "google.com", "gstatic.com", "googleusercontent.com",
    };
    for (size_t i = 0u; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
        size_t alen = strlen(allowed[i]);
        if (clen == alen && memcmp(clean, allowed[i], alen) == 0) return true;
        if (clen > alen + 1u && clean[clen - alen - 1u] == '.' &&
            memcmp(clean + (clen - alen), allowed[i], alen) == 0) {
            return true;
        }
    }
    return false;
}

// Resolves a Location header (absolute https:// URL or single-slash origin-relative path)
// against the current validated HTTPS host. Rejects downgrades, protocol-relative "//",
// backslashes, whitespace, and control characters.
static inline bool sbw_fav_resolve_redirect_url(const char *cur_host, const char *loc,
                                                char *out, size_t out_cap) {
    if (out && out_cap > 0u) out[0] = '\0';
    if (!cur_host || !loc || !out || out_cap == 0u) return false;
    while (*loc == ' ' || *loc == '\t') loc++;
    size_t len = strlen(loc);
    while (len > 0u && (loc[len - 1u] == ' ' || loc[len - 1u] == '\t')) len--;
    if (len == 0u || len >= SBW_FAV_URL_MAX) return false;
    for (size_t i = 0u; i < len; i++) {
        uint8_t b = (uint8_t)loc[i];
        if (b <= 0x20u || b >= 0x7Fu || b == '\\') return false;
    }
    if (loc[0] == '/') {
        if (len >= 2u && loc[1] == '/') return false;
        if (!sbw_fav_redirect_target_allowed(true, cur_host, strlen(cur_host), 443u)) return false;
        int n = snprintf(out, out_cap, "https://%s%.*s", cur_host, (int)len, loc);
        if (n <= 0 || (size_t)n >= out_cap) { out[0] = '\0'; return false; }
        return true;
    }
    static const char scheme[] = "https://";
    if (len <= 8u) return false;
    for (size_t i = 0u; i < 8u; i++) {
        if (sbw_fav_ascii_lower(loc[i]) != scheme[i]) return false;
    }
    if (len >= out_cap) return false;
    memcpy(out, loc, len);
    out[len] = '\0';
    return true;
}

// ----------------------------------------------------------------------------
// In-flight deduplication and TTL negative cache (caller holds lock)
// ----------------------------------------------------------------------------

typedef struct {
    uint64_t key;
    uint64_t retry_after_ms;
} SbwFavFailed;

typedef struct {
    uint64_t     inflight[SBW_FAV_INFLIGHT_CAP];
    uint32_t     inflight_count;
    SbwFavFailed failed[SBW_FAV_FAILED_CAP];
    uint32_t     failed_count;
    uint32_t     failed_next;
} SbwFavTracker;

static inline void sbw_fav_tracker_clear(SbwFavTracker *t) {
    if (!t) return;
    t->inflight_count = 0u;
    t->failed_count = 0u;
    t->failed_next = 0u;
}

static inline bool sbw_fav_tracker_is_inflight(const SbwFavTracker *t, uint64_t key) {
    if (!t) return false;
    for (uint32_t i = 0u; i < t->inflight_count; i++) {
        if (t->inflight[i] == key) return true;
    }
    return false;
}

static inline bool sbw_fav_tracker_is_failed(SbwFavTracker *t, uint64_t key, uint64_t now_ms) {
    if (!t) return false;
    for (uint32_t i = 0u; i < t->failed_count; i++) {
        if (t->failed[i].key != key) continue;
        if (now_ms < t->failed[i].retry_after_ms) return true;
        t->failed_count--;
        t->failed[i] = t->failed[t->failed_count];
        if (t->failed_next >= t->failed_count) t->failed_next = 0u;
        return false;
    }
    return false;
}

static inline bool sbw_fav_tracker_try_begin(SbwFavTracker *t, uint64_t key, uint64_t now_ms) {
    if (!t || key == 0u) return false;
    if (sbw_fav_tracker_is_inflight(t, key)) return false;
    if (sbw_fav_tracker_is_failed(t, key, now_ms)) return false;
    if (t->inflight_count >= SBW_FAV_INFLIGHT_CAP) return false;
    t->inflight[t->inflight_count++] = key;
    return true;
}

static inline bool sbw_fav_tracker_cancel(SbwFavTracker *t, uint64_t key) {
    if (!t) return false;
    for (uint32_t i = 0u; i < t->inflight_count; i++) {
        if (t->inflight[i] == key) {
            t->inflight_count--;
            t->inflight[i] = t->inflight[t->inflight_count];
            return true;
        }
    }
    return false;
}

static inline void sbw_fav_tracker_finish(SbwFavTracker *t, uint64_t key, bool ok,
                                          uint64_t now_ms, uint64_t retry_ms) {
    if (!t) return;
    bool was_inflight = sbw_fav_tracker_cancel(t, key);
    if (ok || !was_inflight) return;
    uint64_t retry_after = (UINT64_MAX - now_ms < retry_ms) ? UINT64_MAX : (now_ms + retry_ms);
    for (uint32_t i = 0u; i < t->failed_count; i++) {
        if (t->failed[i].key == key) {
            t->failed[i].retry_after_ms = retry_after;
            return;
        }
    }
    SbwFavFailed entry = { .key = key, .retry_after_ms = retry_after };
    if (t->failed_count < SBW_FAV_FAILED_CAP) {
        t->failed[t->failed_count++] = entry;
    } else {
        uint32_t slot = t->failed_next % SBW_FAV_FAILED_CAP;
        t->failed[slot] = entry;
        t->failed_next = (slot + 1u) % SBW_FAV_FAILED_CAP;
    }
}

// ----------------------------------------------------------------------------
// Straight-alpha RGBA8 favicon rasterizer (parity with thumb_mac.m)
// ----------------------------------------------------------------------------

static inline double sbw_fav_clampd(double v, double lo, double hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline bool sbw_fav_px_is_white(const uint8_t *rgba, uint32_t iw, uint32_t x, uint32_t y) {
    const uint8_t *px = rgba + ((size_t)y * (size_t)iw + (size_t)x) * 4u;
    return px[3] >= 200u && px[0] >= 240u && px[1] >= 240u && px[2] >= 240u;
}

static inline void sbw_fav_sample_bilinear(const uint8_t *src, uint32_t sw, uint32_t sh,
                                           double sx, double sy, uint8_t out[4]) {
    double csx = sbw_fav_clampd(sx, 0.0, (double)(sw - 1u));
    double csy = sbw_fav_clampd(sy, 0.0, (double)(sh - 1u));
    uint32_t x0 = (uint32_t)floor(csx), y0 = (uint32_t)floor(csy);
    uint32_t x1 = x0 + 1u < sw ? x0 + 1u : x0;
    uint32_t y1 = y0 + 1u < sh ? y0 + 1u : y0;
    double fx = csx - (double)x0, fy = csy - (double)y0;
    const uint8_t *p00 = src + ((size_t)y0 * sw + x0) * 4u;
    const uint8_t *p10 = src + ((size_t)y0 * sw + x1) * 4u;
    const uint8_t *p01 = src + ((size_t)y1 * sw + x0) * 4u;
    const uint8_t *p11 = src + ((size_t)y1 * sw + x1) * 4u;
    double w00 = (1.0 - fx) * (1.0 - fy), w10 = fx * (1.0 - fy);
    double w01 = (1.0 - fx) * fy, w11 = fx * fy;
    double pa = (double)p00[3] * w00 + (double)p10[3] * w10 +
                (double)p01[3] * w01 + (double)p11[3] * w11;
    if (pa <= 0.05) { out[0] = out[1] = out[2] = out[3] = 0u; return; }
    double pr = (double)p00[0] * (double)p00[3] * w00 + (double)p10[0] * (double)p10[3] * w10 +
                (double)p01[0] * (double)p01[3] * w01 + (double)p11[0] * (double)p11[3] * w11;
    double pg = (double)p00[1] * (double)p00[3] * w00 + (double)p10[1] * (double)p10[3] * w10 +
                (double)p01[1] * (double)p01[3] * w01 + (double)p11[1] * (double)p11[3] * w11;
    double pb = (double)p00[2] * (double)p00[3] * w00 + (double)p10[2] * (double)p10[3] * w10 +
                (double)p01[2] * (double)p01[3] * w01 + (double)p11[2] * (double)p11[3] * w11;
    out[0] = (uint8_t)sbw_fav_clampd(floor(pr / pa + 0.5), 0.0, 255.0);
    out[1] = (uint8_t)sbw_fav_clampd(floor(pg / pa + 0.5), 0.0, 255.0);
    out[2] = (uint8_t)sbw_fav_clampd(floor(pb / pa + 0.5), 0.0, 255.0);
    out[3] = (uint8_t)sbw_fav_clampd(floor(pa + 0.5), 0.0, 255.0);
}

static inline void sbw_fav_sample_area(const uint8_t *src, uint32_t sw, uint32_t sh,
                                       double sx0, double sy0, double sx1, double sy1,
                                       uint8_t out[4]) {
    double x0 = sbw_fav_clampd(sx0, 0.0, (double)sw);
    double y0 = sbw_fav_clampd(sy0, 0.0, (double)sh);
    double x1 = sbw_fav_clampd(sx1, 0.0, (double)sw);
    double y1 = sbw_fav_clampd(sy1, 0.0, (double)sh);
    double total_w = (sx1 - sx0) * (sy1 - sy0);
    if (x1 <= x0 || y1 <= y0 || total_w <= 1e-12) {
        out[0] = out[1] = out[2] = out[3] = 0u;
        return;
    }
    uint32_t ix0 = (uint32_t)floor(x0), iy0 = (uint32_t)floor(y0);
    uint32_t ix1 = (uint32_t)ceil(x1), iy1 = (uint32_t)ceil(y1);
    if (ix1 > sw) ix1 = sw;
    if (iy1 > sh) iy1 = sh;
    double pr = 0.0, pg = 0.0, pb = 0.0, pa = 0.0;
    for (uint32_t y = iy0; y < iy1; y++) {
        double wy = fmin((double)(y + 1u), y1) - fmax((double)y, y0);
        if (wy <= 0.0) continue;
        const uint8_t *row = src + (size_t)y * sw * 4u;
        for (uint32_t x = ix0; x < ix1; x++) {
            double wx = fmin((double)(x + 1u), x1) - fmax((double)x, x0);
            if (wx <= 0.0) continue;
            const uint8_t *p = row + (size_t)x * 4u;
            double a = (double)p[3] * (wx * wy);
            pa += a;
            pr += (double)p[0] * a;
            pg += (double)p[1] * a;
            pb += (double)p[2] * a;
        }
    }
    double avg_a = pa / total_w;
    if (avg_a <= 0.05 || pa <= 1e-9) { out[0] = out[1] = out[2] = out[3] = 0u; return; }
    out[0] = (uint8_t)sbw_fav_clampd(floor(pr / pa + 0.5), 0.0, 255.0);
    out[1] = (uint8_t)sbw_fav_clampd(floor(pg / pa + 0.5), 0.0, 255.0);
    out[2] = (uint8_t)sbw_fav_clampd(floor(pb / pa + 0.5), 0.0, 255.0);
    out[3] = (uint8_t)sbw_fav_clampd(floor(avg_a + 0.5), 0.0, 255.0);
}

static inline double sbw_fav_sdf_rrect(double px, double py, double rx, double ry,
                                       double rw, double rh, double r) {
    double hw = rw * 0.5, hh = rh * 0.5;
    double cr = fmin(r, fmin(hw, hh));
    double qx = fabs(px - (rx + hw)) - (hw - cr);
    double qy = fabs(py - (ry + hh)) - (hh - cr);
    double ox = fmax(qx, 0.0), oy = fmax(qy, 0.0);
    return sqrt(ox * ox + oy * oy) + fmin(fmax(qx, qy), 0.0) - cr;
}

static inline void sbw_fav_draw_rect(const uint8_t *src, uint32_t sw, uint32_t sh,
                                     uint8_t *dst, uint16_t pw, uint16_t ph,
                                     double ox, double oy, double dw, double dh,
                                     bool clamp_edges,
                                     bool clip_rrect, double cx, double cy,
                                     double cw, double ch, double cr) {
    if (dw <= 0.0 || dh <= 0.0) return;
    bool down = ((double)sw > dw * 1.15) || ((double)sh > dh * 1.15);
    double inv_w = (double)sw / dw;
    double inv_h = (double)sh / dh;
    for (uint16_t y = 0u; y < ph; y++) {
        for (uint16_t x = 0u; x < pw; x++) {
            double cov = 1.0;
            if (clip_rrect) {
                double d = sbw_fav_sdf_rrect((double)x + 0.5, (double)y + 0.5, cx, cy, cw, ch, cr);
                cov = sbw_fav_clampd(0.5 - d, 0.0, 1.0);
                if (cov <= 0.0) continue;
            }
            uint8_t px[4];
            if (down) {
                double sx0 = ((double)x - ox) * inv_w;
                double sy0 = ((double)y - oy) * inv_h;
                double sx1 = ((double)(x + 1u) - ox) * inv_w;
                double sy1 = ((double)(y + 1u) - oy) * inv_h;
                if (sx1 <= 0.0 || sy1 <= 0.0 || sx0 >= (double)sw || sy0 >= (double)sh) continue;
                sbw_fav_sample_area(src, sw, sh, sx0, sy0, sx1, sy1, px);
            } else {
                double sx = ((double)x + 0.5 - ox) * inv_w - 0.5;
                double sy = ((double)y + 0.5 - oy) * inv_h - 0.5;
                if (!clamp_edges &&
                    (sx < -0.5 || sy < -0.5 || sx > (double)sw - 0.5 || sy > (double)sh - 0.5)) {
                    continue;
                }
                sbw_fav_sample_bilinear(src, sw, sh, sx, sy, px);
            }
            uint8_t a = (uint8_t)lround((double)px[3] * cov);
            if (a == 0u) continue;
            uint8_t *out = dst + ((size_t)y * (size_t)pw + (size_t)x) * 4u;
            out[0] = px[0];
            out[1] = px[1];
            out[2] = px[2];
            out[3] = a;
        }
    }
}

// Rasterizes a decoded straight-alpha RGBA8 favicon (iw x ih) into a newly allocated
// straight-alpha RGBA8 tile (pw x ph). Caller frees with free(). Returns NULL on
// invalid bounds, blank/transparent images, or allocation failure.
static inline uint8_t *sbw_fav_raster_rgba(const uint8_t *src_rgba, uint32_t iw, uint32_t ih,
                                           uint16_t pw, uint16_t ph) {
    if (!src_rgba || iw < SBW_FAV_MIN_DIM || ih < SBW_FAV_MIN_DIM ||
        iw > SBW_FAV_MAX_DIM || ih > SBW_FAV_MAX_DIM || pw < 8u || ph < 8u) {
        return NULL;
    }
    size_t total = (size_t)iw * (size_t)ih;
    size_t trans_n = 0u;
    double lum_sum = 0.0, chr_sum = 0.0, wt_sum = 0.0;
    for (size_t i = 0u; i < total; i++) {
        const uint8_t *px = src_rgba + i * 4u;
        uint8_t a = px[3];
        if (a < 24u) {
            trans_n++;
        } else {
            double fa = (double)a / 255.0;
            double r = (double)px[0] / 255.0;
            double g = (double)px[1] / 255.0;
            double b = (double)px[2] / 255.0;
            double mx = fmax(r, fmax(g, b));
            double mn = fmin(r, fmin(g, b));
            lum_sum += fa * (0.2126 * r + 0.7152 * g + 0.0722 * b);
            chr_sum += fa * (mx - mn);
            wt_sum += fa;
        }
    }
    if (wt_sum < 1.0) return NULL;

    uint8_t *dst = (uint8_t *)calloc((size_t)pw * (size_t)ph, 4u);
    if (!dst) return NULL;
    double w = (double)pw, h = (double)ph;

    if (trans_n > total / 16u) {
        // Case 1: Transparent mark. Lift dark monochrome marks to crisp light ink (242, 244, 249)
        // while keeping exact alpha and no white fill; center with 18% pad.
        bool dark_on_alpha = (lum_sum / wt_sum) < 0.26 && (chr_sum / wt_sum) < 0.30;
        uint8_t *lifted = NULL;
        const uint8_t *mark = src_rgba;
        if (dark_on_alpha) {
            lifted = (uint8_t *)malloc(total * 4u);
            if (!lifted) { free(dst); return NULL; }
            for (size_t i = 0u; i < total; i++) {
                const uint8_t *sp = src_rgba + i * 4u;
                uint8_t *dp = lifted + i * 4u;
                uint8_t a = sp[3];
                if (a == 0u) {
                    dp[0] = dp[1] = dp[2] = dp[3] = 0u;
                    continue;
                }
                double y_lum = (0.2126 * (double)sp[0] + 0.7152 * (double)sp[1] +
                                0.0722 * (double)sp[2]) / 255.0;
                double k = 1.0 - 0.28 * sbw_fav_clampd(y_lum, 0.0, 1.0);
                dp[0] = (uint8_t)lround(242.0 * k);
                dp[1] = (uint8_t)lround(244.0 * k);
                dp[2] = (uint8_t)lround(249.0 * k);
                dp[3] = a;
            }
            mark = lifted;
        }
        double pad = w * 0.18;
        double bw = w - pad * 2.0, bh = h - pad * 2.0;
        double fit = fmin(bw / (double)iw, bh / (double)ih);
        double dw = (double)iw * fit, dh = (double)ih * fit;
        sbw_fav_draw_rect(mark, iw, ih, dst, pw, ph,
                          (w - dw) * 0.5, (h - dh) * 0.5, dw, dh,
                          false, false, 0.0, 0.0, 0.0, 0.0, 0.0);
        free(lifted);
        return dst;
    }

    int white_corners = 0;
    if (sbw_fav_px_is_white(src_rgba, iw, 0u, 0u)) white_corners++;
    if (sbw_fav_px_is_white(src_rgba, iw, iw - 1u, 0u)) white_corners++;
    if (sbw_fav_px_is_white(src_rgba, iw, 0u, ih - 1u)) white_corners++;
    if (sbw_fav_px_is_white(src_rgba, iw, iw - 1u, ih - 1u)) white_corners++;

    if (white_corners >= 3) {
        // Case 2a: White-matted square. Inset as a 14%-padded rounded inner badge.
        double pad = w * 0.14;
        double bw = w - pad * 2.0, bh = h - pad * 2.0;
        double r_in = bw * 0.22;
        double sc = fmax(bw / (double)iw, bh / (double)ih);
        double dw = (double)iw * sc, dh = (double)ih * sc;
        sbw_fav_draw_rect(src_rgba, iw, ih, dst, pw, ph,
                          (w - dw) * 0.5, (h - dh) * 0.5, dw, dh,
                          true, true, pad, pad, bw, bh, r_in);
        return dst;
    }

    // Case 2b: Full-bleed colored/dark brand tile. Clip to a concentric p=4.4 superellipse
    // inset inside the outer glass rim so pure-black tiles keep a crisp rim.
    double sc = fmax(w / (double)iw, h / (double)ih);
    double dw = (double)iw * sc, dh = (double)ih * sc;
    sbw_fav_draw_rect(src_rgba, iw, ih, dst, pw, ph,
                      (w - dw) * 0.5, (h - dh) * 0.5, dw, dh,
                      true, false, 0.0, 0.0, 0.0, 0.0, 0.0);

    double cx = w * 0.5, cy = h * 0.5;
    double rx = fmax(cx - 1.75, 2.0);
    double ry = fmax(cy - 1.75, 2.0);
    double rmin = fmin(rx, ry);
    for (uint16_t y = 0u; y < ph; y++) {
        double uy = fabs(((double)y + 0.5 - cy) / ry);
        double py44 = pow(uy, 4.4);
        for (uint16_t x = 0u; x < pw; x++) {
            double ux = fabs(((double)x + 0.5 - cx) / rx);
            double pnorm = pow(pow(ux, 4.4) + py44, 1.0 / 4.4);
            double sdf_px = (pnorm - 1.0) * rmin;
            double cov = sbw_fav_clampd(0.5 - sdf_px, 0.0, 1.0);
            uint8_t *px = dst + ((size_t)y * (size_t)pw + (size_t)x) * 4u;
            if (cov <= 0.0) {
                px[0] = px[1] = px[2] = px[3] = 0u;
            } else if (cov < 1.0) {
                px[3] = (uint8_t)lround((double)px[3] * cov);
                if (px[3] == 0u) { px[0] = px[1] = px[2] = 0u; }
            }
        }
    }
    return dst;
}