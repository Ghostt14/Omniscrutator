// Windows Confetti: the same Flood as macOS, drawn by a bounded CPU rasterizer
// into a premultiplied BGRA texture. The live overlay is a click-through UI overlay HUD that uploads
// one full-screen image per ~30 Hz tick; headless proofs arm a frozen image on the launcher's own
// offscreen target through ui_win_set_post_image, so no window is opened and the existing
// --headless-render path saves a PNG.
//
// The simulation math (cf_pose, the field and composite shading) mirrors
// libs/switchblade_host/mac/confetti_shaders.metal closely enough for parity without a D3D12 port of
// its two Metal pipelines. Resolution and frame rate are capped in cf_texture_size and CF_LIVE_FPS_MS.
#include <windows.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "switchblade_abi.h"
#include "windows_win_core.h"
#include "../../ui/ui_host_abi.h"

// Extra libs/ui/win exports (not part of the cross-platform ABI).
extern uint64_t ui_win_is_live_host(uint64_t host);
extern uint64_t ui_win_set_post_image(uint64_t host, uint64_t slot, uint64_t on);
extern void *ui_win_hwnd_for_host(uint64_t host);

#define CF_KIND_DROP   0u
#define CF_KIND_POOL   1u
#define CF_KIND_STREAK 2u
#define CF_PF_HARD_END 8u
#define CF_PF_DRAIN    16u
#define CF_PF_DRIP     32u
#define CF_FLAG_REDUCED 1u
#define CF_FLAG_PROOF   2u
#define CF_FLAG_DARK_BG 4u
#define CF_MAX_INSTANCES 4096u
#define CF_MAX_TOTAL_S 8.0f
#define CF_SOFT_MAX_PT 7.0f
#define CF_EXTERNAL_SLOT  7u
#define CF_MAX_PIXELS     960000.0f
#define CF_LIVE_FPS_MS    33u

typedef struct CfPoseState {
    float hx, hy, tx, ty, r_head, r_tail, amp, film;
    bool live;
} CfPoseState;

typedef struct CfLive {
    uint64_t overlay;
    uint64_t start_ms;
    uint32_t w_pt, h_pt;
    int32_t origin_x, origin_y;
    ConfettiParticle *parts;
    uint64_t count;
    ConfettiUniforms u;
    uint32_t tw, th;
    float *canvas;
    float *field;
    uint8_t *bgra;
} CfLive;

static CRITICAL_SECTION g_cf_mu;
static INIT_ONCE g_cf_once = INIT_ONCE_STATIC_INIT;
static CfLive *g_cf_live = NULL;
static volatile LONG g_cf_stop = 0;
static HANDLE g_cf_thread = NULL;

static BOOL CALLBACK cf_lock_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_cf_mu);
    return TRUE;
}

static void cf_lock(void) {
    InitOnceExecuteOnce(&g_cf_once, cf_lock_init, NULL, NULL);
    EnterCriticalSection(&g_cf_mu);
}

static void cf_unlock(void) {
    LeaveCriticalSection(&g_cf_mu);
}

static inline float cf_clampf(float x, float lo, float hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}

static inline float cf_minf(float a, float b) { return a < b ? a : b; }
static inline float cf_maxf(float a, float b) { return a > b ? a : b; }

static inline float cf_smoothstepf(float lo, float hi, float x) {
    float t = cf_clampf((x - lo) / (hi - lo), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// A drip sticks and slips as it runs out; a pour falls ever faster.
static inline float cf_streak_ease(uint32_t kind_seed, float s) {
    if ((kind_seed & CF_PF_DRIP) != 0u) {
        float beats = 6.2831853f * (2.0f + (float)((kind_seed >> 8u) & 1u));
        float w = s - 0.5f * sinf(beats * s) / beats;
        return 1.0f - (1.0f - w) * (1.0f - w);
    }
    return s * s;
}

static inline float cf_envelope(const ConfettiUniforms *u) {
    if ((u->flags & CF_FLAG_REDUCED) == 0u) return 1.0f;
    return cf_smoothstepf(0.0f, 0.2f, u->elapsed_s)
         * (1.0f - cf_smoothstepf(u->total_s - 0.4f, u->total_s, u->elapsed_s));
}

static CfPoseState cf_pose(const ConfettiParticle *p, const ConfettiUniforms *u) {
    CfPoseState o;
    memset(&o, 0, sizeof(o));
    o.hx = p->x0; o.hy = p->y0; o.tx = o.hx; o.ty = o.hy;
    float tau = u->elapsed_s - p->delay_s;
    if (tau < 0.0f || tau >= p->life_s) return o;
    o.live = true;
    uint32_t kind = p->kind_seed & 7u;
    bool reduced = (u->flags & CF_FLAG_REDUCED) != 0u;
    float life = cf_maxf(p->life_s, 0.001f);
    // A drop that hits the glass ends at full thickness: what it turns into takes over that frame.
    bool still = reduced || (p->kind_seed & CF_PF_HARD_END) != 0u;
    float window = cf_minf(0.9f, 0.6f * life);
    float thin = still ? 0.0f : cf_smoothstepf(life - window, life - 0.3f * window, tau);
    float dry = still ? 0.0f : cf_smoothstepf(life - 0.5f * window, life, tau);
    o.amp = p->amp * (1.0f - thin);
    o.film = p->film * (1.0f - dry);
    float span = cf_maxf(p->span_s, 0.001f);
    if (kind == CF_KIND_DROP) {
        float x, y, vx, vy;
        if (u->drag > 0.001f) {
            float d = expf(-u->drag * tau);
            float e = (1.0f - d) / u->drag;
            x = p->x0 + p->vx * e;
            y = p->y0 + p->vy * e + (u->gravity / u->drag) * (tau - e);
            vx = p->vx * d;
            vy = p->vy * d + u->gravity * e;
        } else {
            x = p->x0 + p->vx * tau;
            y = p->y0 + p->vy * tau + 0.5f * u->gravity * tau * tau;
            vx = p->vx;
            vy = p->vy + u->gravity * tau;
        }
        float r = p->radius_pt;
        float speed = sqrtf(vx * vx + vy * vy);
        float streak = cf_minf(speed * p->span_s, 7.0f * r);
        float dx = speed >= 1.0f ? vx / speed : 0.0f;
        float dy = speed >= 1.0f ? vy / speed : 1.0f;
        o.hx = x; o.hy = y;
        o.tx = o.hx - dx * streak;
        o.ty = o.hy - dy * streak;
        o.r_head = r;
        o.r_tail = r * (1.0f - 0.75f * cf_clampf(streak / (4.0f * r), 0.0f, 1.0f));
        return o;
    }
    if (kind == CF_KIND_POOL) {
        float s = cf_minf(tau / span, 1.0f) - 1.0f;
        float swell = reduced ? 1.0f : 1.0f + 2.2f * s * s * s + 1.2f * s * s;
        o.r_head = p->radius_pt * (0.3f + 0.7f * swell);
        o.r_tail = o.r_head;
        o.hx = p->x0;
        o.hy = reduced ? p->y0 : p->y0 + p->shape * cf_maxf(tau - span, 0.0f);
        o.tx = o.hx; o.ty = o.hy;
        return o;
    }
    // A streak. Under Reduce Motion it is already at full stretch and nothing drains.
    float s = reduced ? 1.0f : cf_clampf(tau / span, 0.0f, 1.0f);
    float prog = cf_streak_ease(p->kind_seed, s);
    float drain = cf_clampf((tau / life - 0.45f) / (1.0f - 0.45f), 0.0f, 1.0f);
    float tail = ((p->kind_seed & CF_PF_DRAIN) != 0u && !reduced) ? prog * drain * drain : 0.0f;
    o.hx = p->x0 + p->vx * prog;
    o.hy = p->y0 + p->vy * prog;
    o.tx = p->x0 + p->vx * tail;
    o.ty = p->y0 + p->vy * tail;
    o.r_head = p->radius_pt;
    o.r_tail = p->radius_pt * p->shape;
    return o;
}

static inline float cf_capsule_sd(float qx, float qy, float len, float r0, float r1) {
    float px = fabsf(qy), py = qx;
    float h = cf_maxf(len, 0.0001f);
    float b = cf_clampf((r0 - r1) / h, -0.999f, 0.999f);
    float a = sqrtf(1.0f - b * b);
    float k = -b * px + a * py;
    if (k < 0.0f) return sqrtf(px * px + py * py) - r0;
    if (k > a * h) { float dx = px, dy = py - h; return sqrtf(dx * dx + dy * dy) - r1; }
    return a * px + b * py - r0;
}

static inline float cf_level(float h) {
    return h <= 0.5f ? h : 0.5f + 0.5f * (1.0f - expf(-(h - 0.5f)));
}


static bool cf_texture_size(const ConfettiUniforms *u, uint32_t *out_w, uint32_t *out_h) {
    if (!(u->viewport_w > 1.0f) || !(u->viewport_h > 1.0f)) return false;
    float area = u->viewport_w * u->viewport_h;
    float scale = area > CF_MAX_PIXELS ? sqrtf(CF_MAX_PIXELS / area) : 1.0f;
    if (scale < 0.22f) scale = 0.22f;
    if (scale > 1.0f) scale = 1.0f;
    int w = (int)(u->viewport_w * scale + 0.5f);
    int h = (int)(u->viewport_h * scale + 0.5f);
    if (w < 16) w = 16;
    if (h < 16) h = 16;
    if (w > 2048) w = 2048;
    if (h > 2048) h = 2048;
    *out_w = (uint32_t)w;
    *out_h = (uint32_t)h;
    return true;
}

static uint8_t cf_lin_to_srgb8(float v) {
    v = cf_clampf(v, 0.0f, 1.0f);
    float s = v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
    int n = (int)(cf_clampf(s, 0.0f, 1.0f) * 255.0f + 0.5f);
    return (uint8_t)n;
}

static void cf_canvas_to_bgra(const float *canvas, uint32_t w, uint32_t h, uint8_t *out) {
    for (uint32_t i = 0; i < w * h; i++) {
        float a = canvas[i * 4u + 3u];
        float r = 0.0f, g = 0.0f, b = 0.0f;
        if (a > 0.0005f) {
            float inv = 1.0f / a;
            r = canvas[i * 4u + 0u] * inv;
            g = canvas[i * 4u + 1u] * inv;
            b = canvas[i * 4u + 2u] * inv;
        }
        out[i * 4u + 0u] = cf_lin_to_srgb8(b);
        out[i * 4u + 1u] = cf_lin_to_srgb8(g);
        out[i * 4u + 2u] = cf_lin_to_srgb8(r);
        out[i * 4u + 3u] = (uint8_t)(cf_clampf(a, 0.0f, 1.0f) * 255.0f + 0.5f);
    }
}

static void cf_canvas_blend(float *canvas, uint32_t idx, float r, float g, float b, float a) {
    float inv = 1.0f - cf_clampf(a, 0.0f, 1.0f);
    canvas[idx * 4u + 0u] = r + canvas[idx * 4u + 0u] * inv;
    canvas[idx * 4u + 1u] = g + canvas[idx * 4u + 1u] * inv;
    canvas[idx * 4u + 2u] = b + canvas[idx * 4u + 2u] * inv;
    canvas[idx * 4u + 3u] = a + canvas[idx * 4u + 3u] * inv;
}

static void cf_draw_backdrop(float *canvas, uint32_t w, uint32_t h, const ConfettiUniforms *u) {
    bool dark = (u->flags & CF_FLAG_DARK_BG) != 0u;
    for (uint32_t y = 0; y < h; y++) {
        float uvy = ((float)y + 0.5f) / (float)h;
        float py = uvy * u->viewport_h;
        for (uint32_t x = 0; x < w; x++) {
            float uvx = ((float)x + 0.5f) / (float)w;
            float px = uvx * u->viewport_w;
            float wall_f = dark ? (2.6f + (0.9f - 2.6f) * uvy) : (0.70f + 0.12f * uvy);
            float wall[3] = {
                u->bg_r * wall_f + (dark ? 0.004f : 0.0f),
                u->bg_g * wall_f + (dark ? 0.004f : 0.0f),
                u->bg_b * wall_f + (dark ? 0.004f : 0.0f),
            };
            float ax = fabsf(px - u->viewport_w * 0.36f) - u->viewport_w * 0.27f;
            float ay = fabsf(py - u->viewport_h * 0.47f) - u->viewport_h * 0.33f;
            float mx = cf_maxf(ax, 0.0f), my = cf_maxf(ay, 0.0f);
            float da = sqrtf(mx * mx + my * my) + cf_minf(cf_maxf(ax, ay), 0.0f) - 10.0f;
            float win_a = 1.0f - cf_smoothstepf(-1.0f, 1.0f, da);
            float bx = fabsf(px - u->viewport_w * 0.75f) - u->viewport_w * 0.19f;
            float by = fabsf(py - u->viewport_h * 0.58f) - u->viewport_h * 0.30f;
            mx = cf_maxf(bx, 0.0f); my = cf_maxf(by, 0.0f);
            float db = sqrtf(mx * mx + my * my) + cf_minf(cf_maxf(bx, by), 0.0f) - 10.0f;
            float win_b = 1.0f - cf_smoothstepf(-1.0f, 1.0f, db);
            float face_a[3] = {
                u->bg_r * (dark ? 5.5f : 1.02f) + (dark ? 0.012f : 0.0f),
                u->bg_g * (dark ? 5.5f : 1.02f) + (dark ? 0.012f : 0.0f),
                u->bg_b * (dark ? 5.5f : 1.02f) + (dark ? 0.012f : 0.0f),
            };
            float face_b[3] = {
                u->bg_r * (dark ? 9.0f : 0.93f) + (dark ? 0.03f : 0.0f),
                u->bg_g * (dark ? 9.0f : 0.93f) + (dark ? 0.03f : 0.0f),
                u->bg_b * (dark ? 9.0f : 0.93f) + (dark ? 0.03f : 0.0f),
            };
            float r = wall[0] + (face_a[0] - wall[0]) * win_a;
            float g = wall[1] + (face_a[1] - wall[1]) * win_a;
            float b = wall[2] + (face_a[2] - wall[2]) * win_a;
            r += (face_b[0] - r) * win_b;
            g += (face_b[1] - g) * win_b;
            b += (face_b[2] - b) * win_b;
            uint32_t i = y * w + x;
            canvas[i * 4u + 0u] = cf_clampf(r, 0.0f, 1.0f);
            canvas[i * 4u + 1u] = cf_clampf(g, 0.0f, 1.0f);
            canvas[i * 4u + 2u] = cf_clampf(b, 0.0f, 1.0f);
            canvas[i * 4u + 3u] = 1.0f;
        }
    }
}

static void cf_splat_particle(float *field, uint32_t w, uint32_t h, const ConfettiParticle *p, const ConfettiUniforms *u) {
    CfPoseState ps = cf_pose(p, u);
    if (!ps.live || (ps.amp <= 0.0f && ps.film <= 0.0f)) return;
    uint32_t kind = p->kind_seed & 7u;
    float ax = 1.0f, ay = 0.0f;
    float len = 0.0f;
    float extra = 0.0f;
    if (kind == CF_KIND_POOL) {
        extra = sqrtf(p->vx * p->vx + p->vy * p->vy);
        if (extra > 0.001f) { ax = p->vx / extra; ay = p->vy / extra; }
    } else {
        float dx = ps.hx - ps.tx, dy = ps.hy - ps.ty;
        len = sqrtf(dx * dx + dy * dy);
        if (len > 0.001f) { ax = dx / len; ay = dy / len; }
    }
    float sx = (float)w / u->viewport_w;
    float sy = (float)h / u->viewport_h;
    float seed = (float)((p->kind_seed >> 8u) & 0xFFFFFFu) / 16777215.0f;
    float pad = CF_SOFT_MAX_PT + 2.0f;
    float minx, maxx, miny, maxy;
    if (kind == CF_KIND_POOL) {
        float r = ps.r_head * (1.0f + extra) + pad;
        minx = ps.hx - r; maxx = ps.hx + r; miny = ps.hy - r; maxy = ps.hy + r;
    } else {
        float r = cf_maxf(ps.r_head, ps.r_tail) + pad;
        minx = cf_minf(ps.tx, ps.hx) - r; maxx = cf_maxf(ps.tx, ps.hx) + r;
        miny = cf_minf(ps.ty, ps.hy) - r; maxy = cf_maxf(ps.ty, ps.hy) + r;
    }
    int x0 = (int)floorf(minx * sx), x1 = (int)ceilf(maxx * sx);
    int y0 = (int)floorf(miny * sy), y1 = (int)ceilf(maxy * sy);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)w) x1 = (int)w;
    if (y1 > (int)h) y1 = (int)h;
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            float ptx = ((float)px + 0.5f) / sx;
            float pty = ((float)py + 0.5f) / sy;
            float dx = ptx - ps.tx, dy = pty - ps.ty;
            float qx = dx * ax + dy * ay;
            float qy = -dx * ay + dy * ax;
            float sd, soft;
            if (kind == CF_KIND_POOL) {
                float dxp = qx / (1.0f + extra);
                float th = atan2f(qy, dxp);
                float lobes = 1.0f + 0.15f * cosf(3.0f * th + seed * 37.0f)
                            + 0.09f * cosf(5.0f * th + seed * 91.0f + 1.7f)
                            + 0.05f * cosf(8.0f * th + seed * 173.0f + 4.1f);
                sd = sqrtf(dxp * dxp + qy * qy) - 0.86f * ps.r_head * lobes;
                soft = cf_clampf(ps.r_head * 0.55f, 1.0f, CF_SOFT_MAX_PT);
            } else if (kind == CF_KIND_STREAK && (p->kind_seed & CF_PF_DRIP) != 0u) {
                float bead_from = cf_maxf(len - 2.6f * ps.r_head, 0.0f);
                float qy2 = qy + ps.r_tail * 0.8f * sinf(qx * 0.035f + seed * 40.0f) * (1.0f - cf_smoothstepf(bead_from, len, qx));
                float trail = cf_capsule_sd(qx, qy2, len, ps.r_tail * 0.7f, ps.r_tail);
                float bead = cf_capsule_sd(qx - bead_from, qy2, len - bead_from, ps.r_tail, ps.r_head);
                sd = cf_minf(trail, bead);
                soft = cf_clampf(bead < trail ? ps.r_head : ps.r_tail, 1.0f, CF_SOFT_MAX_PT);
            } else {
                float along = cf_clampf(qx / cf_maxf(len, 0.001f), 0.0f, 1.0f);
                sd = cf_capsule_sd(qx, qy, len, ps.r_tail, ps.r_head);
                soft = cf_clampf(ps.r_tail + (ps.r_head - ps.r_tail) * along, 1.0f,
                                 kind == CF_KIND_DROP ? 2.0f * CF_SOFT_MAX_PT : CF_SOFT_MAX_PT);
            }
            float t = cf_clampf(0.5f - 0.5f * sd / soft, 0.0f, 1.0f);
            float s = t * t * t * (t * (6.0f * t - 15.0f) + 10.0f);
            uint32_t i = (uint32_t)py * w + (uint32_t)px;
            field[i * 2u + 0u] += ps.amp * s;
            field[i * 2u + 1u] += ps.film * s;
        }
    }
}

static void cf_composite(float *canvas, const float *field, uint32_t w, uint32_t h, const ConfettiUniforms *u) {
    float sx = (float)w / u->viewport_w;
    float sy = (float)h / u->viewport_h;
    float env = cf_envelope(u);
    float peak[3] = { u->peak_r, u->peak_g, u->peak_b };
    float rest[3] = { u->rest_r, u->rest_g, u->rest_b };
    float light[3] = { -0.469f, -0.692f, 0.737f };
    float half_v[3] = { -0.351f, -0.518f, 0.780f };
    bool dark = (u->flags & CF_FLAG_DARK_BG) != 0u;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint32_t i = y * w + x;
            float fr = field[i * 2u + 0u];
            float fg = field[i * 2u + 1u];
            int shx = (int)(x + 2.5f * sx);
            int shy = (int)(y + 4.0f * sy);
            if (shx >= (int)w) shx = (int)w - 1;
            if (shy >= (int)h) shy = (int)h - 1;
            float f_shadow = field[((uint32_t)shy * w + (uint32_t)shx) * 2u + 0u];
            if (fr <= 0.003f && fg <= 0.003f && f_shadow <= 0.003f) continue;
            float body = cf_smoothstepf(0.5f - 0.02f, 0.5f + 0.02f, fr);
            float heavy = cf_smoothstepf(0.6f, 2.4f, fg);
            float stain = cf_smoothstepf(0.38f, 0.60f, fg) * (0.36f + 0.50f * heavy);
            float shadow = 0.28f * cf_smoothstepf(0.22f, 0.72f, f_shadow);
            int lx = x > 0 ? (int)x - 1 : 0;
            int rx = x + 1 < w ? (int)x + 1 : (int)w - 1;
            int uy = y > 0 ? (int)y - 1 : 0;
            int dy = y + 1 < h ? (int)y + 1 : (int)h - 1;
            float hx = cf_level(field[((uint32_t)y * w + (uint32_t)rx) * 2u]) - cf_level(field[((uint32_t)y * w + (uint32_t)lx) * 2u]);
            float hy = cf_level(field[((uint32_t)dy * w + (uint32_t)x) * 2u]) - cf_level(field[((uint32_t)uy * w + (uint32_t)x) * 2u]);
            float nx = -hx * 6.0f, ny = -hy * 6.0f, nz = 1.0f;
            float nl = sqrtf(nx * nx + ny * ny + 1.0f);
            nx /= nl; ny /= nl; nz /= nl;
            float depth = cf_clampf((cf_level(fr) - 0.5f) * 2.0f, 0.0f, 1.0f);
            float absorbed = 1.0f - expf(-depth * 4.5f);
            float thin[3] = {
                (rest[0] + (peak[0] - rest[0]) * 0.3f) * 0.86f,
                (rest[1] + (peak[1] - rest[1]) * 0.3f) * 0.80f,
                (rest[2] + (peak[2] - rest[2]) * 0.3f) * 0.80f,
            };
            float deep[3] = {
                rest[0] * (dark ? 0.17f : 0.40f),
                rest[1] * (dark ? 0.035f : 0.10f),
                rest[2] * (dark ? 0.045f : 0.13f),
            };
            float fluid[3];
            for (int c = 0; c < 3; c++) fluid[c] = thin[c] + (deep[c] - thin[c]) * absorbed * 0.92f;
            float ndl = cf_maxf(nx * light[0] + ny * light[1] + nz * light[2], 0.0f);
            float spec = 0.55f + 0.45f * ndl;
            float nh = cf_maxf(nx * half_v[0] + ny * half_v[1] + nz * half_v[2], 0.0f);
            float glint = (powf(nh, 70.0f) + 0.12f * powf(nh, 28.0f)) * u->spec_strength;
            float smear[3] = {
                rest[0] * (0.52f + (0.34f - 0.52f) * heavy),
                rest[1] * (0.22f + (0.07f - 0.22f) * heavy),
                rest[2] * (0.24f + (0.09f - 0.24f) * heavy),
            };
            shadow *= env * (1.0f - body);
            stain *= env;
            body *= env * 0.97f;
            float rgb[3];
            for (int c = 0; c < 3; c++) rgb[c] = smear[c] * stain;
            float a = stain + shadow * (1.0f - stain);
            for (int c = 0; c < 3; c++) {
                fluid[c] = fluid[c] * spec + (c == 0 ? 1.0f : (c == 1 ? 0.93f : 0.90f)) * glint;
                rgb[c] = fluid[c] * body + rgb[c] * (1.0f - body);
            }
            a = body + a * (1.0f - body);
            if (a > 0.002f) cf_canvas_blend(canvas, i, rgb[0], rgb[1], rgb[2], a);
        }
    }
}

static bool cf_render(float *canvas, float *field, uint8_t *bgra, uint32_t w, uint32_t h,
                      const ConfettiParticle *parts, uint64_t count, const ConfettiUniforms *u, bool proof) {
    if (!canvas || !field || !bgra || w == 0u || h == 0u) return false;
    memset(canvas, 0, (size_t)w * h * 4u * sizeof(float));
    memset(field, 0, (size_t)w * h * 2u * sizeof(float));
    if (proof) cf_draw_backdrop(canvas, w, h, u);
    uint64_t n = count < CF_MAX_INSTANCES ? count : CF_MAX_INSTANCES;
    for (uint64_t i = 0; i < n; i++) cf_splat_particle(field, w, h, &parts[i], u);
    cf_composite(canvas, field, w, h, u);
    cf_canvas_to_bgra(canvas, w, h, bgra);
    return true;
}

static void cf_free_live(CfLive *l) {
    if (!l) return;
    free(l->parts);
    free(l->canvas);
    free(l->field);
    free(l->bgra);
    free(l);
}

static DWORD WINAPI cf_live_thread(LPVOID arg) {
    CfLive *l = (CfLive *)arg;
    HostEvent ev[8];
    const char *title = "Switchblade Confetti";
    uint64_t overlay = blood_ui_open(
        l->w_pt, l->h_pt, (const uint8_t *)title, (uint64_t)strlen(title),
        UI_WINDOW_OVERLAY_HUD | UI_WINDOW_IGNORES_MOUSE
    );
    if (overlay == 0u) {
        cf_lock();
        if (g_cf_live == l) g_cf_live = NULL;
        cf_unlock();
        cf_free_live(l);
        return 0;
    }
    l->overlay = overlay;
    (void)blood_ui_set_panel_origin(overlay, (float)l->origin_x, (float)l->origin_y);
    (void)blood_ui_set_window_level(overlay, UI_WINDOW_LEVEL_SCREEN_SAVER);
    (void)blood_ui_set_visible(overlay, 1u);
    while (!g_cf_stop) {
        float elapsed = (float)(GetTickCount64() - l->start_ms) / 1000.0f;
        if (elapsed > l->u.total_s + 0.2f) break;
        l->u.elapsed_s = elapsed;
        if (!cf_render(l->canvas, l->field, l->bgra, l->tw, l->th, l->parts, l->count, &l->u, false)) break;
        uint64_t upload = blood_ui_upload_external_pixels(
            l->overlay, CF_EXTERNAL_SLOT, l->bgra, (uint64_t)l->tw * l->th * 4u,
            l->tw, l->th, (uint64_t)l->tw * 4u, PixelOrder_Bgra8
        );
        if (upload == 0u) break;
        (void)ui_win_set_post_image(l->overlay, CF_EXTERNAL_SLOT, 1u);
        (void)blood_ui_poll(l->overlay, 0u, ev, 8u);
        (void)blood_ui_present_frame(
            l->overlay, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL, 0u, 0u, 0u
        );
        Sleep(CF_LIVE_FPS_MS);
    }
    (void)blood_ui_close(l->overlay);
    cf_lock();
    if (g_cf_live == l) g_cf_live = NULL;
    cf_unlock();
    cf_free_live(l);
    return 0;
}

static void cf_stop_live(void) {
    HANDLE thread = NULL;
    cf_lock();
    if (g_cf_live) g_cf_stop = 1;
    thread = g_cf_thread;
    g_cf_thread = NULL;
    cf_unlock();
    if (thread) {
        (void)WaitForSingleObject(thread, 3000u);
        (void)CloseHandle(thread);
    }
    g_cf_stop = 0;
}

static uint64_t cf_start_live(uint64_t parent, const ConfettiParticle *parts, uint64_t count, const ConfettiUniforms *u) {
    if (!ui_win_is_live_host(parent)) return 0u;
    cf_stop_live();
    HWND src = (HWND)ui_win_hwnd_for_host(parent);
    HMONITOR mon = MonitorFromWindow(src, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return 0u;
    UINT dpi = src ? GetDpiForWindow(src) : 96u;
    if (dpi < 48u) dpi = 96u;
    float scale = (float)dpi / 96.0f;
    WmWorkRect mon_rect = {
        (int32_t)mi.rcMonitor.left, (int32_t)mi.rcMonitor.top,
        (int32_t)mi.rcMonitor.right, (int32_t)mi.rcMonitor.bottom,
    };
    int32_t origin_x = 0, origin_y = 0;
    uint32_t w_pt = 0u, h_pt = 0u;
    wm_monitor_overlay_bounds(mon_rect, scale, &origin_x, &origin_y, &w_pt, &h_pt);

    CfLive *l = (CfLive *)calloc(1u, sizeof(CfLive));
    if (!l) return 0u;
    float sx = (float)w_pt / cf_maxf(u->viewport_w, 1.0f);
    float sy = (float)h_pt / cf_maxf(u->viewport_h, 1.0f);
    float sr = cf_minf(sx, sy);
    l->u = *u;
    l->w_pt = w_pt;
    l->h_pt = h_pt;
    l->origin_x = origin_x;
    l->origin_y = origin_y;
    l->u.viewport_w = (float)w_pt;
    l->u.viewport_h = (float)h_pt;
    l->u.gravity = u->gravity * sy;
    l->start_ms = GetTickCount64();
    l->u.elapsed_s = 0.0f;

    uint32_t tw = 0u, th = 0u;
    if (!cf_texture_size(&l->u, &tw, &th)) { free(l); return 0u; }
    l->tw = tw; l->th = th;
    l->count = count < CF_MAX_INSTANCES ? count : CF_MAX_INSTANCES;
    l->parts = (ConfettiParticle *)malloc((size_t)l->count * sizeof(ConfettiParticle));
    l->canvas = (float *)malloc((size_t)tw * th * 4u * sizeof(float));
    l->field = (float *)malloc((size_t)tw * th * 2u * sizeof(float));
    l->bgra = (uint8_t *)malloc((size_t)tw * th * 4u);
    if (!l->parts || !l->canvas || !l->field || !l->bgra) { cf_free_live(l); return 0u; }
    memcpy(l->parts, parts, (size_t)l->count * sizeof(ConfettiParticle));
    if (sx != 1.0f || sy != 1.0f) {
        for (uint64_t i = 0u; i < l->count; i++) {
            ConfettiParticle *p = &l->parts[i];
            p->x0 *= sx;
            p->y0 *= sy;
            p->radius_pt *= sr;
            if ((p->kind_seed & 7u) == CF_KIND_POOL) {
                // Pool vx/vy is a dimensionless elongation vector; shape is vertical slide (pt/s).
                p->shape *= sy;
            } else {
                p->vx *= sx;
                p->vy *= sy;
            }
        }
    }

    cf_lock();
    g_cf_live = l;
    g_cf_stop = 0;
    cf_unlock();
    HANDLE thread = CreateThread(NULL, 0u, cf_live_thread, l, 0u, NULL);
    if (!thread) {
        cf_lock();
        if (g_cf_live == l) g_cf_live = NULL;
        cf_unlock();
        cf_free_live(l);
        return 0u;
    }
    cf_lock();
    g_cf_thread = thread;
    cf_unlock();
    return 1u;
}

uint64_t switchblade_mac_confetti_fire(
    uint64_t host,
    const ConfettiParticle *particles,
    uint64_t particle_count,
    const ConfettiUniforms *uniforms,
    uint64_t uniform_count
) {
    if (host == 0u || !particles || particle_count == 0u || !uniforms || uniform_count == 0u) return 0u;
    ConfettiUniforms u = uniforms[0];
    if (!(u.viewport_w > 1.0f) || !(u.viewport_h > 1.0f) || !(u.total_s > 0.0f)) return 0u;
    if (u.total_s > CF_MAX_TOTAL_S) u.total_s = CF_MAX_TOTAL_S;
    if (particle_count > CF_MAX_INSTANCES) particle_count = CF_MAX_INSTANCES;

    if ((u.flags & CF_FLAG_PROOF) != 0u) {
        // A proof draws one frozen frame over the offscreen target; never open a window for it.
        if (ui_win_is_live_host(host)) return 0u;
        uint32_t tw = 0u, th = 0u;
        if (!cf_texture_size(&u, &tw, &th)) return 0u;
        float *canvas = (float *)malloc((size_t)tw * th * 4u * sizeof(float));
        float *field = (float *)malloc((size_t)tw * th * 2u * sizeof(float));
        uint8_t *bgra = (uint8_t *)malloc((size_t)tw * th * 4u);
        uint64_t ok = 0u;
        if (canvas && field && bgra && cf_render(canvas, field, bgra, tw, th, particles, particle_count, &u, true)) {
            if (blood_ui_upload_external_pixels(
                    host, CF_EXTERNAL_SLOT, bgra, (uint64_t)tw * th * 4u,
                    tw, th, (uint64_t)tw * 4u, PixelOrder_Bgra8) != 0u) {
                ok = ui_win_set_post_image(host, CF_EXTERNAL_SLOT, 1u);
            }
        }
        free(canvas); free(field); free(bgra);
        return ok;
    }
    return cf_start_live(host, particles, particle_count, &u);
}

void switchblade_confetti_shutdown(uint64_t host) {
    (void)host;
    cf_stop_live();
}
