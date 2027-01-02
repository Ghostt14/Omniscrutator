// Software vector art for Switchblade's Windows icon atlas.
//
// Every function paints straight-alpha RGBA8 into a caller-owned pw*ph canvas. The atlas
// premultiplies that canvas exactly like icon_linux.c, so app tiles, the Switchblade mark and
// fallback documents share the Linux/Mac layout and remain tintable where the renderer expects
// an alpha mask.
#pragma once
#ifndef SWITCHBLADE_WIN_ICON_ART_H
#define SWITCHBLADE_WIN_ICON_ART_H

#include "icons_win_dwrite.h"
#include "../../ui/switchblade_mark.h"
#include "../../ui/switchblade_icons.h"

typedef struct {
    const double *pts; // x,y pairs
    uint32_t n;        // point count
} SbwArtSubpath;

typedef enum {
    SBW_ART_GENERIC = 0,
    SBW_ART_SAFARI,
    SBW_ART_OPENCODE,
    SBW_ART_GHOSTTY,
    SBW_ART_TERMINAL,
    SBW_ART_SETTINGS,
    SBW_ART_ACTIVITY,
    SBW_ART_NOTES,
    SBW_ART_CALENDAR,
    SBW_ART_CALCULATOR,
    SBW_ART_SLACK,
    SBW_ART_APPSTORE,
    SBW_ART_CLOCK,
    SBW_ART_PREVIEW,
    SBW_ART_FINDER,
    SBW_ART_MAIL,
    SBW_ART_MESSAGES,
    SBW_ART_MUSIC,
    SBW_ART_PHOTOS,
    SBW_ART_MAPS,
    SBW_ART_BROWSER,
    SBW_ART_CODE,
    SBW_ART_FIGMA,
    SBW_ART_VIDEO,
    SBW_ART_KEY,
    SBW_ART_GAME,
    SBW_ART_DOCKER,
    SBW_ART_SWITCHBLADE
} SbwArtApp;

static inline double sbwart_clampd(double v, double lo, double hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline double sbwart_sdf_rrect(double x, double y, double w, double h, double r) {
    double hw = w * 0.5, hh = h * 0.5;
    if (r > hw) r = hw;
    if (r > hh) r = hh;
    if (r < 0.0) r = 0.0;
    double qx = fabs(x - hw) - (hw - r);
    double qy = fabs(y - hh) - (hh - r);
    double ax = qx > 0.0 ? qx : 0.0;
    double ay = qy > 0.0 ? qy : 0.0;
    double outside = sqrt(ax * ax + ay * ay);
    double inside = fmin(fmax(qx, qy), 0.0);
    return outside + inside - r;
}

static inline void sbwart_blend(uint8_t *p, double r, double g, double b, double a) {
    if (a <= 0.0) return;
    double da = (double)p[3] / 255.0;
    double oa = a + da * (1.0 - a);
    if (oa <= 0.0) {
        p[0] = p[1] = p[2] = p[3] = 0u;
        return;
    }
    double dr = (double)p[0], dg = (double)p[1], db = (double)p[2];
    p[0] = (uint8_t)sbwart_clampd(floor((r * 255.0 * a + dr * da * (1.0 - a)) / oa + 0.5), 0.0, 255.0);
    p[1] = (uint8_t)sbwart_clampd(floor((g * 255.0 * a + dg * da * (1.0 - a)) / oa + 0.5), 0.0, 255.0);
    p[2] = (uint8_t)sbwart_clampd(floor((b * 255.0 * a + db * da * (1.0 - a)) / oa + 0.5), 0.0, 255.0);
    p[3] = (uint8_t)sbwart_clampd(floor(oa * 255.0 + 0.5), 0.0, 255.0);
}

static inline void sbwart_fill_rrect_grad(uint8_t *dst, uint32_t dw, uint32_t dh,
                                          double x0, double y0, double x1, double y1, double rad,
                                          const double top[3], const double bot[3]) {
    if (!dst || x1 <= x0 || y1 <= y0) return;
    uint32_t ix0 = (uint32_t)fmax(0.0, floor(x0 - 1.0));
    uint32_t iy0 = (uint32_t)fmax(0.0, floor(y0 - 1.0));
    uint32_t ix1 = (uint32_t)fmin((double)dw, ceil(x1 + 1.0));
    uint32_t iy1 = (uint32_t)fmin((double)dh, ceil(y1 + 1.0));
    for (uint32_t y = iy0; y < iy1; y++) {
        for (uint32_t x = ix0; x < ix1; x++) {
            double d = sbwart_sdf_rrect((double)x + 0.5 - x0, (double)y + 0.5 - y0,
                                        x1 - x0, y1 - y0, rad);
            double cov = sbwart_clampd(0.5 - d, 0.0, 1.0);
            if (cov <= 0.0) continue;
            double t = sbwart_clampd(((double)y + 0.5 - y0) / (y1 - y0), 0.0, 1.0);
            sbwart_blend(dst + ((size_t)y * dw + (size_t)x) * 4u,
                         top[0] + (bot[0] - top[0]) * t,
                         top[1] + (bot[1] - top[1]) * t,
                         top[2] + (bot[2] - top[2]) * t, cov);
        }
    }
}

static inline void sbwart_fill_rrect_solid(uint8_t *dst, uint32_t dw, uint32_t dh,
                                           double x0, double y0, double x1, double y1, double rad,
                                           double r, double g, double b, double a) {
    if (!dst || x1 <= x0 || y1 <= y0 || a <= 0.0) return;
    uint32_t ix0 = (uint32_t)fmax(0.0, floor(x0 - 1.0));
    uint32_t iy0 = (uint32_t)fmax(0.0, floor(y0 - 1.0));
    uint32_t ix1 = (uint32_t)fmin((double)dw, ceil(x1 + 1.0));
    uint32_t iy1 = (uint32_t)fmin((double)dh, ceil(y1 + 1.0));
    for (uint32_t y = iy0; y < iy1; y++) {
        for (uint32_t x = ix0; x < ix1; x++) {
            double d = sbwart_sdf_rrect((double)x + 0.5 - x0, (double)y + 0.5 - y0,
                                        x1 - x0, y1 - y0, rad);
            double cov = sbwart_clampd(0.5 - d, 0.0, 1.0);
            if (cov > 0.0) sbwart_blend(dst + ((size_t)y * dw + (size_t)x) * 4u, r, g, b, a * cov);
        }
    }
}

static inline void sbwart_stroke_rrect(uint8_t *dst, uint32_t dw, uint32_t dh,
                                       double x0, double y0, double x1, double y1,
                                       double rad, double lw, double r, double g, double b, double a) {
    if (!dst || x1 <= x0 || y1 <= y0) return;
    uint32_t ix0 = (uint32_t)fmax(0.0, floor(x0 - 1.0));
    uint32_t iy0 = (uint32_t)fmax(0.0, floor(y0 - 1.0));
    uint32_t ix1 = (uint32_t)fmin((double)dw, ceil(x1 + 1.0));
    uint32_t iy1 = (uint32_t)fmin((double)dh, ceil(y1 + 1.0));
    for (uint32_t y = iy0; y < iy1; y++) {
        for (uint32_t x = ix0; x < ix1; x++) {
            double d = sbwart_sdf_rrect((double)x + 0.5 - x0, (double)y + 0.5 - y0,
                                        x1 - x0, y1 - y0, rad);
            double cov = sbwart_clampd(lw * 0.5 + 0.5 - fabs(d), 0.0, 1.0);
            if (cov > 0.0) sbwart_blend(dst + ((size_t)y * dw + (size_t)x) * 4u, r, g, b, a * cov);
        }
    }
}

static inline void sbwart_fill_circle(uint8_t *dst, uint32_t dw, uint32_t dh,
                                      double cx, double cy, double rad,
                                      double r, double g, double b, double a) {
    if (!dst || rad <= 0.0) return;
    int32_t ix0 = (int32_t)fmax(0.0, floor(cx - rad - 1.0));
    int32_t iy0 = (int32_t)fmax(0.0, floor(cy - rad - 1.0));
    int32_t ix1 = (int32_t)fmin((double)dw, ceil(cx + rad + 1.0));
    int32_t iy1 = (int32_t)fmin((double)dh, ceil(cy + rad + 1.0));
    for (int32_t y = iy0; y < iy1; y++) {
        for (int32_t x = ix0; x < ix1; x++) {
            double dx = (double)x + 0.5 - cx, dy = (double)y + 0.5 - cy;
            double cov = sbwart_clampd(rad + 0.5 - sqrt(dx * dx + dy * dy), 0.0, 1.0);
            if (cov > 0.0) sbwart_blend(dst + ((size_t)y * dw + (size_t)x) * 4u, r, g, b, a * cov);
        }
    }
}

static inline void sbwart_fill_ellipse(uint8_t *dst, uint32_t dw, uint32_t dh,
                                       double cx, double cy, double rx, double ry,
                                       double r, double g, double b, double a) {
    if (!dst || rx <= 0.0 || ry <= 0.0) return;
    int32_t ix0 = (int32_t)fmax(0.0, floor(cx - rx - 1.0));
    int32_t iy0 = (int32_t)fmax(0.0, floor(cy - ry - 1.0));
    int32_t ix1 = (int32_t)fmin((double)dw, ceil(cx + rx + 1.0));
    int32_t iy1 = (int32_t)fmin((double)dh, ceil(cy + ry + 1.0));
    for (int32_t y = iy0; y < iy1; y++) {
        for (int32_t x = ix0; x < ix1; x++) {
            double dx = ((double)x + 0.5 - cx) / rx;
            double dy = ((double)y + 0.5 - cy) / ry;
            double d = sqrt(dx * dx + dy * dy);
            double cov = sbwart_clampd((1.0 - d) * fmin(rx, ry) + 0.5, 0.0, 1.0);
            if (cov > 0.0) sbwart_blend(dst + ((size_t)y * dw + (size_t)x) * 4u, r, g, b, a * cov);
        }
    }
}

static inline void sbwart_line(uint8_t *dst, uint32_t dw, uint32_t dh,
                               double x0, double y0, double x1, double y1, double lw,
                               double r, double g, double b, double a) {
    if (!dst || lw <= 0.0) return;
    int32_t ix0 = (int32_t)fmax(0.0, floor(fmin(x0, x1) - lw - 1.0));
    int32_t iy0 = (int32_t)fmax(0.0, floor(fmin(y0, y1) - lw - 1.0));
    int32_t ix1 = (int32_t)fmin((double)dw, ceil(fmax(x0, x1) + lw + 1.0));
    int32_t iy1 = (int32_t)fmin((double)dh, ceil(fmax(y0, y1) + lw + 1.0));
    double vx = x1 - x0, vy = y1 - y0;
    double vv = vx * vx + vy * vy;
    if (vv <= 0.000001) {
        sbwart_fill_circle(dst, dw, dh, x0, y0, lw * 0.5, r, g, b, a);
        return;
    }
    double half = lw * 0.5;
    for (int32_t y = iy0; y < iy1; y++) {
        for (int32_t x = ix0; x < ix1; x++) {
            double px = (double)x + 0.5, py = (double)y + 0.5;
            double t = ((px - x0) * vx + (py - y0) * vy) / vv;
            t = sbwart_clampd(t, 0.0, 1.0);
            double qx = x0 + vx * t, qy = y0 + vy * t;
            double d = sqrt((px - qx) * (px - qx) + (py - qy) * (py - qy));
            double cov = sbwart_clampd(half + 0.5 - d, 0.0, 1.0);
            if (cov > 0.0) sbwart_blend(dst + ((size_t)y * dw + (size_t)x) * 4u, r, g, b, a * cov);
        }
    }
}

static inline bool sbwart_point_eo(const SbwArtSubpath *subs, uint32_t nsub, double px, double py) {
    bool inside = false;
    for (uint32_t s = 0; s < nsub; s++) {
        const double *p = subs[s].pts;
        uint32_t n = subs[s].n;
        for (uint32_t i = 0, j = n ? n - 1u : 0u; i < n; j = i++) {
            double xi = p[i * 2u], yi = p[i * 2u + 1u];
            double xj = p[j * 2u], yj = p[j * 2u + 1u];
            if (((yi > py) != (yj > py)) && (px < (xj - xi) * (py - yi) / (yj - yi) + xi)) {
                inside = !inside;
            }
        }
    }
    return inside;
}

static inline void sbwart_fill_path_eo(uint8_t *dst, uint32_t dw, uint32_t dh,
                                       const SbwArtSubpath *subs, uint32_t nsub,
                                       double r, double g, double b, double a) {
    if (!dst || !subs || nsub == 0u || a <= 0.0) return;
    double minx = (double)dw, miny = (double)dh, maxx = 0.0, maxy = 0.0;
    for (uint32_t s = 0; s < nsub; s++) {
        for (uint32_t i = 0; i < subs[s].n; i++) {
            double x = subs[s].pts[i * 2u], y = subs[s].pts[i * 2u + 1u];
            if (x < minx) minx = x;
            if (y < miny) miny = y;
            if (x > maxx) maxx = x;
            if (y > maxy) maxy = y;
        }
    }
    int32_t ix0 = (int32_t)fmax(0.0, floor(minx));
    int32_t iy0 = (int32_t)fmax(0.0, floor(miny));
    int32_t ix1 = (int32_t)fmin((double)dw, ceil(maxx + 1.0));
    int32_t iy1 = (int32_t)fmin((double)dh, ceil(maxy + 1.0));
    for (int32_t y = iy0; y < iy1; y++) {
        for (int32_t x = ix0; x < ix1; x++) {
            uint32_t hits = 0u;
            for (uint32_t sy = 0; sy < 4u; sy++) {
                for (uint32_t sx = 0; sx < 4u; sx++) {
                    double px = (double)x + ((double)sx + 0.5) * 0.25;
                    double py = (double)y + ((double)sy + 0.5) * 0.25;
                    if (sbwart_point_eo(subs, nsub, px, py)) hits++;
                }
            }
            if (hits) {
                double cov = (double)hits / 16.0;
                sbwart_blend(dst + ((size_t)y * dw + (size_t)x) * 4u, r, g, b, a * cov);
            }
        }
    }
}

static inline void sbwart_push_cubic(double *pts, uint32_t *n, uint32_t cap,
                                     double x0, double y0, double x1, double y1,
                                     double x2, double y2, double x3, double y3, uint32_t steps) {
    for (uint32_t i = 1u; i <= steps && (*n + 1u) < cap; i++) {
        double t = (double)i / (double)steps;
        double u = 1.0 - t;
        double x = u * u * u * x0 + 3.0 * u * u * t * x1 + 3.0 * u * t * t * x2 + t * t * t * x3;
        double y = u * u * u * y0 + 3.0 * u * u * t * y1 + 3.0 * u * t * t * y2 + t * t * t * y3;
        pts[(*n) * 2u] = x;
        pts[(*n) * 2u + 1u] = y;
        (*n)++;
    }
}

// The exact 24x24 Switchblade mark from assets/switchblade-mark.svg (handle bottom-left,
// blade top-right), shared with macOS and Linux via libs/ui/switchblade_mark.h.
static inline void sbwart_draw_brand_mark(uint32_t pw, uint32_t ph, uint8_t *dst) {
    switchblade_mark(dst, pw, ph);
}

static inline uint64_t sbwart_hash(const char *s, uint32_t n) {
    uint64_t h = 14695981039346656037uLL;
    for (uint32_t i = 0; i < n; i++) {
        h ^= (uint8_t)s[i];
        h *= 1099511628211uLL;
    }
    return h ? h : 1uLL;
}

static inline void sbwart_lower_copy(char *dst, size_t cap, const char *src, uint32_t len) {
    if (!dst || cap == 0u || !src) return;
    size_t n = 0u;
    uint32_t base = 0u;
    for (uint32_t i = 0; i < len; i++) {
        if (src[i] == '/' || src[i] == '\\') base = i + 1u;
    }
    // Icon specs are slices of one shared text buffer, not NUL-terminated strings.
    for (uint32_t i = base; i < len && n + 1u < cap; i++) {
        char c = src[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        dst[n++] = c;
    }
    dst[n] = 0;
    if (n >= 4u && strcmp(dst + n - 4u, ".app") == 0) dst[n - 4u] = 0;
    n = strlen(dst);
    while (n > 0u && (dst[n - 1u] == '/' || dst[n - 1u] == '\\' || dst[n - 1u] == ' ')) dst[--n] = 0;
}

static inline bool sbwart_has(const char *s, const char *needle) {
    return s && needle && strstr(s, needle) != NULL;
}

static inline SbwArtApp sbwart_classify(const char *path, uint32_t len) {
    char name[160];
    sbwart_lower_copy(name, sizeof(name), path, len);
    if (!name[0]) return SBW_ART_GENERIC;
    if (sbwart_has(name, "switchblade")) return SBW_ART_SWITCHBLADE;
    if (sbwart_has(name, "opencode") || sbwart_has(name, "rune")) return SBW_ART_OPENCODE;
    if (sbwart_has(name, "safari")) return SBW_ART_SAFARI;
    if (sbwart_has(name, "ghostty")) return SBW_ART_GHOSTTY;
    if (sbwart_has(name, "terminal") || sbwart_has(name, "alacritty") ||
        sbwart_has(name, "kitty") || sbwart_has(name, "iterm") ||
        sbwart_has(name, "powershell") || sbwart_has(name, "pwsh") ||
        sbwart_has(name, "wt.exe") || sbwart_has(name, "cmd.exe")) {
        return SBW_ART_TERMINAL;
    }
    if (sbwart_has(name, "system settings") || sbwart_has(name, "system preferences") ||
        sbwart_has(name, "control panel") || sbwart_has(name, "settings")) {
        return SBW_ART_SETTINGS;
    }
    if (sbwart_has(name, "activity monitor") || sbwart_has(name, "task manager") ||
        sbwart_has(name, "process explorer") || sbwart_has(name, "system monitor")) {
        return SBW_ART_ACTIVITY;
    }
    if (sbwart_has(name, "notes") || sbwart_has(name, "stickies")) return SBW_ART_NOTES;
    if (sbwart_has(name, "calendar") || sbwart_has(name, "ical")) return SBW_ART_CALENDAR;
    if (sbwart_has(name, "calculator") || sbwart_has(name, "calc")) return SBW_ART_CALCULATOR;
    if (sbwart_has(name, "slack")) return SBW_ART_SLACK;
    if (sbwart_has(name, "app store") || sbwart_has(name, "appstore")) return SBW_ART_APPSTORE;
    if (sbwart_has(name, "clock") || sbwart_has(name, "alarm")) return SBW_ART_CLOCK;
    if (sbwart_has(name, "preview")) return SBW_ART_PREVIEW;
    if (sbwart_has(name, "finder") || sbwart_has(name, "explorer.exe") ||
        sbwart_has(name, "file explorer") || sbwart_has(name, "files")) {
        return SBW_ART_FINDER;
    }
    if (sbwart_has(name, "mail") || sbwart_has(name, "outlook") ||
        sbwart_has(name, "thunderbird")) {
        return SBW_ART_MAIL;
    }
    if (sbwart_has(name, "messages") || sbwart_has(name, "imessage")) return SBW_ART_MESSAGES;
    if (sbwart_has(name, "music") || sbwart_has(name, "spotify")) return SBW_ART_MUSIC;
    if (sbwart_has(name, "photos")) return SBW_ART_PHOTOS;
    if (sbwart_has(name, "maps")) return SBW_ART_MAPS;
    if (sbwart_has(name, "chrome") || sbwart_has(name, "brave") ||
        sbwart_has(name, "firefox") || sbwart_has(name, "edge") ||
        sbwart_has(name, "arc") || sbwart_has(name, "browser")) {
        return SBW_ART_BROWSER;
    }
    if (sbwart_has(name, "xcode") || sbwart_has(name, "zed") ||
        sbwart_has(name, "cursor") || sbwart_has(name, "sublime") ||
        sbwart_has(name, "code") || sbwart_has(name, "visual studio")) {
        return SBW_ART_CODE;
    }
    if (sbwart_has(name, "figma")) return SBW_ART_FIGMA;
    if (sbwart_has(name, "zoom") || sbwart_has(name, "teams") ||
        sbwart_has(name, "facetime") || sbwart_has(name, "meet")) {
        return SBW_ART_VIDEO;
    }
    if (sbwart_has(name, "1password") || sbwart_has(name, "keepass") ||
        sbwart_has(name, "bitwarden") || sbwart_has(name, "keychain")) {
        return SBW_ART_KEY;
    }
    if (sbwart_has(name, "discord") || sbwart_has(name, "steam") ||
        sbwart_has(name, "game")) {
        return SBW_ART_GAME;
    }
    if (sbwart_has(name, "docker")) return SBW_ART_DOCKER;
    return SBW_ART_GENERIC;
}

static inline void sbwart_app_tile(uint8_t *dst, uint32_t pw, uint32_t ph,
                                   const double top[3], const double bot[3]) {
    double pad = fmax(1.0, (double)(pw < ph ? pw : ph) * 0.025);
    double side = (double)(pw < ph ? pw : ph);
    double rad = side * 0.225;
    sbwart_fill_rrect_grad(dst, pw, ph, pad, pad, (double)pw - pad, (double)ph - pad,
                           rad, top, bot);
    sbwart_stroke_rrect(dst, pw, ph, pad, pad, (double)pw - pad, (double)ph - pad,
                        rad, fmax(1.0, side * 0.009), 1.0, 1.0, 1.0, 0.20);
}

static inline void sbwart_blend_mask(uint8_t *dst, uint32_t pw, uint32_t ph,
                                     const uint8_t *mask, double r, double g, double b,
                                     double opacity) {
    for (uint32_t i = 0; i < pw * ph; i++) {
        double a = (double)mask[(size_t)i * 4u + 3u] / 255.0 * opacity;
        if (a > 0.0) sbwart_blend(dst + (size_t)i * 4u, r, g, b, a);
    }
}

static inline bool sbwart_tint_codepoint(uint8_t *dst, uint32_t pw, uint32_t ph,
                                         uint32_t cp, uint32_t weight,
                                         double r, double g, double b, double opacity) {
    uint8_t *mask = (uint8_t *)calloc((size_t)pw * ph, 4u);
    if (!mask) return false;
    bool ok = sbw_dw_render_codepoint_fit(cp, weight, 0.56, 0.58, pw, ph, mask);
    if (ok) sbwart_blend_mask(dst, pw, ph, mask, r, g, b, opacity);
    free(mask);
    return ok;
}

static inline bool sbwart_tint_text(uint8_t *dst, uint32_t pw, uint32_t ph,
                                    const char *text, uint32_t len, bool bold,
                                    double r, double g, double b, double opacity) {
    uint8_t *mask = (uint8_t *)calloc((size_t)pw * ph, 4u);
    if (!mask) return false;
    bool ok = sbw_dw_render_text_fit((const uint8_t *)text, len, bold, 0.78, 0.54, pw, ph, mask);
    if (ok) sbwart_blend_mask(dst, pw, ph, mask, r, g, b, opacity);
    free(mask);
    return ok;
}

static inline bool sbwart_tint_text_rect(uint8_t *dst, uint32_t pw, uint32_t ph,
                                         int rx, int ry, uint32_t rw, uint32_t rh,
                                         const char *text, uint32_t len, bool bold,
                                         double r, double g, double b, double opacity) {
    if (!dst || rw < 4u || rh < 4u) return false;
    uint8_t *mask = (uint8_t *)calloc((size_t)rw * rh, 4u);
    if (!mask) return false;
    bool ok = sbw_dw_render_text_fit((const uint8_t *)text, len, bold, 0.85, 0.76, rw, rh, mask);
    if (ok) {
        for (uint32_t y = 0u; y < rh; y++) {
            int dy = ry + (int)y;
            if (dy < 0 || dy >= (int)ph) continue;
            for (uint32_t x = 0u; x < rw; x++) {
                int dx = rx + (int)x;
                if (dx < 0 || dx >= (int)pw) continue;
                double a = (double)mask[((size_t)y * rw + x) * 4u + 3u] / 255.0 * opacity;
                if (a > 0.0) sbwart_blend(dst + ((size_t)dy * pw + (size_t)dx) * 4u, r, g, b, a);
            }
        }
    }
    free(mask);
    return ok;
}

static inline void sbwart_center_text(char *out, size_t cap, const char *name, uint32_t len) {
    size_t n = 0u;
    if (!out || cap < 2u || !name) return;
    uint32_t base = 0u;
    for (uint32_t i = 0; i < len; i++) {
        if (name[i] == '/' || name[i] == '\\') base = i + 1u;
    }
    for (uint32_t i = base; i < len && n + 1u < cap; i++) {
        char c = name[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            if (n == 0u && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
            out[n++] = c;
            break;
        }
    }
    if (n == 0u) { out[n++] = 'S'; }
    out[n] = 0;
}

static inline void sbwart_generic_tile(uint8_t *dst, uint32_t pw, uint32_t ph,
                                       const char *name, uint32_t len) {
    static const double pal[8][6] = {
        { 0.20, 0.48, 0.96, 0.10, 0.28, 0.72 },
        { 0.16, 0.70, 0.55, 0.08, 0.46, 0.34 },
        { 0.55, 0.34, 0.94, 0.34, 0.18, 0.70 },
        { 0.95, 0.45, 0.22, 0.72, 0.24, 0.12 },
        { 0.92, 0.30, 0.54, 0.68, 0.14, 0.36 },
        { 0.30, 0.33, 0.42, 0.14, 0.16, 0.22 },
        { 0.10, 0.62, 0.86, 0.04, 0.34, 0.60 },
        { 0.84, 0.60, 0.12, 0.58, 0.36, 0.05 },
    };
    uint64_t h = sbwart_hash(name, len);
    const double *p = pal[h % 8u];
    sbwart_app_tile(dst, pw, ph, p, p + 3u);
    char mono[2] = { 0, 0 };
    sbwart_center_text(mono, sizeof(mono), name, len);
    if (!sbwart_tint_text(dst, pw, ph, mono, 1u, true, 1.0, 1.0, 1.0, 0.97)) {
        double side = (double)(pw < ph ? pw : ph);
        sbwart_fill_circle(dst, pw, ph, pw * 0.5, ph * 0.5, side * 0.12, 1.0, 1.0, 1.0, 0.95);
    }
}

static inline void sbwart_safari(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.10, 0.55, 0.98 };
    static const double bot[3] = { 0.03, 0.30, 0.78 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double side = (double)(pw < ph ? pw : ph);
    double cx = pw * 0.5, cy = ph * 0.5, rad = side * 0.31;
    sbwart_fill_circle(dst, pw, ph, cx, cy, rad, 1.0, 1.0, 1.0, 0.96);
    sbwart_fill_circle(dst, pw, ph, cx, cy, rad * 0.84, 0.07, 0.38, 0.82, 1.0);
    double needle[4 * 2] = {
        cx, cy - rad * 0.82,
        cx + rad * 0.20, cy - rad * 0.08,
        cx, cy + rad * 0.82,
        cx - rad * 0.20, cy - rad * 0.08,
    };
    SbwArtSubpath np = { needle, 4u };
    sbwart_fill_path_eo(dst, pw, ph, &np, 1u, 1.0, 1.0, 1.0, 0.98);
    double red[3 * 2] = {
        cx, cy - rad * 0.80,
        cx - rad * 0.18, cy - rad * 0.08,
        cx, cy + rad * 0.80,
    };
    SbwArtSubpath rp = { red, 3u };
    sbwart_fill_path_eo(dst, pw, ph, &rp, 1u, 0.95, 0.16, 0.18, 1.0);
    for (int i = 0; i < 8; i++) {
        double ang = (double)i * 3.141592653589793 / 4.0;
        sbwart_line(dst, pw, ph,
                    cx + cos(ang) * rad * 0.78, cy + sin(ang) * rad * 0.78,
                    cx + cos(ang) * rad * 0.90, cy + sin(ang) * rad * 0.90,
                    side * 0.018, 1.0, 1.0, 1.0, 0.72);
    }
}

static inline void sbwart_ghostty(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.12, 0.14, 0.20 };
    static const double bot[3] = { 0.02, 0.03, 0.06 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double w = (double)pw, h = (double)ph;
    double cx = w * 0.5, cy = h * 0.53, side = fmin(w, h);
    // 11 crown + 1 right edge + 6 hem (3 * 2) + 1 left edge = 19 points.
    double body[24 * 2];
    uint32_t n = 0u;
    // rounded ghost crown
    for (int i = 0; i <= 10; i++) {
        double a = 3.141592653589793 + (double)i * 3.141592653589793 / 10.0;
        body[n * 2u] = cx + cos(a) * side * 0.23;
        body[n * 2u + 1u] = cy - side * 0.06 + sin(a) * side * 0.23;
        n++;
    }
    body[n * 2u] = cx + side * 0.23; body[n * 2u + 1u] = cy + side * 0.27; n++;
    for (int i = 0; i < 3; i++) {
        double x = cx + side * 0.23 - (double)i * side * 0.153;
        body[n * 2u] = x; body[n * 2u + 1u] = cy + side * 0.22; n++;
        body[n * 2u] = x - side * 0.076; body[n * 2u + 1u] = cy + side * 0.30; n++;
    }
    body[n * 2u] = cx - side * 0.23; body[n * 2u + 1u] = cy + side * 0.20; n++;
    SbwArtSubpath gp = { body, n };
    sbwart_fill_path_eo(dst, pw, ph, &gp, 1u, 1.0, 1.0, 1.0, 0.97);
    sbwart_fill_circle(dst, pw, ph, cx - side * 0.085, cy - side * 0.10, side * 0.032,
                       0.07, 0.08, 0.12, 1.0);
    sbwart_fill_circle(dst, pw, ph, cx + side * 0.085, cy - side * 0.10, side * 0.032,
                       0.07, 0.08, 0.12, 1.0);
    sbwart_line(dst, pw, ph, cx - side * 0.09, cy + side * 0.07,
                cx + side * 0.09, cy + side * 0.07, side * 0.026, 0.07, 0.08, 0.12, 0.9);
}

static inline void sbwart_terminal(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.14, 0.15, 0.18 };
    static const double bot[3] = { 0.02, 0.02, 0.03 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double side = (double)(pw < ph ? pw : ph);
    double cx = pw * 0.5, cy = ph * 0.5;
    sbwart_line(dst, pw, ph, cx - side * 0.22, cy - side * 0.12,
                cx - side * 0.07, cy, side * 0.052, 0.95, 0.98, 1.0, 0.98);
    sbwart_line(dst, pw, ph, cx - side * 0.07, cy,
                cx - side * 0.22, cy + side * 0.12, side * 0.052, 0.95, 0.98, 1.0, 0.98);
    sbwart_line(dst, pw, ph, cx + side * 0.02, cy + side * 0.13,
                cx + side * 0.22, cy + side * 0.13, side * 0.050, 0.30, 0.86, 0.58, 1.0);
}

static inline void sbwart_code_marks(uint8_t *dst, uint32_t pw, uint32_t ph,
                                     double r, double g, double b) {
    double side = (double)(pw < ph ? pw : ph);
    double cx = pw * 0.5, cy = ph * 0.5;
    sbwart_line(dst, pw, ph, cx - side * 0.11, cy - side * 0.16,
                cx - side * 0.28, cy, side * 0.050, r, g, b, 0.98);
    sbwart_line(dst, pw, ph, cx - side * 0.28, cy,
                cx - side * 0.11, cy + side * 0.16, side * 0.050, r, g, b, 0.98);
    sbwart_line(dst, pw, ph, cx + side * 0.11, cy - side * 0.16,
                cx + side * 0.28, cy, side * 0.050, r, g, b, 0.98);
    sbwart_line(dst, pw, ph, cx + side * 0.28, cy,
                cx + side * 0.11, cy + side * 0.16, side * 0.050, r, g, b, 0.98);
    sbwart_line(dst, pw, ph, cx + side * 0.07, cy - side * 0.20,
                cx - side * 0.05, cy + side * 0.20, side * 0.042, r, g, b, 0.98);
}

static inline void sbwart_opencode(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.17, 0.13, 0.24 };
    static const double bot[3] = { 0.04, 0.03, 0.07 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    sbwart_code_marks(dst, pw, ph, 1.0, 1.0, 1.0);
    double side = (double)(pw < ph ? pw : ph);
    sbwart_fill_circle(dst, pw, ph, pw * 0.80, ph * 0.20, side * 0.045,
                       0.98, 0.46, 0.22, 1.0);
}

static inline void sbwart_settings(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.85, 0.86, 0.88 };
    static const double bot[3] = { 0.55, 0.56, 0.60 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    if (!sbwart_tint_codepoint(dst, pw, ph, 0xE713u, 2u, 0.20, 0.21, 0.25, 0.95)) {
        sbwart_fill_circle(dst, pw, ph, pw * 0.5, ph * 0.5,
                           (double)(pw < ph ? pw : ph) * 0.15, 0.20, 0.21, 0.25, 0.95);
    }
}

static inline void sbwart_activity(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.15, 0.17, 0.20 };
    static const double bot[3] = { 0.03, 0.04, 0.05 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double side = (double)(pw < ph ? pw : ph);
    double x0 = pw * 0.14, x1 = pw * 0.86, y = ph * 0.52;
    for (int i = 0; i < 5; i++) {
        double yy = ph * (0.18 + 0.16 * (double)i);
        sbwart_line(dst, pw, ph, x0, yy, x1, yy, 1.0, 1.0, 1.0, 1.0, 0.08);
    }
    double px[9] = { x0, x0 + side * 0.09, x0 + side * 0.16, x0 + side * 0.24,
                     x0 + side * 0.33, x0 + side * 0.42, x0 + side * 0.52,
                     x0 + side * 0.62, x1 };
    double py[9] = { y, y, y - side * 0.10, y + side * 0.15,
                     y - side * 0.24, y + side * 0.19, y - side * 0.05,
                     y + side * 0.06, y };
    for (int i = 0; i < 8; i++) {
        sbwart_line(dst, pw, ph, px[i], py[i], px[i + 1], py[i + 1],
                    side * 0.035, 0.25, 0.92, 0.50, 1.0);
    }
}

static inline void sbwart_notes(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 1.00, 0.83, 0.24 };
    static const double bot[3] = { 0.94, 0.62, 0.07 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double w = (double)pw, h = (double)ph;
    double px0 = w * 0.22, px1 = w * 0.78, py0 = h * 0.17, py1 = h * 0.83;
    sbwart_fill_rrect_solid(dst, pw, ph, px0, py0, px1, py1, w * 0.055,
                            1.0, 1.0, 1.0, 0.97);
    sbwart_fill_rrect_solid(dst, pw, ph, px0, py0, px1, py0 + h * 0.07, w * 0.05,
                            0.98, 0.72, 0.18, 0.95);
    for (int i = 0; i < 4; i++) {
        double y = h * (0.33 + 0.12 * (double)i);
        sbwart_line(dst, pw, ph, w * 0.32, y, w * (i == 3 ? 0.58 : 0.68), y,
                    fmax(1.0, w * 0.018), 0.55, 0.55, 0.58, 0.9);
    }
}

static inline void sbwart_calendar(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 1.0, 1.0, 1.0 };
    static const double bot[3] = { 0.90, 0.90, 0.93 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double w = (double)pw, h = (double)ph;
    double pad = w * 0.06;
    sbwart_fill_rrect_solid(dst, pw, ph, pad, pad + h * 0.04, w - pad, pad + h * 0.24,
                            w * 0.05, 0.92, 0.16, 0.18, 1.0);
    for (int row = 0; row < 3; row++) {
        for (int col = 0; col < 3; col++) {
            sbwart_fill_circle(dst, pw, ph, w * (0.32 + 0.18 * (double)col),
                               h * (0.46 + 0.16 * (double)row), w * 0.035,
                               0.30, 0.31, 0.34, 0.95);
        }
    }
    sbwart_line(dst, pw, ph, w * 0.30, h * 0.18, w * 0.30, h * 0.12,
                w * 0.025, 0.55, 0.56, 0.60, 1.0);
    sbwart_line(dst, pw, ph, w * 0.70, h * 0.18, w * 0.70, h * 0.12,
                w * 0.025, 0.55, 0.56, 0.60, 1.0);
}

static inline void sbwart_calculator(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.23, 0.24, 0.28 };
    static const double bot[3] = { 0.07, 0.08, 0.09 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double w = (double)pw, h = (double)ph;
    double bx0 = w * 0.20, bx1 = w * 0.80, by0 = h * 0.13, by1 = h * 0.87;
    sbwart_fill_rrect_solid(dst, pw, ph, bx0, by0, bx1, by1, w * 0.08,
                            0.90, 0.91, 0.93, 1.0);
    sbwart_fill_rrect_solid(dst, pw, ph, bx0 + w * 0.06, by0 + h * 0.06,
                            bx1 - w * 0.06, by0 + h * 0.23, w * 0.025,
                            0.10, 0.12, 0.14, 1.0);
    for (int row = 0; row < 3; row++) {
        for (int col = 0; col < 3; col++) {
            double cx = w * (0.33 + 0.17 * (double)col);
            double cy = h * (0.42 + 0.15 * (double)row);
            sbwart_fill_circle(dst, pw, ph, cx, cy, w * 0.045,
                               0.32, 0.34, 0.38, 1.0);
        }
    }
}

static inline void sbwart_slack(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.31, 0.08, 0.32 };
    static const double bot[3] = { 0.16, 0.02, 0.18 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double w = (double)pw, h = (double)ph;
    double lw = w * 0.11, ext = w * 0.26;
    sbwart_fill_rrect_solid(dst, pw, ph, w * 0.36, h * 0.16, w * 0.36 + ext, h * 0.16 + lw,
                            lw * 0.5, 0.21, 0.78, 0.99, 1.0);
    sbwart_fill_rrect_solid(dst, pw, ph, w * 0.62, h * 0.36, w * 0.62 + lw, h * 0.36 + ext,
                            lw * 0.5, 0.18, 0.72, 0.49, 1.0);
    sbwart_fill_rrect_solid(dst, pw, ph, w * 0.38 - ext, h * 0.62 - lw, w * 0.38, h * 0.62,
                            lw * 0.5, 0.93, 0.70, 0.18, 1.0);
    sbwart_fill_rrect_solid(dst, pw, ph, w * 0.38 - lw, h * 0.16, w * 0.38, h * 0.16 + ext,
                            lw * 0.5, 0.88, 0.12, 0.36, 1.0);
}

static inline void sbwart_appstore(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.12, 0.58, 0.98 };
    static const double bot[3] = { 0.04, 0.30, 0.84 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double side = (double)(pw < ph ? pw : ph);
    double cx = pw * 0.5, cy = ph * 0.5;
    sbwart_line(dst, pw, ph, cx - side * 0.20, cy + side * 0.20,
                cx, cy - side * 0.24, side * 0.075, 1.0, 1.0, 1.0, 1.0);
    sbwart_line(dst, pw, ph, cx + side * 0.20, cy + side * 0.20,
                cx, cy - side * 0.24, side * 0.075, 1.0, 1.0, 1.0, 1.0);
    sbwart_line(dst, pw, ph, cx - side * 0.14, cy + side * 0.06,
                cx + side * 0.14, cy + side * 0.06, side * 0.060, 1.0, 1.0, 1.0, 1.0);
}

static inline void sbwart_clock(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.12, 0.13, 0.16 };
    static const double bot[3] = { 0.02, 0.02, 0.03 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double side = (double)(pw < ph ? pw : ph);
    double cx = pw * 0.5, cy = ph * 0.5, rad = side * 0.31;
    sbwart_fill_circle(dst, pw, ph, cx, cy, rad, 1.0, 1.0, 1.0, 0.98);
    for (int i = 0; i < 12; i++) {
        double ang = (double)i * 3.141592653589793 / 6.0;
        sbwart_line(dst, pw, ph, cx + cos(ang) * rad * 0.78, cy + sin(ang) * rad * 0.78,
                    cx + cos(ang) * rad * 0.90, cy + sin(ang) * rad * 0.90,
                    side * 0.018, 0.16, 0.17, 0.20, 0.9);
    }
    sbwart_line(dst, pw, ph, cx, cy, cx, cy - rad * 0.50, side * 0.040, 0.14, 0.15, 0.18, 1.0);
    sbwart_line(dst, pw, ph, cx, cy, cx + rad * 0.42, cy + rad * 0.20, side * 0.035,
                0.14, 0.15, 0.18, 1.0);
    sbwart_line(dst, pw, ph, cx, cy, cx - rad * 0.30, cy + rad * 0.44, side * 0.020,
                0.96, 0.42, 0.16, 1.0);
    sbwart_fill_circle(dst, pw, ph, cx, cy, side * 0.030, 0.92, 0.16, 0.18, 1.0);
}

static inline void sbwart_preview(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.11, 0.55, 0.95 };
    static const double bot[3] = { 0.04, 0.28, 0.72 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double w = (double)pw, h = (double)ph;
    double fx0 = w * 0.18, fx1 = w * 0.74, fy0 = h * 0.20, fy1 = h * 0.66;
    sbwart_fill_rrect_solid(dst, pw, ph, fx0, fy0, fx1, fy1, w * 0.045,
                            1.0, 1.0, 1.0, 0.98);
    double sky[3] = { 0.38, 0.76, 0.98 };
    sbwart_fill_rrect_solid(dst, pw, ph, fx0 + w * 0.035, fy0 + h * 0.035,
                            fx1 - w * 0.035, fy1 - h * 0.035, w * 0.025,
                            sky[0], sky[1], sky[2], 1.0);
    sbwart_fill_circle(dst, pw, ph, fx0 + w * 0.12, fy0 + h * 0.10, w * 0.035,
                       1.0, 0.86, 0.24, 1.0);
    double mt[3 * 2] = { fx0 + w * 0.02, fy1 - h * 0.03,
                         fx0 + w * 0.20, fy0 + h * 0.18,
                         fx0 + w * 0.38, fy1 - h * 0.03 };
    SbwArtSubpath mp = { mt, 3u };
    sbwart_fill_path_eo(dst, pw, ph, &mp, 1u, 0.20, 0.58, 0.32, 1.0);
    sbwart_stroke_rrect(dst, pw, ph, fx0 - w * 0.02, fy0 - h * 0.02,
                        fx1 + w * 0.02, fy1 + h * 0.02, w * 0.05, w * 0.02,
                        1.0, 1.0, 1.0, 0.9);
    double lc = w * 0.66, ly = h * 0.68, lr = w * 0.16;
    sbwart_fill_circle(dst, pw, ph, lc, ly, lr, 0.10, 0.11, 0.14, 0.30);
    sbwart_fill_circle(dst, pw, ph, lc, ly, lr, 0.94, 0.96, 1.0, 0.95);
    sbwart_stroke_rrect(dst, pw, ph, lc - lr, ly - lr, lc + lr, ly + lr, lr,
                        w * 0.035, 0.08, 0.34, 0.70, 1.0);
    sbwart_line(dst, pw, ph, lc + lr * 0.55, ly + lr * 0.55, lc + lr * 1.15, ly + lr * 1.15,
                w * 0.055, 0.08, 0.34, 0.70, 1.0);
}

static inline void sbwart_finder(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.16, 0.62, 0.98 };
    static const double bot[3] = { 0.04, 0.36, 0.82 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double w = (double)pw, h = (double)ph;
    sbwart_fill_rrect_solid(dst, pw, ph, w * 0.14, h * 0.16, w * 0.50, h * 0.84,
                            w * 0.16, 0.98, 0.99, 1.0, 0.98);
    sbwart_fill_rrect_solid(dst, pw, ph, w * 0.50, h * 0.16, w * 0.86, h * 0.84,
                            w * 0.16, 0.10, 0.45, 0.90, 0.98);
    sbwart_line(dst, pw, ph, w * 0.25, h * 0.40, w * 0.31, h * 0.40, w * 0.025,
                0.10, 0.20, 0.30, 0.9);
    sbwart_line(dst, pw, ph, w * 0.69, h * 0.40, w * 0.75, h * 0.40, w * 0.025,
                1.0, 1.0, 1.0, 0.9);
    sbwart_line(dst, pw, ph, w * 0.30, h * 0.66, w * 0.50, h * 0.74, w * 0.020,
                0.10, 0.20, 0.30, 0.9);
    sbwart_line(dst, pw, ph, w * 0.50, h * 0.74, w * 0.70, h * 0.66, w * 0.020,
                1.0, 1.0, 1.0, 0.9);
}

static inline void sbwart_mail(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.16, 0.58, 0.98 };
    static const double bot[3] = { 0.04, 0.32, 0.84 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double w = (double)pw, h = (double)ph;
    double x0 = w * 0.18, x1 = w * 0.82, y0 = h * 0.29, y1 = h * 0.71;
    sbwart_fill_rrect_solid(dst, pw, ph, x0, y0, x1, y1, w * 0.04, 1.0, 1.0, 1.0, 0.98);
    sbwart_line(dst, pw, ph, x0 + w * 0.02, y0 + h * 0.03, w * 0.50, h * 0.54,
                w * 0.026, 0.12, 0.42, 0.80, 0.9);
    sbwart_line(dst, pw, ph, x1 - w * 0.02, y0 + h * 0.03, w * 0.50, h * 0.54,
                w * 0.026, 0.12, 0.42, 0.80, 0.9);
}

static inline void sbwart_messages(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.20, 0.84, 0.40 };
    static const double bot[3] = { 0.08, 0.60, 0.24 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double w = (double)pw, h = (double)ph;
    sbwart_fill_rrect_solid(dst, pw, ph, w * 0.17, h * 0.22, w * 0.83, h * 0.67,
                            w * 0.17, 1.0, 1.0, 1.0, 0.98);
    double tail[3 * 2] = { w * 0.28, h * 0.62, w * 0.22, h * 0.80, w * 0.43, h * 0.67 };
    SbwArtSubpath tp = { tail, 3u };
    sbwart_fill_path_eo(dst, pw, ph, &tp, 1u, 1.0, 1.0, 1.0, 0.98);
}

static inline void sbwart_music(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.98, 0.26, 0.42 };
    static const double bot[3] = { 0.74, 0.10, 0.28 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double side = (double)(pw < ph ? pw : ph);
    double cx = pw * 0.5, cy = ph * 0.5;
    double nx = cx + side * 0.05;
    sbwart_line(dst, pw, ph, nx, cy - side * 0.22, nx, cy + side * 0.10,
                side * 0.040, 1.0, 1.0, 1.0, 0.98);
    sbwart_line(dst, pw, ph, nx, cy - side * 0.22, nx + side * 0.16, cy - side * 0.26,
                side * 0.040, 1.0, 1.0, 1.0, 0.98);
    sbwart_fill_circle(dst, pw, ph, nx - side * 0.07, cy + side * 0.13, side * 0.085,
                       1.0, 1.0, 1.0, 0.98);
}

static inline void sbwart_photos(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.98, 0.72, 0.16 };
    static const double bot[3] = { 0.90, 0.28, 0.44 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double w = (double)pw, h = (double)ph;
    sbwart_fill_circle(dst, pw, ph, w * 0.50, h * 0.50, w * 0.23, 1.0, 1.0, 1.0, 0.96);
    sbwart_fill_circle(dst, pw, ph, w * 0.50, h * 0.50, w * 0.10, 0.98, 0.72, 0.16, 1.0);
    for (int i = 0; i < 6; i++) {
        double a = (double)i * 3.141592653589793 / 3.0;
        sbwart_fill_circle(dst, pw, ph, w * 0.50 + cos(a) * w * 0.31,
                           h * 0.50 + sin(a) * h * 0.31, w * 0.075,
                           1.0, 1.0, 1.0, 0.92);
    }
}

static inline void sbwart_maps(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.46, 0.76, 0.50 };
    static const double bot[3] = { 0.20, 0.52, 0.32 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double w = (double)pw, h = (double)ph;
    sbwart_fill_rrect_solid(dst, pw, ph, w * 0.13, h * 0.25, w * 0.40, h * 0.78,
                            w * 0.02, 0.94, 0.90, 0.70, 0.96);
    sbwart_fill_rrect_solid(dst, pw, ph, w * 0.40, h * 0.25, w * 0.62, h * 0.78,
                            w * 0.02, 0.98, 0.96, 0.84, 0.96);
    sbwart_fill_rrect_solid(dst, pw, ph, w * 0.62, h * 0.25, w * 0.88, h * 0.78,
                            w * 0.02, 0.90, 0.86, 0.64, 0.96);
    sbwart_line(dst, pw, ph, w * 0.40, h * 0.25, w * 0.40, h * 0.78,
                w * 0.014, 0.50, 0.48, 0.36, 0.6);
    sbwart_line(dst, pw, ph, w * 0.62, h * 0.25, w * 0.62, h * 0.78,
                w * 0.014, 0.50, 0.48, 0.36, 0.6);
    double px = w * 0.50, py = h * 0.42, pr = w * 0.10;
    sbwart_fill_circle(dst, pw, ph, px, py, pr, 0.92, 0.14, 0.16, 1.0);
    double tip[3 * 2] = { px - pr * 0.55, py + pr * 0.45, px, py + pr * 1.55,
                          px + pr * 0.55, py + pr * 0.45 };
    SbwArtSubpath mp = { tip, 3u };
    sbwart_fill_path_eo(dst, pw, ph, &mp, 1u, 0.92, 0.14, 0.16, 1.0);
    sbwart_fill_circle(dst, pw, ph, px, py, pr * 0.36, 1.0, 1.0, 1.0, 1.0);
}

static inline void sbwart_browser(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.12, 0.56, 0.98 };
    static const double bot[3] = { 0.02, 0.28, 0.76 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    if (!sbwart_tint_codepoint(dst, pw, ph, 0xE774u, 1u, 1.0, 1.0, 1.0, 0.96)) {
        double side = (double)(pw < ph ? pw : ph);
        sbwart_fill_circle(dst, pw, ph, pw * 0.5, ph * 0.5, side * 0.28,
                           1.0, 1.0, 1.0, 0.95);
    }
}

static inline void sbwart_code(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.10, 0.30, 0.62 };
    static const double bot[3] = { 0.02, 0.10, 0.26 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    sbwart_code_marks(dst, pw, ph, 1.0, 1.0, 1.0);
}

static inline void sbwart_figma(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.16, 0.16, 0.18 };
    static const double bot[3] = { 0.04, 0.04, 0.05 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double w = (double)pw, h = (double)ph;
    sbwart_fill_circle(dst, pw, ph, w * 0.38, h * 0.32, w * 0.10, 0.96, 0.30, 0.20, 1.0);
    sbwart_fill_circle(dst, pw, ph, w * 0.62, h * 0.32, w * 0.10, 0.98, 0.62, 0.18, 1.0);
    sbwart_fill_circle(dst, pw, ph, w * 0.38, h * 0.52, w * 0.10, 0.28, 0.62, 0.98, 1.0);
    sbwart_fill_circle(dst, pw, ph, w * 0.62, h * 0.52, w * 0.10, 0.30, 0.78, 0.48, 1.0);
    sbwart_fill_circle(dst, pw, ph, w * 0.38, h * 0.72, w * 0.10, 0.72, 0.32, 0.90, 1.0);
}

static inline void sbwart_video(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.12, 0.52, 0.96 };
    static const double bot[3] = { 0.03, 0.26, 0.72 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    sbwart_tint_codepoint(dst, pw, ph, 0xE714u, 1u, 1.0, 1.0, 1.0, 0.97);
}

static inline void sbwart_key(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.72, 0.64, 0.36 };
    static const double bot[3] = { 0.38, 0.32, 0.14 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    sbwart_tint_codepoint(dst, pw, ph, 0xE8D7u, 1u, 1.0, 1.0, 1.0, 0.98);
}

static inline void sbwart_game(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.34, 0.34, 0.92 };
    static const double bot[3] = { 0.16, 0.16, 0.62 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    sbwart_tint_codepoint(dst, pw, ph, 0xE7FCu, 1u, 1.0, 1.0, 1.0, 0.98);
}

static inline void sbwart_docker(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.10, 0.48, 0.90 };
    static const double bot[3] = { 0.03, 0.26, 0.66 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    double w = (double)pw, h = (double)ph;
    sbwart_fill_rrect_solid(dst, pw, ph, w * 0.17, h * 0.48, w * 0.78, h * 0.68,
                            w * 0.10, 1.0, 1.0, 1.0, 0.98);
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 2; j++) {
            sbwart_fill_rrect_solid(dst, pw, ph,
                                    w * (0.26 + 0.16 * (double)i), h * (0.30 + 0.16 * (double)j),
                                    w * (0.36 + 0.16 * (double)i), h * (0.42 + 0.16 * (double)j),
                                    w * 0.015, 1.0, 1.0, 1.0, 0.98);
        }
    }
}

static inline void sbwart_switchblade_app(uint8_t *dst, uint32_t pw, uint32_t ph) {
    static const double top[3] = { 0.36, 0.37, 0.40 };
    static const double bot[3] = { 0.10, 0.10, 0.12 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    sbwart_draw_brand_mark(pw, ph, dst);
}

static inline void sbwart_draw_app(SbwArtApp kind, const char *path, uint32_t len,
                                   uint32_t pw, uint32_t ph, uint8_t *dst) {
    switch (kind) {
        case SBW_ART_SAFARI: sbwart_safari(dst, pw, ph); break;
        case SBW_ART_OPENCODE: sbwart_opencode(dst, pw, ph); break;
        case SBW_ART_GHOSTTY: sbwart_ghostty(dst, pw, ph); break;
        case SBW_ART_TERMINAL: sbwart_terminal(dst, pw, ph); break;
        case SBW_ART_SETTINGS: sbwart_settings(dst, pw, ph); break;
        case SBW_ART_ACTIVITY: sbwart_activity(dst, pw, ph); break;
        case SBW_ART_NOTES: sbwart_notes(dst, pw, ph); break;
        case SBW_ART_CALENDAR: sbwart_calendar(dst, pw, ph); break;
        case SBW_ART_CALCULATOR: sbwart_calculator(dst, pw, ph); break;
        case SBW_ART_SLACK: sbwart_slack(dst, pw, ph); break;
        case SBW_ART_APPSTORE: sbwart_appstore(dst, pw, ph); break;
        case SBW_ART_CLOCK: sbwart_clock(dst, pw, ph); break;
        case SBW_ART_PREVIEW: sbwart_preview(dst, pw, ph); break;
        case SBW_ART_FINDER: sbwart_finder(dst, pw, ph); break;
        case SBW_ART_MAIL: sbwart_mail(dst, pw, ph); break;
        case SBW_ART_MESSAGES: sbwart_messages(dst, pw, ph); break;
        case SBW_ART_MUSIC: sbwart_music(dst, pw, ph); break;
        case SBW_ART_PHOTOS: sbwart_photos(dst, pw, ph); break;
        case SBW_ART_MAPS: sbwart_maps(dst, pw, ph); break;
        case SBW_ART_BROWSER: sbwart_browser(dst, pw, ph); break;
        case SBW_ART_CODE: sbwart_code(dst, pw, ph); break;
        case SBW_ART_FIGMA: sbwart_figma(dst, pw, ph); break;
        case SBW_ART_VIDEO: sbwart_video(dst, pw, ph); break;
        case SBW_ART_KEY: sbwart_key(dst, pw, ph); break;
        case SBW_ART_GAME: sbwart_game(dst, pw, ph); break;
        case SBW_ART_DOCKER: sbwart_docker(dst, pw, ph); break;
        case SBW_ART_SWITCHBLADE: sbwart_switchblade_app(dst, pw, ph); break;
        default: sbwart_generic_tile(dst, pw, ph, path, len); break;
    }
}

static inline void sbwart_draw_folder(uint32_t pw, uint32_t ph, uint8_t *dst) {
    static const double top[3] = { 0.99, 0.84, 0.36 };
    static const double bot[3] = { 0.94, 0.67, 0.14 };
    double w = (double)pw, h = (double)ph;
    double pad = w * 0.07;
    sbwart_fill_rrect_grad(dst, pw, ph, pad, h * 0.18, w * 0.56, h * 0.38,
                           w * 0.06, top, bot);
    sbwart_fill_rrect_grad(dst, pw, ph, pad, h * 0.27, w - pad, h * 0.84,
                           w * 0.10, top, bot);
    sbwart_stroke_rrect(dst, pw, ph, pad, h * 0.27, w - pad, h * 0.84,
                        w * 0.10, fmax(1.0, w * 0.012), 1.0, 1.0, 1.0, 0.25);
    sbwart_line(dst, pw, ph, pad + w * 0.06, h * 0.34, w - pad - w * 0.06, h * 0.34,
                fmax(1.0, w * 0.012), 1.0, 1.0, 1.0, 0.18);
}

static inline void sbwart_draw_document(const char *ext, uint32_t ext_len,
                                        uint32_t pw, uint32_t ph, uint8_t *dst) {
    double w = (double)pw, h = (double)ph;
    double x0 = w * 0.15, x1 = w * 0.85, y0 = h * 0.07, y1 = h * 0.93;
    double fold = w * 0.16;
    sbwart_fill_rrect_solid(dst, pw, ph, x0, y0, x1, y1, w * 0.045, 1.0, 1.0, 1.0, 0.99);
    double fold_pts[3 * 2] = { x1 - fold, y0, x1, y0 + fold, x1 - fold, y0 + fold };
    SbwArtSubpath fp = { fold_pts, 3u };
    sbwart_fill_path_eo(dst, pw, ph, &fp, 1u, 0.80, 0.82, 0.86, 1.0);
    for (int i = 0; i < 4; i++) {
        double y = h * (0.30 + 0.12 * (double)i);
        sbwart_line(dst, pw, ph, w * 0.25, y, w * (i == 3 ? 0.55 : 0.75), y,
                    fmax(1.0, w * 0.018), 0.55, 0.56, 0.60, 0.9);
    }
    if (ext && ext_len > 0u && pw >= 24u) {
        char tag[6];
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < ext_len && n < 4u; i++) {
            char c = ext[i];
            if (c == '.') continue;
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
            if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) tag[n++] = c;
        }
        tag[n] = 0;
        if (n > 0u) {
            double bx0 = w * 0.18, bx1 = w * 0.82, by0 = h * 0.70, by1 = h * 0.88;
            sbwart_fill_rrect_solid(dst, pw, ph, bx0, by0, bx1, by1, w * 0.03,
                                    0.16, 0.42, 0.86, 1.0);
            if (!sbwart_tint_text_rect(dst, pw, ph, (int)floor(bx0), (int)floor(by0), (uint32_t)fmax(4.0, bx1 - bx0), (uint32_t)fmax(4.0, by1 - by0), tag, n, true, 1.0, 1.0, 1.0, 0.98)) {
                sbwart_fill_circle(dst, pw, ph, w * 0.5, h * 0.79, w * 0.05,
                                   1.0, 1.0, 1.0, 0.95);
            }
        }
    }
}

static inline void sbwart_draw_extension(uint32_t pw, uint32_t ph, uint8_t *dst) {
    static const double top[3] = { 0.44, 0.32, 0.90 };
    static const double bot[3] = { 0.20, 0.12, 0.58 };
    sbwart_app_tile(dst, pw, ph, top, bot);
    sbwart_tint_codepoint(dst, pw, ph, 0xEA86u, 1u, 1.0, 1.0, 1.0, 0.97);
}

static inline void sbwart_draw_prewarm(uint32_t pw, uint32_t ph, uint8_t *dst) {
    sbwart_draw_brand_mark(pw, ph, dst);
}

static inline void sbwart_draw_symbol_fallback(uint32_t pw, uint32_t ph, uint8_t *dst) {
    double side = (double)(pw < ph ? pw : ph);
    double pad = side * 0.14;
    sbwart_stroke_rrect(dst, pw, ph, pad, pad, (double)pw - pad, (double)ph - pad,
                        side * 0.20, fmax(1.0, side * 0.07), 1.0, 1.0, 1.0, 0.95);
    sbwart_fill_circle(dst, pw, ph, pw * 0.5, ph * 0.5, side * 0.075,
                       1.0, 1.0, 1.0, 0.95);
}

static inline void sbwart_draw_emoji_fallback(uint32_t pw, uint32_t ph, uint8_t *dst) {
    double side = (double)(pw < ph ? pw : ph);
    double cx = pw * 0.5, cy = ph * 0.5, rad = side * 0.36;
    sbwart_fill_circle(dst, pw, ph, cx, cy, rad, 1.0, 1.0, 1.0, 0.95);
    sbwart_fill_circle(dst, pw, ph, cx - rad * 0.35, cy - rad * 0.22, rad * 0.09,
                       0.12, 0.12, 0.14, 1.0);
    sbwart_fill_circle(dst, pw, ph, cx + rad * 0.35, cy - rad * 0.22, rad * 0.09,
                       0.12, 0.12, 0.14, 1.0);
    sbwart_line(dst, pw, ph, cx - rad * 0.30, cy + rad * 0.25, cx, cy + rad * 0.48,
                rad * 0.09, 0.12, 0.12, 0.14, 1.0);
    sbwart_line(dst, pw, ph, cx, cy + rad * 0.48, cx + rad * 0.30, cy + rad * 0.25,
                rad * 0.09, 0.12, 0.12, 0.14, 1.0);
}

// ----------------------------------------------------------------------------
// Crisp vector SF Symbols missing or ambiguous in Segoe Fluent Icons
// (window-tiling rectangle.*, weather conditions, git branch, location, bookmark, #).
// ----------------------------------------------------------------------------

static inline bool sbwart_sym_eq(const char *name, uint32_t len, const char *lit) {
    size_t n = strlen(lit);
    return (size_t)len == n && memcmp(name, lit, n) == 0;
}

static inline void sbwart_mask_put(uint8_t *dst, uint32_t pw, uint32_t ph,
                                   int32_t x, int32_t y, double cov) {
    if (x < 0 || y < 0 || (uint32_t)x >= pw || (uint32_t)y >= ph || cov <= 0.0) return;
    if (cov > 1.0) cov = 1.0;
    uint8_t a = (uint8_t)floor(cov * 255.0 + 0.5);
    uint8_t *p = dst + ((size_t)y * pw + (size_t)x) * 4u;
    p[0] = p[1] = p[2] = 255u;
    if (a > p[3]) p[3] = a;
}

static inline void sbwart_mask_cut(uint8_t *dst, uint32_t pw, uint32_t ph,
                                   int32_t x, int32_t y, double cov) {
    if (x < 0 || y < 0 || (uint32_t)x >= pw || (uint32_t)y >= ph || cov <= 0.0) return;
    if (cov > 1.0) cov = 1.0;
    uint8_t *p = dst + ((size_t)y * pw + (size_t)x) * 4u;
    double keep = ((double)p[3] / 255.0) * (1.0 - cov);
    p[0] = p[1] = p[2] = 255u;
    p[3] = (uint8_t)floor(keep * 255.0 + 0.5);
}

static inline void sbwart_mask_circle(uint8_t *dst, uint32_t pw, uint32_t ph,
                                      double cx, double cy, double r, bool cut) {
    int32_t ix0 = (int32_t)floor(cx - r - 1.0), iy0 = (int32_t)floor(cy - r - 1.0);
    int32_t ix1 = (int32_t)ceil(cx + r + 1.0), iy1 = (int32_t)ceil(cy + r + 1.0);
    for (int32_t y = iy0; y < iy1; y++) {
        for (int32_t x = ix0; x < ix1; x++) {
            double dx = (double)x + 0.5 - cx, dy = (double)y + 0.5 - cy;
            double cov = r + 0.5 - sqrt(dx * dx + dy * dy);
            if (cut) sbwart_mask_cut(dst, pw, ph, x, y, cov);
            else sbwart_mask_put(dst, pw, ph, x, y, cov);
        }
    }
}

static inline void sbwart_mask_ring(uint8_t *dst, uint32_t pw, uint32_t ph,
                                    double cx, double cy, double r, double lw) {
    double half = lw * 0.5;
    int32_t ix0 = (int32_t)floor(cx - r - half - 1.0), iy0 = (int32_t)floor(cy - r - half - 1.0);
    int32_t ix1 = (int32_t)ceil(cx + r + half + 1.0), iy1 = (int32_t)ceil(cy + r + half + 1.0);
    for (int32_t y = iy0; y < iy1; y++) {
        for (int32_t x = ix0; x < ix1; x++) {
            double dx = (double)x + 0.5 - cx, dy = (double)y + 0.5 - cy;
            double cov = half + 0.5 - fabs(sqrt(dx * dx + dy * dy) - r);
            sbwart_mask_put(dst, pw, ph, x, y, cov);
        }
    }
}

static inline void sbwart_mask_seg(uint8_t *dst, uint32_t pw, uint32_t ph,
                                   double x0, double y0, double x1, double y1, double lw) {
    double half = lw * 0.5;
    int32_t ix0 = (int32_t)floor(fmin(x0, x1) - half - 1.0);
    int32_t iy0 = (int32_t)floor(fmin(y0, y1) - half - 1.0);
    int32_t ix1 = (int32_t)ceil(fmax(x0, x1) + half + 1.0);
    int32_t iy1 = (int32_t)ceil(fmax(y0, y1) + half + 1.0);
    double vx = x1 - x0, vy = y1 - y0, vv = vx * vx + vy * vy;
    for (int32_t y = iy0; y < iy1; y++) {
        double py = (double)y + 0.5;
        for (int32_t x = ix0; x < ix1; x++) {
            double px = (double)x + 0.5;
            double t = vv > 1e-9 ? sbwart_clampd(((px - x0) * vx + (py - y0) * vy) / vv, 0.0, 1.0) : 0.0;
            double dx = px - (x0 + vx * t), dy = py - (y0 + vy * t);
            sbwart_mask_put(dst, pw, ph, x, y, half + 0.5 - sqrt(dx * dx + dy * dy));
        }
    }
}

// Signed distance to a rounded cloud silhouette centered around (cx, cy) with scale s (16-unit grid).
static inline double sbwart_cloud_sdf(double px, double py, double ox, double oy, double s,
                                      double cx, double base_y, double sc) {
    double x = (px - ox) / s;
    double y = (py - oy) / s;
    double lx = (x - cx) / sc;
    double ly = (y - base_y) / sc;
    // Flat-bottomed pill + two overlapping puffs.
    double d_base = sbwart_sdf_rrect(lx + 5.2, ly + 4.0, 10.4, 4.0, 2.0);
    double dx1 = lx + 1.4, dy1 = ly + 3.8;
    double d1 = sqrt(dx1 * dx1 + dy1 * dy1) - 2.65;
    double dx2 = lx - 2.0, dy2 = ly + 3.0;
    double d2 = sqrt(dx2 * dx2 + dy2 * dy2) - 2.05;
    double d = fmin(d_base, fmin(d1, d2));
    return d * sc * s;
}

static inline void sbwart_draw_cloud(uint8_t *dst, uint32_t pw, uint32_t ph,
                                     double ox, double oy, double s,
                                     double cx, double base_y, double sc,
                                     bool filled, double halo_px) {
    double lw = fmax(1.0, 1.15 * s);
    for (uint32_t y = 0u; y < ph; y++) {
        double py = (double)y + 0.5;
        for (uint32_t x = 0u; x < pw; x++) {
            double px = (double)x + 0.5;
            double d = sbwart_cloud_sdf(px, py, ox, oy, s, cx, base_y, sc);
            if (halo_px > 0.0) {
                sbwart_mask_cut(dst, pw, ph, (int32_t)x, (int32_t)y, halo_px + 0.5 - d);
            }
            double cov = filled ? (0.5 - d) : (lw * 0.5 + 0.5 - fabs(d + lw * 0.35));
            sbwart_mask_put(dst, pw, ph, (int32_t)x, (int32_t)y, cov);
        }
    }
}

static inline void sbwart_draw_tile_rect(uint8_t *dst, uint32_t pw, uint32_t ph,
                                         double fx0, double fy0, double fx1, double fy1) {
    double s = (double)(pw < ph ? pw : ph) / 16.0;
    double ox = ((double)pw - 16.0 * s) * 0.5;
    double oy = ((double)ph - 16.0 * s) * 0.5;
    double lw = fmax(1.0, 1.2 * s);
    double x0 = ox + 1.5 * s, y0 = oy + 2.8 * s;
    double x1 = ox + 14.5 * s, y1 = oy + 13.2 * s;
    double rad = 1.9 * s;
    sbwart_stroke_rrect(dst, pw, ph, x0, y0, x1, y1, rad, lw, 1.0, 1.0, 1.0, 1.0);
    if (fx1 > fx0 && fy1 > fy0) {
        double pad = lw * 0.5 + fmax(1.0, 1.05 * s);
        double ix0 = x0 + pad, iy0 = y0 + pad, ix1 = x1 - pad, iy1 = y1 - pad;
        double iw = ix1 - ix0, ih = iy1 - iy0;
        if (iw > 1.0 && ih > 1.0) {
            sbwart_fill_rrect_solid(dst, pw, ph,
                                    ix0 + iw * fx0, iy0 + ih * fy0,
                                    ix0 + iw * fx1, iy0 + ih * fy1,
                                    fmax(0.6, 0.85 * s), 1.0, 1.0, 1.0, 1.0);
        }
    }
}

static inline bool sbwart_draw_vector_symbol(const char *name, uint32_t len,
                                             uint32_t pw, uint32_t ph, uint8_t *dst) {
    if (!name || len == 0u || !dst || pw < 4u || ph < 4u) return false;
    double s = (double)(pw < ph ? pw : ph) / 16.0;
    double ox = ((double)pw - 16.0 * s) * 0.5;
    double oy = ((double)ph - 16.0 * s) * 0.5;
    double lw = fmax(1.0, 1.2 * s);

    // Window-tiling rectangle.* icons: crisp 2-rect vectors.
    if (len > 10u && memcmp(name, "rectangle.", 10u) == 0) {
        const char *sub = name + 10u;
        uint32_t sl = len - 10u;
        if (sbwart_sym_eq(sub, sl, "lefthalf.inset.filled")) { sbw_dw_clear_mask(dst, pw, ph); sbwart_draw_tile_rect(dst, pw, ph, 0.0, 0.0, 0.48, 1.0); return true; }
        if (sbwart_sym_eq(sub, sl, "righthalf.inset.filled")) { sbw_dw_clear_mask(dst, pw, ph); sbwart_draw_tile_rect(dst, pw, ph, 0.52, 0.0, 1.0, 1.0); return true; }
        if (sbwart_sym_eq(sub, sl, "tophalf.inset.filled")) { sbw_dw_clear_mask(dst, pw, ph); sbwart_draw_tile_rect(dst, pw, ph, 0.0, 0.0, 1.0, 0.47); return true; }
        if (sbwart_sym_eq(sub, sl, "bottomhalf.inset.filled")) { sbw_dw_clear_mask(dst, pw, ph); sbwart_draw_tile_rect(dst, pw, ph, 0.0, 0.53, 1.0, 1.0); return true; }
        if (sbwart_sym_eq(sub, sl, "bottomthird.inset.filled")) { sbw_dw_clear_mask(dst, pw, ph); sbwart_draw_tile_rect(dst, pw, ph, 0.0, 0.66, 1.0, 1.0); return true; }
        if (sbwart_sym_eq(sub, sl, "leadingthird.inset.filled")) { sbw_dw_clear_mask(dst, pw, ph); sbwart_draw_tile_rect(dst, pw, ph, 0.0, 0.0, 0.34, 1.0); return true; }
        if (sbwart_sym_eq(sub, sl, "trailingthird.inset.filled")) { sbw_dw_clear_mask(dst, pw, ph); sbwart_draw_tile_rect(dst, pw, ph, 0.66, 0.0, 1.0, 1.0); return true; }
        if (sbwart_sym_eq(sub, sl, "center.inset.filled") ||
            sbwart_sym_eq(sub, sl, "center.inset.filled.badge.plus")) {
            sbw_dw_clear_mask(dst, pw, ph);
            sbwart_draw_tile_rect(dst, pw, ph, 0.22, 0.16, 0.78, 0.84);
            return true;
        }
        if (sbwart_sym_eq(sub, sl, "inset.filled")) { sbw_dw_clear_mask(dst, pw, ph); sbwart_draw_tile_rect(dst, pw, ph, 0.0, 0.0, 1.0, 1.0); return true; }
        if (sbwart_sym_eq(sub, sl, "inset.topleft.filled")) { sbw_dw_clear_mask(dst, pw, ph); sbwart_draw_tile_rect(dst, pw, ph, 0.0, 0.0, 0.48, 0.47); return true; }
        if (sbwart_sym_eq(sub, sl, "inset.topright.filled")) { sbw_dw_clear_mask(dst, pw, ph); sbwart_draw_tile_rect(dst, pw, ph, 0.52, 0.0, 1.0, 0.47); return true; }
        if (sbwart_sym_eq(sub, sl, "inset.bottomleft.filled")) { sbw_dw_clear_mask(dst, pw, ph); sbwart_draw_tile_rect(dst, pw, ph, 0.0, 0.53, 0.48, 1.0); return true; }
        if (sbwart_sym_eq(sub, sl, "inset.bottomright.filled")) { sbw_dw_clear_mask(dst, pw, ph); sbwart_draw_tile_rect(dst, pw, ph, 0.52, 0.53, 1.0, 1.0); return true; }
        if (sbwart_sym_eq(sub, sl, "split.2x1")) {
            sbw_dw_clear_mask(dst, pw, ph);
            sbwart_draw_tile_rect(dst, pw, ph, 0.0, 0.0, 0.0, 0.0);
            sbwart_mask_seg(dst, pw, ph, ox + 8.0 * s, oy + 3.0 * s, ox + 8.0 * s, oy + 13.0 * s, lw);
            return true;
        }
        if (sbwart_sym_eq(sub, sl, "split.3x1")) {
            sbw_dw_clear_mask(dst, pw, ph);
            sbwart_draw_tile_rect(dst, pw, ph, 0.0, 0.0, 0.0, 0.0);
            sbwart_mask_seg(dst, pw, ph, ox + 5.85 * s, oy + 3.0 * s, ox + 5.85 * s, oy + 13.0 * s, lw);
            sbwart_mask_seg(dst, pw, ph, ox + 10.15 * s, oy + 3.0 * s, ox + 10.15 * s, oy + 13.0 * s, lw);
            return true;
        }
        if (sbwart_sym_eq(sub, sl, "expand.vertical")) {
            sbw_dw_clear_mask(dst, pw, ph);
            sbwart_stroke_rrect(dst, pw, ph, ox + 2.0 * s, oy + 4.8 * s, ox + 14.0 * s, oy + 11.2 * s, 1.4 * s, lw, 1.0, 1.0, 1.0, 1.0);
            sbwart_mask_seg(dst, pw, ph, ox + 5.8 * s, oy + 3.0 * s, ox + 8.0 * s, oy + 1.3 * s, lw);
            sbwart_mask_seg(dst, pw, ph, ox + 8.0 * s, oy + 1.3 * s, ox + 10.2 * s, oy + 3.0 * s, lw);
            sbwart_mask_seg(dst, pw, ph, ox + 5.8 * s, oy + 13.0 * s, ox + 8.0 * s, oy + 14.7 * s, lw);
            sbwart_mask_seg(dst, pw, ph, ox + 8.0 * s, oy + 14.7 * s, ox + 10.2 * s, oy + 13.0 * s, lw);
            return true;
        }
        if (sbwart_sym_eq(sub, sl, "dashed")) {
            sbw_dw_clear_mask(dst, pw, ph);
            sbwart_mask_seg(dst, pw, ph, ox + 2.2 * s, oy + 3.0 * s, ox + 5.0 * s, oy + 3.0 * s, lw);
            sbwart_mask_seg(dst, pw, ph, ox + 6.8 * s, oy + 3.0 * s, ox + 9.2 * s, oy + 3.0 * s, lw);
            sbwart_mask_seg(dst, pw, ph, ox + 11.0 * s, oy + 3.0 * s, ox + 13.8 * s, oy + 3.0 * s, lw);
            sbwart_mask_seg(dst, pw, ph, ox + 2.2 * s, oy + 13.0 * s, ox + 5.0 * s, oy + 13.0 * s, lw);
            sbwart_mask_seg(dst, pw, ph, ox + 6.8 * s, oy + 13.0 * s, ox + 9.2 * s, oy + 13.0 * s, lw);
            sbwart_mask_seg(dst, pw, ph, ox + 11.0 * s, oy + 13.0 * s, ox + 13.8 * s, oy + 13.0 * s, lw);
            sbwart_mask_seg(dst, pw, ph, ox + 2.0 * s, oy + 3.2 * s, ox + 2.0 * s, oy + 6.2 * s, lw);
            sbwart_mask_seg(dst, pw, ph, ox + 2.0 * s, oy + 9.8 * s, ox + 2.0 * s, oy + 12.8 * s, lw);
            sbwart_mask_seg(dst, pw, ph, ox + 14.0 * s, oy + 3.2 * s, ox + 14.0 * s, oy + 6.2 * s, lw);
            sbwart_mask_seg(dst, pw, ph, ox + 14.0 * s, oy + 9.8 * s, ox + 14.0 * s, oy + 12.8 * s, lw);
            return true;
        }
    }

    // Weather icons (Segoe Fluent Icons omits the weather glyph block).
    if (sbwart_sym_eq(name, len, "cloud.sun") || sbwart_sym_eq(name, len, "cloud.sun.fill")) {
        bool filled = sbwart_sym_eq(name, len, "cloud.sun.fill");
        sbw_dw_clear_mask(dst, pw, ph);
        double sx = ox + 10.6 * s, sy = oy + 5.8 * s, sr = 2.25 * s;
        if (filled) sbwart_mask_circle(dst, pw, ph, sx, sy, sr, false);
        else sbwart_mask_ring(dst, pw, ph, sx, sy, sr, lw * 0.9);
        for (int i = 0; i < 8; i++) {
            double ang = (double)i * 0.7853981633974483;
            sbwart_mask_seg(dst, pw, ph,
                            sx + cos(ang) * 3.35 * s, sy + sin(ang) * 3.35 * s,
                            sx + cos(ang) * 4.45 * s, sy + sin(ang) * 4.45 * s,
                            fmax(0.9, 1.0 * s));
        }
        sbwart_draw_cloud(dst, pw, ph, ox, oy, s, 6.8, 12.4, 0.92, filled, fmax(1.0, 0.95 * s));
        return true;
    }
    if (sbwart_sym_eq(name, len, "cloud.moon.fill")) {
        sbw_dw_clear_mask(dst, pw, ph);
        sbwart_mask_circle(dst, pw, ph, ox + 10.9 * s, oy + 5.6 * s, 2.75 * s, false);
        sbwart_mask_circle(dst, pw, ph, ox + 12.2 * s, oy + 4.4 * s, 2.35 * s, true);
        sbwart_draw_cloud(dst, pw, ph, ox, oy, s, 6.8, 12.4, 0.92, true, fmax(1.0, 0.95 * s));
        return true;
    }
    if (sbwart_sym_eq(name, len, "cloud.fill")) {
        sbw_dw_clear_mask(dst, pw, ph);
        sbwart_draw_cloud(dst, pw, ph, ox, oy, s, 8.0, 11.4, 1.12, true, 0.0);
        return true;
    }
    if (sbwart_sym_eq(name, len, "cloud.fog.fill")) {
        sbw_dw_clear_mask(dst, pw, ph);
        sbwart_draw_cloud(dst, pw, ph, ox, oy, s, 8.0, 9.6, 1.05, true, 0.0);
        sbwart_mask_seg(dst, pw, ph, ox + 3.2 * s, oy + 11.7 * s, ox + 12.8 * s, oy + 11.7 * s, lw * 0.9);
        sbwart_mask_seg(dst, pw, ph, ox + 4.6 * s, oy + 13.8 * s, ox + 11.4 * s, oy + 13.8 * s, lw * 0.9);
        return true;
    }
    if (sbwart_sym_eq(name, len, "cloud.drizzle.fill")) {
        sbw_dw_clear_mask(dst, pw, ph);
        sbwart_draw_cloud(dst, pw, ph, ox, oy, s, 8.0, 9.6, 1.05, true, 0.0);
        double dr = fmax(0.75, 0.78 * s);
        sbwart_mask_circle(dst, pw, ph, ox + 5.2 * s, oy + 11.8 * s, dr, false);
        sbwart_mask_circle(dst, pw, ph, ox + 8.0 * s, oy + 13.2 * s, dr, false);
        sbwart_mask_circle(dst, pw, ph, ox + 10.8 * s, oy + 11.8 * s, dr, false);
        return true;
    }
    if (sbwart_sym_eq(name, len, "cloud.rain.fill")) {
        sbw_dw_clear_mask(dst, pw, ph);
        sbwart_draw_cloud(dst, pw, ph, ox, oy, s, 8.0, 9.4, 1.05, true, 0.0);
        double rlw = fmax(0.95, 1.05 * s);
        sbwart_mask_seg(dst, pw, ph, ox + 5.4 * s, oy + 11.2 * s, ox + 4.4 * s, oy + 13.4 * s, rlw);
        sbwart_mask_seg(dst, pw, ph, ox + 8.4 * s, oy + 11.2 * s, ox + 7.4 * s, oy + 13.4 * s, rlw);
        sbwart_mask_seg(dst, pw, ph, ox + 11.4 * s, oy + 11.2 * s, ox + 10.4 * s, oy + 13.4 * s, rlw);
        return true;
    }
    if (sbwart_sym_eq(name, len, "cloud.heavyrain.fill")) {
        sbw_dw_clear_mask(dst, pw, ph);
        sbwart_draw_cloud(dst, pw, ph, ox, oy, s, 8.0, 9.0, 1.04, true, 0.0);
        double rlw = fmax(0.95, 1.05 * s);
        sbwart_mask_seg(dst, pw, ph, ox + 4.2 * s, oy + 10.7 * s, ox + 2.9 * s, oy + 14.0 * s, rlw);
        sbwart_mask_seg(dst, pw, ph, ox + 6.9 * s, oy + 10.7 * s, ox + 5.6 * s, oy + 14.5 * s, rlw);
        sbwart_mask_seg(dst, pw, ph, ox + 9.6 * s, oy + 10.7 * s, ox + 8.3 * s, oy + 14.0 * s, rlw);
        sbwart_mask_seg(dst, pw, ph, ox + 12.3 * s, oy + 10.7 * s, ox + 11.0 * s, oy + 14.5 * s, rlw);
        return true;
    }
    if (sbwart_sym_eq(name, len, "cloud.sleet.fill")) {
        sbw_dw_clear_mask(dst, pw, ph);
        sbwart_draw_cloud(dst, pw, ph, ox, oy, s, 8.0, 9.4, 1.05, true, 0.0);
        double rlw = fmax(0.9, 1.0 * s);
        sbwart_mask_seg(dst, pw, ph, ox + 5.2 * s, oy + 11.2 * s, ox + 4.3 * s, oy + 13.3 * s, rlw);
        sbwart_mask_circle(dst, pw, ph, ox + 8.0 * s, oy + 12.6 * s, fmax(0.8, 0.85 * s), false);
        sbwart_mask_seg(dst, pw, ph, ox + 11.2 * s, oy + 11.2 * s, ox + 10.3 * s, oy + 13.3 * s, rlw);
        return true;
    }
    if (sbwart_sym_eq(name, len, "cloud.snow.fill")) {
        sbw_dw_clear_mask(dst, pw, ph);
        sbwart_draw_cloud(dst, pw, ph, ox, oy, s, 8.0, 9.4, 1.05, true, 0.0);
        double sr = fmax(0.85, 0.92 * s);
        sbwart_mask_circle(dst, pw, ph, ox + 4.8 * s, oy + 11.9 * s, sr, false);
        sbwart_mask_circle(dst, pw, ph, ox + 8.0 * s, oy + 13.4 * s, sr, false);
        sbwart_mask_circle(dst, pw, ph, ox + 11.2 * s, oy + 11.9 * s, sr, false);
        sbwart_mask_circle(dst, pw, ph, ox + 8.0 * s, oy + 11.2 * s, sr * 0.78, false);
        return true;
    }
    if (sbwart_sym_eq(name, len, "cloud.bolt.rain.fill")) {
        sbw_dw_clear_mask(dst, pw, ph);
        sbwart_draw_cloud(dst, pw, ph, ox, oy, s, 8.0, 9.0, 1.05, true, 0.0);
        double bolt[6 * 2] = {
            ox + 8.6 * s, oy + 9.6 * s,
            ox + 6.4 * s, oy + 12.2 * s,
            ox + 8.1 * s, oy + 12.2 * s,
            ox + 7.2 * s, oy + 14.8 * s,
            ox + 9.8 * s, oy + 11.5 * s,
            ox + 8.1 * s, oy + 11.5 * s,
        };
        SbwArtSubpath bp = { bolt, 6u };
        sbwart_fill_path_eo(dst, pw, ph, &bp, 1u, 1.0, 1.0, 1.0, 1.0);
        double rlw = fmax(0.9, 0.95 * s);
        sbwart_mask_seg(dst, pw, ph, ox + 4.6 * s, oy + 11.0 * s, ox + 3.8 * s, oy + 13.0 * s, rlw);
        sbwart_mask_seg(dst, pw, ph, ox + 12.0 * s, oy + 11.0 * s, ox + 11.2 * s, oy + 13.0 * s, rlw);
        return true;
    }
    if (sbwart_sym_eq(name, len, "moon.stars.fill")) {
        sbw_dw_clear_mask(dst, pw, ph);
        sbwart_mask_circle(dst, pw, ph, ox + 7.4 * s, oy + 8.6 * s, 4.8 * s, false);
        sbwart_mask_circle(dst, pw, ph, ox + 9.8 * s, oy + 6.4 * s, 4.1 * s, true);
        sbwart_mask_circle(dst, pw, ph, ox + 11.8 * s, oy + 4.2 * s, fmax(0.75, 0.85 * s), false);
        sbwart_mask_circle(dst, pw, ph, ox + 13.2 * s, oy + 6.8 * s, fmax(0.6, 0.62 * s), false);
        return true;
    }

    // Diagonal navigation arrow matching SF Symbols location / location.fill.
    if (sbwart_sym_eq(name, len, "location") || sbwart_sym_eq(name, len, "location.fill")) {
        sbw_dw_clear_mask(dst, pw, ph);
        double pts[4 * 2] = {
            ox + 13.6 * s, oy + 2.4 * s,
            ox + 2.2 * s,  oy + 7.3 * s,
            ox + 7.3 * s,  oy + 8.7 * s,
            ox + 8.7 * s,  oy + 13.8 * s,
        };
        if (sbwart_sym_eq(name, len, "location.fill")) {
            SbwArtSubpath lp = { pts, 4u };
            sbwart_fill_path_eo(dst, pw, ph, &lp, 1u, 1.0, 1.0, 1.0, 1.0);
        } else {
            for (int i = 0; i < 4; i++) {
                int j = (i + 1) & 3;
                sbwart_mask_seg(dst, pw, ph, pts[i * 2], pts[i * 2 + 1], pts[j * 2], pts[j * 2 + 1], lw);
            }
        }
        return true;
    }

    // Git branch (arrow.triangle.branch).
    if (sbwart_sym_eq(name, len, "arrow.triangle.branch")) {
        sbw_dw_clear_mask(dst, pw, ph);
        double nr = 1.65 * s;
        sbwart_mask_ring(dst, pw, ph, ox + 5.0 * s, oy + 3.6 * s, nr, lw);
        sbwart_mask_ring(dst, pw, ph, ox + 5.0 * s, oy + 12.4 * s, nr, lw);
        sbwart_mask_ring(dst, pw, ph, ox + 11.2 * s, oy + 5.0 * s, nr, lw);
        sbwart_mask_seg(dst, pw, ph, ox + 5.0 * s, oy + 5.3 * s, ox + 5.0 * s, oy + 10.7 * s, lw);
        // Smooth elbow from right node down into the main stem.
        double px = ox + 11.2 * s, py = oy + 6.7 * s;
        for (int i = 1; i <= 10; i++) {
            double t = (double)i / 10.0, u = 1.0 - t;
            double nx = ox + (u * u * 11.2 + 2.0 * u * t * 11.2 + t * t * 5.0) * s;
            double ny = oy + (u * u * 6.7 + 2.0 * u * t * 9.8 + t * t * 10.4) * s;
            sbwart_mask_seg(dst, pw, ph, px, py, nx, ny, lw);
            px = nx; py = ny;
        }
        return true;
    }

    // Bookmark ribbon.
    if (sbwart_sym_eq(name, len, "bookmark") || sbwart_sym_eq(name, len, "bookmark.fill")) {
        sbw_dw_clear_mask(dst, pw, ph);
        double pts[5 * 2] = {
            ox + 4.0 * s, oy + 2.2 * s,
            ox + 12.0 * s, oy + 2.2 * s,
            ox + 12.0 * s, oy + 13.8 * s,
            ox + 8.0 * s, oy + 10.8 * s,
            ox + 4.0 * s, oy + 13.8 * s,
        };
        if (sbwart_sym_eq(name, len, "bookmark.fill")) {
            SbwArtSubpath bp = { pts, 5u };
            sbwart_fill_path_eo(dst, pw, ph, &bp, 1u, 1.0, 1.0, 1.0, 1.0);
        } else {
            for (int i = 0; i < 5; i++) {
                int j = (i + 1) % 5;
                sbwart_mask_seg(dst, pw, ph, pts[i * 2], pts[i * 2 + 1], pts[j * 2], pts[j * 2 + 1], lw);
            }
        }
        return true;
    }

    // Number sign (#).
    if (sbwart_sym_eq(name, len, "number")) {
        sbw_dw_clear_mask(dst, pw, ph);
        sbwart_mask_seg(dst, pw, ph, ox + 6.4 * s, oy + 2.6 * s, ox + 5.0 * s, oy + 13.4 * s, lw);
        sbwart_mask_seg(dst, pw, ph, ox + 11.0 * s, oy + 2.6 * s, ox + 9.6 * s, oy + 13.4 * s, lw);
        sbwart_mask_seg(dst, pw, ph, ox + 2.8 * s, oy + 6.0 * s, ox + 13.4 * s, oy + 6.0 * s, lw);
        sbwart_mask_seg(dst, pw, ph, ox + 2.4 * s, oy + 10.0 * s, ox + 13.0 * s, oy + 10.0 * s, lw);
        return true;
    }

    return false;
}

#endif // SWITCHBLADE_WIN_ICON_ART_H
