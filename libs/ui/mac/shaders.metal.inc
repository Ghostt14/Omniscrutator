// Owned Metal shaders for ui (libs/ui/mac/shaders.metal.inc):
// - Instanced 80-byte QuadInst: continuous squircle corners, crisp 1px borders,
//   Wallace analytical Gaussian box shadows (polynomial erf), rounded clip, Jimenez dither.
// - Instanced 32-byte GlyphInst: CoreText R8 4-subpixel-bin atlas with linear-premultiplied blend,
//   a run in motion moved between pixels by its fractional origin, and BGRA8_sRGB
//   icon/symbol/emoji atlas (icon_fs) sharing glyph_vs.
// - Instanced 64-byte StrokeInst: quadratic Bézier and circle-arc distance fields, an arc-length
//   window with a feathered tail, dashes, and round caps, so a canvas line is one instance.
// - Glass quads (kind 2 a surface, 3 a pill): a smooth outward normal, a top-down wash, a Fresnel edge
//   glow and an inner specular rim lit from above and at the corners.
// - Instanced 64-byte ImageInst: an uploaded RGBA8 texture or an external texture slot stretched over
//   a rect, clipped and tinted.
// - Frosted backdrop: a 9-tap separable Gaussian ping-pong at half-point resolution, laid inside the
//   rounded rect of each QUAD_FROST overlay quad, bent toward its centre at the rim and lit along it.
// QuadInst, GlyphInst, StrokeInst, ImageInst, FrameUniforms and FrostUniforms, with their layout asserts,
// are ui_types.metal.inc, derived from libs/ui/gpu_abi.blood with the same layouts as ui_types.h.
#ifndef UI_TYPES_METAL
#include "ui_types.metal.inc"
#endif
#pragma METAL fp contract(off)

struct QuadVOut {
    float4 pos       [[position]];
    float2 pt;
    uint   iid       [[flat]];
};

// Dual-source output for quad_fs: index(0) is premultiplied color, index(1).a is the
// destination attenuation factor (out = color + dst * (1 - mask.a)). Regular quads set
// mask.a = color.a (standard premul source-over); QUAD_VIBRANCY sets mask.a = fill_cov
// so it punches a true anti-aliased alpha hole even over opaque background quads.
struct QuadFOut {
    float4 color [[color(0), index(0)]];
    float4 mask  [[color(0), index(1)]];
};

static inline QuadFOut quad_over(float4 c) {
    return QuadFOut { c, float4(0.0f, 0.0f, 0.0f, c.a) };
}

static inline float2 to_ndc_pt(float2 pt, float2 viewport_pt) {
    float2 vp = max(viewport_pt, float2(1.0f));
    return float2((pt.x / vp.x) * 2.0f - 1.0f, 1.0f - (pt.y / vp.y) * 2.0f);
}

// Slots in the clip table the host uploads (UI_CLIP_CAP in ui_clips.h / MAX_CLIPS in the hosts).
// A clip index at or past this bound is treated as unclipped here, but the hosts drop it first.
static inline bool clip_reject(float4 c, float2 pt) {
    if (!any(c != 0.0f)) return false;
    return !(c.z > 0.0f) || !(c.w > 0.0f) ||
           pt.x < c.x || pt.x > c.x + c.z ||
           pt.y < c.y || pt.y > c.y + c.w;
}

// Exact 4-corner CSG intersection clip coverage in [0, 1].
// All-zero rect is unclipped (1.0); max(radii) <= 0.01 keeps the exact AABB fast path (0 or 1).
// Inherited radii are never shrunk to the sub-rect, avoiding bleed on short lines/nested clips
// and eliminating midline discontinuities when r_i > min(w, h) * 0.5.
static inline float clip_coverage(ClipRect cr, float2 pt, float aa) {
    float4 c = cr.rect;
    if (!any(c != 0.0f)) return 1.0f;
    float x0 = c.x, y0 = c.y, x1 = c.x + c.z, y1 = c.y + c.w;
    if (!(c.z > 0.0f && c.w > 0.0f && c.z < 1e9f && c.w < 1e9f) ||
        !(pt.x >= x0 && pt.x <= x1 && pt.y >= y0 && pt.y <= y1)) {
        return 0.0f;
    }
    // A tagged page clip carries its original horizontal limits through
    // shaping, even when the run's own ink box is only one digit wide.
    if (cr.radii.w == -1.0f && cr.radii.z > 0.0f) {
        return smoothstep(0.0f, cr.radii.z, pt.x - cr.radii.x)
             * smoothstep(0.0f, cr.radii.z, cr.radii.y - pt.x);
    }
    float tl = (cr.radii.x > 0.01f && cr.radii.x < 1e9f) ? cr.radii.x : 0.0f;
    float tr = (cr.radii.y > 0.01f && cr.radii.y < 1e9f) ? cr.radii.y : 0.0f;
    float br = (cr.radii.z > 0.01f && cr.radii.z < 1e9f) ? cr.radii.z : 0.0f;
    float bl = (cr.radii.w > 0.01f && cr.radii.w < 1e9f) ? cr.radii.w : 0.0f;
    float max_r = max(max(tl, tr), max(br, bl));
    if (max_r <= 0.01f) return 1.0f;
    float2 qbox = float2(max(x0 - pt.x, pt.x - x1), max(y0 - pt.y, pt.y - y1));
    float d = length(max(qbox, float2(0.0f))) + min(max(qbox.x, qbox.y), 0.0f);
    if (tl > 0.0f && pt.x < x0 + tl && pt.y < y0 + tl) d = max(d, length(pt - float2(x0 + tl, y0 + tl)) - tl);
    if (tr > 0.0f && pt.x > x1 - tr && pt.y < y0 + tr) d = max(d, length(pt - float2(x1 - tr, y0 + tr)) - tr);
    if (br > 0.0f && pt.x > x1 - br && pt.y > y1 - br) d = max(d, length(pt - float2(x1 - br, y1 - br)) - br);
    if (bl > 0.0f && pt.x < x0 + bl && pt.y > y1 - bl) d = max(d, length(pt - float2(x0 + bl, y1 - bl)) - bl);
    return clamp(0.5f - d / (2.0f * aa), 0.0f, 1.0f);
}

struct GlyphVOut {
    float4 pos       [[position]];
    float2 uv;
    float2 pt;
    // The pixel's place in the glyph's bitmap, in texels from its top left.
    float2 cell;
    half4  color     [[flat]];
    uint   clip_ix   [[flat]];
    // How far right of and below the pixel grid the glyph sits, 0..1 pixels: zero for text at rest.
    float2 frac      [[flat]];
    float2 size      [[flat]];
    float4 uv_rect   [[flat]];
};


struct StrokeVOut {
    float4 pos      [[position]];
    float2 pt;
    uint   iid      [[flat]];
};

struct ImageVOut {
    float4 pos      [[position]];
    float2 pt;
    float2 uv;
    uint   iid      [[flat]];
};

// Abramowitz & Stegun 7.1.26 polynomial erf (max error < 1.5e-7) for Wallace analytical box shadows.
static inline float poly_erf(float x) {
    float s = sign(x);
    float a = abs(x);
    float t = 1.0f / (1.0f + 0.3275911f * a);
    float y = 1.0f - (((((1.061405429f * t - 1.453152027f) * t) + 1.421413741f) * t - 0.284496736f) * t + 0.254829592f) * t * exp(-a * a);
    return s * y;
}

// Analytical Gaussian-convolved rounded box shadow. Straight edges stay flush with the box
// (half-plane erf at signed distance d); rounded corners add a 3-point tangential Gauss-Hermite
// curvature correction for the corner arc, smoothed into the straight-edge segments.
static inline float shadow_rounded_box(float2 p, float2 half_size, float r, float sigma, bool sharp) {
    float s = max(sigma * 0.5f, 0.5f);
    float inv_s = 1.0f / (1.41421356f * s);
    float2 qa = abs(p);
    // Sharp rectangle: exact separable Wallace convolution across the entire quad.
    if (sharp) {
        float gx = 0.5f * (poly_erf((half_size.x - qa.x) * inv_s) + poly_erf((half_size.x + qa.x) * inv_s));
        float gy = 0.5f * (poly_erf((half_size.y - qa.y) * inv_s) + poly_erf((half_size.y + qa.y) * inv_s));
        return clamp(gx * gy, 0.0f, 1.0f);
    }
    float rad = clamp(r, 0.0f, min(half_size.x, half_size.y));
    float2 q = qa - (half_size - float2(rad));
    float2 qp = max(q, float2(0.0f));
    float d = length(qp) + min(max(q.x, q.y), 0.0f) - rad;
    float base = 0.5f * (1.0f - poly_erf(d * inv_s));
    float delta = 3.0f * s * s / (2.0f * max(rad, 1e-3f));
    float arc = 0.6666667f * base + 0.3333333f * (0.5f * (1.0f - poly_erf((d + delta) * inv_s)));
    float corner_w = 0.0f;
    if (q.x > 0.0f && q.y > 0.0f) {
        corner_w = 1.0f;
    } else if (q.y > 0.0f) {
        corner_w = clamp(0.5f + q.x * (0.5f / s), 0.0f, 1.0f);
    } else if (q.x > 0.0f) {
        corner_w = clamp(0.5f + q.y * (0.5f / s), 0.0f, 1.0f);
    }
    return clamp(mix(base, arc, corner_w), 0.0f, 1.0f);
}

// Apple's continuous corner, the curve CALayer and NSGlassEffectView round a window with: its three
// Béziers per corner fit a p = 2.611 superellipse in a 1.241 r box to within 0.07 pt at r = 22, so a
// QUAD_CONTINUOUS quad's edge and rim follow the native mask instead of crossing it at the corners.
static inline float sdf_continuous(float2 p, float2 half_size, float r) {
    float box = min(r * 1.241f, min(half_size.x, half_size.y));
    float2 q = abs(p) - (half_size - float2(box));
    float2 u = max(q, float2(0.0f)) / max(box, 1e-4f);
    float outer = pow(pow(u.x, 2.611f) + pow(u.y, 2.611f), 1.0f / 2.611f) * box;
    return outer + min(max(q.x, q.y), 0.0f) - box;
}

// Continuous Apple-style squircle SDF: gentle p=2.7 superellipse for cards/panes, blending
// smoothly to a true circular arc (p=2.0) by rad >= 0.95 * min_half so pills/switches stay round.
static inline float sdf_rrect(float2 p, float2 half_size, float r, bool squircle) {
    float min_half = min(half_size.x, half_size.y);
    float rad = min(r, min_half);
    float2 q = abs(p) - (half_size - float2(rad));
    float2 qp = max(q, float2(0.0f));
    float outer;
    if (squircle && rad > 1.5f && rad < min_half * 0.95f && qp.x > 0.0f && qp.y > 0.0f) {
        float ratio = rad / max(min_half, 1e-4f);
        float exp_p = mix(2.7f, 2.0f, smoothstep(0.55f, 0.95f, ratio));
        float2 u = qp / rad;
        outer = pow(pow(u.x, exp_p) + pow(u.y, exp_p), 1.0f / exp_p) * rad;
    } else {
        outer = length(qp);
    }
    return outer + min(max(q.x, q.y), 0.0f) - rad;
}

// Selects the quadrant corner radius for p from (TL, TR, BR, BL) = (x, y, z, w).
static inline float quad_corner_radius(float2 p, half4 radii) {
    half2 pair = (p.x > 0.0f) ? radii.yz : radii.xw;
    return max(float((p.y > 0.0f) ? pair.y : pair.x), 0.0f);
}

// Smoothly interpolates corner radii across the Gaussian blur scale so asymmetric shadows
// remain C1-continuous across sp.x == 0 and sp.y == 0 (exact r when all four corners match).
static inline float shadow_corner_radius(float2 sp, half4 radii, float sigma) {
    float s = max(sigma * 0.5f, 0.5f);
    float tx = smoothstep(-s, s, sp.x);
    float ty = smoothstep(-s, s, sp.y);
    float top_r = mix(max(float(radii.x), 0.0f), max(float(radii.y), 0.0f), tx);
    float bot_r = mix(max(float(radii.w), 0.0f), max(float(radii.z), 0.0f), tx);
    return mix(top_r, bot_r, ty);
}

// Jimenez interleaved gradient noise against 8-bit banding on color ramps.
static inline float ign_dither(float2 pixel_pos) {
    float n = fract(52.9829189f * fract(dot(pixel_pos, float2(0.06711056f, 0.00583715f))));
    return (n - 0.5f) / 255.0f;
}

// Translucent ambient sky wash for the Weather view (QUAD_WEATHER = 8u).
// Requires UI_FLAG_CLIP_INDEX so q.clip carries four full-precision f32 lanes:
//   q.clip   = (seconds, wind_drift, sun_elev, wind)
//   q.radii  = (sun_x, night, moon_phase, cloud)
//   q.border = (rain, snow, fog, storm)
//   q.fill   = (is_light, search_dim, alpha, 1.0)
// Returns straight (rgb, alpha) in linear space; the sRGB attachment encodes on store.
static inline float wx_sat(float x) { return clamp(x, 0.0f, 1.0f); }

static inline float4 wx_scene(float2 p, float4 u_sky, float4 u_wx, float4 u_dyn) {
    float night = wx_sat(u_sky.z);
    float dusk = (1.0f - night) * (1.0f - smoothstep(0.04f, 0.28f, u_sky.x));
    float day = wx_sat(1.0f - night - dusk);
    float cloud = wx_sat(u_wx.x);
    float rain = wx_sat(u_wx.y);
    float snow = wx_sat(u_wx.z);
    float fog = wx_sat(u_wx.w);
    float storm = wx_sat(u_dyn.x);
    float is_light = wx_sat(u_dyn.z);

    float3 sky = day * float3(0.14f, 0.36f, 0.72f)
               + dusk * float3(0.28f, 0.20f, 0.48f)
               + night * float3(0.10f, 0.16f, 0.42f);
    float3 bloom = day * float3(0.88f, 0.70f, 0.44f)
                 + dusk * float3(0.92f, 0.42f, 0.16f)
                 + night * float3(0.46f, 0.56f, 0.84f);

    sky = mix(sky, float3(0.28f, 0.34f, 0.42f), cloud * 0.78f);
    sky = mix(sky, float3(0.36f, 0.40f, 0.45f), fog * 0.65f);
    sky = mix(sky, float3(0.15f, 0.25f, 0.40f), rain * 0.55f);
    sky = mix(sky, float3(0.13f, 0.17f, 0.36f), storm * 0.60f);
    sky = mix(sky, float3(0.46f, 0.58f, 0.74f), snow * 0.65f);
    sky = mix(sky, float3(0.52f, 0.66f, 0.88f), is_light * 0.32f);

    float v = 1.0f - smoothstep(0.0f, 250.0f, p.y);
    v = v * v;
    float2 center = float2(750.0f * clamp(u_sky.y, 0.18f, 0.82f), 14.0f);
    float2 d = (p - center) / float2(340.0f, 155.0f);
    float g = exp(-dot(d, d));
    float clear_k = (1.0f - 0.76f * cloud) * (1.0f - 0.80f * fog) * (1.0f - 0.55f * rain);

    float3 col = mix(sky, bloom, wx_sat(g * 0.62f * clear_k));
    float env = v * (0.68f + 0.48f * g * clear_k);
    float strength = mix(0.085f, 0.080f, is_light);
    float a = strength * mix(1.0f, 0.62f, cloud) * (1.0f - 0.65f * wx_sat(u_dyn.w)) * env;
    return float4(col, a);
}

vertex QuadVOut quad_vs(
    uint vid [[vertex_id]],
    uint iid [[instance_id]],
    device const QuadInst *quads [[buffer(0)]],
    constant FrameUniforms &u    [[buffer(1)]]
) {
    device const QuadInst &q = quads[iid];
    float blur = float(q.shadow.x);
    float dy   = float(q.shadow.y);
    // Only a plain rect casts a shadow: a glass quad keeps its rim light in the shadow lanes.
    float pad  = (q.kind == 0u && blur > 0.01f && float(q.shadow.w) > 0.001f) ? (blur * 2.4f + abs(dy) + 2.0f) : 1.5f;

    float x0 = q.rect.x - pad;
    float y0 = q.rect.y - pad;
    float x1 = q.rect.x + q.rect.z + pad;
    float y1 = q.rect.y + q.rect.w + pad;

    float2 corners[6] = {
        float2(x0, y0), float2(x1, y0), float2(x0, y1),
        float2(x1, y0), float2(x1, y1), float2(x0, y1)
    };
    float2 pt = corners[vid];
    float2 ndc = to_ndc_pt(pt, u.viewport_pt);
    QuadVOut out;
    out.pos = float4(ndc, 0.0f, 1.0f);
    out.pt = pt;
    out.iid = iid;
    return out;
}

// The highlight takes the rim's hue at full brightness: white when the rim is neutral.
static inline float3 glass_hi_tint(half4 second_ink) {
    if (float(second_ink.w) > 0.0005f) {
        float3 unpre = clamp(float3(second_ink.rgb) / max(float(second_ink.w), 0.0005f), float3(0.0f), float3(1.0f));
        float mx = max(max(unpre.r, unpre.g), max(unpre.b, 0.001f));
        return unpre / mx;
    }
    return float3(1.0f);
}

// A C-infinity smooth two-sided outward normal inside the rounded rect (max_rad prevents midline
// steps on asymmetric radii), plus directional weights (top_light, bot_bounce, diag_tl, diag_br).
static inline float2 glass_normal(float2 p, float2 half_sz, float max_rad, thread float4 &dir) {
    float2 k = min(float2(max(max_rad * 1.25f, 12.0f)), max(half_sz * 0.85f, float2(2.0f)));
    float2 d_pos = max(half_sz - p, float2(0.0f));
    float2 d_neg = max(half_sz + p, float2(0.0f));
    float2 raw_n = exp(-d_pos / k) - exp(-d_neg / k);
    float2 n = raw_n / sqrt(dot(raw_n, raw_n) + 0.015f);
    dir = float4(
        clamp(-n.y, 0.0f, 1.0f),
        clamp(n.y, 0.0f, 1.0f),
        pow(clamp(dot(n, normalize(float2(-0.65f, -0.76f))), 0.0f, 1.0f), 2.1f),
        pow(clamp(dot(n, normalize(float2(0.65f, 0.76f))), 0.0f, 1.0f), 2.4f)
    );
    return n;
}

static inline float4 glass_glow_term(
    uint kind, float inset, float fill_cov, float glow_spread, float glow_str,
    float corner_boost, float4 dir, float3 hi_tint
) {
    float fresnel = exp(-inset / (glow_spread * 0.36f)) * fill_cov;
    float dir_w = (kind == 3u)
        ? (0.45f + 0.65f * dir.x)
        : (0.72f + 0.28f * dir.x + 0.14f * dir.y + corner_boost * (0.25f * dir.z + 0.18f * dir.w));
    float g_amt = fresnel * glow_str * dir_w;
    return float4(hi_tint * g_amt, clamp(g_amt * 0.82f, 0.0f, 0.88f));
}

fragment QuadFOut quad_fs(
    QuadVOut in                    [[stage_in]],
    device const QuadInst *quads   [[buffer(0)]],
    constant FrameUniforms &u      [[buffer(1)]],
    device const ClipRect *clips   [[buffer(2)]]
) {
    device const QuadInst &q = quads[in.iid];
    float aa = 0.75f / max(u.scale, 1.0f);
    // Per-instance clip: bit 5 (UI_FLAG_CLIP_INDEX) selects clips[flags >> 16] (rounded);
    // otherwise q.clip is an inline AABB where all-zero is none and zero-area hides the quad.
    float clip_cov = 1.0f;
    if ((q.flags & 32u) != 0u) {
        uint cslot = q.flags >> 16u;
        if (cslot >= 16384u) discard_fragment();
        clip_cov = clip_coverage(clips[cslot], in.pt, aa);
        if (clip_cov <= 0.0005f) discard_fragment();
    } else if (clip_reject(q.clip, in.pt)) {
        discard_fragment();
    }

    if (q.kind == 8u) {
        float4 wx_rad = float4(q.radii);
        float4 wx_brd = float4(q.border);
        float4 wx_fl = float4(q.fill);
        float wx_a = wx_fl.z * clip_cov;
        if (wx_a <= 0.0002f) discard_fragment();
        float4 u_sky = float4(q.clip.z, wx_rad.x, wx_rad.y, wx_rad.z);
        float4 u_wx = float4(wx_rad.w, wx_brd.x, wx_brd.y, wx_brd.z);
        float4 u_dyn = float4(wx_brd.w, q.clip.w, wx_fl.x, wx_fl.y);
        float2 wp = (in.pt - q.rect.xy) * (750.0f / max(q.rect.z, 1.0f));
        float4 res = wx_scene(wp, u_sky, u_wx, u_dyn);
        float out_a = res.a * wx_a;
        if (out_a <= 0.0002f) discard_fragment();
        float dith = ign_dither(in.pos.xy) * min(out_a * 8.0f, 1.0f);
        float3 premul = clamp(res.rgb * out_a + dith, float3(0.0f), float3(1.0f));
        return quad_over(float4(premul, out_a));
    }
    float2 center = q.rect.xy + q.rect.zw * 0.5f;
    float2 half_sz = q.rect.zw * 0.5f;
    float2 p = in.pt - center;
    float rad = quad_corner_radius(p, q.radii);
    float max_rad = max(max(float(q.radii.x), float(q.radii.y)), max(float(q.radii.z), float(q.radii.w)));
    bool squircle = (q.flags & 1u) != 0u;

    float d = (q.flags & 2u) ? sdf_continuous(p, half_sz, rad) : sdf_rrect(p, half_sz, rad, squircle);
    // A window or floating sheet has a dark contact edge and a lighter inner lip.
    // The continuous corner's distance isn't Euclidean: divide by its screen
    // gradient to keep the stroke a pixel wide even at 45 degrees.
    if (q.kind == 6u) {
        float2 slope = float2(dfdx(d), dfdy(d));
        float mag = max(length(slope), 0.5f / u.scale);
        float px = d / mag;
        float cover = saturate(0.5f - px);
        if (cover <= 0.0f) discard_fragment();
        float4 base = float4(q.fill);
        // QUAD_SOFT_TOP: follow the upward-facing curve, fading inward over 2 pt.
        if ((q.flags & 128u) != 0u && px > -24.0f * u.scale) {
            float depth = max(-px - 1.5f, 0.0f) / u.scale;
            float facing = smoothstep(0.0f, 1.0f, -slope.y / mag);
            base = mix(base, float4(1.0f), exp(-depth / 2.0f) * facing * 0.005f);
        }
        if (px <= -2.5f) return quad_over(base * clip_cov);

        float side = 0.5f + 0.5f * slope.y / mag;
        float2 gain = mix(float2(q.border.xz), float2(q.border.yw), side);
        float4 key = float4(q.second_ink) * gain.x;
        float4 lip = float4(q.shadow) * gain.y;
        float outer = saturate(-0.5f - px);
        float inside = saturate(0.5f - px - clamp(u.scale, 1.0f, 2.0f));
        // At 1x the two inks share one pixel. At 2x each gets one.
        float4 edge = key + base * (1.0f - key.a);
        float4 face = lip + base * (1.0f - lip.a);
        float4 single = mix(edge, face, 0.5f);
        float overlap = saturate(2.0f - u.scale);
        float4 col = mix(edge, single, overlap) * (cover - outer)
                   + face * (outer - inside) + base * inside;
        // Core Animation receives encoded, premultiplied pixels. Applying partial
        // coverage in linear light turns the light panel's corner pixels white.
        if (cover < 1.0f && (q.flags & 4u) == 0u) {
            float3 rgb = max(col.rgb / cover, 0.0f);
            float3 v = select(1.055f * pow(rgb, 1.0f / 2.4f) - 0.055f, 12.92f * rgb, rgb <= 0.0031308f) * cover;
            col.rgb = select(pow((v + 0.055f) / 1.055f, 2.4f), v / 12.92f, v <= 0.04045f);
        }
        return quad_over(col * clip_cov);
    }
    // Sharp axis-aligned rectangles (panes, 1px hairlines, scrims) use exact coverage so adjacent
    // opaque panes keep out_col.a == 1.0 with zero translucent AA seams.
    float fill_cov = (max_rad <= 0.01f)
        ? ((abs(p.x) <= half_sz.x && abs(p.y) <= half_sz.y) ? 1.0f : 0.0f)
        : clamp(0.5f - d / (2.0f * aa), 0.0f, 1.0f);

    // A page casts one soft shadow on the exposed part of its parent.
    // shadow.xy = width and ambient dim; shadow.w = contact opacity.
    if (q.kind == 7u) {
        float4 shade = float4(q.shadow);
        float x = saturate(1.0f - (half_sz.x - p.x) / max(shade.x, 1.0f));
        float y = 0.5f + p.y / max(q.rect.w, 1.0f);
        float v = saturate(min(y / 0.055f, (1.0f - y) / 0.075f));
        float fall = 0.035f * saturate(x / 0.25f) + 0.105f * saturate((x - 0.25f) / 0.25f)
                   + 0.22f * saturate((x - 0.50f) / 0.25f)
                   + 0.28f * saturate((x - 0.75f) / 0.16f) + 0.36f * saturate((x - 0.91f) / 0.09f);
        float alpha = mix(shade.y, 1.0f, shade.w * fall) * v * fill_cov * clip_cov;
        return quad_over(float4(0.0f, 0.0f, 0.0f, alpha));
    }

    // Vibrancy hole: punch alpha (or replace with optional translucent tint) via dual-source
    // mask = fill_cov so NSVisualEffectView shines through even over earlier opaque quads.
    if (q.kind == 1u) {
        float vc = fill_cov * clip_cov;
        if (vc <= 0.0005f) discard_fragment();
        return QuadFOut { float4(q.fill) * vc, float4(0.0f, 0.0f, 0.0f, vc) };
    }

    // Radial Gaussian glow (kind 4): rect = center/half-extents, fill = peak premul linear sRGB, shadow.x = sigma.
    if (q.kind == 4u) {
        float2 ur = p / max(half_sz, float2(1e-4f));
        float d2 = dot(ur, ur);
        if (d2 >= 1.0f) discard_fragment();
        float s0 = float(q.shadow.x);
        float sigma = (s0 > 0.01f) ? s0 : 0.45f;
        float k = 0.5f / (sigma * sigma);
        float edge = exp(-k);
        float fall = clamp((exp(-k * d2) - edge) / max(1.0f - edge, 1e-5f), 0.0f, 1.0f) * (1.0f - d2);
        float4 out_col = float4(q.fill) * (fall * clip_cov);
        if (out_col.a <= 0.0005f) discard_fragment();
        out_col.rgb = max(out_col.rgb + ign_dither(in.pos.xy) * out_col.a, float3(0.0f));
        return quad_over(out_col);
    }

    // Glass (kind 2 a surface, kind 3 a pill). border: rim width, glow spread, glow strength;
    // shadow: rim sheen, corner catch-light, top-down wash; second_ink: the rim's light.
    if (q.kind == 2u || q.kind == 3u) {
        if (fill_cov <= 0.0005f) discard_fragment();
        float inset = max(-d, 0.0f);
        float bw = max(float(q.border.x), 0.5f);
        float glow_spread = max(float(q.border.y), 1.0f);
        float glow_str = float(q.border.z);
        float top_sheen = float(q.shadow.x);
        float corner_boost = float(q.shadow.y);
        float wash = float(q.shadow.z);

        float4 dir;
        float2 n = glass_normal(p, half_sz, max_rad, dir);
        float top_light = dir.x;
        float bot_bounce = dir.y;
        float diag_tl = dir.z;
        float diag_br = dir.w;
        float3 hi_tint = glass_hi_tint(q.second_ink);

        float ny = clamp((in.pt.y - q.rect.y) / max(q.rect.w, 1.0f), 0.0f, 1.0f);
        float4 out_col = float4(q.fill) * fill_cov;
        if (wash > 0.0005f) {
            float sheen = exp(-ny * 5.2f) * wash * fill_cov;
            out_col.rgb += hi_tint * sheen;
            out_col.a = clamp(out_col.a + sheen * 0.4f, 0.0f, 1.0f);
        }
        if (glow_str > 0.0005f) {
            float4 gc = glass_glow_term(q.kind, inset, fill_cov, glow_spread, glow_str, corner_boost, dir, hi_tint);
            out_col = gc + out_col * (1.0f - gc.a);
        }
        float inner_cov = clamp(0.5f - (d + bw) / (2.0f * aa), 0.0f, 1.0f);
        float ring = clamp(fill_cov - inner_cov, 0.0f, 1.0f);
        if (ring > 0.0005f && float(q.second_ink.w) > 0.0005f) {
            float rim_w = (q.kind == 3u)
                ? (0.30f + 0.85f * top_light)
                : (0.45f + 0.55f * top_light + 0.25f * bot_bounce + top_sheen * (0.35f * diag_tl + 0.22f * diag_br));
            float4 bc = float4(q.second_ink) * (ring * rim_w);
            // Optional chromatic prism dispersion packed in border.w when QUAD_FROST (bit 4) is unset.
            if ((q.flags & 16u) == 0u && float(q.border.w) > 0.0005f) {
                float prism = float(q.border.w) * ring * (0.35f + 0.65f * (diag_tl + diag_br));
                float3 disp = float3(clamp(-n.x, 0.0f, 1.0f), clamp(abs(n.y), 0.0f, 1.0f) * 0.5f, clamp(n.x, 0.0f, 1.0f));
                bc.rgb += disp * (prism * 0.35f);
            }
            out_col = bc + out_col * (1.0f - clamp(bc.a, 0.0f, 1.0f));
        }
        out_col *= clip_cov;
        if (out_col.a <= 0.0005f) discard_fragment();
        float gdith = ign_dither(in.pos.xy);
        out_col.rgb = max(out_col.rgb + gdith * out_col.a, float3(0.0f));
        return quad_over(out_col);
    }

    // Rounded 2-stop linear gradient (kind 5): fill -> second_ink, shadow.x > 0.5 vertical,
    // border.x + shadow.y optional inner rim.
    if (q.kind == 5u) {
        if (fill_cov <= 0.0005f) discard_fragment();
        float t = (float(q.shadow.x) > 0.5f)
            ? clamp((in.pt.y - q.rect.y) / max(q.rect.w, 1.0f), 0.0f, 1.0f)
            : clamp((in.pt.x - q.rect.x) / max(q.rect.z, 1.0f), 0.0f, 1.0f);
        float4 out_col = mix(float4(q.fill), float4(q.second_ink), t) * fill_cov;
        float bw = float(q.border.x);
        float rim_a = float(q.shadow.y);
        if (bw > 0.01f && rim_a > 0.001f) {
            float inner_cov = clamp(0.5f - (d + bw) / (2.0f * aa), 0.0f, 1.0f);
            float ring = clamp(fill_cov - inner_cov, 0.0f, 1.0f);
            float ra = clamp(rim_a * ring, 0.0f, 1.0f);
            out_col = float4(ra, ra, ra, ra) + out_col * (1.0f - ra);
        }
        out_col *= clip_cov;
        if (out_col.a <= 0.0005f) discard_fragment();
        out_col.rgb = max(out_col.rgb + ign_dither(in.pos.xy) * out_col.a, float3(0.0f));
        return quad_over(out_col);
    }

    // 1. Wallace analytical Gaussian box shadow (drawn outside/behind box).
    float4 out_col = float4(0.0f);
    float blur = float(q.shadow.x);
    float sh_alpha = float(q.shadow.w);
    bool has_shadow = blur > 0.01f && sh_alpha > 0.001f;
    if (has_shadow) {
        float2 sp = p - float2(0.0f, float(q.shadow.y));
        float sh = shadow_rounded_box(sp, half_sz, shadow_corner_radius(sp, q.radii, blur), blur, max_rad <= 0.01f) * sh_alpha;
        // Premultiplied black shadow.
        out_col = float4(0.0f, 0.0f, 0.0f, sh);
    }

    // 2. Interior fill composited over shadow (premultiplied source-over).
    float4 fc = float4(q.fill) * fill_cov;
    out_col = fc + out_col * (1.0f - fc.a);

    // 3. Crisp inner 1px border ring.
    float bw = float(q.border.x);
    if (bw > 0.01f && float(q.second_ink.w) > 0.001f) {
        float inner_d = d + bw;
        float inner_cov = clamp(0.5f - inner_d / (2.0f * aa), 0.0f, 1.0f);
        float ring = clamp(fill_cov - inner_cov, 0.0f, 1.0f);
        float4 bc = float4(q.second_ink) * ring;
        out_col = bc + out_col * (1.0f - bc.a);
    }

    out_col *= clip_cov;
    if (out_col.a <= 0.0005f) discard_fragment();
    // A constant fill has no ramp to band. In dark sRGB a half-step of linear
    // noise can span several code values, even across a perfectly flat pane.
    if (has_shadow && fc.a < 1.0f) {
        out_col.rgb = max(out_col.rgb + ign_dither(in.pos.xy) * out_col.a, float3(0.0f));
    }
    return quad_over(out_col);
}

static inline float cross2(float2 a, float2 b) { return a.x * b.y - a.y * b.x; }

static inline float tri_edge_cov(float d, float2 e, float sgn, float aa, bool sharp) {
    if (!sharp) return clamp(0.5f + d / (2.0f * aa), 0.0f, 1.0f);
    float2 dir = e * sgn;
    bool tl = (dir.y < 0.0f) || (dir.y == 0.0f && dir.x > 0.0f);
    return (d > 0.0f || (d == 0.0f && tl)) ? 1.0f : 0.0f;
}

// One 64-byte Gouraud-shaded triangle over its padded bounding quad for analytical edge AA.
vertex QuadVOut tri_vs(
    uint vid [[vertex_id]], uint iid [[instance_id]],
    device const TriInst *tris [[buffer(0)]], constant FrameUniforms &u [[buffer(1)]]
) {
    device const TriInst &t = tris[iid];
    float2 lo = min(t.a, min(t.b, t.c)) - 1.5f, hi = max(t.a, max(t.b, t.c)) + 1.5f;
    float2 c[6] = { { lo.x, lo.y }, { hi.x, lo.y }, { lo.x, hi.y }, { hi.x, lo.y }, { hi.x, hi.y }, { lo.x, hi.y } };
    float2 pt = c[vid];
    float2 ndc = to_ndc_pt(pt, u.viewport_pt);
    return QuadVOut { float4(ndc, 0.0f, 1.0f), pt, iid };
}

fragment float4 tri_fs(
    QuadVOut in                  [[stage_in]],
    device const TriInst *tris   [[buffer(0)]],
    constant FrameUniforms &u    [[buffer(1)]],
    device const ClipRect *clips [[buffer(2)]]
) {
    device const TriInst &t = tris[in.iid];
    float aa = 0.75f / max(u.scale, 1.0f);
    float clip_cov = 1.0f;
    uint cix = t.meta.x;
    if (cix != 0xFFFFFFFFu && cix < 16384u) {
        clip_cov = clip_coverage(clips[cix], in.pt, aa);
        if (clip_cov <= 0.0005f) discard_fragment();
    }
    float2 e0 = t.b - t.a, e1 = t.c - t.b, e2 = t.a - t.c;
    float area2 = cross2(e0, t.c - t.a);
    if (abs(area2) < 1e-5f) discard_fragment();
    float sgn = area2 >= 0.0f ? 1.0f : -1.0f;
    uint fl = t.meta.y;
    float c0 = tri_edge_cov(sgn * cross2(e0, in.pt - t.a) / max(length(e0), 1e-5f), e0, sgn, aa, (fl & 8u) != 0u);
    float c1 = tri_edge_cov(sgn * cross2(e1, in.pt - t.b) / max(length(e1), 1e-5f), e1, sgn, aa, (fl & 16u) != 0u);
    float c2 = tri_edge_cov(sgn * cross2(e2, in.pt - t.c) / max(length(e2), 1e-5f), e2, sgn, aa, (fl & 32u) != 0u);
    float cov = min(c0, min(c1, c2)) * clip_cov;
    if (cov <= 0.0005f) discard_fragment();
    float wa = cross2(e1, in.pt - t.b) / area2;
    float wc = cross2(e0, in.pt - t.a) / area2;
    float3 w = max(float3(wa, 1.0f - wa - wc, wc), float3(0.0f));
    w /= max(w.x + w.y + w.z, 1e-6f);
    float4 col = (float4(t.ink_a) * w.x + float4(t.ink_b) * w.y + float4(t.ink_c) * w.z) * cov;
    if (col.a <= 0.0005f) discard_fragment();
    col.rgb = max(col.rgb + ign_dither(in.pos.xy) * col.a, float3(0.0f));
    return col;
}

vertex GlyphVOut glyph_vs(
    uint vid [[vertex_id]],
    uint iid [[instance_id]],
    device const GlyphInst *glyphs [[buffer(0)]],
    constant FrameUniforms &u      [[buffer(1)]],
    constant float2 &proj_px       [[buffer(4)]]
) {
    device const GlyphInst &g = glyphs[iid];
    // Text at rest and every icon sit on whole pixels, where px0 is g.pos and frac and grow are
    // zero. A run in motion (TextRun.shift) sits between pixels: its quad stays on the grid, a
    // pixel wider and taller, and glyph_fs moves the coverage by frac inside it.
    float2 px0 = floor(g.pos);
    float2 frac = g.pos - px0;
    float2 grow = ceil(frac);
    float2 sz  = float2(g.size);
    float2 uv0 = float2(g.uv_pos);
    float2 uvs = float2(g.uv_size);

    float2 offs[6] = {
        float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(0.0f, 1.0f),
        float2(1.0f, 0.0f), float2(1.0f, 1.0f), float2(0.0f, 1.0f)
    };
    float2 o = offs[vid];
    float2 cell = o * (sz + grow);
    // Only moving number reels need space for the shutter's vertical support.
    if ((g.clip_ix & 0xC000u) == 0x4000u) {
        float sigma = float((g.clip_ix >> 16) & 0x3FFFu) / 256.0f;
        cell.y += (o.y * 2.0f - 1.0f) * ceil(3.0f * sigma);
    }
    float2 px = px0 + cell;
    float2 pt = px / max(u.scale, 1e-4f);
    // Project pixel-snapped glyph and icon quads against proj_px (the active target's pixel size
    // across ordinary rounding mismatches, or viewport_pt * scale on capped/divergent axes) so
    // nearest-sampled glyph texels stay 1:1 without dropping or duplicating rows or columns.
    float2 ndc = to_ndc_pt(px, proj_px);
    GlyphVOut out;
    out.pos = float4(ndc, 0.0f, 1.0f);
    out.uv = uv0 + (o * uvs + (cell - o * sz) * (uvs / max(sz, float2(1.0f))));
    out.pt = pt;
    out.cell = cell;
    out.color = g.color;
    out.clip_ix = g.clip_ix;
    out.frac = frac;
    out.size = sz;
    out.uv_rect = float4(uv0, uvs);
    return out;
}

static inline float txb_srgb_encode(float l) {
    return (l <= 0.0031308f) ? (l * 12.92f) : (1.055f * pow(max(l, 0.0031308f), 1.0f / 2.4f) - 0.055f);
}

static inline float txb_srgb_decode(float c) {
    return (c <= 0.04045f) ? (c / 12.92f) : pow(max(c + 0.055f, 0.09545f) / 1.055f, 2.4f);
}

static inline float txb_srgb_cov(float a, float ink_lin, float ink_srgb, float bg_srgb) {
    float bg_lin = txb_srgb_decode(bg_srgb);
    float denom = ink_lin - bg_lin;
    if (abs(denom) < 0.02f) return a;
    float target_lin = txb_srgb_decode(mix(bg_srgb, ink_srgb, a));
    return saturate((target_lin - bg_lin) / denom);
}

// Linear-light *_sRGB coverage transfer: analytically solves (1 - b) * bg_lin + b * ink_lin =
// srgb_decode(mix(bg_srgb, ink_srgb, a)) so hardware linear blending matches CoreGraphics sRGB
// stem weight on both light backdrops (pol == 1, bg_srgb = 0.94) and dark backdrops (pol == 2,
// bg_srgb = 0.06), including shared mid-luminance inks (#73787F) and theme accents.
static inline float txb_text_coverage(float cov, float luminance, uint pol) {
    float a = saturate(cov);
    float ink_lin = saturate(luminance);
    float ink_srgb = txb_srgb_encode(ink_lin);
    if (pol == 1u) return txb_srgb_cov(a, ink_lin, ink_srgb, 0.94f);
    if (pol == 2u) return txb_srgb_cov(a, ink_lin, ink_srgb, 0.06f);
    float t = smoothstep(0.35f, 0.65f, ink_srgb);
    return mix(txb_srgb_cov(a, ink_lin, ink_srgb, 0.94f), txb_srgb_cov(a, ink_lin, ink_srgb, 0.06f), t);
}

// Shared glyph fragment body. Ordinary text uses glyph_fs_plain (ReelBlur = false) so the
// 17-tap rolling-digit blur loop compiles out completely without runtime function-constant
// specialization overhead; glyph_fs keeps ReelBlur = true for moving number reels.
template <bool ReelBlur>
static inline float4 glyph_fs_impl(
    GlyphVOut in,
    constant FrameUniforms &u,
    texture2d<float> atlas,
    device const ClipRect *clips
) {
    float coverage_scale = 1.0f;
    // Bits 0..15 select one of MAX_CLIPS (0xFFFF = none); bits 16..29 carry a 14-bit vertical
    // edge feather in 1/64 pt; bits 30..31 carry backdrop polarity (0/3 auto, 1 light, 2 dark).
    uint pol = in.clip_ix >> 30;
    bool drum = (in.clip_ix & 0xC000u) == 0x4000u;
    uint slot = in.clip_ix & (drum ? 0x3FFFu : 0xFFFFu);
    float sigma = 0.0f;
    if (slot < 16384u) {
        ClipRect cr = clips[slot];
        float aa = 0.75f / max(u.scale, 1.0f);
        float cc = clip_coverage(cr, in.pt, aa);
        if (cc <= 0.0005f) discard_fragment();
        coverage_scale = cc;
        float4 box = cr.rect;
        uint feather = (in.clip_ix >> 16) & 0x3FFFu;
        if (drum) {
            float v = (in.pt.y - box.y) / max(box.w, 1.0f);
            coverage_scale *= pow(smoothstep(0.02f, 0.31f, min(v, 1.0f - v)), 1.65f);
            sigma = float(feather) / 256.0f;
        } else if (feather != 0u) {
            float edge = min(in.pt.y - box.y, box.y + box.w - in.pt.y);
            coverage_scale *= saturate(edge * (64.0f / float(feather)));
        }
    }
    // Keep every tap strictly inside the glyph's own [uv0, uv0 + uvs) texel rectangle so edge
    // interpolation on non-1:1 drawables can never sample the uncleared atlas gutter.
    constexpr sampler s(mag_filter::nearest, min_filter::nearest, address::clamp_to_edge);
    float2 texel = 1.0f / float2(atlas.get_width(), atlas.get_height());
    float2 half_texel = 0.5f * texel;
    float2 uv_min = in.uv_rect.xy + half_texel;
    float2 uv_max = max(uv_min, in.uv_rect.xy + in.uv_rect.zw - half_texel);
    float cov = 0.0f;
    if (ReelBlur && sigma > 0.0f) {
        // Only advancing number reels enter this path. Sample Gaussian
        // coverage along the direction of travel, before the stationary
        // drum mask. Clamp every tap to the glyph's transparent atlas rim.
        constexpr sampler smoothAtlas(mag_filter::linear, min_filter::linear, address::clamp_to_edge);
        float2 base = in.uv_rect.xy;
        float2 cell = in.cell - in.frac;
        float sum = 0.0f;
        // Dense, symmetric taps keep fast strokes continuous. Constant
        // weights normalize to unit coverage, including the center sample.
        for (int k = -8; k <= 8; ++k) {
            float z = 0.375f * float(k);
            float2 tap = cell + float2(0.0f, z * sigma);
            tap = clamp(tap, float2(0.5f), in.size - 0.5f);
            sum += exp(-0.5f * z * z) * atlas.sample(smoothAtlas, clamp(base + tap * texel, uv_min, uv_max)).r;
        }
        cov = sum * 0.14980486f;
    } else if (in.frac.x > 0.0f || in.frac.y > 0.0f) {
        // The glyph is frac of a pixel right of and below this pixel grid, so each pixel takes its
        // own texel and the ones to the left and above, weighted by frac: the bitmap moved by a
        // fraction of a pixel. A texel outside the glyph's own bitmap counts as empty, whatever
        // the atlas holds there.
        float2 uv_step = in.uv_rect.zw / max(in.size, float2(1.0f));
        float2 here = float2(in.cell < in.size);
        float2 back = step(float2(1.0f), in.cell);
        float c00 = (here.x * here.y > 0.0f)
            ? atlas.sample(s, clamp(in.uv, uv_min, uv_max)).r : 0.0f;
        float c10 = (in.frac.x > 0.0f && back.x * here.y > 0.0f)
            ? atlas.sample(s, clamp(in.uv - float2(uv_step.x, 0.0f), uv_min, uv_max)).r : 0.0f;
        float c01 = (in.frac.y > 0.0f && here.x * back.y > 0.0f)
            ? atlas.sample(s, clamp(in.uv - float2(0.0f, uv_step.y), uv_min, uv_max)).r : 0.0f;
        float c11 = (in.frac.x > 0.0f && in.frac.y > 0.0f && back.x * back.y > 0.0f)
            ? atlas.sample(s, clamp(in.uv - uv_step, uv_min, uv_max)).r : 0.0f;
        cov = mix(mix(c00, c10, in.frac.x), mix(c01, c11, in.frac.x), in.frac.y);
    } else {
        cov = atlas.sample(s, clamp(in.uv, uv_min, uv_max)).r;
    }
    if (cov <= 0.002f) discard_fragment();
    // Unpremultiply the linear run colour to judge polarity, then apply polarity-aware coverage.
    float4 lin = float4(in.color);
    float alpha = max(lin.a, 1e-6f);
    float luminance = saturate(dot(lin.rgb / alpha, float3(0.2126f, 0.7152f, 0.0722f)));
    float boosted = txb_text_coverage(cov, luminance, pol) * coverage_scale;
    if (boosted <= 0.002f) discard_fragment();
    return lin * boosted;
}

fragment float4 glyph_fs(
    GlyphVOut in                  [[stage_in]],
    constant FrameUniforms &u     [[buffer(1)]],
    texture2d<float> atlas        [[texture(0)]],
    device const ClipRect *clips  [[buffer(2)]]
) {
    return glyph_fs_impl<true>(in, u, atlas, clips);
}

fragment float4 glyph_fs_plain(
    GlyphVOut in                  [[stage_in]],
    constant FrameUniforms &u     [[buffer(1)]],
    texture2d<float> atlas        [[texture(0)]],
    device const ClipRect *clips  [[buffer(2)]]
) {
    return glyph_fs_impl<false>(in, u, atlas, clips);
}

// One icon instance from the BGRA8_sRGB icon atlas, positioned by glyph_vs: positive color.a tints
// an alpha-mask symbol with linear-premultiplied color; negative color.a scales a full-color icon's
// opacity by -color.a; zero draws the premultiplied BGRA8 texel at full opacity.
fragment float4 icon_fs(
    GlyphVOut in                  [[stage_in]],
    constant FrameUniforms &u     [[buffer(1)]],
    texture2d<float> icon_atlas   [[texture(0)]],
    device const ClipRect *clips  [[buffer(2)]]
) {
    float clip_cov = 1.0f;
    if (in.clip_ix != 0xFFFFFFFFu && in.clip_ix < 16384u) {
        float aa = 0.75f / max(u.scale, 1.0f);
        clip_cov = clip_coverage(clips[in.clip_ix], in.pt, aa);
        if (clip_cov <= 0.0005f) discard_fragment();
    }
    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);
    float4 tex = icon_atlas.sample(s, in.uv);
    if (tex.a <= 0.002f) discard_fragment();
    float4 tint = float4(in.color);
    if (tint.a > 0.001f) {
        return tint * (tex.a * clip_cov);
    }
    float op = tint.a < -0.001f ? -tint.a : 1.0f;
    return tex * (op * clip_cov);
}

// One stroke instance covers its curve's bounding box plus a point of feather; the fragment shader
// keeps only what lies within half_width of the centre line and inside the arc window.
vertex StrokeVOut stroke_vs(
    uint vid [[vertex_id]],
    uint iid [[instance_id]],
    device const StrokeInst *strokes [[buffer(0)]],
    constant FrameUniforms &u      [[buffer(1)]]
) {
    device const StrokeInst &s = strokes[iid];
    float pad = float(s.end_w.z) + 2.0f;
    float2 lo;
    float2 hi;
    if (s.meta.w == 2u) {
        float2 c = s.ctrl.xy;
        float r = float(s.end_w.x) + pad;
        lo = c - r;
        hi = c + r;
    } else {
        float2 p0 = s.ctrl.xy;
        float2 p1 = s.ctrl.zw;
        float2 p2 = s.end_w.xy;
        lo = min(p0, min(p1, p2)) - pad;
        hi = max(p0, max(p1, p2)) + pad;
    }
    float2 corners[6] = {
        float2(lo.x, lo.y), float2(hi.x, lo.y), float2(lo.x, hi.y),
        float2(hi.x, lo.y), float2(hi.x, hi.y), float2(lo.x, hi.y)
    };
    float2 pt = corners[vid];
    float2 ndc = to_ndc_pt(pt, u.viewport_pt);
    StrokeVOut out;
    out.pos = float4(ndc, 0.0f, 1.0f);
    out.pt = pt;
    out.iid = iid;
    return out;
}

// The t on a quadratic Bézier nearest p, by five Newton steps from the midpoint.
static inline float bezier_t(float2 p, float2 p0, float2 p1, float2 p2) {
    float t = 0.5f;
    for (int i = 0; i < 5; i++) {
        float u = 1.0f - t;
        float2 b = u * u * p0 + 2.0f * u * t * p1 + t * t * p2;
        float2 db = 2.0f * u * (p1 - p0) + 2.0f * t * (p2 - p1);
        t = clamp(t - dot(b - p, db) / (dot(db, db) + 1e-5f), 0.0f, 1.0f);
    }
    return t;
}

fragment float4 stroke_fs(
    StrokeVOut in                    [[stage_in]],
    device const StrokeInst *strokes [[buffer(0)]],
    constant FrameUniforms &u        [[buffer(1)]],
    device const ClipRect *clips     [[buffer(2)]]
) {
    device const StrokeInst &s = strokes[in.iid];
    float aa = 0.75f / max(u.scale, 1.0f);
    float clip_cov = 1.0f;
    uint cix = s.meta.x;
    if (cix != 0xFFFFFFFFu && cix < 16384u) {
        clip_cov = clip_coverage(clips[cix], in.pt, aa);
        if (clip_cov <= 0.0005f) discard_fragment();
    }
    float hw = float(s.end_w.z);
    float len = float(s.end_w.w);
    float2 p = in.pt;
    float s0 = float(s.arc.x);
    float s1 = float(s.arc.y);
    float feather = float(s.arc.z);
    float d;
    float t;
    if (s.meta.w == 2u) {
        // Where p falls along the swept angle, as a fraction of the sweep. Wrapping forward into
        // [0, 2*pi), or back into (-2*pi, 0] when the sweep runs the other way, keeps a sweep past
        // 180 degrees whole: rounding to the nearest full turn folds anything wider than a half
        // circle back on itself and cuts its far side off.
        float2 c = s.ctrl.xy;
        float2 v = p - c;
        d = abs(length(v) - float(s.end_w.x));
        float a0 = s.ctrl.z;
        float sweep = s.ctrl.w - a0;
        float ang = (dot(v, v) < 1e-12f) ? a0 : atan2(v.y, v.x);
        float rel = fmod(ang - a0, 6.2831853f);
        if (sweep >= 0.0f) {
            if (rel < 0.0f) rel += 6.2831853f;
        } else if (rel > 0.0f) {
            rel -= 6.2831853f;
        }
        t = (sweep == 0.0f) ? 0.0f : rel / sweep;
        // A sector has four softly rounded corners, not two semicircular caps.
        // Work in points normal to the circle and tangent to it. The cut edges
        // get the same pixel coverage as the radial edges, including at 12:00.
        if (s.end_w.y > 0.0f) {
            aa = 1.15f / max(u.scale, 1.0f);
            if (abs(sweep) < 6.28318f) {
                float along = abs(rel - 0.5f * sweep);
                along = min(along, 6.2831853f - along);
                float cut = (along - 0.5f * abs(sweep)) * length(v) + float(s.arc.w);
                float corner = s.end_w.y;
                float2 q = float2(d - hw, cut) + corner;
                d = hw + length(max(q, float2(0.0f))) + min(max(q.x, q.y), 0.0f) - corner;
            }
            t = 0.5f; // The signed distance already clips both ends.
        }
    } else {
        float2 p0 = s.ctrl.xy;
        float2 p1 = s.ctrl.zw;
        float2 p2 = s.end_w.xy;
        t = bezier_t(p, p0, p1, p2);
        float mu = 1.0f - t;
        float2 b = mu * mu * p0 + 2.0f * mu * t * p1 + t * t * p2;
        d = length(p - b);
    }
    // A round cap is a disc of the half width at each end of the visible window, so its distance
    // folds in before the window discards anything: a sliced line and a ring alike keep a clean
    // round end instead of a butt cut, and only the ends the window actually shows get a cap.
    if ((s.meta.z & 1u) != 0u) {
        float2 e0;
        float2 e1;
        if (s.meta.w == 2u) {
            float2 c = s.ctrl.xy;
            float r = float(s.end_w.x);
            float a0 = s.ctrl.z;
            float sweep = s.ctrl.w - a0;
            e0 = c + r * float2(cos(a0 + sweep * s0), sin(a0 + sweep * s0));
            e1 = c + r * float2(cos(a0 + sweep * s1), sin(a0 + sweep * s1));
        } else {
            float2 p0 = s.ctrl.xy;
            float2 p1 = s.ctrl.zw;
            float2 p2 = s.end_w.xy;
            float u0 = 1.0f - s0;
            float u1 = 1.0f - s1;
            e0 = u0 * u0 * p0 + 2.0f * u0 * s0 * p1 + s0 * s0 * p2;
            e1 = u1 * u1 * p0 + 2.0f * u1 * s1 * p1 + s1 * s1 * p2;
        }
        float d0 = length(p - e0);
        float d1 = length(p - e1);
        float cap_d = min(d0, d1);
        if (t < s0 || t > s1) {
            if (cap_d > hw + aa) discard_fragment();
            d = cap_d;
            t = (d0 <= d1) ? s0 : s1;
        } else {
            d = min(d, cap_d);
        }
    } else {
        if (t < s0 || t > s1) discard_fragment();
        if (s.meta.w != 2u) {
            float2 p0 = s.ctrl.xy;
            float2 p1 = s.ctrl.zw;
            float2 p2 = s.end_w.xy;
            if (s0 <= 0.0f && t <= 0.0f) {
                float2 tg0 = p1 - p0;
                if (dot(tg0, tg0) < 1e-8f) tg0 = p2 - p0;
                if (dot(p - p0, tg0) < 0.0f) discard_fragment();
            }
            if (s1 >= 1.0f && t >= 1.0f) {
                float2 tg1 = p2 - p1;
                if (dot(tg1, tg1) < 1e-8f) tg1 = p2 - p0;
                if (dot(p - p2, tg1) > 0.0f) discard_fragment();
            }
        }
    }
    float cov = clamp((hw + 0.5f * aa - d) / max(aa, 1e-4f), 0.0f, 1.0f) * clip_cov;
    if (cov <= 0.002f) discard_fragment();
    float fade = 1.0f;
    if (feather > 0.01f) {
        float span = max(len * u.scale, 1e-3f);
        fade = clamp((t - s0) * span / feather, 0.0f, 1.0f);
        fade = fade * fade;
    }
    float period = float(s.arc.w);
    if ((s.meta.z & 16u) != 0u && period > 0.01f) {
        float duty = float(s.meta.y) / 255.0f;
        if (fract(t * len / period) > duty) discard_fragment();
    }
    float4 ink = float4(s.ink);
    float a = ink.a * cov * fade;
    if (a <= 0.0005f) discard_fragment();
    float dith = ign_dither(in.pos.xy);
    return float4(max(ink.rgb * cov * fade + dith * a, float3(0.0f)), a);
}

// One image instance is its rect as two triangles, its texture coordinates spread across it.
vertex ImageVOut image_vs(
    uint vid [[vertex_id]],
    uint iid [[instance_id]],
    device const ImageInst *images [[buffer(0)]],
    constant FrameUniforms &u      [[buffer(1)]]
) {
    device const ImageInst &m = images[iid];
    float2 offs[6] = {
        float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(0.0f, 1.0f),
        float2(1.0f, 0.0f), float2(1.0f, 1.0f), float2(0.0f, 1.0f)
    };
    float2 o = offs[vid];
    float2 pt = m.rect.xy + o * m.rect.zw;
    float2 ndc = to_ndc_pt(pt, u.viewport_pt);
    ImageVOut out;
    out.pos = float4(ndc, 0.0f, 1.0f);
    out.pt = pt;
    out.uv = mix(m.uv.xy, m.uv.zw, o);
    out.iid = iid;
    return out;
}

// The texture holds sRGB texels the sampler reads back linear, straight alpha unless bit 0 of
// `texels` says an external texture's are premultiplied already. Bit 1 marks sRGB primaries
// (blood_ui_image uploads) converted to the Display P3 render target via the CSS Color 4 D65
// matrix before premultiplying and tinting.
fragment float4 image_fs(
    ImageVOut in                   [[stage_in]],
    device const ImageInst *images [[buffer(0)]],
    constant uint &texels          [[buffer(1)]],
    device const ClipRect *clips   [[buffer(2)]],
    constant FrameUniforms &u      [[buffer(3)]],
    texture2d<float> tex           [[texture(0)]]
) {
    device const ImageInst &m = images[in.iid];
    float clip_cov = 1.0f;
    if ((m.flags & 32u) != 0u) {
        uint cslot = m.flags >> 16u;
        if (cslot >= 16384u) discard_fragment();
        clip_cov = clip_coverage(clips[cslot], in.pt, 0.75f / max(u.scale, 1.0f));
        if (clip_cov <= 0.0005f) discard_fragment();
    } else if (clip_reject(m.clip, in.pt)) {
        discard_fragment();
    }
    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);
    float4 c = tex.sample(s, in.uv);
    if ((texels & 2u) != 0u) {
        c.rgb = float3(
            0.8224620f * c.r + 0.1775380f * c.g,
            0.0331942f * c.r + 0.9668058f * c.g,
            0.0170826f * c.r + 0.0723974f * c.g + 0.9105199f * c.b
        );
    }
    float4 pm = (texels & 1u) != 0u ? c : float4(c.rgb * c.a, c.a);
    float4 out_col = pm * float4(m.tint) * clip_cov;
    if (out_col.a <= 0.0005f) discard_fragment();
    return out_col;
}

// Frosted backdrop. vs_fullscreen covers the target with one triangle; fs_blur is one direction of a
// 9-tap separable Gaussian whose taps are texel_step apart, so six ping-pong passes at three spacings
// (horizontal then vertical each) on half-point (quarter-Retina) targets give a wide, smooth blur. The
// source is linear-premultiplied, so the blur is too.
struct FullscreenVOut {
    float4 pos [[position]];
    float2 uv;
};

constant float BLUR_WEIGHTS[5] = { 0.2270270270f, 0.1945945946f, 0.1216216216f, 0.0540540541f, 0.0162162162f };

vertex FullscreenVOut vs_fullscreen(uint vid [[vertex_id]]) {
    float2 p = float2(float((vid << 1u) & 2u), float(vid & 2u));
    FullscreenVOut out;
    out.pos = float4(p * 2.0f - 1.0f, 0.0f, 1.0f);
    out.uv = float2(p.x, 1.0f - p.y);
    return out;
}

fragment float4 fs_blur(
    FullscreenVOut in            [[stage_in]],
    texture2d<float> src         [[texture(0)]],
    constant float2 &texel_step  [[buffer(0)]]
) {
    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);
    float4 acc = src.sample(s, in.uv) * BLUR_WEIGHTS[0];
    for (uint i = 1u; i < 5u; i++) {
        float2 o = texel_step * float(i);
        acc += (src.sample(s, in.uv + o) + src.sample(s, in.uv - o)) * BLUR_WEIGHTS[i];
    }
    return acc;
}

struct FrostedVOut {
    float4 pos [[position]];
    float2 pt;
};

// Dual-source output: color(0) index(0) is the frosted color at coverage k, index(1) carries the
// blurred alpha so the alpha channel blends to mix(dst.a, blurred.a, k) instead of saturating to opaque.
struct FrostedFOut {
    float4 color  [[color(0), index(0)]];
    float4 source [[color(0), index(1)]];
};

vertex FrostedVOut vs_frosted(
    uint vid [[vertex_id]],
    constant FrostUniforms &f [[buffer(0)]]
) {
    float2 lo = f.rect.xy - 1.0f;
    float2 hi = f.rect.xy + f.rect.zw + 1.0f;
    float2 corners[6] = {
        float2(lo.x, lo.y), float2(hi.x, lo.y), float2(lo.x, hi.y),
        float2(hi.x, lo.y), float2(hi.x, hi.y), float2(lo.x, hi.y)
    };
    float2 pt = corners[vid];
    FrostedVOut out;
    out.pos = float4(to_ndc_pt(pt, f.viewport_pt), 0.0f, 1.0f);
    out.pt = pt;
    return out;
}

static inline float scroll_depth(float y, constant FrostUniforms &f) {
    float t = saturate((y - f.rect.y) / f.rect.w);
    return ((f.squircle >> 1u) & 3u) == 2u ? 1.0f - t : t;
}

static inline float4 scroll_filter(texture2d<float> src, constant FrostUniforms &f,
                                   float2 pt, bool vertical) {
    constexpr sampler s(filter::linear, address::clamp_to_edge);
    float t = scroll_depth(pt.y, f);
    bool chrome = f.rect.w > 28.0f;
    float radius_pt = chrome ? 14.0f * smoothstep(0.0f, 0.74f, t)
                             : 8.0f * smoothstep(0.0f, 0.78f, t);
    float2 size = float2(src.get_width(), src.get_height());
    float2 axis = vertical ? float2(0, 1) : float2(1, 0);
    float radius = radius_pt * f.alpha * dot(axis, size / f.viewport_pt);
    float2 uv = pt / f.viewport_pt;
    float4 sum = src.sample(s, uv, level(0));
    if (radius <= 1.0f) return sum;

    // Read across the list boundary, but never past a split or into the rim.
    float2 lo = f.rect.xy / f.viewport_pt + 0.5f / size;
    float2 hi = (f.rect.xy + f.rect.zw) / f.viewport_pt - 0.5f / size;
    if (chrome && vertical) {
        lo.y = 8.0f / f.viewport_pt.y;
        hi.y = 1.0f - lo.y;
    }
    // Compact bell: (1 - x²)^4 has zero slope as each new tap enters.
    // Combine adjacent texels with one bilinear fetch on each side.
    float weight = 1.0f;
    for (float i = 1.0f; i < radius; i += 2.0f) {
        float2 x = float2(i, i + 1.0f) / radius;
        float2 w = saturate(1.0f - x * x);
        w *= w;
        w *= w;
        float pair = w.x + w.y;
        float2 offset = axis * (i + w.y / max(pair, 1e-8f)) / size;
        sum += pair * (src.sample(s, clamp(uv + offset, lo, hi), level(0))
                     + src.sample(s, clamp(uv - offset, lo, hi), level(0)));
        weight += 2.0f * pair;
    }
    return sum / weight;
}

fragment float4 fs_scroll_vertical(
    FrostedVOut in [[stage_in]],
    constant FrostUniforms &f [[buffer(0)]],
    texture2d<float> src [[texture(0)]]
) {
    return scroll_filter(src, f, in.pt, true);
}

// The blur under the panel, bent toward its centre within a few points of the rim the way a thick
// pane refracts, its chroma scattered a little, with a soft frost lift toward the top and a thin
// specular rim lit from above.
// Evaluate a QUAD_GLASS surface's Fresnel edge glow (or full interior fill + wash + glow when
// include_base is true) at pt, sharing quad_fs's exact math.
static inline float4 glass_eval_at(constant QuadInst &q, float2 pt, float aa, bool include_base) {
    float2 half_sz = q.rect.zw * 0.5f;
    float2 p = pt - (q.rect.xy + half_sz);
    float rad = quad_corner_radius(p, q.radii);
    float max_rad = max(max(float(q.radii.x), float(q.radii.y)), max(float(q.radii.z), float(q.radii.w)));
    float d = (q.flags & 2u) ? sdf_continuous(p, half_sz, rad) : sdf_rrect(p, half_sz, rad, (q.flags & 1u) != 0u);
    float fill_cov = (max_rad <= 0.01f)
        ? ((abs(p.x) <= half_sz.x && abs(p.y) <= half_sz.y) ? 1.0f : 0.0f)
        : clamp(0.5f - d / (2.0f * aa), 0.0f, 1.0f);
    if (fill_cov <= 0.0005f) return float4(0.0f);
    float4 dir;
    (void)glass_normal(p, half_sz, max_rad, dir);
    float3 hi_tint = glass_hi_tint(q.second_ink);
    float glow_str = float(q.border.z);
    float4 gc = (glow_str > 0.0005f)
        ? glass_glow_term(q.kind, max(-d, 0.0f), fill_cov, max(float(q.border.y), 1.0f),
                          glow_str, float(q.shadow.y), dir, hi_tint)
        : float4(0.0f);
    if (!include_base) return gc;
    float4 out_col = float4(q.fill) * fill_cov;
    float wash = float(q.shadow.z);
    if (wash > 0.0005f) {
        float ny = clamp((pt.y - q.rect.y) / max(q.rect.w, 1.0f), 0.0f, 1.0f);
        float sheen = exp(-ny * 5.2f) * wash * fill_cov;
        out_col.rgb += hi_tint * sheen;
        out_col.a = clamp(out_col.a + sheen * 0.4f, 0.0f, 1.0f);
    }
    if (glow_str > 0.0005f) out_col = gc + out_col * (1.0f - gc.a);
    return out_col;
}

// Match fs_scroll_vertical's vertical kernel when removing edge glow from a sampled gutter texel.
static inline float4 scroll_glow_vertical(constant QuadInst &q, constant FrostUniforms &f,
                                          float2 pt, float aa, float tex_h) {
    float t = scroll_depth(pt.y, f);
    bool chrome = f.rect.w > 28.0f;
    float radius_pt = chrome ? 14.0f * smoothstep(0.0f, 0.74f, t)
                             : 8.0f * smoothstep(0.0f, 0.78f, t);
    float px_per_pt = tex_h / max(f.viewport_pt.y, 1e-4f);
    float radius = radius_pt * f.alpha * px_per_pt;
    float4 sum = glass_eval_at(q, pt, aa, false);
    if (radius <= 1.0f) return sum;
    float lo_y = chrome ? 8.0f : (f.rect.y + 0.5f / px_per_pt);
    float hi_y = max(lo_y, chrome ? (f.viewport_pt.y - 8.0f) : (f.rect.y + f.rect.w - 0.5f / px_per_pt));
    float weight = 1.0f;
    for (float i = 1.0f; i < radius; i += 2.0f) {
        float2 x = float2(i, i + 1.0f) / radius;
        float2 w = saturate(1.0f - x * x);
        w *= w;
        w *= w;
        float pair = w.x + w.y;
        float off_pt = (i + w.y / max(pair, 1e-8f)) / px_per_pt;
        sum += pair * (glass_eval_at(q, float2(pt.x, clamp(pt.y + off_pt, lo_y, hi_y)), aa, false)
                     + glass_eval_at(q, float2(pt.x, clamp(pt.y - off_pt, lo_y, hi_y)), aa, false));
        weight += 2.0f * pair;
    }
    return sum / weight;
}

fragment FrostedFOut fs_frosted(
    FrostedVOut in              [[stage_in]],
    constant FrostUniforms &f   [[buffer(0)]],
    constant QuadInst &glow_q   [[buffer(1)]],
    constant float4 &glow_under [[buffer(2)]],
    texture2d<float> blurred    [[texture(0)]]
) {
    float2 half_sz = f.rect.zw * 0.5f;
    float2 p = in.pt - (f.rect.xy + half_sz);
    float aa = 0.75f / max(f.scale, 1.0f);
    uint grad_mode = (f.squircle >> 1u) & 3u;
    float d = ((f.squircle & 8u) != 0u) ? sdf_continuous(p, half_sz, f.radius) : sdf_rrect(p, half_sz, f.radius, (f.squircle & 1u) != 0u);
    float cov = clamp(0.5f - d / (2.0f * aa), 0.0f, 1.0f);
    if (grad_mode != 0u) {
        float t = scroll_depth(in.pt.y, f);
        bool chrome = f.rect.w > 28.0f;
        float2 side = float2(in.pt.x - f.rect.x, f.rect.x + f.rect.z - in.pt.x);
        if (!chrome && f.radius <= 0.01f) {
            // Inset scroll bands meet a hard AABB clip (clip_coverage / clip_reject).
            // Drop the SDF AA ramp on the flat edge touching that clip so the first or
            // last inside pixel row keeps 1.0 coverage instead of leaking sharp ink.
            // Also check glyph_vs's scale-derived y when target height rounds slightly
            // from viewport_pt * scale, with a small epsilon for half-pixel ties.
            float sc = max(f.scale, 1e-4f);
            bool glyph_1to1 = abs(float(blurred.get_height()) - f.viewport_pt.y * sc) <= max(2.0f, ceil(sc) + 1.0f);
            float gy = glyph_1to1 ? (in.pos.y / sc) : in.pt.y;
            if (grad_mode == 2u && max(in.pt.y, gy) >= f.rect.y - 1e-4f) {
                cov = clamp(0.5f - max(abs(p.x) - half_sz.x, p.y - half_sz.y) / (2.0f * aa), 0.0f, 1.0f);
            } else if (grad_mode == 1u && min(in.pt.y, gy) <= f.rect.y + f.rect.w + 1e-4f) {
                cov = clamp(0.5f - max(abs(p.x) - half_sz.x, -p.y - half_sz.y) / (2.0f * aa), 0.0f, 1.0f);
            }
        }
        float outer = chrome ? smoothstep(1.0f, 6.0f, (1.0f - t) * f.rect.w) : 1.0f;
        float gk = cov * smoothstep(0.0f, 8.0f, min(side.x, side.y)) * outer;
        if (chrome) {
            float2 center = f.viewport_pt * 0.5f;
            float panel_d = sdf_continuous(in.pt - center, center - 2.0f, 20.0f);
            gk *= saturate(0.5f - panel_d / (2.0f * aa));
        }
        if (gk <= 0.0005f) discard_fragment();
        float4 b = scroll_filter(blurred, f, in.pt, false);
        // Tahoe Whisper: fade the composed ink once into the clear gutter.
        // Use the same premultiplied glass for light, dark and translucent panels.
        constexpr sampler s(filter::linear, address::clamp_to_edge);
        float gutter_y = chrome ? (f.rect.y + half_sz.y)
                                : clamp(in.pt.y, f.rect.y + 0.5f, f.rect.y + f.rect.w - 0.5f);
        float2 gutter = float2(f.rect.x + min(5.0f, half_sz.x), gutter_y);
        float4 glass = blurred.sample(s, gutter / f.viewport_pt, level(0));
        if (float(glow_q.border.z) > 0.0005f) {
            // The left gutter sits inside the enclosing panel's Fresnel edge glow.
            // Evaluate the exact panel glass at in.pt when the gutter is unobstructed
            // (avoiding 8-bit sRGB subtraction noise on dark translucent panels), or
            // remove the gutter's glow and re-apply it at in.pt when another layer sits there.
            if (glow_under.w >= 0.0f) {
                float4 surf = glass_eval_at(glow_q, in.pt, aa, true);
                surf.rgb = max(surf.rgb + ign_dither(in.pos.xy) * surf.a, float3(0.0f));
                glass = surf + glow_under * (1.0f - surf.a);
            } else {
                float4 gc_g = scroll_glow_vertical(glow_q, f, gutter, aa, float(blurred.get_height()));
                float4 base = max(glass - gc_g, float4(0.0f)) / max(1.0f - gc_g.a, 1e-4f);
                base.a = min(base.a, 1.0f);
                float4 gc_p = glass_eval_at(glow_q, in.pt, aa, false);
                glass = gc_p + base * (1.0f - gc_p.a);
            }
        }
        if (chrome) {
            float transmission = pow(1.0f - smoothstep(0.0f, 0.76f, t), 2.85f);
            float veil = (1.0f - transmission) * f.alpha;
            if (grad_mode == 2u) {
                // Search: finish the fade from the list edge (56 pt) to 5 pt
                // below the caret (43.5 pt), even during a short scroll.
                veil = mix(veil, 1.0f, smoothstep(0.20f, 0.39f, t));
            }
            b = mix(b, glass, veil);
        } else {
            // Inset list (under filter chips or above an inline edge): dissolve
            // into the gutter before the row reaches the scissor edge.
            float transmission = pow(1.0f - smoothstep(0.0f, 0.88f, t), 2.0f);
            float veil = (1.0f - transmission) * f.alpha;
            if (grad_mode == 2u) {
                veil = mix(veil, 1.0f, smoothstep(0.58f, 0.90f, t));
            }
            b = mix(b, glass, veil);
        }
        FrostedFOut out;
        out.color = float4(b.rgb * gk, gk);
        out.source = float4(0.0f, 0.0f, 0.0f, b.a);
        return out;
    }
    float k = cov * clamp(f.alpha, 0.0f, 1.0f);
    if (k <= 0.0005f) discard_fragment();
    float edge = exp(-max(-d, 0.0f) / 5.0f);
    float2 across = p / max(half_sz, float2(1.0f));
    float2 bent = in.pt - across * (edge * 3.0f);
    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);
    float4 b = blurred.sample(s, bent / max(f.viewport_pt, float2(1.0f)));
    // Display P3 luminance weights for the launcher surface.
    float lum = dot(b.rgb, float3(0.2289746f, 0.6917385f, 0.0792869f));
    float3 scattered = mix(b.rgb, float3(lum), 0.28f);
    float top_t = clamp(1.0f - (in.pt.y - f.rect.y) / max(f.rect.w, 1.0f), 0.0f, 1.0f);
    float frost_lift = (0.008f + 0.012f * top_t * top_t) * b.a;
    float spec = edge * edge * (0.25f + 0.75f * clamp(-across.y, 0.0f, 1.0f)) * 0.06f;
    float3 frosted = scattered + float3(frost_lift + spec);
    FrostedFOut out;
    out.color = float4(frosted * k, k);
    out.source = float4(0.0f, 0.0f, 0.0f, b.a);
    return out;
}
