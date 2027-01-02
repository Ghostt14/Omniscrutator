#pragma once

// assets/switchblade-mark.svg, on a 24 pt grid. Draw with the caller's
// current fill so the same path serves the template and both icon atlases.
#ifdef __APPLE__
static inline void switchblade_mark(CGContextRef ctx, CGFloat w, CGFloat h) {
    const CGFloat s = (w < h ? w : h) / 24.0;
    CGContextSaveGState(ctx);
    CGContextTranslateCTM(ctx, w / 2 + 0.16 * s, h / 2 + 0.16 * s);
    CGContextScaleCTM(ctx, s, -s);
    CGContextRotateCTM(ctx, -M_PI_4);
    CGContextBeginPath(ctx);
#define SB_MOVE(...) CGContextMoveToPoint(ctx, __VA_ARGS__)
#define SB_LINE(...) CGContextAddLineToPoint(ctx, __VA_ARGS__)
#define SB_CURVE(...) CGContextAddCurveToPoint(ctx, __VA_ARGS__)
#define SB_CLOSE() CGContextClosePath(ctx)
#elif defined(_WIN32)
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    double pts[256 * 2];
    uint32_t sub_off[4];
    uint32_t sub_len[4];
    uint32_t nsub;
    uint32_t npts;
    double cx, cy;
    double tx, ty, sc;
} SbWinMarkPath;

static inline void sb_win_mark_push(SbWinMarkPath *p, double x, double y) {
    if (p->nsub == 0u || p->npts >= 256u) return;
    const double k = 0.7071067811865475244; // cos(-pi/4) = k, sin(-pi/4) = -k
    double rx = (x + y) * k;
    double ry = (-x + y) * k;
    p->pts[p->npts * 2u] = p->tx + rx * p->sc;
    p->pts[p->npts * 2u + 1u] = p->ty + ry * p->sc;
    p->npts++;
    p->sub_len[p->nsub - 1u]++;
    p->cx = x;
    p->cy = y;
}

static inline void sb_win_mark_move(SbWinMarkPath *p, double x, double y) {
    if (p->nsub >= 4u) return;
    p->sub_off[p->nsub] = p->npts;
    p->sub_len[p->nsub] = 0u;
    p->nsub++;
    sb_win_mark_push(p, x, y);
}

static inline void sb_win_mark_curve(SbWinMarkPath *p, double x1, double y1,
                                     double x2, double y2, double x3, double y3) {
    double x0 = p->cx, y0 = p->cy;
    const uint32_t steps = 16u;
    for (uint32_t i = 1u; i <= steps; i++) {
        double t = (double)i / (double)steps;
        double u = 1.0 - t;
        double x = u * u * u * x0 + 3.0 * u * u * t * x1 + 3.0 * u * t * t * x2 + t * t * t * x3;
        double y = u * u * u * y0 + 3.0 * u * u * t * y1 + 3.0 * u * t * t * y2 + t * t * t * y3;
        sb_win_mark_push(p, x, y);
    }
}

static inline void switchblade_mark(uint8_t *dst_rgba, uint32_t w, uint32_t h) {
    if (!dst_rgba || w == 0u || h == 0u) return;
    const double s = (double)(w < h ? w : h) / 24.0;
    SbWinMarkPath mp;
    mp.nsub = 0u;
    mp.npts = 0u;
    mp.cx = 0.0;
    mp.cy = 0.0;
    mp.tx = (double)w * 0.5 + 0.16 * s;
    mp.ty = (double)h * 0.5 - 0.16 * s;
    mp.sc = s;
#define SB_MOVE(x, y) sb_win_mark_move(&mp, (x), (y))
#define SB_LINE(x, y) sb_win_mark_push(&mp, (x), (y))
#define SB_CURVE(x1, y1, x2, y2, x3, y3) sb_win_mark_curve(&mp, (x1), (y1), (x2), (y2), (x3), (y3))
#define SB_CLOSE() ((void)0)
#else
static inline void switchblade_mark(cairo_t *ctx) {
    cairo_save(ctx);
    cairo_translate(ctx, 12.16, 11.84);
    cairo_rotate(ctx, -0.7853981633974483);
    cairo_set_fill_rule(ctx, CAIRO_FILL_RULE_EVEN_ODD);
#define SB_MOVE(...) cairo_move_to(ctx, __VA_ARGS__)
#define SB_LINE(...) cairo_line_to(ctx, __VA_ARGS__)
#define SB_CURVE(...) cairo_curve_to(ctx, __VA_ARGS__)
#define SB_CLOSE() cairo_close_path(ctx)
#endif
    SB_MOVE(-12.5, -1.78);
    SB_LINE(-11.82, -2.46);
    SB_LINE(-3.78, -2.46);
    SB_LINE(-3.11, -3.07);
    SB_LINE(-0.52, -3.07);
    SB_LINE(0.1, -2.46);
    SB_LINE(0.1, 1.78);
    SB_LINE(-0.58, 2.46);
    SB_LINE(-11.82, 2.46);
    SB_LINE(-12.5, 1.78);
    SB_CLOSE();
    SB_MOVE(1.42, -1.99);
    SB_LINE(3.58, -1.99);
    SB_CURVE(3.926667, -0.916667, 4.6, -0.38, 5.6, -0.38);
    SB_CURVE(6.6, -0.38, 7.273333, -0.916667, 7.62, -1.99);
    SB_LINE(8, -1.99);
    SB_CURVE(10.35, -1.99, 12.35, -1.05, 14.1, 0);
    SB_CURVE(12.35, 1.05, 10.35, 1.99, 7.8, 1.99);
    SB_LINE(1.42, 1.99);
    SB_CLOSE();
#undef SB_MOVE
#undef SB_LINE
#undef SB_CURVE
#undef SB_CLOSE
#ifdef __APPLE__
    CGContextEOFillPath(ctx);
    CGContextRestoreGState(ctx);
#elif defined(_WIN32)
    for (uint32_t y = 0u; y < h; y++) {
        for (uint32_t x = 0u; x < w; x++) {
            uint32_t hits = 0u;
            for (uint32_t sy = 0u; sy < 4u; sy++) {
                double py = (double)y + ((double)sy + 0.5) * 0.25;
                for (uint32_t sx = 0u; sx < 4u; sx++) {
                    double px = (double)x + ((double)sx + 0.5) * 0.25;
                    bool inside = false;
                    for (uint32_t si = 0u; si < mp.nsub; si++) {
                        const double *pt = mp.pts + (size_t)mp.sub_off[si] * 2u;
                        uint32_t n = mp.sub_len[si];
                        for (uint32_t i = 0u, j = n ? n - 1u : 0u; i < n; j = i++) {
                            double xi = pt[i * 2u], yi = pt[i * 2u + 1u];
                            double xj = pt[j * 2u], yj = pt[j * 2u + 1u];
                            if (((yi > py) != (yj > py)) &&
                                (px < (xj - xi) * (py - yi) / (yj - yi) + xi)) {
                                inside = !inside;
                            }
                        }
                    }
                    if (inside) hits++;
                }
            }
            if (hits > 0u) {
                double a = (double)hits / 16.0;
                uint8_t *d = dst_rgba + ((size_t)y * w + x) * 4u;
                double da = (double)d[3] / 255.0;
                double oa = a + da * (1.0 - a);
                if (oa > 0.0) {
                    double r = (255.0 * a + (double)d[0] * da * (1.0 - a)) / oa;
                    double g = (255.0 * a + (double)d[1] * da * (1.0 - a)) / oa;
                    double b = (255.0 * a + (double)d[2] * da * (1.0 - a)) / oa;
                    d[0] = (uint8_t)(r > 255.0 ? 255.0 : floor(r + 0.5));
                    d[1] = (uint8_t)(g > 255.0 ? 255.0 : floor(g + 0.5));
                    d[2] = (uint8_t)(b > 255.0 ? 255.0 : floor(b + 0.5));
                    d[3] = (uint8_t)(oa >= 1.0 ? 255.0 : floor(oa * 255.0 + 0.5));
                }
            }
        }
    }
#else
    cairo_fill(ctx);
    cairo_restore(ctx);
#endif
}
