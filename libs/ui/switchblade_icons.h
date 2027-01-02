#pragma once
// Generated from assets/icons/*.svg by scripts/gen-icons.py — do not hand-edit.
// All glyphs share a 16x16 optical viewBox with 1.25 stroke, round caps/joins, and
// sub-0.06 opacity-weighted optical centering (audited with Jaksenc/icon-design).
#include <stdbool.h>
#include <string.h>
#ifdef __APPLE__
#define SB_CTX CGContextRef
#define SB_BEGIN(c) CGContextBeginPath(c)
#define SB_MOVE(c, x, y) CGContextMoveToPoint(c, (x), (y))
#define SB_LINE(c, x, y) CGContextAddLineToPoint(c, (x), (y))
#define SB_CURVE(c, x1, y1, x2, y2, x3, y3) CGContextAddCurveToPoint(c, (x1), (y1), (x2), (y2), (x3), (y3))
#define SB_CLOSE(c) CGContextClosePath(c)
#define SB_STROKE(c) CGContextStrokePath(c)
#define SB_CIRCLE_STROKE(c, cx, cy, r) do { CGContextBeginPath(c); CGContextAddEllipseInRect(c, CGRectMake((cx)-(r), (cy)-(r), (r)*2.0, (r)*2.0)); CGContextStrokePath(c); } while (0)
#define SB_CIRCLE_FILL(c, cx, cy, r) do { CGContextBeginPath(c); CGContextAddEllipseInRect(c, CGRectMake((cx)-(r), (cy)-(r), (r)*2.0, (r)*2.0)); CGContextFillPath(c); } while (0)
#elif defined(_WIN32)
#include <math.h>
#include <stdint.h>

typedef struct {
    uint8_t *dst;
    uint32_t w, h;
    double ox, oy, sc, half_lw;
    double cx, cy, sx, sy;
    bool has_cur;
} SbWinIconCtx;

static inline void sb_win_icon_put(SbWinIconCtx *c, uint32_t x, uint32_t y, double cov) {
    if (cov <= 0.0) return;
    if (cov > 1.0) cov = 1.0;
    uint8_t a = (uint8_t)floor(cov * 255.0 + 0.5);
    uint8_t *p = c->dst + ((size_t)y * c->w + x) * 4u;
    p[0] = 255u;
    p[1] = 255u;
    p[2] = 255u;
    if (a > p[3]) p[3] = a;
}

static inline void sb_win_icon_seg(SbWinIconCtx *c, double ax, double ay, double bx, double by) {
    double x0 = c->ox + ax * c->sc, y0 = c->oy + ay * c->sc;
    double x1 = c->ox + bx * c->sc, y1 = c->oy + by * c->sc;
    double pad = c->half_lw + 1.0;
    int32_t ix0 = (int32_t)floor((x0 < x1 ? x0 : x1) - pad);
    int32_t iy0 = (int32_t)floor((y0 < y1 ? y0 : y1) - pad);
    int32_t ix1 = (int32_t)ceil((x0 > x1 ? x0 : x1) + pad);
    int32_t iy1 = (int32_t)ceil((y0 > y1 ? y0 : y1) + pad);
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > (int32_t)c->w) ix1 = (int32_t)c->w;
    if (iy1 > (int32_t)c->h) iy1 = (int32_t)c->h;
    double vx = x1 - x0, vy = y1 - y0;
    double vv = vx * vx + vy * vy;
    for (int32_t y = iy0; y < iy1; y++) {
        double py = (double)y + 0.5;
        for (int32_t x = ix0; x < ix1; x++) {
            double px = (double)x + 0.5;
            double t = vv > 1e-9 ? ((px - x0) * vx + (py - y0) * vy) / vv : 0.0;
            if (t < 0.0) t = 0.0;
            else if (t > 1.0) t = 1.0;
            double dx = px - (x0 + vx * t), dy = py - (y0 + vy * t);
            double d = sqrt(dx * dx + dy * dy);
            sb_win_icon_put(c, (uint32_t)x, (uint32_t)y, c->half_lw + 0.5 - d);
        }
    }
}

static inline void sb_win_icon_move(SbWinIconCtx *c, double x, double y) {
    c->cx = c->sx = x;
    c->cy = c->sy = y;
    c->has_cur = true;
}

static inline void sb_win_icon_line(SbWinIconCtx *c, double x, double y) {
    if (c->has_cur) sb_win_icon_seg(c, c->cx, c->cy, x, y);
    c->cx = x;
    c->cy = y;
    c->has_cur = true;
}

static inline void sb_win_icon_curve(SbWinIconCtx *c, double x1, double y1,
                                     double x2, double y2, double x3, double y3) {
    double x0 = c->cx, y0 = c->cy;
    const uint32_t steps = 16u;
    double px = x0, py = y0;
    for (uint32_t i = 1u; i <= steps; i++) {
        double t = (double)i / (double)steps;
        double u = 1.0 - t;
        double nx = u * u * u * x0 + 3.0 * u * u * t * x1 + 3.0 * u * t * t * x2 + t * t * t * x3;
        double ny = u * u * u * y0 + 3.0 * u * u * t * y1 + 3.0 * u * t * t * y2 + t * t * t * y3;
        sb_win_icon_seg(c, px, py, nx, ny);
        px = nx;
        py = ny;
    }
    c->cx = x3;
    c->cy = y3;
    c->has_cur = true;
}

static inline void sb_win_icon_close(SbWinIconCtx *c) {
    if (c->has_cur) {
        sb_win_icon_seg(c, c->cx, c->cy, c->sx, c->sy);
        c->cx = c->sx;
        c->cy = c->sy;
    }
}

static inline void sb_win_icon_circle(SbWinIconCtx *c, double cx, double cy, double r, bool fill) {
    double px0 = c->ox + cx * c->sc, py0 = c->oy + cy * c->sc, pr = r * c->sc;
    double pad = pr + (fill ? 1.0 : c->half_lw + 1.0);
    int32_t ix0 = (int32_t)floor(px0 - pad), iy0 = (int32_t)floor(py0 - pad);
    int32_t ix1 = (int32_t)ceil(px0 + pad), iy1 = (int32_t)ceil(py0 + pad);
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > (int32_t)c->w) ix1 = (int32_t)c->w;
    if (iy1 > (int32_t)c->h) iy1 = (int32_t)c->h;
    for (int32_t y = iy0; y < iy1; y++) {
        double dy = (double)y + 0.5 - py0;
        for (int32_t x = ix0; x < ix1; x++) {
            double dx = (double)x + 0.5 - px0;
            double d = sqrt(dx * dx + dy * dy);
            double cov = fill ? (pr + 0.5 - d) : (c->half_lw + 0.5 - fabs(d - pr));
            sb_win_icon_put(c, (uint32_t)x, (uint32_t)y, cov);
        }
    }
}

#define SB_CTX SbWinIconCtx *
#define SB_BEGIN(c) do { (c)->has_cur = false; } while (0)
#define SB_MOVE(c, x, y) sb_win_icon_move((c), (x), (y))
#define SB_LINE(c, x, y) sb_win_icon_line((c), (x), (y))
#define SB_CURVE(c, x1, y1, x2, y2, x3, y3) sb_win_icon_curve((c), (x1), (y1), (x2), (y2), (x3), (y3))
#define SB_CLOSE(c) sb_win_icon_close((c))
#define SB_STROKE(c) do { (c)->has_cur = false; } while (0)
#define SB_CIRCLE_STROKE(c, cx, cy, r) sb_win_icon_circle((c), (cx), (cy), (r), false)
#define SB_CIRCLE_FILL(c, cx, cy, r) sb_win_icon_circle((c), (cx), (cy), (r), true)
#else
#define SB_CTX cairo_t *
#define SB_BEGIN(c) cairo_new_path(c)
#define SB_MOVE(c, x, y) cairo_move_to(c, (x), (y))
#define SB_LINE(c, x, y) cairo_line_to(c, (x), (y))
#define SB_CURVE(c, x1, y1, x2, y2, x3, y3) cairo_curve_to(c, (x1), (y1), (x2), (y2), (x3), (y3))
#define SB_CLOSE(c) cairo_close_path(c)
#define SB_STROKE(c) cairo_stroke(c)
#define SB_CIRCLE_STROKE(c, cx, cy, r) do { cairo_new_path(c); cairo_arc(c, (cx), (cy), (r), 0.0, 6.283185307179586); cairo_stroke(c); } while (0)
#define SB_CIRCLE_FILL(c, cx, cy, r) do { cairo_new_path(c); cairo_arc(c, (cx), (cy), (r), 0.0, 6.283185307179586); cairo_fill(c); } while (0)
#endif

static inline void sb_icon_audio(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 3.2500, 6.0000);
    SB_LINE(ctx, 4.7500, 6.0000);
    SB_LINE(ctx, 7.5000, 3.2500);
    SB_LINE(ctx, 7.5000, 12.7500);
    SB_LINE(ctx, 4.7500, 10.0000);
    SB_LINE(ctx, 3.2500, 10.0000);
    SB_CURVE(ctx, 2.5596, 10.0000, 2.0000, 9.4404, 2.0000, 8.7500);
    SB_LINE(ctx, 2.0000, 7.2500);
    SB_CURVE(ctx, 2.0000, 6.5596, 2.5596, 6.0000, 3.2500, 6.0000);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 10.1950, 6.0550);
    SB_CURVE(ctx, 10.7110, 6.5708, 11.0009, 7.2704, 11.0009, 8.0000);
    SB_CURVE(ctx, 11.0009, 8.7296, 10.7110, 9.4292, 10.1950, 9.9450);
    SB_MOVE(ctx, 12.1390, 4.1110);
    SB_CURVE(ctx, 14.2868, 6.2589, 14.2868, 9.7411, 12.1390, 11.8890);
    SB_STROKE(ctx);
}

static inline void sb_icon_calculator(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 2.8750, 3.8750);
    SB_LINE(ctx, 6.8750, 3.8750);
    SB_MOVE(ctx, 4.8750, 1.8750);
    SB_LINE(ctx, 4.8750, 5.8750);
    SB_MOVE(ctx, 9.8750, 3.8750);
    SB_LINE(ctx, 13.8750, 3.8750);
    SB_MOVE(ctx, 3.3750, 9.3750);
    SB_LINE(ctx, 6.3750, 12.3750);
    SB_MOVE(ctx, 6.3750, 9.3750);
    SB_LINE(ctx, 3.3750, 12.3750);
    SB_MOVE(ctx, 9.8750, 9.7500);
    SB_LINE(ctx, 13.8750, 9.7500);
    SB_MOVE(ctx, 9.8750, 12.0000);
    SB_LINE(ctx, 13.8750, 12.0000);
    SB_STROKE(ctx);
}

static inline void sb_icon_camera(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 3.7500, 3.5000);
    SB_LINE(ctx, 5.0000, 3.5000);
    SB_LINE(ctx, 6.5000, 2.0000);
    SB_LINE(ctx, 9.5000, 2.0000);
    SB_LINE(ctx, 11.0000, 3.5000);
    SB_LINE(ctx, 12.2500, 3.5000);
    SB_CURVE(ctx, 13.3546, 3.5000, 14.2500, 4.3954, 14.2500, 5.5000);
    SB_LINE(ctx, 14.2500, 11.0000);
    SB_CURVE(ctx, 14.2500, 12.1046, 13.3546, 13.0000, 12.2500, 13.0000);
    SB_LINE(ctx, 3.7500, 13.0000);
    SB_CURVE(ctx, 2.6454, 13.0000, 1.7500, 12.1046, 1.7500, 11.0000);
    SB_LINE(ctx, 1.7500, 5.5000);
    SB_CURVE(ctx, 1.7500, 4.3954, 2.6454, 3.5000, 3.7500, 3.5000);
    SB_CLOSE(ctx);
    SB_STROKE(ctx);
    SB_CIRCLE_STROKE(ctx, 8.0000, 8.2500, 2.2500);
}

static inline void sb_icon_chat(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 4.8500, 3.1630);
    SB_LINE(ctx, 11.0250, 3.1630);
    SB_CURVE(ctx, 12.5990, 3.1630, 13.8750, 4.4390, 13.8750, 6.0130);
    SB_LINE(ctx, 13.8750, 9.3380);
    SB_CURVE(ctx, 13.8750, 10.0939, 13.5747, 10.8188, 13.0403, 11.3533);
    SB_CURVE(ctx, 12.5058, 11.8877, 11.7809, 12.1880, 11.0250, 12.1880);
    SB_LINE(ctx, 11.0250, 14.5630);
    SB_LINE(ctx, 8.6500, 12.1880);
    SB_LINE(ctx, 4.8500, 12.1880);
    SB_CURVE(ctx, 4.0941, 12.1880, 3.3692, 11.8877, 2.8347, 11.3533);
    SB_CURVE(ctx, 2.3003, 10.8188, 2.0000, 10.0939, 2.0000, 9.3380);
    SB_LINE(ctx, 2.0000, 6.0130);
    SB_CURVE(ctx, 2.0000, 4.4390, 3.2760, 3.1630, 4.8500, 3.1630);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 4.8500, 6.4880);
    SB_LINE(ctx, 11.0250, 6.4880);
    SB_MOVE(ctx, 4.8500, 8.8630);
    SB_LINE(ctx, 8.6500, 8.8630);
    SB_STROKE(ctx);
}

static inline void sb_icon_clipboard(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 5.5000, 2.8750);
    SB_LINE(ctx, 5.0000, 2.8750);
    SB_CURVE(ctx, 3.8954, 2.8750, 3.0000, 3.7704, 3.0000, 4.8750);
    SB_LINE(ctx, 3.0000, 12.3750);
    SB_CURVE(ctx, 3.0000, 13.4796, 3.8954, 14.3750, 5.0000, 14.3750);
    SB_LINE(ctx, 11.0000, 14.3750);
    SB_CURVE(ctx, 12.1046, 14.3750, 13.0000, 13.4796, 13.0000, 12.3750);
    SB_LINE(ctx, 13.0000, 4.8750);
    SB_CURVE(ctx, 13.0000, 3.7704, 12.1046, 2.8750, 11.0000, 2.8750);
    SB_LINE(ctx, 10.5000, 2.8750);
    SB_MOVE(ctx, 6.5000, 1.6250);
    SB_LINE(ctx, 9.5000, 1.6250);
    SB_CURVE(ctx, 10.0523, 1.6250, 10.5000, 2.0727, 10.5000, 2.6250);
    SB_LINE(ctx, 10.5000, 3.1250);
    SB_CURVE(ctx, 10.5000, 3.6773, 10.0523, 4.1250, 9.5000, 4.1250);
    SB_LINE(ctx, 6.5000, 4.1250);
    SB_CURVE(ctx, 5.9477, 4.1250, 5.5000, 3.6773, 5.5000, 3.1250);
    SB_LINE(ctx, 5.5000, 2.6250);
    SB_CURVE(ctx, 5.5000, 2.0727, 5.9477, 1.6250, 6.5000, 1.6250);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 6.0000, 7.8750);
    SB_LINE(ctx, 10.0000, 7.8750);
    SB_MOVE(ctx, 6.0000, 10.6250);
    SB_LINE(ctx, 8.5000, 10.6250);
    SB_STROKE(ctx);
}

static inline void sb_icon_color_picker(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 7.7800, 6.5660);
    SB_LINE(ctx, 3.6430, 10.7020);
    SB_LINE(ctx, 3.6430, 12.3570);
    SB_LINE(ctx, 5.2980, 12.3570);
    SB_LINE(ctx, 9.4340, 8.2200);
    SB_MOVE(ctx, 6.4010, 5.1870);
    SB_LINE(ctx, 10.8130, 9.5990);
    SB_MOVE(ctx, 7.2280, 6.0140);
    SB_LINE(ctx, 9.5260, 3.7160);
    SB_CURVE(ctx, 10.2876, 2.9544, 11.5224, 2.9544, 12.2840, 3.7160);
    SB_CURVE(ctx, 13.0456, 4.4776, 13.0456, 5.7124, 12.2840, 6.4740);
    SB_LINE(ctx, 9.9860, 8.7720);
    SB_MOVE(ctx, 2.7240, 13.2760);
    SB_LINE(ctx, 3.6430, 12.3570);
    SB_STROKE(ctx);
}

static inline void sb_icon_dark_mode(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 7.4380, 2.3000);
    SB_LINE(ctx, 7.4380, 13.7000);
    SB_MOVE(ctx, 7.4380, 5.6250);
    SB_LINE(ctx, 12.6190, 5.6250);
    SB_MOVE(ctx, 7.4380, 8.0000);
    SB_LINE(ctx, 13.1380, 8.0000);
    SB_MOVE(ctx, 7.4380, 10.3750);
    SB_LINE(ctx, 12.6190, 10.3750);
    SB_STROKE(ctx);
    SB_CIRCLE_STROKE(ctx, 7.4380, 8.0000, 5.7000);
}

static inline void sb_icon_dictionary(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 1.9550, 3.7250);
    SB_LINE(ctx, 5.4430, 3.7250);
    SB_CURVE(ctx, 6.8554, 3.7256, 8.0000, 4.8706, 8.0000, 6.2830);
    SB_LINE(ctx, 8.0000, 13.7230);
    SB_CURVE(ctx, 8.0000, 13.2297, 7.8040, 12.7566, 7.4552, 12.4078);
    SB_CURVE(ctx, 7.1064, 12.0590, 6.6333, 11.8630, 6.1400, 11.8630);
    SB_LINE(ctx, 1.9550, 11.8630);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 14.0450, 3.7250);
    SB_LINE(ctx, 10.5580, 3.7250);
    SB_CURVE(ctx, 9.1453, 3.7250, 8.0000, 4.8703, 8.0000, 6.2830);
    SB_LINE(ctx, 8.0000, 13.7230);
    SB_CURVE(ctx, 8.0000, 13.2297, 8.1960, 12.7566, 8.5448, 12.4078);
    SB_CURVE(ctx, 8.8936, 12.0590, 9.3667, 11.8630, 9.8600, 11.8630);
    SB_LINE(ctx, 14.0450, 11.8630);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 4.0470, 6.5150);
    SB_LINE(ctx, 5.6750, 6.5150);
    SB_MOVE(ctx, 4.0470, 8.8400);
    SB_LINE(ctx, 5.6750, 8.8400);
    SB_MOVE(ctx, 10.3250, 6.5150);
    SB_LINE(ctx, 11.9530, 6.5150);
    SB_MOVE(ctx, 10.3250, 8.8400);
    SB_LINE(ctx, 11.9530, 8.8400);
    SB_STROKE(ctx);
}

static inline void sb_icon_dock_bar(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 3.8150, 3.1000);
    SB_LINE(ctx, 12.1850, 3.1000);
    SB_CURVE(ctx, 13.2122, 3.1000, 14.0450, 3.9328, 14.0450, 4.9600);
    SB_LINE(ctx, 14.0450, 10.5400);
    SB_CURVE(ctx, 14.0450, 11.0333, 13.8490, 11.5064, 13.5002, 11.8552);
    SB_CURVE(ctx, 13.1514, 12.2040, 12.6783, 12.4000, 12.1850, 12.4000);
    SB_LINE(ctx, 3.8150, 12.4000);
    SB_CURVE(ctx, 3.3217, 12.4000, 2.8486, 12.2040, 2.4998, 11.8552);
    SB_CURVE(ctx, 2.1510, 11.5064, 1.9550, 11.0333, 1.9550, 10.5400);
    SB_LINE(ctx, 1.9550, 4.9600);
    SB_CURVE(ctx, 1.9550, 3.9328, 2.7878, 3.1000, 3.8150, 3.1000);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 5.6750, 9.8430);
    SB_LINE(ctx, 10.3250, 9.8430);
    SB_STROKE(ctx);
}

static inline void sb_icon_download(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 8.0000, 1.2370);
    SB_LINE(ctx, 8.0000, 7.7620);
    SB_MOVE(ctx, 4.4000, 4.1630);
    SB_LINE(ctx, 8.0000, 7.7620);
    SB_LINE(ctx, 11.6000, 4.1630);
    SB_MOVE(ctx, 2.6000, 10.0130);
    SB_LINE(ctx, 2.6000, 10.4630);
    SB_CURVE(ctx, 2.6000, 10.8210, 2.7422, 11.1644, 2.9954, 11.4176);
    SB_CURVE(ctx, 3.2486, 11.6708, 3.5920, 11.8130, 3.9500, 11.8130);
    SB_LINE(ctx, 12.0500, 11.8130);
    SB_CURVE(ctx, 12.4080, 11.8130, 12.7514, 11.6708, 13.0046, 11.4176);
    SB_CURVE(ctx, 13.2578, 11.1644, 13.4000, 10.8210, 13.4000, 10.4630);
    SB_LINE(ctx, 13.4000, 10.0130);
    SB_STROKE(ctx);
}

static inline void sb_icon_emoji(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 5.2500, 9.2500);
    SB_CURVE(ctx, 5.8451, 10.1948, 6.8834, 10.7679, 8.0000, 10.7679);
    SB_CURVE(ctx, 9.1166, 10.7679, 10.1549, 10.1948, 10.7500, 9.2500);
    SB_STROKE(ctx);
    SB_CIRCLE_STROKE(ctx, 8.0000, 7.7500, 6.1250);
    SB_CIRCLE_FILL(ctx, 5.7500, 6.2500, 0.8750);
    SB_CIRCLE_FILL(ctx, 10.2500, 6.2500, 0.8750);
}

static inline void sb_icon_files(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 6.8320, 12.3750);
    SB_LINE(ctx, 3.5000, 12.3750);
    SB_CURVE(ctx, 2.6716, 12.3750, 2.0000, 11.7034, 2.0000, 10.8750);
    SB_LINE(ctx, 2.0000, 3.8750);
    SB_CURVE(ctx, 2.0000, 3.0466, 2.6716, 2.3750, 3.5000, 2.3750);
    SB_LINE(ctx, 6.0000, 2.3750);
    SB_LINE(ctx, 7.5000, 3.8750);
    SB_LINE(ctx, 12.5000, 3.8750);
    SB_CURVE(ctx, 13.3284, 3.8750, 14.0000, 4.5466, 14.0000, 5.3750);
    SB_LINE(ctx, 14.0000, 6.3800);
    SB_MOVE(ctx, 12.8410, 11.9660);
    SB_LINE(ctx, 14.5000, 13.6250);
    SB_STROKE(ctx);
    SB_CIRCLE_STROKE(ctx, 11.2500, 10.3750, 2.2500);
}

static inline void sb_icon_keyboard(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 3.6300, 3.3370);
    SB_LINE(ctx, 12.3700, 3.3370);
    SB_CURVE(ctx, 12.8582, 3.3370, 13.3263, 3.5310, 13.6714, 3.8763);
    SB_CURVE(ctx, 14.0165, 4.2216, 14.2103, 4.6898, 14.2100, 5.1780);
    SB_LINE(ctx, 14.2100, 10.6980);
    SB_CURVE(ctx, 14.2100, 11.1860, 14.0161, 11.6540, 13.6711, 11.9991);
    SB_CURVE(ctx, 13.3260, 12.3441, 12.8580, 12.5380, 12.3700, 12.5380);
    SB_LINE(ctx, 3.6300, 12.5380);
    SB_CURVE(ctx, 2.6138, 12.5380, 1.7900, 11.7142, 1.7900, 10.6980);
    SB_LINE(ctx, 1.7900, 5.1780);
    SB_CURVE(ctx, 1.7897, 4.6898, 1.9835, 4.2216, 2.3286, 3.8763);
    SB_CURVE(ctx, 2.6737, 3.5310, 3.1418, 3.3370, 3.6300, 3.3370);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 5.7000, 10.2380);
    SB_LINE(ctx, 10.3000, 10.2380);
    SB_STROKE(ctx);
    SB_CIRCLE_FILL(ctx, 4.5500, 5.8680, 0.7360);
    SB_CIRCLE_FILL(ctx, 6.8500, 5.8680, 0.7360);
    SB_CIRCLE_FILL(ctx, 9.1500, 5.8680, 0.7360);
    SB_CIRCLE_FILL(ctx, 11.4500, 5.8680, 0.7360);
    SB_CIRCLE_FILL(ctx, 5.7000, 8.0530, 0.7360);
    SB_CIRCLE_FILL(ctx, 8.0000, 8.0530, 0.7360);
    SB_CIRCLE_FILL(ctx, 10.3000, 8.0530, 0.7360);
}

static inline void sb_icon_lock(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 5.0000, 6.1250);
    SB_LINE(ctx, 11.0000, 6.1250);
    SB_CURVE(ctx, 12.1046, 6.1250, 13.0000, 7.0204, 13.0000, 8.1250);
    SB_LINE(ctx, 13.0000, 11.3750);
    SB_CURVE(ctx, 13.0000, 12.4796, 12.1046, 13.3750, 11.0000, 13.3750);
    SB_LINE(ctx, 5.0000, 13.3750);
    SB_CURVE(ctx, 3.8954, 13.3750, 3.0000, 12.4796, 3.0000, 11.3750);
    SB_LINE(ctx, 3.0000, 8.1250);
    SB_CURVE(ctx, 3.0000, 7.0204, 3.8954, 6.1250, 5.0000, 6.1250);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 5.2500, 6.1250);
    SB_LINE(ctx, 5.2500, 4.1250);
    SB_CURVE(ctx, 5.2500, 2.6062, 6.4812, 1.3750, 8.0000, 1.3750);
    SB_CURVE(ctx, 9.5188, 1.3750, 10.7500, 2.6062, 10.7500, 4.1250);
    SB_LINE(ctx, 10.7500, 6.1250);
    SB_STROKE(ctx);
    SB_CIRCLE_FILL(ctx, 8.0000, 9.7500, 0.9000);
}

static inline void sb_icon_media_next(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 4.0000, 3.7500);
    SB_LINE(ctx, 10.2500, 8.0000);
    SB_LINE(ctx, 4.0000, 12.2500);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 12.7500, 3.7500);
    SB_LINE(ctx, 12.7500, 12.2500);
    SB_STROKE(ctx);
}

static inline void sb_icon_media_play_pause(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 2.3750, 3.7500);
    SB_LINE(ctx, 8.6250, 8.0000);
    SB_LINE(ctx, 2.3750, 12.2500);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 11.1250, 3.7500);
    SB_LINE(ctx, 11.1250, 12.2500);
    SB_MOVE(ctx, 13.8750, 3.7500);
    SB_LINE(ctx, 13.8750, 12.2500);
    SB_STROKE(ctx);
}

static inline void sb_icon_media_prev(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 12.0000, 3.7500);
    SB_LINE(ctx, 5.7500, 8.0000);
    SB_LINE(ctx, 12.0000, 12.2500);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 3.2500, 3.7500);
    SB_LINE(ctx, 3.2500, 12.2500);
    SB_STROKE(ctx);
}

static inline void sb_icon_mute(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 3.8750, 6.0000);
    SB_LINE(ctx, 5.3750, 6.0000);
    SB_LINE(ctx, 8.1250, 3.2500);
    SB_LINE(ctx, 8.1250, 12.7500);
    SB_LINE(ctx, 5.3750, 10.0000);
    SB_LINE(ctx, 3.8750, 10.0000);
    SB_CURVE(ctx, 3.1846, 10.0000, 2.6250, 9.4404, 2.6250, 8.7500);
    SB_LINE(ctx, 2.6250, 7.2500);
    SB_CURVE(ctx, 2.6250, 6.5596, 3.1846, 6.0000, 3.8750, 6.0000);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 10.6250, 6.2500);
    SB_LINE(ctx, 14.1250, 9.7500);
    SB_MOVE(ctx, 14.1250, 6.2500);
    SB_LINE(ctx, 10.6250, 9.7500);
    SB_STROKE(ctx);
}

static inline void sb_icon_opencode(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 4.7500, 3.0000);
    SB_LINE(ctx, 11.7500, 3.0000);
    SB_CURVE(ctx, 13.1307, 3.0000, 14.2500, 4.1193, 14.2500, 5.5000);
    SB_LINE(ctx, 14.2500, 9.5000);
    SB_CURVE(ctx, 14.2500, 10.8807, 13.1307, 12.0000, 11.7500, 12.0000);
    SB_LINE(ctx, 7.7500, 12.0000);
    SB_LINE(ctx, 5.2500, 14.5000);
    SB_LINE(ctx, 5.2500, 12.0000);
    SB_LINE(ctx, 4.7500, 12.0000);
    SB_CURVE(ctx, 3.3693, 12.0000, 2.2500, 10.8807, 2.2500, 9.5000);
    SB_LINE(ctx, 2.2500, 5.5000);
    SB_CURVE(ctx, 2.2500, 4.1193, 3.3693, 3.0000, 4.7500, 3.0000);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 5.5000, 5.5000);
    SB_LINE(ctx, 7.5000, 7.5000);
    SB_LINE(ctx, 5.5000, 9.5000);
    SB_MOVE(ctx, 9.0000, 9.5000);
    SB_LINE(ctx, 11.0000, 9.5000);
    SB_STROKE(ctx);
}

static inline void sb_icon_paste_deck(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 4.1600, 6.2380);
    SB_LINE(ctx, 11.8400, 6.2380);
    SB_CURVE(ctx, 12.9004, 6.2380, 13.7600, 7.0976, 13.7600, 8.1580);
    SB_LINE(ctx, 13.7600, 11.5180);
    SB_CURVE(ctx, 13.7600, 12.5784, 12.9004, 13.4380, 11.8400, 13.4380);
    SB_LINE(ctx, 4.1600, 13.4380);
    SB_CURVE(ctx, 3.0996, 13.4380, 2.2400, 12.5784, 2.2400, 11.5180);
    SB_LINE(ctx, 2.2400, 8.1580);
    SB_CURVE(ctx, 2.2400, 7.0976, 3.0996, 6.2380, 4.1600, 6.2380);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 3.9200, 3.8380);
    SB_LINE(ctx, 12.0800, 3.8380);
    SB_MOVE(ctx, 5.6000, 1.4380);
    SB_LINE(ctx, 10.4000, 1.4380);
    SB_MOVE(ctx, 5.3600, 9.8380);
    SB_LINE(ctx, 10.6400, 9.8380);
    SB_STROKE(ctx);
}

static inline void sb_icon_processes(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 5.6250, 4.2000);
    SB_LINE(ctx, 10.3750, 4.2000);
    SB_CURVE(ctx, 10.7529, 4.2000, 11.1154, 4.3501, 11.3826, 4.6174);
    SB_CURVE(ctx, 11.6499, 4.8846, 11.8000, 5.2471, 11.8000, 5.6250);
    SB_LINE(ctx, 11.8000, 10.3750);
    SB_CURVE(ctx, 11.8000, 10.7529, 11.6499, 11.1154, 11.3826, 11.3826);
    SB_CURVE(ctx, 11.1154, 11.6499, 10.7529, 11.8000, 10.3750, 11.8000);
    SB_LINE(ctx, 5.6250, 11.8000);
    SB_CURVE(ctx, 5.2471, 11.8000, 4.8846, 11.6499, 4.6174, 11.3826);
    SB_CURVE(ctx, 4.3501, 11.1154, 4.2000, 10.7529, 4.2000, 10.3750);
    SB_LINE(ctx, 4.2000, 5.6250);
    SB_CURVE(ctx, 4.2000, 4.8380, 4.8380, 4.2000, 5.6250, 4.2000);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 7.2880, 6.5750);
    SB_LINE(ctx, 8.7130, 6.5750);
    SB_CURVE(ctx, 8.9020, 6.5750, 9.0833, 6.6502, 9.2168, 6.7839);
    SB_CURVE(ctx, 9.3504, 6.9176, 9.4253, 7.0990, 9.4250, 7.2880);
    SB_LINE(ctx, 9.4250, 8.7130);
    SB_CURVE(ctx, 9.4250, 8.9018, 9.3500, 9.0829, 9.2165, 9.2165);
    SB_CURVE(ctx, 9.0829, 9.3500, 8.9018, 9.4250, 8.7130, 9.4250);
    SB_LINE(ctx, 7.2880, 9.4250);
    SB_CURVE(ctx, 7.0990, 9.4253, 6.9176, 9.3504, 6.7839, 9.2168);
    SB_CURVE(ctx, 6.6502, 9.0833, 6.5750, 8.9020, 6.5750, 8.7130);
    SB_LINE(ctx, 6.5750, 7.2880);
    SB_CURVE(ctx, 6.5747, 7.0988, 6.6498, 6.9173, 6.7835, 6.7835);
    SB_CURVE(ctx, 6.9173, 6.6498, 7.0988, 6.5747, 7.2880, 6.5750);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 6.5750, 2.0630);
    SB_LINE(ctx, 6.5750, 4.2000);
    SB_MOVE(ctx, 6.5750, 11.8000);
    SB_LINE(ctx, 6.5750, 13.9380);
    SB_MOVE(ctx, 2.0630, 6.5750);
    SB_LINE(ctx, 4.2000, 6.5750);
    SB_MOVE(ctx, 11.8000, 6.5750);
    SB_LINE(ctx, 13.9380, 6.5750);
    SB_MOVE(ctx, 9.4250, 2.0630);
    SB_LINE(ctx, 9.4250, 4.2000);
    SB_MOVE(ctx, 9.4250, 11.8000);
    SB_LINE(ctx, 9.4250, 13.9380);
    SB_MOVE(ctx, 2.0630, 9.4250);
    SB_LINE(ctx, 4.2000, 9.4250);
    SB_MOVE(ctx, 11.8000, 9.4250);
    SB_LINE(ctx, 13.9380, 9.4250);
    SB_STROKE(ctx);
}

static inline void sb_icon_quicklinks(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 6.8420, 8.5680);
    SB_CURVE(ctx, 7.3646, 9.2615, 8.1622, 9.6946, 9.0285, 9.7552);
    SB_CURVE(ctx, 9.8948, 9.8158, 10.7449, 9.4980, 11.3590, 8.8840);
    SB_LINE(ctx, 13.3030, 6.9390);
    SB_CURVE(ctx, 14.4399, 5.7619, 14.4237, 3.8907, 13.2665, 2.7335);
    SB_CURVE(ctx, 12.1093, 1.5763, 10.2381, 1.5601, 9.0610, 2.6970);
    SB_LINE(ctx, 8.0000, 3.7570);
    SB_MOVE(ctx, 9.1580, 7.4320);
    SB_CURVE(ctx, 8.6354, 6.7385, 7.8378, 6.3054, 6.9715, 6.2448);
    SB_CURVE(ctx, 6.1052, 6.1842, 5.2551, 6.5020, 4.6410, 7.1160);
    SB_LINE(ctx, 2.6970, 9.0610);
    SB_CURVE(ctx, 1.5601, 10.2381, 1.5763, 12.1093, 2.7335, 13.2665);
    SB_CURVE(ctx, 3.8907, 14.4237, 5.7619, 14.4399, 6.9390, 13.3030);
    SB_LINE(ctx, 8.0000, 12.2430);
    SB_STROKE(ctx);
}

static inline void sb_icon_quit(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 10.8940, 4.3610);
    SB_CURVE(ctx, 12.4745, 5.5961, 13.0970, 7.6982, 12.4439, 9.5947);
    SB_CURVE(ctx, 11.7907, 11.4913, 10.0059, 12.7643, 8.0000, 12.7643);
    SB_CURVE(ctx, 5.9941, 12.7643, 4.2093, 11.4913, 3.5561, 9.5947);
    SB_CURVE(ctx, 2.9030, 7.6982, 3.5255, 5.5961, 5.1060, 4.3610);
    SB_MOVE(ctx, 8.0000, 1.4850);
    SB_LINE(ctx, 8.0000, 6.8900);
    SB_STROKE(ctx);
}

static inline void sb_icon_refresh(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 13.1330, 10.8440);
    SB_CURVE(ctx, 12.1647, 12.9207, 9.9615, 14.1295, 7.6897, 13.8305);
    SB_CURVE(ctx, 5.4180, 13.5315, 3.6026, 11.7938, 3.2046, 9.5373);
    SB_CURVE(ctx, 2.8066, 7.2807, 3.9181, 5.0268, 5.9505, 3.9687);
    SB_CURVE(ctx, 7.9829, 2.9106, 10.4667, 3.2928, 12.0870, 4.9130);
    SB_MOVE(ctx, 12.0870, 1.9130);
    SB_LINE(ctx, 12.0870, 4.9130);
    SB_LINE(ctx, 9.0870, 4.9130);
    SB_STROKE(ctx);
}

static inline void sb_icon_schedule(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 4.5000, 3.2500);
    SB_LINE(ctx, 11.5000, 3.2500);
    SB_CURVE(ctx, 12.6046, 3.2500, 13.5000, 4.1454, 13.5000, 5.2500);
    SB_LINE(ctx, 13.5000, 12.0000);
    SB_CURVE(ctx, 13.5000, 13.1046, 12.6046, 14.0000, 11.5000, 14.0000);
    SB_LINE(ctx, 4.5000, 14.0000);
    SB_CURVE(ctx, 3.3954, 14.0000, 2.5000, 13.1046, 2.5000, 12.0000);
    SB_LINE(ctx, 2.5000, 5.2500);
    SB_CURVE(ctx, 2.5000, 4.1454, 3.3954, 3.2500, 4.5000, 3.2500);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 2.5000, 6.7500);
    SB_LINE(ctx, 13.5000, 6.7500);
    SB_MOVE(ctx, 5.5000, 1.7500);
    SB_LINE(ctx, 5.5000, 4.2500);
    SB_MOVE(ctx, 10.5000, 1.7500);
    SB_LINE(ctx, 10.5000, 4.2500);
    SB_STROKE(ctx);
    SB_CIRCLE_FILL(ctx, 5.5000, 10.3750, 0.8500);
    SB_CIRCLE_FILL(ctx, 8.0000, 10.3750, 0.8500);
    SB_CIRCLE_FILL(ctx, 10.5000, 10.3750, 0.8500);
}

static inline void sb_icon_screen_ocr(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 1.8750, 5.3130);
    SB_LINE(ctx, 1.8750, 3.8130);
    SB_CURVE(ctx, 1.8750, 2.7084, 2.7704, 1.8130, 3.8750, 1.8130);
    SB_LINE(ctx, 5.3750, 1.8130);
    SB_MOVE(ctx, 10.8750, 1.8130);
    SB_LINE(ctx, 12.3750, 1.8130);
    SB_CURVE(ctx, 13.4796, 1.8130, 14.3750, 2.7084, 14.3750, 3.8130);
    SB_LINE(ctx, 14.3750, 5.3130);
    SB_MOVE(ctx, 14.3750, 10.8130);
    SB_LINE(ctx, 14.3750, 12.3130);
    SB_CURVE(ctx, 14.3750, 13.4176, 13.4796, 14.3130, 12.3750, 14.3130);
    SB_LINE(ctx, 10.8750, 14.3130);
    SB_MOVE(ctx, 5.3750, 14.3130);
    SB_LINE(ctx, 3.8750, 14.3130);
    SB_CURVE(ctx, 2.7704, 14.3130, 1.8750, 13.4176, 1.8750, 12.3130);
    SB_LINE(ctx, 1.8750, 10.8130);
    SB_MOVE(ctx, 5.1250, 6.8130);
    SB_LINE(ctx, 11.1250, 6.8130);
    SB_MOVE(ctx, 5.1250, 9.3130);
    SB_LINE(ctx, 9.1250, 9.3130);
    SB_STROKE(ctx);
}

static inline void sb_icon_scripts(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 4.8130, 1.4380);
    SB_LINE(ctx, 9.5630, 1.4380);
    SB_LINE(ctx, 13.3130, 5.1880);
    SB_LINE(ctx, 13.3130, 11.9380);
    SB_CURVE(ctx, 13.3130, 13.0426, 12.4176, 13.9380, 11.3130, 13.9380);
    SB_LINE(ctx, 4.8130, 13.9380);
    SB_CURVE(ctx, 3.7084, 13.9380, 2.8130, 13.0426, 2.8130, 11.9380);
    SB_LINE(ctx, 2.8130, 3.4380);
    SB_CURVE(ctx, 2.8130, 2.3334, 3.7084, 1.4380, 4.8130, 1.4380);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 9.5630, 1.4380);
    SB_LINE(ctx, 9.5630, 4.1880);
    SB_CURVE(ctx, 9.5630, 4.7403, 10.0107, 5.1880, 10.5630, 5.1880);
    SB_LINE(ctx, 13.3130, 5.1880);
    SB_MOVE(ctx, 5.3130, 7.9380);
    SB_LINE(ctx, 7.0630, 9.6880);
    SB_LINE(ctx, 5.3130, 11.4380);
    SB_MOVE(ctx, 8.5630, 11.4380);
    SB_LINE(ctx, 10.8130, 11.4380);
    SB_STROKE(ctx);
}

static inline void sb_icon_secrets(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 7.5930, 8.1570);
    SB_LINE(ctx, 13.1830, 2.5670);
    SB_LINE(ctx, 14.4980, 3.8830);
    SB_MOVE(ctx, 11.5380, 4.2120);
    SB_LINE(ctx, 12.8540, 5.5270);
    SB_STROKE(ctx);
    SB_CIRCLE_STROKE(ctx, 5.6200, 10.1300, 2.7900);
}

static inline void sb_icon_settings(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 2.0000, 5.0000);
    SB_LINE(ctx, 8.5000, 5.0000);
    SB_MOVE(ctx, 12.5000, 5.0000);
    SB_LINE(ctx, 14.0000, 5.0000);
    SB_MOVE(ctx, 2.0000, 11.0000);
    SB_LINE(ctx, 3.5000, 11.0000);
    SB_MOVE(ctx, 7.5000, 11.0000);
    SB_LINE(ctx, 14.0000, 11.0000);
    SB_STROKE(ctx);
    SB_CIRCLE_STROKE(ctx, 10.5000, 5.0000, 2.0000);
    SB_CIRCLE_STROKE(ctx, 5.5000, 11.0000, 2.0000);
}

static inline void sb_icon_sleep(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 8.4450, 1.8130);
    SB_CURVE(ctx, 6.1179, 1.8098, 4.0183, 3.2095, 3.1262, 5.3589);
    SB_CURVE(ctx, 2.2342, 7.5082, 2.7256, 9.9833, 4.3711, 11.6289);
    SB_CURVE(ctx, 6.0167, 13.2744, 8.4918, 13.7658, 10.6411, 12.8738);
    SB_CURVE(ctx, 12.7905, 11.9817, 14.1902, 9.8821, 14.1870, 7.5550);
    SB_CURVE(ctx, 12.5526, 8.1324, 10.7317, 7.7197, 9.5060, 6.4940);
    SB_CURVE(ctx, 8.2803, 5.2683, 7.8676, 3.4474, 8.4450, 1.8130);
    SB_CLOSE(ctx);
    SB_STROKE(ctx);
}

static inline void sb_icon_snippets(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 5.1950, 2.6450);
    SB_LINE(ctx, 5.1950, 2.6450);
    SB_CURVE(ctx, 4.3500, 2.6450, 3.6650, 3.3300, 3.6650, 4.1750);
    SB_LINE(ctx, 3.6650, 6.4700);
    SB_CURVE(ctx, 3.6650, 6.8758, 3.5038, 7.2649, 3.2169, 7.5519);
    SB_CURVE(ctx, 2.9299, 7.8388, 2.5408, 8.0000, 2.1350, 8.0000);
    SB_CURVE(ctx, 2.9800, 8.0000, 3.6650, 8.6850, 3.6650, 9.5300);
    SB_LINE(ctx, 3.6650, 11.8250);
    SB_CURVE(ctx, 3.6650, 12.2308, 3.8262, 12.6199, 4.1131, 12.9069);
    SB_CURVE(ctx, 4.4001, 13.1938, 4.7892, 13.3550, 5.1950, 13.3550);
    SB_MOVE(ctx, 10.8050, 2.6450);
    SB_CURVE(ctx, 11.2108, 2.6450, 11.5999, 2.8062, 11.8869, 3.0931);
    SB_CURVE(ctx, 12.1738, 3.3801, 12.3350, 3.7692, 12.3350, 4.1750);
    SB_LINE(ctx, 12.3350, 6.4700);
    SB_CURVE(ctx, 12.3350, 7.3150, 13.0200, 8.0000, 13.8650, 8.0000);
    SB_CURVE(ctx, 13.0200, 8.0000, 12.3350, 8.6850, 12.3350, 9.5300);
    SB_LINE(ctx, 12.3350, 11.8250);
    SB_CURVE(ctx, 12.3350, 12.2308, 12.1738, 12.6199, 11.8869, 12.9069);
    SB_CURVE(ctx, 11.5999, 13.1938, 11.2108, 13.3550, 10.8050, 13.3550);
    SB_STROKE(ctx);
    SB_CIRCLE_FILL(ctx, 6.2150, 8.0000, 0.7650);
    SB_CIRCLE_FILL(ctx, 8.0000, 8.0000, 0.7650);
    SB_CIRCLE_FILL(ctx, 9.7850, 8.0000, 0.7650);
}

static inline void sb_icon_tabs(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 3.6280, 3.5250);
    SB_LINE(ctx, 11.8720, 3.5250);
    SB_CURVE(ctx, 12.3867, 3.5247, 12.8804, 3.7290, 13.2444, 4.0929);
    SB_CURVE(ctx, 13.6085, 4.4567, 13.8130, 4.9503, 13.8130, 5.4650);
    SB_LINE(ctx, 13.8130, 11.2850);
    SB_CURVE(ctx, 13.8130, 11.7997, 13.6085, 12.2933, 13.2444, 12.6571);
    SB_CURVE(ctx, 12.8804, 13.0210, 12.3867, 13.2253, 11.8720, 13.2250);
    SB_LINE(ctx, 3.6280, 13.2250);
    SB_CURVE(ctx, 2.5566, 13.2250, 1.6880, 12.3564, 1.6880, 11.2850);
    SB_LINE(ctx, 1.6880, 5.4650);
    SB_CURVE(ctx, 1.6880, 4.9505, 1.8924, 4.4570, 2.2562, 4.0932);
    SB_CURVE(ctx, 2.6200, 3.7294, 3.1135, 3.5250, 3.6280, 3.5250);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 6.7800, 3.5250);
    SB_LINE(ctx, 6.7800, 5.9500);
    SB_CURVE(ctx, 6.7800, 6.4857, 7.2143, 6.9200, 7.7500, 6.9200);
    SB_LINE(ctx, 13.8130, 6.9200);
    SB_STROKE(ctx);
}

static inline void sb_icon_timers(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 6.3750, 1.6250);
    SB_LINE(ctx, 9.3750, 1.6250);
    SB_MOVE(ctx, 7.8750, 1.6250);
    SB_LINE(ctx, 7.8750, 3.6250);
    SB_MOVE(ctx, 7.8750, 8.8750);
    SB_LINE(ctx, 9.8750, 6.8750);
    SB_STROKE(ctx);
    SB_CIRCLE_STROKE(ctx, 7.8750, 8.8750, 5.2500);
}

static inline void sb_icon_uninstall(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 2.2500, 4.2500);
    SB_LINE(ctx, 13.7500, 4.2500);
    SB_MOVE(ctx, 6.0000, 4.2500);
    SB_LINE(ctx, 6.0000, 3.0000);
    SB_CURVE(ctx, 6.0000, 2.3096, 6.5596, 1.7500, 7.2500, 1.7500);
    SB_LINE(ctx, 8.7500, 1.7500);
    SB_CURVE(ctx, 9.4404, 1.7500, 10.0000, 2.3096, 10.0000, 3.0000);
    SB_LINE(ctx, 10.0000, 4.2500);
    SB_MOVE(ctx, 3.7500, 4.2500);
    SB_LINE(ctx, 3.7500, 12.7500);
    SB_CURVE(ctx, 3.7500, 13.5784, 4.4216, 14.2500, 5.2500, 14.2500);
    SB_LINE(ctx, 10.7500, 14.2500);
    SB_CURVE(ctx, 11.5784, 14.2500, 12.2500, 13.5784, 12.2500, 12.7500);
    SB_LINE(ctx, 12.2500, 4.2500);
    SB_MOVE(ctx, 6.7500, 7.0000);
    SB_LINE(ctx, 6.7500, 11.5000);
    SB_MOVE(ctx, 9.2500, 7.0000);
    SB_LINE(ctx, 9.2500, 11.5000);
    SB_STROKE(ctx);
}

static inline void sb_icon_weather(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 6.6050, 12.6850);
    SB_CURVE(ctx, 5.8744, 12.6851, 5.2098, 12.2619, 4.9009, 11.5998);
    SB_CURVE(ctx, 4.5920, 10.9377, 4.6947, 10.1565, 5.1643, 9.5968);
    SB_CURVE(ctx, 5.6339, 9.0370, 6.3852, 8.8000, 7.0910, 8.9890);
    SB_CURVE(ctx, 6.9712, 7.8656, 7.5335, 6.7791, 8.5198, 6.2281);
    SB_CURVE(ctx, 9.5061, 5.6771, 10.7260, 5.7680, 11.6199, 6.4590);
    SB_CURVE(ctx, 12.5137, 7.1500, 12.9089, 8.3077, 12.6240, 9.4010);
    SB_CURVE(ctx, 13.5027, 9.4762, 14.1657, 10.2310, 14.1271, 11.1121);
    SB_CURVE(ctx, 14.0885, 11.9931, 13.3619, 12.6870, 12.4800, 12.6850);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 4.5400, 6.8370);
    SB_CURVE(ctx, 3.9520, 6.0591, 4.0118, 4.9702, 4.6815, 4.2613);
    SB_CURVE(ctx, 5.3512, 3.5525, 6.4350, 3.4310, 7.2450, 3.9740);
    SB_MOVE(ctx, 2.8450, 5.6350);
    SB_LINE(ctx, 1.7880, 5.6350);
    SB_MOVE(ctx, 3.8090, 3.3090);
    SB_LINE(ctx, 3.0610, 2.5610);
    SB_MOVE(ctx, 6.1350, 2.3450);
    SB_LINE(ctx, 6.1350, 1.2880);
    SB_STROKE(ctx);
}

static inline void sb_icon_widgets(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 3.4730, 2.1250);
    SB_LINE(ctx, 5.1180, 2.1250);
    SB_CURVE(ctx, 5.8967, 2.1250, 6.5280, 2.7563, 6.5280, 3.5350);
    SB_LINE(ctx, 6.5280, 12.4650);
    SB_CURVE(ctx, 6.5280, 13.2437, 5.8967, 13.8750, 5.1180, 13.8750);
    SB_LINE(ctx, 3.4730, 13.8750);
    SB_CURVE(ctx, 2.6943, 13.8750, 2.0630, 13.2437, 2.0630, 12.4650);
    SB_LINE(ctx, 2.0630, 3.5350);
    SB_CURVE(ctx, 2.0630, 2.7563, 2.6943, 2.1250, 3.4730, 2.1250);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 10.7580, 2.1250);
    SB_LINE(ctx, 12.4030, 2.1250);
    SB_CURVE(ctx, 12.7770, 2.1250, 13.1356, 2.2736, 13.4000, 2.5380);
    SB_CURVE(ctx, 13.6644, 2.8024, 13.8130, 3.1610, 13.8130, 3.5350);
    SB_LINE(ctx, 13.8130, 5.1800);
    SB_CURVE(ctx, 13.8130, 5.5540, 13.6644, 5.9126, 13.4000, 6.1770);
    SB_CURVE(ctx, 13.1356, 6.4414, 12.7770, 6.5900, 12.4030, 6.5900);
    SB_LINE(ctx, 10.7580, 6.5900);
    SB_CURVE(ctx, 9.9793, 6.5900, 9.3480, 5.9587, 9.3480, 5.1800);
    SB_LINE(ctx, 9.3480, 3.5350);
    SB_CURVE(ctx, 9.3480, 2.7563, 9.9793, 2.1250, 10.7580, 2.1250);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 10.7580, 9.4100);
    SB_LINE(ctx, 12.4030, 9.4100);
    SB_CURVE(ctx, 12.7770, 9.4100, 13.1356, 9.5586, 13.4000, 9.8230);
    SB_CURVE(ctx, 13.6644, 10.0874, 13.8130, 10.4460, 13.8130, 10.8200);
    SB_LINE(ctx, 13.8130, 12.4650);
    SB_CURVE(ctx, 13.8130, 12.8390, 13.6644, 13.1976, 13.4000, 13.4620);
    SB_CURVE(ctx, 13.1356, 13.7264, 12.7770, 13.8750, 12.4030, 13.8750);
    SB_LINE(ctx, 10.7580, 13.8750);
    SB_CURVE(ctx, 9.9793, 13.8750, 9.3480, 13.2437, 9.3480, 12.4650);
    SB_LINE(ctx, 9.3480, 10.8200);
    SB_CURVE(ctx, 9.3480, 10.0413, 9.9793, 9.4100, 10.7580, 9.4100);
    SB_CLOSE(ctx);
    SB_STROKE(ctx);
}

static inline void sb_icon_windows(SB_CTX ctx) {
    SB_BEGIN(ctx);
    SB_MOVE(ctx, 1.9380, 8.7130);
    SB_LINE(ctx, 1.9380, 3.9630);
    SB_CURVE(ctx, 1.9380, 2.9137, 2.7887, 2.0630, 3.8380, 2.0630);
    SB_LINE(ctx, 8.5880, 2.0630);
    SB_MOVE(ctx, 7.1630, 5.3880);
    SB_LINE(ctx, 11.9130, 5.3880);
    SB_CURVE(ctx, 12.4169, 5.3880, 12.9002, 5.5882, 13.2565, 5.9445);
    SB_CURVE(ctx, 13.6128, 6.3008, 13.8130, 6.7841, 13.8130, 7.2880);
    SB_LINE(ctx, 13.8130, 12.0380);
    SB_CURVE(ctx, 13.8130, 12.5419, 13.6128, 13.0252, 13.2565, 13.3815);
    SB_CURVE(ctx, 12.9002, 13.7378, 12.4169, 13.9380, 11.9130, 13.9380);
    SB_LINE(ctx, 7.1630, 13.9380);
    SB_CURVE(ctx, 6.6591, 13.9380, 6.1758, 13.7378, 5.8195, 13.3815);
    SB_CURVE(ctx, 5.4632, 13.0252, 5.2630, 12.5419, 5.2630, 12.0380);
    SB_LINE(ctx, 5.2630, 7.2880);
    SB_CURVE(ctx, 5.2630, 6.7841, 5.4632, 6.3008, 5.8195, 5.9445);
    SB_CURVE(ctx, 6.1758, 5.5882, 6.6591, 5.3880, 7.1630, 5.3880);
    SB_CLOSE(ctx);
    SB_MOVE(ctx, 5.2630, 8.2380);
    SB_LINE(ctx, 13.8130, 8.2380);
    SB_STROKE(ctx);
}

#ifdef __APPLE__
static inline bool switchblade_draw_custom_icon(const char *name, CGContextRef ctx, CGFloat w, CGFloat h) {
    if (!name || strncmp(name, "sb.", 3) != 0) return false;
    const char *id = name + 3;
    const CGFloat s = (w < h ? w : h) / 16.0;
    CGContextSaveGState(ctx);
    // Flip Y into SVG top-down 16x16 coordinates inside the bottom-up CGContext.
    CGContextTranslateCTM(ctx, (w - 16.0 * s) * 0.5, (h + 16.0 * s) * 0.5);
    CGContextScaleCTM(ctx, s, -s);
    CGContextSetRGBStrokeColor(ctx, 1.0, 1.0, 1.0, 1.0);
    CGContextSetRGBFillColor(ctx, 1.0, 1.0, 1.0, 1.0);
    CGContextSetLineWidth(ctx, 1.25);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextSetLineJoin(ctx, kCGLineJoinRound);
    bool drawn = true;
    if (strcmp(id, "audio") == 0) { sb_icon_audio(ctx); }
    else if (strcmp(id, "calculator") == 0) { sb_icon_calculator(ctx); }
    else if (strcmp(id, "camera") == 0) { sb_icon_camera(ctx); }
    else if (strcmp(id, "chat") == 0) { sb_icon_chat(ctx); }
    else if (strcmp(id, "clipboard") == 0) { sb_icon_clipboard(ctx); }
    else if (strcmp(id, "color-picker") == 0) { sb_icon_color_picker(ctx); }
    else if (strcmp(id, "dark-mode") == 0) { sb_icon_dark_mode(ctx); }
    else if (strcmp(id, "dictionary") == 0) { sb_icon_dictionary(ctx); }
    else if (strcmp(id, "dock-bar") == 0) { sb_icon_dock_bar(ctx); }
    else if (strcmp(id, "download") == 0) { sb_icon_download(ctx); }
    else if (strcmp(id, "emoji") == 0) { sb_icon_emoji(ctx); }
    else if (strcmp(id, "files") == 0) { sb_icon_files(ctx); }
    else if (strcmp(id, "keyboard") == 0) { sb_icon_keyboard(ctx); }
    else if (strcmp(id, "lock") == 0) { sb_icon_lock(ctx); }
    else if (strcmp(id, "media-next") == 0) { sb_icon_media_next(ctx); }
    else if (strcmp(id, "media-play-pause") == 0) { sb_icon_media_play_pause(ctx); }
    else if (strcmp(id, "media-prev") == 0) { sb_icon_media_prev(ctx); }
    else if (strcmp(id, "mute") == 0) { sb_icon_mute(ctx); }
    else if (strcmp(id, "opencode") == 0) { sb_icon_opencode(ctx); }
    else if (strcmp(id, "paste-deck") == 0) { sb_icon_paste_deck(ctx); }
    else if (strcmp(id, "processes") == 0) { sb_icon_processes(ctx); }
    else if (strcmp(id, "quicklinks") == 0) { sb_icon_quicklinks(ctx); }
    else if (strcmp(id, "quit") == 0) { sb_icon_quit(ctx); }
    else if (strcmp(id, "refresh") == 0) { sb_icon_refresh(ctx); }
    else if (strcmp(id, "schedule") == 0) { sb_icon_schedule(ctx); }
    else if (strcmp(id, "screen-ocr") == 0) { sb_icon_screen_ocr(ctx); }
    else if (strcmp(id, "scripts") == 0) { sb_icon_scripts(ctx); }
    else if (strcmp(id, "secrets") == 0) { sb_icon_secrets(ctx); }
    else if (strcmp(id, "settings") == 0) { sb_icon_settings(ctx); }
    else if (strcmp(id, "sleep") == 0) { sb_icon_sleep(ctx); }
    else if (strcmp(id, "snippets") == 0) { sb_icon_snippets(ctx); }
    else if (strcmp(id, "tabs") == 0) { sb_icon_tabs(ctx); }
    else if (strcmp(id, "timers") == 0) { sb_icon_timers(ctx); }
    else if (strcmp(id, "uninstall") == 0) { sb_icon_uninstall(ctx); }
    else if (strcmp(id, "weather") == 0) { sb_icon_weather(ctx); }
    else if (strcmp(id, "widgets") == 0) { sb_icon_widgets(ctx); }
    else if (strcmp(id, "windows") == 0) { sb_icon_windows(ctx); }
    else { drawn = false; }
    CGContextRestoreGState(ctx);
    return drawn;
}
#elif defined(_WIN32)
static inline bool switchblade_draw_custom_icon(const char *name, uint8_t *dst_rgba, uint32_t w, uint32_t h) {
    if (!name || strncmp(name, "sb.", 3) != 0 || !dst_rgba || w == 0u || h == 0u) return false;
    const char *id = name + 3;
    const double s = (double)(w < h ? w : h) / 16.0;
    SbWinIconCtx state;
    state.dst = dst_rgba;
    state.w = w;
    state.h = h;
    state.ox = ((double)w - 16.0 * s) * 0.5;
    state.oy = ((double)h - 16.0 * s) * 0.5;
    state.sc = s;
    state.half_lw = 0.5 * 1.25 * s;
    if (state.half_lw < 0.45) state.half_lw = 0.45;
    state.cx = state.cy = state.sx = state.sy = 0.0;
    state.has_cur = false;
    for (size_t i = 0u; i < (size_t)w * (size_t)h; i++) {
        dst_rgba[i * 4u + 0u] = 255u;
        dst_rgba[i * 4u + 1u] = 255u;
        dst_rgba[i * 4u + 2u] = 255u;
        dst_rgba[i * 4u + 3u] = 0u;
    }
    SbWinIconCtx *ctx = &state;
    if (strcmp(id, "audio") == 0) { sb_icon_audio(ctx); }
    else if (strcmp(id, "calculator") == 0) { sb_icon_calculator(ctx); }
    else if (strcmp(id, "camera") == 0) { sb_icon_camera(ctx); }
    else if (strcmp(id, "chat") == 0) { sb_icon_chat(ctx); }
    else if (strcmp(id, "clipboard") == 0) { sb_icon_clipboard(ctx); }
    else if (strcmp(id, "color-picker") == 0) { sb_icon_color_picker(ctx); }
    else if (strcmp(id, "dark-mode") == 0) { sb_icon_dark_mode(ctx); }
    else if (strcmp(id, "dictionary") == 0) { sb_icon_dictionary(ctx); }
    else if (strcmp(id, "dock-bar") == 0) { sb_icon_dock_bar(ctx); }
    else if (strcmp(id, "download") == 0) { sb_icon_download(ctx); }
    else if (strcmp(id, "emoji") == 0) { sb_icon_emoji(ctx); }
    else if (strcmp(id, "files") == 0) { sb_icon_files(ctx); }
    else if (strcmp(id, "keyboard") == 0) { sb_icon_keyboard(ctx); }
    else if (strcmp(id, "lock") == 0) { sb_icon_lock(ctx); }
    else if (strcmp(id, "media-next") == 0) { sb_icon_media_next(ctx); }
    else if (strcmp(id, "media-play-pause") == 0) { sb_icon_media_play_pause(ctx); }
    else if (strcmp(id, "media-prev") == 0) { sb_icon_media_prev(ctx); }
    else if (strcmp(id, "mute") == 0) { sb_icon_mute(ctx); }
    else if (strcmp(id, "opencode") == 0) { sb_icon_opencode(ctx); }
    else if (strcmp(id, "paste-deck") == 0) { sb_icon_paste_deck(ctx); }
    else if (strcmp(id, "processes") == 0) { sb_icon_processes(ctx); }
    else if (strcmp(id, "quicklinks") == 0) { sb_icon_quicklinks(ctx); }
    else if (strcmp(id, "quit") == 0) { sb_icon_quit(ctx); }
    else if (strcmp(id, "refresh") == 0) { sb_icon_refresh(ctx); }
    else if (strcmp(id, "schedule") == 0) { sb_icon_schedule(ctx); }
    else if (strcmp(id, "screen-ocr") == 0) { sb_icon_screen_ocr(ctx); }
    else if (strcmp(id, "scripts") == 0) { sb_icon_scripts(ctx); }
    else if (strcmp(id, "secrets") == 0) { sb_icon_secrets(ctx); }
    else if (strcmp(id, "settings") == 0) { sb_icon_settings(ctx); }
    else if (strcmp(id, "sleep") == 0) { sb_icon_sleep(ctx); }
    else if (strcmp(id, "snippets") == 0) { sb_icon_snippets(ctx); }
    else if (strcmp(id, "tabs") == 0) { sb_icon_tabs(ctx); }
    else if (strcmp(id, "timers") == 0) { sb_icon_timers(ctx); }
    else if (strcmp(id, "uninstall") == 0) { sb_icon_uninstall(ctx); }
    else if (strcmp(id, "weather") == 0) { sb_icon_weather(ctx); }
    else if (strcmp(id, "widgets") == 0) { sb_icon_widgets(ctx); }
    else if (strcmp(id, "windows") == 0) { sb_icon_windows(ctx); }
    else { return false; }
    return true;
}
#else
static inline bool switchblade_draw_custom_icon(const char *name, cairo_t *ctx, double w, double h) {
    if (!name || strncmp(name, "sb.", 3) != 0) return false;
    const char *id = name + 3;
    const double s = (w < h ? w : h) / 16.0;
    cairo_save(ctx);
    cairo_translate(ctx, (w - 16.0 * s) * 0.5, (h - 16.0 * s) * 0.5);
    cairo_scale(ctx, s, s);
    cairo_set_source_rgba(ctx, 1.0, 1.0, 1.0, 1.0);
    cairo_set_line_width(ctx, 1.25);
    cairo_set_line_cap(ctx, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(ctx, CAIRO_LINE_JOIN_ROUND);
    bool drawn = true;
    if (strcmp(id, "audio") == 0) { sb_icon_audio(ctx); }
    else if (strcmp(id, "calculator") == 0) { sb_icon_calculator(ctx); }
    else if (strcmp(id, "camera") == 0) { sb_icon_camera(ctx); }
    else if (strcmp(id, "chat") == 0) { sb_icon_chat(ctx); }
    else if (strcmp(id, "clipboard") == 0) { sb_icon_clipboard(ctx); }
    else if (strcmp(id, "color-picker") == 0) { sb_icon_color_picker(ctx); }
    else if (strcmp(id, "dark-mode") == 0) { sb_icon_dark_mode(ctx); }
    else if (strcmp(id, "dictionary") == 0) { sb_icon_dictionary(ctx); }
    else if (strcmp(id, "dock-bar") == 0) { sb_icon_dock_bar(ctx); }
    else if (strcmp(id, "download") == 0) { sb_icon_download(ctx); }
    else if (strcmp(id, "emoji") == 0) { sb_icon_emoji(ctx); }
    else if (strcmp(id, "files") == 0) { sb_icon_files(ctx); }
    else if (strcmp(id, "keyboard") == 0) { sb_icon_keyboard(ctx); }
    else if (strcmp(id, "lock") == 0) { sb_icon_lock(ctx); }
    else if (strcmp(id, "media-next") == 0) { sb_icon_media_next(ctx); }
    else if (strcmp(id, "media-play-pause") == 0) { sb_icon_media_play_pause(ctx); }
    else if (strcmp(id, "media-prev") == 0) { sb_icon_media_prev(ctx); }
    else if (strcmp(id, "mute") == 0) { sb_icon_mute(ctx); }
    else if (strcmp(id, "opencode") == 0) { sb_icon_opencode(ctx); }
    else if (strcmp(id, "paste-deck") == 0) { sb_icon_paste_deck(ctx); }
    else if (strcmp(id, "processes") == 0) { sb_icon_processes(ctx); }
    else if (strcmp(id, "quicklinks") == 0) { sb_icon_quicklinks(ctx); }
    else if (strcmp(id, "quit") == 0) { sb_icon_quit(ctx); }
    else if (strcmp(id, "refresh") == 0) { sb_icon_refresh(ctx); }
    else if (strcmp(id, "schedule") == 0) { sb_icon_schedule(ctx); }
    else if (strcmp(id, "screen-ocr") == 0) { sb_icon_screen_ocr(ctx); }
    else if (strcmp(id, "scripts") == 0) { sb_icon_scripts(ctx); }
    else if (strcmp(id, "secrets") == 0) { sb_icon_secrets(ctx); }
    else if (strcmp(id, "settings") == 0) { sb_icon_settings(ctx); }
    else if (strcmp(id, "sleep") == 0) { sb_icon_sleep(ctx); }
    else if (strcmp(id, "snippets") == 0) { sb_icon_snippets(ctx); }
    else if (strcmp(id, "tabs") == 0) { sb_icon_tabs(ctx); }
    else if (strcmp(id, "timers") == 0) { sb_icon_timers(ctx); }
    else if (strcmp(id, "uninstall") == 0) { sb_icon_uninstall(ctx); }
    else if (strcmp(id, "weather") == 0) { sb_icon_weather(ctx); }
    else if (strcmp(id, "widgets") == 0) { sb_icon_widgets(ctx); }
    else if (strcmp(id, "windows") == 0) { sb_icon_windows(ctx); }
    else { drawn = false; }
    cairo_restore(ctx);
    return drawn;
}
#endif
#undef SB_CTX
#undef SB_BEGIN
#undef SB_MOVE
#undef SB_LINE
#undef SB_CURVE
#undef SB_CLOSE
#undef SB_STROKE
#undef SB_CIRCLE_STROKE
#undef SB_CIRCLE_FILL
