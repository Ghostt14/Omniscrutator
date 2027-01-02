// The launcher encodes its window edge as a single PANEL_BEVEL quad.
// Mirror the Metal host's continuous corners and two one-pixel strokes.
// This entry point shares the desktop WGSL's quad vertex and buffer layout.
@fragment
fn panel_fs(in: QuadVOut) -> @location(0) vec4<f32> {
    let q = quads[in.iid];
    let half_size = q.rect.zw * 0.5;
    let p = in.pt - (q.rect.xy + half_size);
    let box = min(f16x4(q.radii).x * 1.241, min(half_size.x, half_size.y));
    let delta = abs(p) - (half_size - vec2<f32>(box));
    let t = max(delta, vec2<f32>(0.0)) / max(box, 0.0001);
    let distance = (pow(pow(t.x, 2.611) + pow(t.y, 2.611), 1.0 / 2.611) - 1.0) * box
        + min(max(delta.x, delta.y), 0.0);
    let slope = vec2<f32>(dpdx(distance), dpdy(distance));
    let mag = max(length(slope), 0.5 / u.scale);
    let px = distance / mag;
    let cover = saturate(0.5 - px);
    if (cover <= 0.0) { discard; }
    let base = f16x4(q.fill);
    if (px <= -2.5) { return base; }
    let border = f16x4(q.border);
    let gain = mix(border.xz, border.yw, 0.5 + 0.5 * slope.y / mag);
    let key = f16x4(q.second_ink) * gain.x;
    let lip = f16x4(q.shadow) * gain.y;
    let outside = saturate(-0.5 - px);
    let inside = saturate(-1.5 - px);
    let edge = key + base * (1.0 - key.a);
    let face = lip + base * (1.0 - lip.a);
    return edge * (cover - outside) + face * (outside - inside) + base * inside;
}
