// Switchblade Confetti Metal shaders: the Flood, blood as one merged fluid, in two passes.
// - `confetti_field_vs`/`confetti_field_fs` add every particle into a fluid field (R = fluid thickness, G = the
//   stain it leaves on the glass). `cf_pose` evaluates each particle's closed-form motion (a drop's flight
//   under gravity and air drag, a pool that pops open and sags, a streak whose head runs along its extent:
//   a drip that sticks and slips, or a pour that falls and drains off); it mirrors `confetti_pose_at` in
//   src/confetti.blood, which the unit tests cover.
// - `confetti_screen_vs`/`confetti_composite_fs` turn the field into wet blood: neighbours merge where their
//   thickness adds up, the surface normal comes from the field's slope, Beer-Lambert reds pool dark where the
//   fluid is deep, glints sit on the beads' shoulders, thin fluid stays a translucent smear, and the fluid
//   drops a small contact shadow on whatever is under the glass. No glow, no halo.
#include "confetti_types.metal"
#pragma METAL fp contract(off)

#define CF_KIND_DROP   0u
#define CF_KIND_POOL   1u
#define CF_KIND_STREAK 2u
// The widest the fluid's rounded shoulder gets, in points, and how far past its edge a particle's field reaches.
#define CF_SOFT_MAX_PT 7.0f

// Jimenez interleaved gradient noise (sub-LSB dither against 8-bit banding).
static inline float confetti_dither(float2 pixel_pos) {
    float n = fract(52.9829189f * fract(dot(pixel_pos, float2(0.06711056f, 0.00583715f))));
    return (n - 0.5f) / 255.0f;
}

struct CfPose {
    float2 head;
    float2 tail;
    float  r_head;
    float  r_tail;
    float  amp;
    float  film;
    bool   live;
};

// How far along its extent a streak's head is, s (0..1) through its travel: a drip sticks and slips as it
// runs out, a pour falls ever faster.
static inline float cf_streak_ease(uint kind_seed, float s) {
    if ((kind_seed & 32u) != 0u) {
        float beats = 6.2831853f * (2.0f + float((kind_seed >> 8u) & 1u));
        float w = s - 0.5f * sin(beats * s) / beats;
        return 1.0f - (1.0f - w) * (1.0f - w);
    }
    return s * s;
}

static inline CfPose cf_pose(ConfettiParticle p, constant ConfettiUniforms &u) {
    CfPose o;
    o.head = float2(p.x0, p.y0);
    o.tail = o.head;
    o.r_head = 0.0f;
    o.r_tail = 0.0f;
    o.amp = 0.0f;
    o.film = 0.0f;
    o.live = false;
    float tau = u.elapsed_s - p.delay_s;
    if (tau < 0.0f || tau >= p.life_s) return o;
    o.live = true;
    uint kind = p.kind_seed & 7u;
    bool reduced = (u.flags & 1u) != 0u;
    float life = max(p.life_s, 0.001f);
    bool still = reduced || (p.kind_seed & 8u) != 0u;
    float window = min(0.9f, 0.6f * life);
    float thin = still ? 0.0f : smoothstep(life - window, life - 0.3f * window, tau);
    float dry = still ? 0.0f : smoothstep(life - 0.5f * window, life, tau);
    // Nothing fades in: a particle arrives at full thickness, so whatever a drop turns into as it hits the
    // glass takes over on the very frame the drop ends.
    o.amp = p.amp * (1.0f - thin);
    o.film = p.film * (1.0f - dry);
    float span = max(p.span_s, 0.001f);
    if (kind == CF_KIND_DROP) {
        float x;
        float y;
        float vx;
        float vy;
        if (u.drag > 0.001f) {
            float d = exp(-u.drag * tau);
            float e = (1.0f - d) / u.drag;
            x = p.x0 + p.vx * e;
            y = p.y0 + p.vy * e + (u.gravity / u.drag) * (tau - e);
            vx = p.vx * d;
            vy = p.vy * d + u.gravity * e;
        } else {
            x = p.x0 + p.vx * tau;
            y = p.y0 + p.vy * tau + 0.5f * u.gravity * tau * tau;
            vx = p.vx;
            vy = p.vy + u.gravity * tau;
        }
        float r = p.radius_pt;
        float speed = length(float2(vx, vy));
        float streak = min(speed * p.span_s, 7.0f * r);
        float2 dir = (speed >= 1.0f) ? float2(vx, vy) / speed : float2(0.0f, 1.0f);
        o.head = float2(x, y);
        o.tail = o.head - dir * streak;
        o.r_head = r;
        o.r_tail = r * (1.0f - 0.75f * clamp(streak / (4.0f * r), 0.0f, 1.0f));
        return o;
    }
    if (kind == CF_KIND_POOL) {
        float s = min(tau / span, 1.0f) - 1.0f;
        float pop = reduced ? 1.0f : 1.0f + 2.2f * s * s * s + 1.2f * s * s;
        o.r_head = p.radius_pt * (0.3f + 0.7f * pop);
        o.r_tail = o.r_head;
        o.head = float2(p.x0, reduced ? p.y0 : p.y0 + p.shape * max(tau - span, 0.0f));
        o.tail = o.head;
        return o;
    }
    // A streak. Under Reduce Motion it is already at full stretch and nothing drains.
    float s = reduced ? 1.0f : clamp(tau / span, 0.0f, 1.0f);
    float2 extent = float2(p.vx, p.vy);
    float prog = cf_streak_ease(p.kind_seed, s);
    float drain = clamp((tau / life - 0.45f) / (1.0f - 0.45f), 0.0f, 1.0f);
    float tail = ((p.kind_seed & 16u) != 0u && !reduced) ? prog * drain * drain : 0.0f;
    o.head = float2(p.x0, p.y0) + extent * prog;
    o.tail = float2(p.x0, p.y0) + extent * tail;
    o.r_head = p.radius_pt;
    o.r_tail = p.radius_pt * p.shape;
    return o;
}

struct CfFieldVOut {
    float4 pos    [[position]];
    // Points in the particle's own frame: x runs from its tail toward its head, y across.
    float2 q;
    float  len    [[flat]];
    float  r_head [[flat]];
    float  r_tail [[flat]];
    float  amp    [[flat]];
    float  film   [[flat]];
    // A pool's elongation along x (0 = round).
    float  extra  [[flat]];
    float  seed   [[flat]];
    // The particle's kind and flag bits (kind_seed's low byte).
    uint   kind   [[flat]];
};

static inline float4 cf_clip(float2 pt, constant ConfettiUniforms &u) {
    return float4((pt.x / u.viewport_w) * 2.0f - 1.0f, 1.0f - (pt.y / u.viewport_h) * 2.0f, 0.0f, 1.0f);
}

static inline float2 cf_corner(uint vid) {
    const float2 corners[6] = {
        float2(0.0f, -1.0f), float2(1.0f, -1.0f), float2(0.0f, 1.0f),
        float2(1.0f, -1.0f), float2(1.0f, 1.0f), float2(0.0f, 1.0f)
    };
    return corners[vid];
}

vertex CfFieldVOut confetti_field_vs(
    uint vid                               [[vertex_id]],
    uint iid                               [[instance_id]],
    device const ConfettiParticle *parts   [[buffer(0)]],
    constant ConfettiUniforms &u           [[buffer(1)]]
) {
    ConfettiParticle p = parts[iid];
    CfPose pose = cf_pose(p, u);
    CfFieldVOut out;
    out.pos = float4(-2.0f, -2.0f, 0.0f, 1.0f);
    out.q = float2(0.0f, 0.0f);
    out.len = 0.0f;
    out.r_head = pose.r_head;
    out.r_tail = pose.r_tail;
    out.amp = pose.amp;
    out.film = pose.film;
    out.extra = 0.0f;
    out.seed = float(p.kind_seed >> 8u) / 16777215.0f;
    out.kind = p.kind_seed & 255u;
    uint kind = p.kind_seed & 7u;
    if (!pose.live || (pose.amp <= 0.0f && pose.film <= 0.0f) || u.viewport_w <= 0.0f || u.viewport_h <= 0.0f) return out;

    float pad = (kind == CF_KIND_DROP ? 2.0f : 1.0f) * CF_SOFT_MAX_PT + 1.5f / max(u.scale, 0.5f);
    float2 origin = pose.tail;
    float2 axis = float2(1.0f, 0.0f);
    float x_lo;
    float x_hi;
    float half_wid;
    if (kind == CF_KIND_POOL) {
        float el = length(float2(p.vx, p.vy));
        if (el > 0.001f) axis = float2(p.vx, p.vy) / el;
        out.extra = el;
        float reach = pose.r_head * 1.2f * (1.0f + el) + pad;
        x_lo = -reach;
        x_hi = reach;
        half_wid = pose.r_head * 1.2f + pad;
    } else {
        float len = length(pose.head - pose.tail);
        axis = (len > 0.001f) ? (pose.head - pose.tail) / len : float2(0.0f, 1.0f);
        out.len = len;
        x_lo = -(pose.r_tail + pad);
        x_hi = len + pose.r_head + pad;
        // A drip's trail meanders by up to its own width.
        half_wid = max(pose.r_head, pose.r_tail) + pose.r_tail + pad;
    }
    float2 perp = float2(-axis.y, axis.x);
    float2 c = cf_corner(vid);
    float2 q = float2(mix(x_lo, x_hi, c.x), c.y * half_wid);
    out.q = q;
    out.pos = cf_clip(origin + axis * q.x + perp * q.y, u);
    return out;
}

// Signed distance to a tapered capsule along +x: radius r0 at the origin, r1 at (len, 0).
static inline float cf_capsule_sd(float2 q, float len, float r0, float r1) {
    float2 p = float2(abs(q.y), q.x);
    float h = max(len, 0.0001f);
    float b = clamp((r0 - r1) / h, -0.999f, 0.999f);
    float a = sqrt(1.0f - b * b);
    float k = dot(p, float2(-b, a));
    if (k < 0.0f) return length(p) - r0;
    if (k > a * h) return length(p - float2(0.0f, h)) - r1;
    return dot(p, float2(a, b)) - r0;
}

// The field one particle adds: R = fluid, G = stain. Both are 0.5 at the particle's own edge, rise over a
// rounded shoulder inside it and fall to nothing just outside, so neighbours bridge where they nearly touch.
fragment float4 confetti_field_fs(CfFieldVOut in [[stage_in]]) {
    float sd;
    float soft;
    uint kind = in.kind & 7u;
    if (kind == CF_KIND_POOL) {
        // A lobed pool, stretched along x by its elongation.
        float2 d = float2(in.q.x / (1.0f + in.extra), in.q.y);
        float th = atan2(d.y, d.x);
        float lobes = 1.0f + 0.15f * cos(3.0f * th + in.seed * 37.0f) + 0.09f * cos(5.0f * th + in.seed * 91.0f + 1.7f)
            + 0.05f * cos(8.0f * th + in.seed * 173.0f + 4.1f);
        sd = length(d) - 0.86f * in.r_head * lobes;
        soft = clamp(in.r_head * 0.55f, 1.0f, CF_SOFT_MAX_PT);
    } else if ((in.kind & 32u) != 0u) {
        // A drip: a thin trail that meanders a little, and a heavy bead hanging at its head.
        float bead_from = max(in.len - 2.6f * in.r_head, 0.0f);
        float2 q = float2(in.q.x, in.q.y + in.r_tail * 0.8f * sin(in.q.x * 0.035f + in.seed * 40.0f) * (1.0f - smoothstep(bead_from, in.len, in.q.x)));
        float trail = cf_capsule_sd(q, in.len, in.r_tail * 0.7f, in.r_tail);
        float bead = cf_capsule_sd(float2(q.x - bead_from, q.y), in.len - bead_from, in.r_tail, in.r_head);
        sd = min(trail, bead);
        soft = clamp(bead < trail ? in.r_head : in.r_tail, 1.0f, CF_SOFT_MAX_PT);
    } else {
        float along = clamp(in.q.x / max(in.len, 0.001f), 0.0f, 1.0f);
        sd = cf_capsule_sd(in.q, in.len, in.r_tail, in.r_head);
        // A drop in the air is round all the way through; a streak on the glass flattens like a pool.
        soft = clamp(mix(in.r_tail, in.r_head, along), 1.0f, kind == CF_KIND_DROP ? 2.0f * CF_SOFT_MAX_PT : CF_SOFT_MAX_PT);
    }
    float t = clamp(0.5f - 0.5f * sd / soft, 0.0f, 1.0f);
    float s = t * t * t * (t * (6.0f * t - 15.0f) + 10.0f);
    return float4(in.amp * s, in.film * s, 0.0f, 0.0f);
}

struct CfScreenVOut {
    float4 pos [[position]];
    float2 uv;
};

vertex CfScreenVOut confetti_screen_vs(uint vid [[vertex_id]]) {
    CfScreenVOut out;
    float2 c = float2(float((vid << 1u) & 2u), float(vid & 2u));
    out.pos = float4(c * 2.0f - 1.0f, 0.0f, 1.0f);
    out.uv = float2(c.x, 1.0f - c.y);
    return out;
}

// Fluid piled on fluid levels out: thickness passes through unchanged up to the surface level (0.5) and
// saturates above it, so overlapping pools read as one body with soft folds instead of stacked terraces.
static inline float cf_level(float h) {
    return h <= 0.5f ? h : 0.5f + 0.5f * (1.0f - exp(-(h - 0.5f)));
}

// A stand-in desktop for headless proofs: a dim wallpaper with two windows, all shades of one backdrop color.
static inline float3 cf_proof_backdrop(float2 uv, constant ConfettiUniforms &u) {
    float3 bg = float3(u.bg_r, u.bg_g, u.bg_b);
    bool dark = (u.flags & 4u) != 0u;
    float2 pt = uv * float2(u.viewport_w, u.viewport_h);
    float3 wall = dark ? bg * mix(2.6f, 0.9f, uv.y) + 0.004f : bg * mix(0.70f, 0.82f, uv.y);
    float2 a = abs(pt - float2(u.viewport_w * 0.36f, u.viewport_h * 0.47f)) - float2(u.viewport_w * 0.27f, u.viewport_h * 0.33f);
    float2 b = abs(pt - float2(u.viewport_w * 0.75f, u.viewport_h * 0.58f)) - float2(u.viewport_w * 0.19f, u.viewport_h * 0.30f);
    float win_a = 1.0f - smoothstep(-1.0f, 1.0f, length(max(a, 0.0f)) + min(max(a.x, a.y), 0.0f) - 10.0f);
    float win_b = 1.0f - smoothstep(-1.0f, 1.0f, length(max(b, 0.0f)) + min(max(b.x, b.y), 0.0f) - 10.0f);
    float3 face_a = dark ? bg * 5.5f + 0.012f : bg * 1.02f;
    float3 face_b = dark ? bg * 9.0f + 0.03f : bg * 0.93f;
    float3 rgb = mix(wall, face_a, win_a);
    return mix(rgb, face_b, win_b);
}

fragment float4 confetti_composite_fs(
    CfScreenVOut in               [[stage_in]],
    constant ConfettiUniforms &u  [[buffer(1)]],
    texture2d<float> field        [[texture(0)]],
    sampler smp                   [[sampler(0)]]
) {
    bool proof = (u.flags & 2u) != 0u;
    float2 uv_pt = 1.0f / float2(u.viewport_w, u.viewport_h);
    float2 f = field.sample(smp, in.uv).rg;
    // The light comes from the upper left, so the fluid's shadow falls down and to the right.
    float f_shadow = field.sample(smp, in.uv - float2(2.5f, 4.0f) * uv_pt).r;
    if (!proof && f.r <= 0.003f && f.g <= 0.003f && f_shadow <= 0.003f) discard_fragment();

    float aa = clamp(fwidth(f.r) * 0.75f, 0.0005f, 0.2f);
    float body = smoothstep(0.5f - aa, 0.5f + aa, f.r);
    float heavy = smoothstep(0.6f, 2.4f, f.g);
    float stain = smoothstep(0.38f, 0.60f, f.g) * mix(0.36f, 0.86f, heavy);
    float shadow = 0.28f * smoothstep(0.22f, 0.72f, f_shadow);

    // Surface normal from the field's slope (central differences, one field texel apart).
    float2 texel = float2(u.field_du, u.field_dv);
    float hx = cf_level(field.sample(smp, in.uv + float2(texel.x, 0.0f)).r) - cf_level(field.sample(smp, in.uv - float2(texel.x, 0.0f)).r);
    float hy = cf_level(field.sample(smp, in.uv + float2(0.0f, texel.y)).r) - cf_level(field.sample(smp, in.uv - float2(0.0f, texel.y)).r);
    float2 slope = float2(hx, hy) / (2.0f * max(texel / uv_pt, float2(0.001f, 0.001f)));
    float3 n = normalize(float3(-slope * 12.0f, 1.0f));
    float3 light = normalize(float3(-0.42f, -0.62f, 0.66f));
    float3 half_v = normalize(light + float3(0.0f, 0.0f, 1.0f));

    float3 peak = float3(u.peak_r, u.peak_g, u.peak_b);
    float3 rest = float3(u.rest_r, u.rest_g, u.rest_b);
    // Beer-Lambert: a vivid arterial rim that pools into deep crimson where the fluid is thick.
    float depth = clamp((cf_level(f.r) - 0.5f) * 2.0f, 0.0f, 1.0f);
    float absorbed = 1.0f - exp(-depth * 4.5f);
    float3 thin_rgb = mix(rest, peak, 0.3f) * float3(0.86f, 0.80f, 0.80f);
    // The light theme's reds are darker to begin with, so they are deepened less.
    float3 deep = rest * (((u.flags & 4u) != 0u) ? float3(0.17f, 0.035f, 0.045f) : float3(0.40f, 0.10f, 0.13f));
    float3 fluid = mix(thin_rgb, deep, absorbed * 0.92f);
    fluid *= 0.55f + 0.45f * max(dot(n, light), 0.0f);
    float n_h = max(dot(n, half_v), 0.0f);
    float glint = (pow(n_h, 70.0f) + 0.12f * pow(n_h, 28.0f)) * u.spec_strength;
    fluid += float3(1.0f, 0.93f, 0.90f) * glint;
    float3 smear = rest * mix(float3(0.52f, 0.22f, 0.24f), float3(0.34f, 0.07f, 0.09f), heavy);

    // Bottom to top: contact shadow, stain, fluid (premultiplied).
    float envelope = 1.0f;
    if ((u.flags & 1u) != 0u) {
        envelope = smoothstep(0.0f, 0.2f, u.elapsed_s) * (1.0f - smoothstep(u.total_s - 0.4f, u.total_s, u.elapsed_s));
    }
    shadow *= envelope * (1.0f - body);
    stain *= envelope;
    body *= envelope * 0.97f;
    float3 rgb = smear * stain;
    float a = stain + shadow * (1.0f - stain);
    rgb = fluid * body + rgb * (1.0f - body);
    a = body + a * (1.0f - body);
    if (proof) {
        rgb += cf_proof_backdrop(in.uv, u) * (1.0f - a);
        a = 1.0f;
    }
    // The target is sRGB-encoded, so the dither shrinks with the color to stay under one step in the darks.
    rgb = clamp(rgb + confetti_dither(in.pos.xy) * sqrt(max(rgb, 0.0005f)) * 1.4f, 0.0f, 1.0f);
    return float4(rgb, a);
}
