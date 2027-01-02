// Blood UI quad, glyph coverage, clip and stroke math with the launcher's
// icon atlas, scroll feather and frosted overlays. See scripts/sync-ui.sh.

struct QuadInst {
    rect: vec4<f32>,
    clip: vec4<f32>,
    kind: u32,
    flags: u32,
    radii: vec2<u32>,
    border: vec2<u32>,
    fill: vec2<u32>,
    second_ink: vec2<u32>,
    shadow: vec2<u32>,
}

struct GlyphInst {
    pos: vec2<f32>,
    color: vec2<u32>,
    size: u32,
    uv_pos: u32,
    uv_size: u32,
    clip_ix: u32,
}

struct FrameUniforms {
    viewport_pt: vec2<f32>,
    scale: f32,
    frame_ix: u32,
}

struct BlurUniforms {
    texel_step: vec2<f32>,
    _pad: vec2<f32>,
}

struct FrostedUni {
    rect: vec4<f32>,
    viewport: vec2<f32>,
    radius: f32,
    alpha: f32,
    scale: f32,
    squircle: u32,
    _pad: vec2<f32>,
}
struct TriInst {
    a: vec2<f32>,
    b: vec2<f32>,
    c: vec2<f32>,
    ink_a: vec2<u32>,
    ink_b: vec2<u32>,
    ink_c: vec2<u32>,
    info: vec4<u32>,
}

struct StrokeInst {
    ctrl: vec4<f32>,
    end_w: vec4<f32>,
    arc: vec2<u32>,
    ink: vec2<u32>,
    info: vec4<u32>,
}

struct ImageInst {
    rect: vec4<f32>,
    clip: vec4<f32>,
    uv: vec4<f32>,
    tint: vec2<u32>,
    image: u32,
    flags: u32,
}

struct ClipRect {
    rect: vec4<f32>,
    radii: vec4<f32>,
}
@group(0) @binding(0) var<uniform> u: FrameUniforms;
@group(0) @binding(1) var<storage, read> quads: array<QuadInst>;
@group(0) @binding(2) var<storage, read> glyphs: array<GlyphInst>;
@group(0) @binding(3) var<storage, read> icons: array<GlyphInst>;
@group(0) @binding(4) var<storage, read> clips: array<ClipRect>;
@group(0) @binding(5) var glyph_tex: texture_2d<f32>;
@group(0) @binding(6) var glyph_samp: sampler;
@group(0) @binding(7) var icon_tex: texture_2d<f32>;
@group(0) @binding(8) var icon_samp: sampler;
@group(0) @binding(9) var<storage, read> strokes: array<StrokeInst>;
@group(0) @binding(10) var<storage, read> tris: array<TriInst>;

fn g2_ndc(pt: vec2<f32>, vp: vec2<f32>) -> vec2<f32> {
    return vec2<f32>((pt.x / vp.x) * 2.0 - 1.0, 1.0 - (pt.y / vp.y) * 2.0);
}
fn g2_sdf_cov(d: f32, aa: f32) -> f32 {
    return clamp(0.5 - d / (2.0 * aa), 0.0, 1.0);
}

fn g2_rrect_cov(d: f32, p: vec2<f32>, half_sz: vec2<f32>, rad: f32, aa: f32) -> f32 {
    if (rad <= 0.01) {
        return select(0.0, 1.0, abs(p.x) <= half_sz.x && abs(p.y) <= half_sz.y);
    }
    return g2_sdf_cov(d, aa);
}
// 22 pt top fade (t^2.5) and a gentler 14 pt bottom fade (b^1.5), matching libs/ui/mac/shaders.metal.
fn scroll_edge_alpha(c: vec4<f32>, y: f32, vp: vec2<f32>) -> f32 {
    if (c.z <= 0.0 || c.w <= 0.0) { return 1.0; }
    let clip_bot = c.y + c.w;
    let wide = c.z >= 260.0;
    let above_footer = clip_bot >= vp.y - 96.0 && clip_bot <= vp.y - 16.0;
    if (!wide || !above_footer) { return 1.0; }
    let b = smoothstep(0.0, 14.0, clip_bot - y);
    let t = smoothstep(0.0, 22.0, y - c.y);
    return (b * sqrt(b)) * (t * t * sqrt(t));
}
fn f16x4(v: vec2<u32>) -> vec4<f32> {
    return vec4<f32>(unpack2x16float(v.x), unpack2x16float(v.y));
}

fn to_ndc(pt: vec2<f32>) -> vec4<f32> {
    let vp = max(u.viewport_pt, vec2<f32>(1.0));
    return vec4<f32>((pt.x / vp.x) * 2.0 - 1.0, 1.0 - (pt.y / vp.y) * 2.0, 0.0, 1.0);
}

// Per-instance scissor clip in points: all-zero is none, and one with no area hides the instance.
fn clipped(c: vec4<f32>, pt: vec2<f32>) -> bool {
    if (all(c == vec4<f32>(0.0))) { return false; }
    return !(c.z > 0.0) || !(c.w > 0.0) || pt.x < c.x || pt.x > c.x + c.z || pt.y < c.y || pt.y > c.y + c.w;
}

// Exact 4-corner CSG intersection clip coverage in [0, 1].
// All-zero rect is unclipped (1.0); max(radii) <= 0.01 keeps the exact AABB fast path (0 or 1).
// Inherited radii are never shrunk to the sub-rect, avoiding bleed on short lines/nested clips
// and eliminating midline discontinuities when r_i > min(w, h) * 0.5.
fn clip_coverage(cr: ClipRect, pt: vec2<f32>, aa: f32) -> f32 {
    let c = cr.rect;
    if (all(c == vec4<f32>(0.0))) { return 1.0; }
    let x0 = c.x;
    let y0 = c.y;
    let x1 = c.x + c.z;
    let y1 = c.y + c.w;
    if (!(c.z > 0.0 && c.w > 0.0 && c.z < 1e9 && c.w < 1e9) ||
        !(pt.x >= x0 && pt.x <= x1 && pt.y >= y0 && pt.y <= y1)) {
        return 0.0;
    }
    // A tagged page clip carries its original horizontal limits through
    // shaping, even when the run's own ink box is only one digit wide.
    if (cr.radii.w == -1.0 && cr.radii.z > 0.0) {
        return smoothstep(0.0, cr.radii.z, pt.x - cr.radii.x)
             * smoothstep(0.0, cr.radii.z, cr.radii.y - pt.x);
    }
    let tl = select(0.0, cr.radii.x, cr.radii.x > 0.01 && cr.radii.x < 1e9);
    let tr = select(0.0, cr.radii.y, cr.radii.y > 0.01 && cr.radii.y < 1e9);
    let br = select(0.0, cr.radii.z, cr.radii.z > 0.01 && cr.radii.z < 1e9);
    let bl = select(0.0, cr.radii.w, cr.radii.w > 0.01 && cr.radii.w < 1e9);
    let max_r = max(max(tl, tr), max(br, bl));
    if (max_r <= 0.01) { return 1.0; }
    let qbox = vec2<f32>(max(x0 - pt.x, pt.x - x1), max(y0 - pt.y, pt.y - y1));
    var d = length(max(qbox, vec2<f32>(0.0))) + min(max(qbox.x, qbox.y), 0.0);
    if (tl > 0.0 && pt.x < x0 + tl && pt.y < y0 + tl) { d = max(d, length(pt - vec2<f32>(x0 + tl, y0 + tl)) - tl); }
    if (tr > 0.0 && pt.x > x1 - tr && pt.y < y0 + tr) { d = max(d, length(pt - vec2<f32>(x1 - tr, y0 + tr)) - tr); }
    if (br > 0.0 && pt.x > x1 - br && pt.y > y1 - br) { d = max(d, length(pt - vec2<f32>(x1 - br, y1 - br)) - br); }
    if (bl > 0.0 && pt.x < x0 + bl && pt.y > y1 - bl) { d = max(d, length(pt - vec2<f32>(x0 + bl, y1 - bl)) - bl); }
    return clamp(0.5 - d / (2.0 * aa), 0.0, 1.0);
}

// Abramowitz & Stegun 7.1.26 polynomial erf (max error < 1.5e-7) for Wallace analytical box shadows.
fn poly_erf(x: f32) -> f32 {
    let s = sign(x);
    let a = abs(x);
    let t = 1.0 / (1.0 + 0.3275911 * a);
    let y = 1.0 - (((((1.061405429 * t - 1.453152027) * t) + 1.421413741) * t - 0.284496736) * t + 0.254829592) * t * exp(-a * a);
    return s * y;
}

// Analytical Gaussian-convolved rounded box shadow. Straight edges stay flush with the box
// (half-plane erf at signed distance d); rounded corners add a 3-point tangential Gauss-Hermite
// curvature correction for the corner arc, smoothed into the straight-edge segments.
fn shadow_rounded_box(p: vec2<f32>, half_size: vec2<f32>, r: f32, sigma: f32, sharp: bool) -> f32 {
    let s = max(sigma * 0.5, 0.5);
    let inv_s = 1.0 / (1.41421356 * s);
    let qa = abs(p);
    // Sharp rectangle: exact separable Wallace convolution across the entire quad.
    if (sharp) {
        let gx = 0.5 * (poly_erf((half_size.x - qa.x) * inv_s) + poly_erf((half_size.x + qa.x) * inv_s));
        let gy = 0.5 * (poly_erf((half_size.y - qa.y) * inv_s) + poly_erf((half_size.y + qa.y) * inv_s));
        return clamp(gx * gy, 0.0, 1.0);
    }
    let rad = clamp(r, 0.0, min(half_size.x, half_size.y));
    let q = qa - (half_size - vec2<f32>(rad));
    let qp = max(q, vec2<f32>(0.0));
    let d = length(qp) + min(max(q.x, q.y), 0.0) - rad;
    let base = 0.5 * (1.0 - poly_erf(d * inv_s));
    let delta = 3.0 * s * s / (2.0 * max(rad, 1e-3));
    let arc = 0.6666667 * base + 0.3333333 * (0.5 * (1.0 - poly_erf((d + delta) * inv_s)));
    var corner_w = 0.0;
    if (q.x > 0.0 && q.y > 0.0) {
        corner_w = 1.0;
    } else if (q.y > 0.0) {
        corner_w = clamp(0.5 + q.x * (0.5 / s), 0.0, 1.0);
    } else if (q.x > 0.0) {
        corner_w = clamp(0.5 + q.y * (0.5 / s), 0.0, 1.0);
    }
    return clamp(mix(base, arc, corner_w), 0.0, 1.0);
}

// Continuous corner SDF matching Metal's sdf_continuous (PANEL_CORNER = flag 2).
fn sdf_continuous(p: vec2<f32>, half_size: vec2<f32>, r: f32) -> f32 {
    let box_r = min(r * 1.241, min(half_size.x, half_size.y));
    let q = abs(p) - (half_size - vec2<f32>(box_r));
    let qp = max(q, vec2<f32>(0.0));
    var outer: f32;
    if (qp.x > 0.0 && qp.y > 0.0) {
        let n = qp / max(box_r, 1e-4);
        outer = pow(pow(n.x, 2.611) + pow(n.y, 2.611), 1.0 / 2.611) * box_r;
    } else {
        outer = length(qp);
    }
    return outer + min(max(q.x, q.y), 0.0) - box_r;
}

// Continuous Apple-style squircle SDF: gentle p=2.7 superellipse for cards/panes, blending
// smoothly to a true circular arc (p=2.0) by rad >= 0.95 * min_half so pills/switches stay round.
fn sdf_rrect(p: vec2<f32>, half_size: vec2<f32>, r: f32, squircle: bool) -> f32 {
    let min_half = min(half_size.x, half_size.y);
    let rad = min(r, min_half);
    let q = abs(p) - (half_size - vec2<f32>(rad));
    let qp = max(q, vec2<f32>(0.0));
    var outer: f32;
    if (squircle && rad > 1.5 && rad < min_half * 0.95 && qp.x > 0.0 && qp.y > 0.0) {
        let ratio = rad / max(min_half, 1e-4);
        let exp_p = mix(2.7, 2.0, smoothstep(0.55, 0.95, ratio));
        let n = qp / rad;
        outer = pow(pow(n.x, exp_p) + pow(n.y, exp_p), 1.0 / exp_p) * rad;
    } else {
        outer = length(qp);
    }
    return outer + min(max(q.x, q.y), 0.0) - rad;
}

// Selects the quadrant corner radius for p from (TL, TR, BR, BL) = (x, y, z, w).
fn quad_corner_radius(p: vec2<f32>, r: vec4<f32>) -> f32 {
    let pair = select(r.xw, r.yz, p.x > 0.0);
    return max(select(pair.x, pair.y, p.y > 0.0), 0.0);
}

fn shadow_corner_radius(sp: vec2<f32>, r: vec4<f32>, sigma: f32) -> f32 {
    let s = max(sigma * 0.5, 0.5);
    let tx = smoothstep(-s, s, sp.x);
    let ty = smoothstep(-s, s, sp.y);
    let top_r = mix(max(r.x, 0.0), max(r.y, 0.0), tx);
    let bot_r = mix(max(r.w, 0.0), max(r.z, 0.0), tx);
    return mix(top_r, bot_r, ty);
}

// Jimenez interleaved gradient noise (sub-LSB triangular dither against 8-bit banding).
fn ign_dither(pixel_pos: vec2<f32>) -> f32 {
    let n = fract(52.9829189 * fract(dot(pixel_pos, vec2<f32>(0.06711056, 0.00583715))));
    return (n - 0.5) / 255.0;
}

// Translucent ambient sky wash for the Weather view (QUAD_WEATHER = 8u).
// Requires UI_FLAG_CLIP_INDEX so q.clip carries four full-precision f32 lanes:
//   q.clip   = (seconds, wind_drift, sun_elev, wind)
//   q.radii  = (sun_x, night, moon_phase, cloud)
//   q.border = (rain, snow, fog, storm)
//   q.fill   = (is_light, search_dim, alpha, 1.0)
// Returns straight (rgb, alpha) in linear space; the sRGB attachment encodes on store.
fn wx_sat(x: f32) -> f32 { return clamp(x, 0.0, 1.0); }

fn wx_scene(p: vec2<f32>, u_sky: vec4<f32>, u_wx: vec4<f32>, u_dyn: vec4<f32>) -> vec4<f32> {
    let night = wx_sat(u_sky.z);
    let dusk = (1.0 - night) * (1.0 - smoothstep(0.04, 0.28, u_sky.x));
    let day = wx_sat(1.0 - night - dusk);
    let cloud = wx_sat(u_wx.x);
    let rain = wx_sat(u_wx.y);
    let snow = wx_sat(u_wx.z);
    let fog = wx_sat(u_wx.w);
    let storm = wx_sat(u_dyn.x);
    let is_light = wx_sat(u_dyn.z);

    var sky = day * vec3<f32>(0.14, 0.36, 0.72)
            + dusk * vec3<f32>(0.28, 0.20, 0.48)
            + night * vec3<f32>(0.10, 0.16, 0.42);
    let bloom = day * vec3<f32>(0.88, 0.70, 0.44)
              + dusk * vec3<f32>(0.92, 0.42, 0.16)
              + night * vec3<f32>(0.46, 0.56, 0.84);

    sky = mix(sky, vec3<f32>(0.28, 0.34, 0.42), cloud * 0.78);
    sky = mix(sky, vec3<f32>(0.36, 0.40, 0.45), fog * 0.65);
    sky = mix(sky, vec3<f32>(0.15, 0.25, 0.40), rain * 0.55);
    sky = mix(sky, vec3<f32>(0.13, 0.17, 0.36), storm * 0.60);
    sky = mix(sky, vec3<f32>(0.46, 0.58, 0.74), snow * 0.65);
    sky = mix(sky, vec3<f32>(0.52, 0.66, 0.88), is_light * 0.32);

    var v = 1.0 - smoothstep(0.0, 250.0, p.y);
    v = v * v;
    let center = vec2<f32>(750.0 * clamp(u_sky.y, 0.18, 0.82), 14.0);
    let d = (p - center) / vec2<f32>(340.0, 155.0);
    let g = exp(-dot(d, d));
    let clear_k = (1.0 - 0.76 * cloud) * (1.0 - 0.80 * fog) * (1.0 - 0.55 * rain);

    let col = mix(sky, bloom, wx_sat(g * 0.62 * clear_k));
    let env = v * (0.68 + 0.48 * g * clear_k);
    let strength = mix(0.085, 0.080, is_light);
    let a = strength * mix(1.0, 0.62, cloud) * (1.0 - 0.65 * wx_sat(u_dyn.w)) * env;
    return vec4<f32>(col, a);
}

struct QuadVOut {
    @builtin(position) pos: vec4<f32>,
    @location(0) pt: vec2<f32>,
    @location(1) @interpolate(flat) iid: u32,
}

@vertex
fn quad_vs(@builtin(vertex_index) vid: u32, @builtin(instance_index) iid: u32) -> QuadVOut {
    let q = quads[iid];
    let sh = f16x4(q.shadow);
    // Only a plain rect casts a shadow: a glass quad keeps its rim light in the shadow lanes.
    let pad = select(1.5, sh.x * 2.4 + abs(sh.y) + 2.0, q.kind == 0u && sh.x > 0.01 && sh.w > 0.001);
    let lo = q.rect.xy - vec2<f32>(pad);
    let hi = q.rect.xy + q.rect.zw + vec2<f32>(pad);
    var corners = array<vec2<f32>, 6>(
        vec2<f32>(lo.x, lo.y), vec2<f32>(hi.x, lo.y), vec2<f32>(lo.x, hi.y),
        vec2<f32>(hi.x, lo.y), vec2<f32>(hi.x, hi.y), vec2<f32>(lo.x, hi.y),
    );
    var out: QuadVOut;
    out.pt = corners[vid];
    out.pos = to_ndc(out.pt);
    out.iid = iid;
    return out;
}

@fragment
fn quad_fs(in: QuadVOut) -> @location(0) vec4<f32> {
    let q = quads[in.iid];
    let fill = f16x4(q.fill);
    let aa = 0.75 / max(u.scale, 1.0);
    var clip_cov = 1.0;
    if ((q.flags & 32u) != 0u) {
        let cslot = q.flags >> 16u;
        if (cslot >= arrayLength(&clips)) { discard; }
        clip_cov = clip_coverage(clips[cslot], in.pt, aa);
        if (clips[cslot].radii.w == -1.0) { clip_cov *= scroll_edge_alpha(q.clip, in.pt.y, u.viewport_pt); }
        if (clip_cov <= 0.0005) { discard; }
    } else if (clipped(q.clip, in.pt)) {
        discard;
    }
    if ((q.flags & 32u) == 0u) {
        clip_cov *= scroll_edge_alpha(q.clip, in.pt.y, u.viewport_pt);
    }
    if (q.kind == 8u) {
        let wx_rad = f16x4(q.radii);
        let wx_brd = f16x4(q.border);
        let wx_a = fill.z * clip_cov;
        if (wx_a <= 0.0002) { discard; }
        let u_sky = vec4<f32>(q.clip.z, wx_rad.x, wx_rad.y, wx_rad.z);
        let u_wx = vec4<f32>(wx_rad.w, wx_brd.x, wx_brd.y, wx_brd.z);
        let u_dyn = vec4<f32>(wx_brd.w, q.clip.w, fill.x, fill.y);
        let wp = (in.pt - q.rect.xy) * (750.0 / max(q.rect.z, 1.0));
        let res = wx_scene(wp, u_sky, u_wx, u_dyn);
        let out_a = res.a * wx_a;
        if (out_a <= 0.0002) { discard; }
        let dith = ign_dither(in.pos.xy) * min(out_a * 8.0, 1.0);
        let premul = clamp(res.rgb * out_a + dith, vec3<f32>(0.0), vec3<f32>(1.0));
        return vec4<f32>(premul, out_a);
    }
    let half_sz = q.rect.zw * 0.5;
    let p = in.pt - (q.rect.xy + half_sz);
    let r4 = f16x4(q.radii);
    let rad = quad_corner_radius(p, r4);
    let max_rad = max(max(r4.x, r4.y), max(r4.z, r4.w));
    let cont = (q.flags & 2u) != 0u;
    let squircle = (q.flags & 1u) != 0u;
    var d: f32;
    if (cont) {
        d = sdf_continuous(p, half_sz, rad);
    } else {
        d = sdf_rrect(p, half_sz, rad, squircle);
    }
    // A window or floating sheet has a dark contact edge and a lighter inner lip (kind 6).
    // Use a 1-pixel central difference instead of dpdx/dpdy so the gradient stays valid in
    // non-uniform control flow after earlier clip/kind branches and keeps the stroke 1 px wide.
    if (q.kind == 6u) {
        let sc = max(u.scale, 0.25);
        let eps = 0.5 / sc;
        var dx: f32;
        var dy: f32;
        if (cont) {
            dx = sdf_continuous(p + vec2<f32>(eps, 0.0), half_sz, rad)
               - sdf_continuous(p - vec2<f32>(eps, 0.0), half_sz, rad);
            dy = sdf_continuous(p + vec2<f32>(0.0, eps), half_sz, rad)
               - sdf_continuous(p - vec2<f32>(0.0, eps), half_sz, rad);
        } else {
            dx = sdf_rrect(p + vec2<f32>(eps, 0.0), half_sz, rad, squircle)
               - sdf_rrect(p - vec2<f32>(eps, 0.0), half_sz, rad, squircle);
            dy = sdf_rrect(p + vec2<f32>(0.0, eps), half_sz, rad, squircle)
               - sdf_rrect(p - vec2<f32>(0.0, eps), half_sz, rad, squircle);
        }
        let slope = vec2<f32>(dx, dy);
        let mag = max(length(slope), 0.5 / sc);
        let px = d / mag;
        let cover = saturate(0.5 - px);
        if (cover <= 0.0) { discard; }
        var base = fill;
        // PANEL_SOFT_TOP (128): follow the upward-facing curve, fading inward over 2 pt.
        if ((q.flags & 128u) != 0u && px > -24.0 * sc) {
            let depth = max(-px - 1.5, 0.0) / sc;
            let facing = smoothstep(0.0, 1.0, -slope.y / mag);
            base = mix(base, vec4<f32>(1.0), exp(-depth / 2.0) * facing * 0.005);
        }
        if (px <= -2.5) { return base * clip_cov; }

        let brd = f16x4(q.border);
        let side = 0.5 + 0.5 * slope.y / mag;
        let gain = mix(brd.xz, brd.yw, side);
        let key = f16x4(q.second_ink) * gain.x;
        let lip = f16x4(q.shadow) * gain.y;
        let outer = saturate(-0.5 - px);
        let inside = saturate(0.5 - px - clamp(sc, 1.0, 2.0));
        // At 1x the two inks share one pixel. At 2x each gets one.
        let edge = key + base * (1.0 - key.a);
        let face = lip + base * (1.0 - lip.a);
        let single = mix(edge, face, 0.5);
        let overlap = saturate(2.0 - sc);
        var col = mix(edge, single, overlap) * (cover - outer)
                + face * (outer - inside) + base * inside;
        // Compositors receive encoded, premultiplied pixels; applying partial coverage in
        // linear light would brighten light-panel corner fringes.
        if (cover < 1.0 && (q.flags & 4u) == 0u) {
            let rgb = max(col.rgb / cover, vec3<f32>(0.0));
            let enc = select(
                1.055 * pow(max(rgb, vec3<f32>(0.0031308)), vec3<f32>(1.0 / 2.4)) - 0.055,
                12.92 * rgb,
                rgb <= vec3<f32>(0.0031308),
            ) * cover;
            let lin = select(
                pow(max(enc + 0.055, vec3<f32>(0.09545)) / 1.055, vec3<f32>(2.4)),
                enc / 12.92,
                enc <= vec3<f32>(0.04045),
            );
            col = vec4<f32>(lin, col.a);
        }
        return col * clip_cov;
    }
    // Sharp axis-aligned rectangles (panes, 1px hairlines, scrims) use exact coverage so adjacent
    // opaque panes keep alpha 1.0 with no translucent AA seams.
    var fill_cov = clamp(0.5 - d / (2.0 * aa), 0.0, 1.0);
    if (max_rad <= 0.01) {
        fill_cov = select(0.0, 1.0, abs(p.x) <= half_sz.x && abs(p.y) <= half_sz.y);
    }
    // A page casts one soft shadow on the exposed part of its parent.
    // shadow.xy = width and ambient dim; shadow.w = contact opacity.
    if (q.kind == 7u) {
        let shade = f16x4(q.shadow);
        let x = saturate(1.0 - (half_sz.x - p.x) / max(shade.x, 1.0));
        let y = 0.5 + p.y / max(q.rect.w, 1.0);
        let v = saturate(min(y / 0.055, (1.0 - y) / 0.075));
        let fall = 0.035 * saturate(x / 0.25) + 0.105 * saturate((x - 0.25) / 0.25)
                   + 0.22 * saturate((x - 0.50) / 0.25)
                   + 0.28 * saturate((x - 0.75) / 0.16) + 0.36 * saturate((x - 0.91) / 0.09);
        let alpha = mix(shade.y, 1.0, shade.w * fall) * v * fill_cov * clip_cov;
        return vec4<f32>(0.0, 0.0, 0.0, alpha);
    }

    // Vibrancy hole (kind 1): handled via vibrancy_fs + vibrancy_pso; discard zero-cov fallback here.
    if (q.kind == 1u) {
        let vc = fill_cov * clip_cov;
        if (vc <= 0.0005) { discard; }
        return fill * vc;
    }
    // Radial Gaussian glow (kind 4): rect = center/half-extents, fill = peak premul linear sRGB, shadow.x = sigma.
    if (q.kind == 4u) {
        let ur = p / max(half_sz, vec2<f32>(1e-4));
        let d2 = dot(ur, ur);
        if (d2 >= 1.0) { discard; }
        let s0 = f16x4(q.shadow).x;
        let sigma = select(0.45, s0, s0 > 0.01);
        let k = 0.5 / (sigma * sigma);
        let edge = exp(-k);
        let fall = clamp((exp(-k * d2) - edge) / max(1.0 - edge, 1e-5), 0.0, 1.0) * (1.0 - d2);
        let out_col = fill * (fall * clip_cov);
        if (out_col.a <= 0.0005) { discard; }
        return vec4<f32>(max(out_col.rgb + ign_dither(in.pos.xy) * out_col.a, vec3<f32>(0.0)), out_col.a);
    }
    // Glass (kind 2 a surface, kind 3 a pill), lit as mac/shaders.metal.inc lights it. border: rim width,
    // glow spread, glow strength; shadow: rim sheen, corner catch-light, top-down wash.
    if (q.kind == 2u || q.kind == 3u) {
        if (fill_cov <= 0.0005) { discard; }
        let rim = f16x4(q.border);
        let lit = f16x4(q.shadow);
        let rim_ink = f16x4(q.second_ink);
        let pill = q.kind == 3u;
        // A C-infinity smooth two-sided outward normal inside the rounded rect (max_rad prevents midline steps on asymmetric radii).
        let k = min(vec2<f32>(max(max_rad * 1.25, 12.0)), max(half_sz * 0.85, vec2<f32>(2.0)));
        let d_pos = max(half_sz - p, vec2<f32>(0.0));
        let d_neg = max(half_sz + p, vec2<f32>(0.0));
        let raw_n = exp(-d_pos / k) - exp(-d_neg / k);
        let n = raw_n / sqrt(dot(raw_n, raw_n) + 0.015);
        let top_light = clamp(-n.y, 0.0, 1.0);
        let bot_bounce = clamp(n.y, 0.0, 1.0);
        let diag_tl = pow(clamp(dot(n, normalize(vec2<f32>(-0.65, -0.76))), 0.0, 1.0), 2.1);
        let diag_br = pow(clamp(dot(n, normalize(vec2<f32>(0.65, 0.76))), 0.0, 1.0), 2.4);
        // The highlight takes the rim's hue at full brightness: white when the rim is neutral.
        var hi = vec3<f32>(1.0);
        if (rim_ink.w > 0.0005) {
            let unpre = clamp(rim_ink.rgb / max(rim_ink.w, 0.0005), vec3<f32>(0.0), vec3<f32>(1.0));
            hi = unpre / max(max(unpre.r, unpre.g), max(unpre.b, 0.001));
        }
        var col = fill * fill_cov;
        if (lit.z > 0.0005) {
            let ny = clamp((in.pt.y - q.rect.y) / max(q.rect.w, 1.0), 0.0, 1.0);
            let sheen = exp(-ny * 5.2) * lit.z * fill_cov;
            col = vec4<f32>(col.rgb + hi * sheen, clamp(col.a + sheen * 0.4, 0.0, 1.0));
        }
        if (rim.z > 0.0005) {
            let fresnel = exp(-max(-d, 0.0) / (max(rim.y, 1.0) * 0.36)) * fill_cov;
            let dir_w = select(0.72 + 0.28 * top_light + 0.14 * bot_bounce + lit.y * (0.25 * diag_tl + 0.18 * diag_br), 0.45 + 0.65 * top_light, pill);
            let g = fresnel * rim.z * dir_w;
            let gc = vec4<f32>(hi * g, clamp(g * 0.82, 0.0, 0.88));
            col = gc + col * (1.0 - gc.a);
        }
        let ring = clamp(fill_cov - clamp(0.5 - (d + max(rim.x, 0.5)) / (2.0 * aa), 0.0, 1.0), 0.0, 1.0);
        if (ring > 0.0005 && rim_ink.w > 0.0005) {
            let rim_w = select(0.45 + 0.55 * top_light + 0.25 * bot_bounce + lit.x * (0.35 * diag_tl + 0.22 * diag_br), 0.30 + 0.85 * top_light, pill);
            var bc = rim_ink * (ring * rim_w);
            if ((q.flags & 16u) == 0u && rim.w > 0.0005) {
                let prism = rim.w * ring * (0.35 + 0.65 * (diag_tl + diag_br));
                let disp = vec3<f32>(clamp(-n.x, 0.0, 1.0), clamp(abs(n.y), 0.0, 1.0) * 0.5, clamp(n.x, 0.0, 1.0));
                bc = vec4<f32>(bc.rgb + disp * (prism * 0.35), bc.a);
            }
            col = bc + col * (1.0 - clamp(bc.a, 0.0, 1.0));
        }
        col = col * clip_cov;
        if (col.a <= 0.0005) { discard; }
        return vec4<f32>(max(col.rgb + ign_dither(in.pos.xy) * col.a, vec3<f32>(0.0)), col.a);
    }
    // Rounded 2-stop linear gradient (kind 5): fill -> second_ink, shadow.x > 0.5 vertical,
    // border.x + shadow.y optional inner rim.
    if (q.kind == 5u) {
        if (fill_cov <= 0.0005) { discard; }
        let gsh = f16x4(q.shadow);
        let gb = f16x4(q.border);
        let tx = clamp((in.pt.x - q.rect.x) / max(q.rect.z, 1.0), 0.0, 1.0);
        let ty = clamp((in.pt.y - q.rect.y) / max(q.rect.w, 1.0), 0.0, 1.0);
        let t = select(tx, ty, gsh.x > 0.5);
        var gcol = mix(fill, f16x4(q.second_ink), t) * fill_cov;
        if (gb.x > 0.01 && gsh.y > 0.001) {
            let ring = clamp(fill_cov - clamp(0.5 - (d + gb.x) / (2.0 * aa), 0.0, 1.0), 0.0, 1.0);
            let ra = clamp(gsh.y * ring, 0.0, 1.0);
            gcol = vec4<f32>(ra, ra, ra, ra) + gcol * (1.0 - ra);
        }
        gcol = gcol * clip_cov;
        if (gcol.a <= 0.0005) { discard; }
        return vec4<f32>(max(gcol.rgb + ign_dither(in.pos.xy) * gcol.a, vec3<f32>(0.0)), gcol.a);
    }
    // 1. Wallace analytical Gaussian box shadow (drawn outside and behind the box).
    var out_col = vec4<f32>(0.0);
    let shadow = f16x4(q.shadow);
    let has_shadow = shadow.x > 0.01 && shadow.w > 0.001;
    if (has_shadow) {
        let sp = p - vec2<f32>(0.0, shadow.y);
        out_col = vec4<f32>(0.0, 0.0, 0.0, shadow_rounded_box(sp, half_sz, shadow_corner_radius(sp, r4, shadow.x), shadow.x, max_rad <= 0.01) * shadow.w);
    }
    // 2. Interior fill composited over the shadow (premultiplied source-over).
    let fc = fill * fill_cov;
    out_col = fc + out_col * (1.0 - fc.a);
    // 3. Crisp inner border ring.
    let bw = f16x4(q.border).x;
    let ink = f16x4(q.second_ink);
    if (bw > 0.01 && ink.w > 0.001) {
        let inner_cov = clamp(0.5 - (d + bw) / (2.0 * aa), 0.0, 1.0);
        let bc = ink * clamp(fill_cov - inner_cov, 0.0, 1.0);
        out_col = bc + out_col * (1.0 - bc.a);
    }
    out_col = out_col * clip_cov;
    if (out_col.a <= 0.0005) { discard; }
    // A constant opaque fill has no ramp to band; dither only translucent/shadowed coverage.
    if (has_shadow && fc.a < 1.0) {
        out_col = vec4<f32>(max(out_col.rgb + ign_dither(in.pos.xy) * out_col.a, vec3<f32>(0.0)), out_col.a);
    }
    return out_col;
}

struct GlyphVOut {
    @builtin(position) pos: vec4<f32>,
    @location(0) uv: vec2<f32>,
    @location(1) pt: vec2<f32>,
    @location(2) @interpolate(flat) color: vec4<f32>,
    @location(3) @interpolate(flat) clip_ix: u32,
}

fn run_vs_common(g: GlyphInst, vid: u32) -> GlyphVOut {
    let px0 = g.pos;
    let sz = unpack2x16float(g.size);
    let uv0 = unpack2x16float(g.uv_pos);
    let uvs = unpack2x16float(g.uv_size);

    var offs = array<vec2<f32>, 6>(
        vec2<f32>(0.0, 0.0), vec2<f32>(1.0, 0.0), vec2<f32>(0.0, 1.0),
        vec2<f32>(1.0, 0.0), vec2<f32>(1.0, 1.0), vec2<f32>(0.0, 1.0),
    );
    let o = offs[vid];
    let px = px0 + o * sz;
    let pt = px / u.scale;
    var out: GlyphVOut;
    out.pos = vec4<f32>(g2_ndc(pt, u.viewport_pt), 0.0, 1.0);
    out.uv = uv0 + o * uvs;
    out.pt = pt;
    out.color = f16x4(g.color);
    out.clip_ix = g.clip_ix;
    return out;
}

@vertex
fn glyph_vs(@builtin(vertex_index) vid: u32, @builtin(instance_index) iid: u32) -> GlyphVOut {
    return run_vs_common(glyphs[iid], vid);
}

@vertex
fn icon_vs(@builtin(vertex_index) vid: u32, @builtin(instance_index) iid: u32) -> GlyphVOut {
    return run_vs_common(icons[iid], vid);
}

fn txb_srgb_encode(l: f32) -> f32 {
    return select(1.055 * pow(max(l, 0.0031308), 1.0 / 2.4) - 0.055, l * 12.92, l <= 0.0031308);
}

fn txb_srgb_decode(c: f32) -> f32 {
    return select(pow(max(c + 0.055, 0.09545) / 1.055, 2.4), c / 12.92, c <= 0.04045);
}

fn txb_srgb_cov(a: f32, ink_lin: f32, ink_srgb: f32, bg_srgb: f32) -> f32 {
    let bg_lin = txb_srgb_decode(bg_srgb);
    let denom = ink_lin - bg_lin;
    if (abs(denom) < 0.02) { return a; }
    let target_lin = txb_srgb_decode(mix(bg_srgb, ink_srgb, a));
    return clamp((target_lin - bg_lin) / denom, 0.0, 1.0);
}

// Linear-light *_sRGB coverage transfer (matches mac/shaders.metal.inc): analytical IEC 61966-2-1
// sRGB-blend inverse across light backdrops (pol == 1) and dark backdrops (pol == 2).
fn txb_text_coverage(cov: f32, luminance: f32, pol: u32) -> f32 {
    let a = clamp(cov, 0.0, 1.0);
    let ink_lin = clamp(luminance, 0.0, 1.0);
    let ink_srgb = txb_srgb_encode(ink_lin);
    if (pol == 1u) { return txb_srgb_cov(a, ink_lin, ink_srgb, 0.94); }
    if (pol == 2u) { return txb_srgb_cov(a, ink_lin, ink_srgb, 0.06); }
    let t = smoothstep(0.35, 0.65, ink_srgb);
    return mix(txb_srgb_cov(a, ink_lin, ink_srgb, 0.94), txb_srgb_cov(a, ink_lin, ink_srgb, 0.06), t);
}

// Run slots follow the frame slots. Each has a second record holding
// the original scroll viewport, before intersecting it with the ink.
fn run_clip_alpha(pt: vec2<f32>, clip_ix: u32) -> f32 {
    let slot = clip_ix & 0xFFFFu;
    if (slot + 1u >= arrayLength(&clips)) { return 0.0; }
    let cc = clip_coverage(clips[slot], pt, 0.75 / max(u.scale, 1.0));
    let viewport = clips[slot + 1u].rect;
    let feather = (clip_ix >> 16u) & 0x3FFFu;
    if (feather > 0u) {
        let edge = min(pt.y - viewport.y, viewport.y + viewport.w - pt.y);
        return cc * clamp(edge * (64.0 / f32(feather)), 0.0, 1.0);
    }
    return cc * scroll_edge_alpha(viewport, pt.y, u.viewport_pt);
}

@fragment
fn glyph_fs(in: GlyphVOut) -> @location(0) vec4<f32> {
    let coverage_scale = run_clip_alpha(in.pt, in.clip_ix);
    let pol = in.clip_ix >> 30u;
    let cov = textureSampleLevel(glyph_tex, glyph_samp, in.uv, 0.0).r;
    if (cov <= 0.002) { discard; }
    // Unpremultiply the linear run colour to judge polarity, then apply polarity-aware coverage.
    let lin = in.color;
    let alpha = max(lin.a, 1e-6);
    let luminance = clamp(dot(lin.rgb / alpha, vec3<f32>(0.2126, 0.7152, 0.0722)), 0.0, 1.0);
    let boosted = txb_text_coverage(cov, luminance, pol) * coverage_scale;
    if (boosted <= 0.002) { discard; }
    return lin * boosted;
}

fn tri_cross2(a: vec2<f32>, b: vec2<f32>) -> f32 {
    return a.x * b.y - a.y * b.x;
}

fn tri_edge_cov(d: f32, e: vec2<f32>, sgn: f32, aa: f32, sharp: bool) -> f32 {
    if (!sharp) { return clamp(0.5 + d / (2.0 * aa), 0.0, 1.0); }
    let dir = e * sgn;
    let tl = (dir.y < 0.0) || (dir.y == 0.0 && dir.x > 0.0);
    return select(0.0, 1.0, d > 0.0 || (d == 0.0 && tl));
}

// One 64-byte Gouraud-shaded triangle over its padded bounding quad for analytical edge AA.
@vertex
fn tri_vs(@builtin(vertex_index) vid: u32, @builtin(instance_index) iid: u32) -> QuadVOut {
    let t = tris[iid];
    let lo = min(t.a, min(t.b, t.c)) - vec2<f32>(1.5);
    let hi = max(t.a, max(t.b, t.c)) + vec2<f32>(1.5);
    var corners = array<vec2<f32>, 6>(
        vec2<f32>(lo.x, lo.y), vec2<f32>(hi.x, lo.y), vec2<f32>(lo.x, hi.y),
        vec2<f32>(hi.x, lo.y), vec2<f32>(hi.x, hi.y), vec2<f32>(lo.x, hi.y),
    );
    var out: QuadVOut;
    out.pt = corners[vid];
    out.pos = to_ndc(out.pt);
    out.iid = iid;
    return out;
}

@fragment
fn tri_fs(in: QuadVOut) -> @location(0) vec4<f32> {
    let t = tris[in.iid];
    let aa = 0.75 / max(u.scale, 1.0);
    var clip_cov = 1.0;
    let cix = t.info.x;
    if (cix != 0xFFFFFFFFu && cix < arrayLength(&clips)) {
        clip_cov = clip_coverage(clips[cix], in.pt, aa);
        if (clip_cov <= 0.0005) { discard; }
    }
    let e0 = t.b - t.a;
    let e1 = t.c - t.b;
    let e2 = t.a - t.c;
    let area2 = tri_cross2(e0, t.c - t.a);
    if (abs(area2) < 1e-5) { discard; }
    let sgn = select(-1.0, 1.0, area2 >= 0.0);
    let fl = t.info.y;
    let c0 = tri_edge_cov(sgn * tri_cross2(e0, in.pt - t.a) / max(length(e0), 1e-5), e0, sgn, aa, (fl & 8u) != 0u);
    let c1 = tri_edge_cov(sgn * tri_cross2(e1, in.pt - t.b) / max(length(e1), 1e-5), e1, sgn, aa, (fl & 16u) != 0u);
    let c2 = tri_edge_cov(sgn * tri_cross2(e2, in.pt - t.c) / max(length(e2), 1e-5), e2, sgn, aa, (fl & 32u) != 0u);
    let cov = min(c0, min(c1, c2)) * clip_cov;
    if (cov <= 0.0005) { discard; }
    let wa = tri_cross2(e1, in.pt - t.b) / area2;
    let wc = tri_cross2(e0, in.pt - t.a) / area2;
    var w = max(vec3<f32>(wa, 1.0 - wa - wc, wc), vec3<f32>(0.0));
    w = w / max(w.x + w.y + w.z, 1e-6);
    let col = (f16x4(t.ink_a) * w.x + f16x4(t.ink_b) * w.y + f16x4(t.ink_c) * w.z) * cov;
    if (col.a <= 0.0005) { discard; }
    let rgb = max(col.rgb + ign_dither(in.pos.xy) * col.a, vec3<f32>(0.0));
    return vec4<f32>(rgb, col.a);
}

struct StrokeVOut {
    @builtin(position) pos: vec4<f32>,
    @location(0) pt: vec2<f32>,
    @location(1) @interpolate(flat) iid: u32,
}

// One stroke instance covers its curve's bounding box plus a point of feather; the fragment shader
// keeps only what lies within half_width of the centre line and inside the arc window.
@vertex
fn stroke_vs(@builtin(vertex_index) vid: u32, @builtin(instance_index) iid: u32) -> StrokeVOut {
    let s = strokes[iid];
    let pad = s.end_w.z + 2.0;
    var lo: vec2<f32>;
    var hi: vec2<f32>;
    if (s.info.w == 2u) {
        let r = s.end_w.x + pad;
        lo = s.ctrl.xy - vec2<f32>(r);
        hi = s.ctrl.xy + vec2<f32>(r);
    } else {
        lo = min(s.ctrl.xy, min(s.ctrl.zw, s.end_w.xy)) - vec2<f32>(pad);
        hi = max(s.ctrl.xy, max(s.ctrl.zw, s.end_w.xy)) + vec2<f32>(pad);
    }
    var corners = array<vec2<f32>, 6>(
        vec2<f32>(lo.x, lo.y), vec2<f32>(hi.x, lo.y), vec2<f32>(lo.x, hi.y),
        vec2<f32>(hi.x, lo.y), vec2<f32>(hi.x, hi.y), vec2<f32>(lo.x, hi.y),
    );
    var out: StrokeVOut;
    out.pt = corners[vid];
    out.pos = to_ndc(out.pt);
    out.iid = iid;
    return out;
}

fn bezier_at(p0: vec2<f32>, p1: vec2<f32>, p2: vec2<f32>, t: f32) -> vec2<f32> {
    let m = 1.0 - t;
    return m * m * p0 + 2.0 * m * t * p1 + t * t * p2;
}

// The t on a quadratic Bezier nearest p, by five Newton steps from the midpoint.
fn bezier_t(p: vec2<f32>, p0: vec2<f32>, p1: vec2<f32>, p2: vec2<f32>) -> f32 {
    var t = 0.5;
    for (var i = 0; i < 5; i = i + 1) {
        let m = 1.0 - t;
        let db = 2.0 * m * (p1 - p0) + 2.0 * t * (p2 - p1);
        t = clamp(t - dot(bezier_at(p0, p1, p2, t) - p, db) / (dot(db, db) + 1e-5), 0.0, 1.0);
    }
    return t;
}

@fragment
fn stroke_fs(in: StrokeVOut) -> @location(0) vec4<f32> {
    let s = strokes[in.iid];
    let hw = s.end_w.z;
    let len = s.end_w.w;
    let aa = 0.75 / max(u.scale, 1.0);
    var clip_cov = 1.0;
    let cix = s.info.x;
    if (cix != 0xFFFFFFFFu && cix < arrayLength(&clips)) {
        clip_cov = clip_coverage(clips[cix], in.pt, aa);
        if (clip_cov <= 0.0005) { discard; }
    }
    let p = in.pt;
    let arc = f16x4(s.arc);
    let s0 = arc.x;
    let s1 = arc.y;
    let feather = arc.z;
    let is_arc = s.info.w == 2u;
    let a0 = s.ctrl.z;
    let sweep = s.ctrl.w - a0;
    var d: f32;
    var t: f32;
    if (is_arc) {
        // Where p falls along the swept angle, as a fraction of the sweep. Wrapping forward into
        // [0, 2*pi), or back into (-2*pi, 0] when the sweep runs the other way, keeps a sweep past
        // 180 degrees whole. WGSL's float % truncates like C's fmod.
        let v = p - s.ctrl.xy;
        d = abs(length(v) - s.end_w.x);
        var ang = a0;
        if (dot(v, v) >= 1e-12) { ang = atan2(v.y, v.x); }
        var rel = (ang - a0) % 6.2831853;
        if (sweep >= 0.0) {
            if (rel < 0.0) { rel = rel + 6.2831853; }
        } else if (rel > 0.0) {
            rel = rel - 6.2831853;
        }
        t = select(rel / sweep, 0.0, sweep == 0.0);
        // Storage packs the sector corner in end_w.y and the gutter in
        // arc.w. Match the Metal distance at both sides of the 12:00 seam.
        if (s.end_w.y > 0.0) {
            if (abs(sweep) < 6.28318) {
                let raw = abs(rel - 0.5 * sweep);
                let along = min(raw, 6.2831853 - raw);
                let cut = (along - 0.5 * abs(sweep)) * length(v) + arc.w;
                let corner = s.end_w.y;
                let q = vec2<f32>(d - hw, cut) + vec2<f32>(corner);
                d = hw + length(max(q, vec2<f32>(0.0))) + min(max(q.x, q.y), 0.0) - corner;
            }
            t = 0.5;
        }
    } else {
        t = bezier_t(p, s.ctrl.xy, s.ctrl.zw, s.end_w.xy);
        d = length(p - bezier_at(s.ctrl.xy, s.ctrl.zw, s.end_w.xy, t));
    }
    // A round cap is a disc of the half width at each end of the visible window, so its distance
    // folds in before the window discards anything, and only the ends the window shows get a cap.
    if ((s.info.z & 1u) != 0u) {
        var e0: vec2<f32>;
        var e1: vec2<f32>;
        if (is_arc) {
            let r = s.end_w.x;
            e0 = s.ctrl.xy + r * vec2<f32>(cos(a0 + sweep * s0), sin(a0 + sweep * s0));
            e1 = s.ctrl.xy + r * vec2<f32>(cos(a0 + sweep * s1), sin(a0 + sweep * s1));
        } else {
            e0 = bezier_at(s.ctrl.xy, s.ctrl.zw, s.end_w.xy, s0);
            e1 = bezier_at(s.ctrl.xy, s.ctrl.zw, s.end_w.xy, s1);
        }
        let d0 = length(p - e0);
        let d1 = length(p - e1);
        let cap_d = min(d0, d1);
        if (t < s0 || t > s1) {
            if (cap_d > hw + aa) { discard; }
            d = cap_d;
            t = select(s1, s0, d0 <= d1);
        } else {
            d = min(d, cap_d);
        }
    } else {
        if (t < s0 || t > s1) { discard; }
        if (!is_arc) {
            let p0 = s.ctrl.xy;
            let p1 = s.ctrl.zw;
            let p2 = s.end_w.xy;
            if (s0 <= 0.0 && t <= 0.0) {
                var tg0 = p1 - p0;
                if (dot(tg0, tg0) < 1e-8) { tg0 = p2 - p0; }
                if (dot(p - p0, tg0) < 0.0) { discard; }
            }
            if (s1 >= 1.0 && t >= 1.0) {
                var tg1 = p2 - p1;
                if (dot(tg1, tg1) < 1e-8) { tg1 = p2 - p0; }
                if (dot(p - p2, tg1) > 0.0) { discard; }
            }
        }
    }
    let width = select(aa, 1.15 / max(u.scale, 1.0), is_arc && s.end_w.y > 0.0);
    let cov = clamp((hw + 0.5 * width - d) / max(width, 1e-4), 0.0, 1.0) * clip_cov;
    if (cov <= 0.002) { discard; }
    var fade = 1.0;
    if (feather > 0.01) {
        let span = max(len * u.scale, 1e-3);
        fade = clamp((t - s0) * span / feather, 0.0, 1.0);
        fade = fade * fade;
    }
    let period = arc.w;
    if ((s.info.z & 16u) != 0u && period > 0.01) {
        let duty = f32(s.info.y) / 255.0;
        if (fract(t * len / period) > duty) { discard; }
    }
    let ink = f16x4(s.ink);
    let a = ink.a * cov * fade;
    if (a <= 0.0005) { discard; }
    return vec4<f32>(max(ink.rgb * cov * fade + ign_dither(in.pos.xy) * a, vec3<f32>(0.0)), a);
}
@fragment
fn icon_fs(in: GlyphVOut) -> @location(0) vec4<f32> {
    let edge_a = run_clip_alpha(in.pt, in.clip_ix);
    if (edge_a <= 0.002) { discard; }
    let tex = textureSampleLevel(icon_tex, icon_samp, in.uv, 0.0);
    if (tex.a <= 0.002) { discard; }
    if (in.color.a > 0.001) {
        return in.color * (tex.a * edge_a);
    }
    return tex * edge_a;
}

// --- Instanced uploaded RGBA8 sRGB images (straight alpha, premultiplied here) ---
@group(1) @binding(0) var<storage, read> images: array<ImageInst>;
@group(1) @binding(1) var image_tex: texture_2d<f32>;
@group(1) @binding(2) var image_samp: sampler;

struct ImageVOut {
    @builtin(position) pos: vec4<f32>,
    @location(0) pt: vec2<f32>,
    @location(1) uv: vec2<f32>,
    @location(2) @interpolate(flat) iid: u32,
}

@vertex
fn image_vs(@builtin(vertex_index) vid: u32, @builtin(instance_index) iid: u32) -> ImageVOut {
    let m = images[iid];
    var offs = array<vec2<f32>, 6>(
        vec2<f32>(0.0, 0.0), vec2<f32>(1.0, 0.0), vec2<f32>(0.0, 1.0),
        vec2<f32>(1.0, 0.0), vec2<f32>(1.0, 1.0), vec2<f32>(0.0, 1.0),
    );
    let o = offs[vid];
    let pt = m.rect.xy + o * m.rect.zw;
    var out: ImageVOut;
    out.pos = to_ndc(pt);
    out.pt = pt;
    out.uv = mix(m.uv.xy, m.uv.zw, o);
    out.iid = iid;
    return out;
}

@fragment
fn image_fs(in: ImageVOut) -> @location(0) vec4<f32> {
    let m = images[in.iid];
    var clip_cov = 1.0;
    if ((m.flags & 32u) != 0u) {
        let cslot = m.flags >> 16u;
        if (cslot >= arrayLength(&clips)) { discard; }
        let aa = 0.75 / max(u.scale, 1.0);
        clip_cov = clip_coverage(clips[cslot], in.pt, aa);
        if (clip_cov <= 0.0005) { discard; }
    } else if (clipped(m.clip, in.pt)) {
        discard;
    }
    let c = textureSampleLevel(image_tex, image_samp, in.uv, 0.0);
    let pm = vec4<f32>(c.rgb * c.a, c.a);
    let out_col = pm * f16x4(m.tint) * clip_cov;
    if (out_col.a <= 0.0005) { discard; }
    return out_col;
}

// --- 9-tap separable Gaussian blur & QUAD_FROST overlay composite ---
@group(1) @binding(0) var<uniform> blur_u: BlurUniforms;
@group(1) @binding(1) var blur_src: texture_2d<f32>;
@group(1) @binding(2) var blur_samp: sampler;

struct FullscreenVOut {
    @builtin(position) pos: vec4<f32>,
    @location(0) uv: vec2<f32>,
}

@vertex
fn vs_fullscreen(@builtin(vertex_index) vid: u32) -> FullscreenVOut {
    let px = f32((vid << 1u) & 2u);
    let py = f32(vid & 2u);
    var out: FullscreenVOut;
    out.pos = vec4<f32>(px * 2.0 - 1.0, py * 2.0 - 1.0, 0.0, 1.0);
    out.uv = vec2<f32>(px, 1.0 - py);
    return out;
}

@fragment
fn fs_blur(in: FullscreenVOut) -> @location(0) vec4<f32> {
    var w = array<f32, 5>(0.2270270270, 0.1945945946, 0.1216216216, 0.0540540541, 0.0162162162);
    var acc = textureSample(blur_src, blur_samp, in.uv) * w[0];
    for (var i: u32 = 1u; i < 5u; i = i + 1u) {
        let o = blur_u.texel_step * f32(i);
        acc = acc + (textureSample(blur_src, blur_samp, in.uv + o) + textureSample(blur_src, blur_samp, in.uv - o)) * w[i];
    }
    return acc;
}

@group(2) @binding(0) var<uniform> frost_u: FrostedUni;
@group(2) @binding(1) var frost_src: texture_2d<f32>;
@group(2) @binding(2) var frost_samp: sampler;

struct FrostedVOut {
    @builtin(position) pos: vec4<f32>,
    @location(0) pt: vec2<f32>,
}

@vertex
fn vs_frosted(@builtin(vertex_index) vid: u32) -> FrostedVOut {
    let lo = frost_u.rect.xy - vec2<f32>(1.0);
    let hi = frost_u.rect.xy + frost_u.rect.zw + vec2<f32>(1.0);
    var corners = array<vec2<f32>, 6>(
        vec2<f32>(lo.x, lo.y), vec2<f32>(hi.x, lo.y), vec2<f32>(lo.x, hi.y),
        vec2<f32>(hi.x, lo.y), vec2<f32>(hi.x, hi.y), vec2<f32>(lo.x, hi.y),
    );
    let pt = corners[vid];
    var out: FrostedVOut;
    out.pos = vec4<f32>(g2_ndc(pt, frost_u.viewport), 0.0, 1.0);
    out.pt = pt;
    return out;
}

fn scroll_depth(y: f32) -> f32 {
    let t = clamp((y - frost_u.rect.y) / max(frost_u.rect.w, 1e-4), 0.0, 1.0);
    return select(t, 1.0 - t, ((frost_u.squircle >> 1u) & 3u) == 2u);
}

fn scroll_filter(pt: vec2<f32>, vertical: bool) -> vec4<f32> {
    let vp = max(frost_u.viewport, vec2<f32>(1.0));
    let t = scroll_depth(pt.y);
    let chrome = frost_u.rect.w > 28.0;
    let radius_pt = select(8.0 * smoothstep(0.0, 0.78, t), 14.0 * smoothstep(0.0, 0.74, t), chrome);
    let size = max(vec2<f32>(textureDimensions(frost_src)), vec2<f32>(1.0));
    let axis = select(vec2<f32>(1.0, 0.0), vec2<f32>(0.0, 1.0), vertical);
    let radius = min(radius_pt * frost_u.alpha * dot(axis, size / vp), 128.0);
    let uv = pt / vp;
    var sum = textureSampleLevel(frost_src, frost_samp, uv, 0.0);
    if (radius <= 1.0) { return sum; }

    // Read across the list boundary, but never past a split or into the panel rim.
    var lo = frost_u.rect.xy / vp + 0.5 / size;
    var hi = (frost_u.rect.xy + frost_u.rect.zw) / vp - 0.5 / size;
    if (chrome && vertical) {
        lo.y = 8.0 / vp.y;
        hi.y = 1.0 - lo.y;
    }
    hi = max(hi, lo);
    // Compact bell: (1 - x^2)^4 has zero slope as each new tap enters.
    // Combine adjacent texels with one bilinear fetch on each side.
    var weight = 1.0;
    var i = 1.0;
    loop {
        if (i >= radius) { break; }
        let x = vec2<f32>(i, i + 1.0) / radius;
        var w = clamp(vec2<f32>(1.0) - x * x, vec2<f32>(0.0), vec2<f32>(1.0));
        w = w * w;
        w = w * w;
        let pair = w.x + w.y;
        let offset = axis * (i + w.y / max(pair, 1e-8)) / size;
        sum = sum + pair * (textureSampleLevel(frost_src, frost_samp, clamp(uv + offset, lo, hi), 0.0)
                          + textureSampleLevel(frost_src, frost_samp, clamp(uv - offset, lo, hi), 0.0));
        weight = weight + 2.0 * pair;
        i = i + 2.0;
    }
    return sum / weight;
}

@fragment
fn fs_scroll_vertical(in: FrostedVOut) -> @location(0) vec4<f32> {
    return scroll_filter(in.pt, true);
}

// Group 1 (blur_src) holds a snapshot of the destination rect so fs_frosted computes
// mix(dst, b, k) for both RGB and alpha without requiring dual-source blending,
// matching Metal's FrostedFOut and avoiding alpha saturation on translucent panels.
@fragment
fn fs_frosted(in: FrostedVOut) -> @location(0) vec4<f32> {
    let half_sz = frost_u.rect.zw * 0.5;
    let p = in.pt - (frost_u.rect.xy + half_sz);
    let aa = 0.75 / max(frost_u.scale, 1.0);
    let grad_mode = (frost_u.squircle >> 1u) & 3u;
    let d = select(
        sdf_rrect(p, half_sz, frost_u.radius, (frost_u.squircle & 1u) != 0u),
        sdf_continuous(p, half_sz, frost_u.radius),
        (frost_u.squircle & 8u) != 0u,
    );
    let base_cov = g2_rrect_cov(d, p, half_sz, frost_u.radius, aa);
    let vp = max(frost_u.viewport, vec2<f32>(1.0));
    let dst_size = max(vec2<f32>(textureDimensions(blur_src)), vec2<f32>(1.0));
    let dst_uv = in.pos.xy / dst_size;
    if (grad_mode != 0u) {
        // Progressive directional scroll-edge blur + fade (1 = down/footer, 2 = up/header),
        // matching Metal's fs_frosted and D3D12's frosted_fs.
        let t = scroll_depth(in.pt.y);
        let chrome = frost_u.rect.w > 28.0;
        let side = vec2<f32>(in.pt.x - frost_u.rect.x, frost_u.rect.x + frost_u.rect.z - in.pt.x);
        let outer = select(1.0, smoothstep(1.0, 6.0, (1.0 - t) * frost_u.rect.w), chrome);
        var gk = base_cov * smoothstep(0.0, 8.0, min(side.x, side.y)) * outer;
        if (chrome) {
            let vp_c = vp * 0.5;
            let panel_d = sdf_continuous(in.pt - vp_c, max(vp_c - vec2<f32>(2.0), vec2<f32>(1.0)), 20.0);
            gk = gk * clamp(0.5 - panel_d / (2.0 * aa), 0.0, 1.0);
        }
        if (gk <= 0.0005) { discard; }
        var b = scroll_filter(in.pt, false);
        // Sample the clear left gutter (vertically filtered only, past the 22 pt rounded corners
        // and outside the 12 pt row margin) so transparent corners and icons never tint the veil.
        let gy_lo = frost_u.rect.y + 0.5;
        let gy_hi = max(frost_u.rect.y + frost_u.rect.w - 0.5, gy_lo);
        let gutter_y = select(clamp(in.pt.y, gy_lo, gy_hi), frost_u.rect.y + half_sz.y, chrome);
        let gutter = vec2<f32>(frost_u.rect.x + min(5.0, half_sz.x), gutter_y);
        let glass = textureSampleLevel(frost_src, frost_samp, gutter / vp, 0.0);
        let fa = clamp(frost_u.alpha, 0.0, 1.0);
        if (chrome) {
            let rem = max(1.0 - smoothstep(0.0, 0.76, t), 0.0);
            let transmission = select(0.0, pow(rem, 2.85), rem > 0.0);
            var veil = (1.0 - transmission) * fa;
            if (grad_mode == 2u) {
                veil = mix(veil, 1.0, smoothstep(0.20, 0.39, t));
            }
            b = mix(b, glass, veil);
        } else {
            let rem = max(1.0 - smoothstep(0.0, 0.88, t), 0.0);
            var veil = (1.0 - rem * rem) * fa;
            if (grad_mode == 2u) {
                veil = mix(veil, 1.0, smoothstep(0.58, 0.90, t));
            }
            b = mix(b, glass, veil);
        }
        let dst = textureSampleLevel(blur_src, blur_samp, dst_uv, 0.0);
        return mix(dst, b, gk);
    }
    let cov = base_cov * clamp(frost_u.alpha, 0.0, 1.0);
    if (cov <= 0.002) { discard; }
    let uv = clamp(in.pt / vp, vec2<f32>(0.0), vec2<f32>(1.0));
    let b = textureSampleLevel(frost_src, frost_samp, uv, 0.0);
    let dst = textureSampleLevel(blur_src, blur_samp, dst_uv, 0.0);
    return mix(dst, b, cov);
}
