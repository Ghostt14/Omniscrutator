// Ink in still water: the viscous field and shader from blood-lang.org, lit by the app icon.
// The pointer drags the water it touches, a click on the hero pushes it outward and a flick of
// the icon sends one stronger ring. Without WebGL2 the page keeps its painted glow.
(() => {
  const top = document.querySelector('.top'), hero = top.querySelector('.hero'), icon = top.querySelector('.icon');
  const box = document.createElement('div'), canvas = document.createElement('canvas');
  box.className = 'ink';
  box.setAttribute('aria-hidden', 'true');
  box.append(canvas);
  const gl = canvas.getContext('webgl2', { alpha: false, antialias: false, depth: false, stencil: false, powerPreference: 'low-power' });
  if (!gl) return;
  top.prepend(box);

  const still = matchMedia('(prefers-reduced-motion: reduce)');
  // gain: water speed per unit of hand speed. couple, visc, drag, relax: per second. radius and
  // reach: fractions of the short side. kick: peak outward speed of a press, over `press` seconds.
  const FEEL = { gain: .08, couple: 9, radius: .1, visc: 9, drag: 2.2, relax: .5, kick: .16, reach: .18, press: .5 };
  const N = 48, PULSES = 6, PULSE = 2.5, BUDGET = 600_000;
  // The water is already stained on arrival, then blooms for a few seconds more.
  const BLOOM = 9, HEAD = .34;

  // Per cell: velocity x, y, then how far the ink there has been carried x, y.
  const cells = new Float32Array(N * N * 4), prev = new Float32Array(cells.length);
  const here = [0, 0, 0, 0], near = [0, 0, 0, 0], sum = [0, 0, 0, 0];
  const sample = (x, y, out) => {
    x = Math.min(Math.max(x, 0), N - 1);
    y = Math.min(Math.max(y, 0), N - 1);
    const x0 = x | 0, y0 = y | 0, x1 = Math.min(x0 + 1, N - 1), y1 = Math.min(y0 + 1, N - 1), fx = x - x0, fy = y - y0;
    const a = (y0 * N + x0) * 4, b = (y0 * N + x1) * 4, c = (y1 * N + x0) * 4, d = (y1 * N + x1) * 4;
    for (let k = 0; k < 4; k++) {
      const t = prev[a + k] + (prev[b + k] - prev[a + k]) * fx;
      out[k] = t + (prev[c + k] + (prev[d + k] - prev[c + k]) * fx - t) * fy;
    }
  };
  const flow = (dt, w, h, seg, hand, pushes) => {
    prev.set(cells);
    const U = Math.min(w, h), cw = w / N, ch = h / N;
    const visc = 1 - Math.exp(-dt * FEEL.visc), drag = Math.exp(-dt * FEEL.drag), relax = Math.exp(-dt * FEEL.relax);
    const abx = seg[2] - seg[0], aby = seg[3] - seg[1], ab2 = Math.max(abx * abx + aby * aby, 1e-4);
    for (let j = 0; j < N; j++) for (let i = 0; i < N; i++) {
      const o = (j * N + i) * 4, px = (i + .5) * cw, py = (j + .5) * ch;
      // Ride the flow back one step, then ease toward the neighbors.
      const bx = i - prev[o] * U / cw * dt, by = j - prev[o + 1] * U / ch * dt;
      sample(bx, by, here);
      sum.fill(0);
      for (let s = 0; s < 4; s++) {
        sample(bx + (s === 0) - (s === 1), by + (s === 2) - (s === 3), near);
        for (let k = 0; k < 4; k++) sum[k] += near[k] * .25;
      }
      let vx = (here[0] + (sum[0] - here[0]) * visc) * drag, vy = (here[1] + (sum[1] - here[1]) * visc) * drag;
      const dx = here[2] + (sum[2] - here[2]) * visc * .5, dy = here[3] + (sum[3] - here[3]) * visc * .5;
      if (hand[2] > 0) {
        const ax = px - seg[0], ay = py - seg[1], t = Math.min(Math.max((ax * abx + ay * aby) / ab2, 0), 1);
        const cx = (ax - abx * t) / U, cy = (ay - aby * t) / U;
        const g = Math.exp(-(cx * cx + cy * cy) / (FEEL.radius * FEEL.radius)) * hand[2];
        vx += (hand[0] - vx) * g;
        vy += (hand[1] - vy) * g;
      }
      for (const p of pushes) {
        const rx = (px - p.x) / U, ry = (py - p.y) / U, r = Math.hypot(rx, ry), x = r / FEEL.reach;
        const g = x * Math.exp(-x * x) * 2.33 * p.now / Math.max(r, 1e-4);
        vx += rx * g;
        vy += ry * g;
      }
      cells[o] = vx;
      cells[o + 1] = vy;
      cells[o + 2] = (dx + vx * dt) * relax;
      cells[o + 3] = (dy + vy * dt) * relax;
    }
  };

  const VERTEX = `#version 300 es
void main() {
  vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
  gl_Position = vec4(p * 2. - 1., 0., 1.);
}`;

  const FRAGMENT = `#version 300 es
precision highp float;
uniform vec2 uRes;       // canvas px
uniform float uScale;    // canvas px per CSS px
uniform float uTime, uEmerge;
uniform vec4 uPulses[6]; // xy: origin in CSS px, z: age in seconds (below 0 is idle), w: strength
uniform vec2 uLamp;      // CSS px, the middle of the app icon
uniform sampler2D uNoise, uField;
out vec4 o;

const vec3 BG = vec3(11., 10., 11.) / 255.;
const vec3 WINE = vec3(46., 10., 17.) / 255.;
const float UNIT = 900.;
const float PULSE = 2.5;

float fbm(vec2 p) {
  return texture(uNoise, p).r * .5
    + texture(uNoise, p * 2.07 + vec2(.31, .67)).g * .3
    + texture(uNoise, p * 4.13 + vec2(.83, .19)).b * .2;
}

void main() {
  vec2 view = uRes / uScale;
  vec2 p = vec2(gl_FragCoord.x, uRes.y - gl_FragCoord.y) / uScale;
  float U = min(view.x, view.y);
  float t = uTime;

  vec4 f = texture(uField, p / view);
  vec2 D = f.zw * U / (1. + length(f.zw) / .11);
  float crest = clamp(length(f.xy) / .28, 0., 1.) * .34;
  vec2 s = p / UNIT;
  vec2 wob = (vec2(texture(uNoise, s * 2.4).r, texture(uNoise, s * 2.4 + .5).g) - .5) * 3.8;

  // Each ring swirls the plumes outward. The stronger ones also open a bloom where they start.
  vec2 push = vec2(0.);
  float raw = 0., drops = 0.;
  for (int i = 0; i < 6; i++) {
    float age = uPulses[i].z;
    if (age < 0. || age >= PULSE) continue;
    float k = age / PULSE;
    vec2 dp = p - uPulses[i].xy;
    float dist = length(dp);
    vec2 dir = dp / max(dist, 1.);
    float reach = (.015 + .66 * (1. - pow(1. - k, 2.))) * UNIT;
    float band = (.09 + .18 * k) * UNIT;
    float warp = (fbm(s * .85 + vec2(float(i) * .19, t * .018)) - .5) * 92.;
    float off = (dist + warp - reach) / band;
    float w = exp(-off * off) * pow(1. - k, 1.35) * smoothstep(0., .08, k) * uPulses[i].w;
    push += (dir * 54. + vec2(-dir.y, dir.x) * warp * .24) * w;
    raw += w;
    float extra = max(0., uPulses[i].w - .95);
    if (extra > 0.) {
      float rad = 36. + 175. * (1. - pow(1. - k, 2.4));
      float fringe = (fbm(s * 2.1 + vec2(float(i) * .37, -t * .025)) - .5) * 68.;
      float q = max(0., dist + fringe) / rad;
      drops += exp(-q * q) * smoothstep(0., .05, k) * pow(1. - k, 1.45) * extra;
    }
  }
  float swell = 1. - exp(-raw * 1.15);
  float bloom = 1. - exp(-drops * 1.9);

  vec2 sq = (p - D - push + wob) / UNIT;

  // Each region arrives in its own time, then everything drifts on one slow flow.
  float a = clamp((texture(uNoise, s * .3 + vec2(.17, .53)).a * .75 + texture(uNoise, s * .7 + vec2(.6, .2)).r * .25 - .25) / .5, 0., 1.);
  float lc = smoothstep(a * .6, a * .6 + .4, uEmerge);
  vec2 flow = vec2(fbm(sq * .45 + vec2(t * .011, 0.)), fbm(sq * .45 + vec2(.5, .9) - vec2(0., t * .009))) - .5;

  // A few tall plumes, the way ink sinks through still water, and silt between them.
  // They lean with the blade, and hang from the icon so every window width gets the same picture.
  vec2 sp = mat2(.913, -.408, .408, .913) * (sq - uLamp / UNIT) * vec2(.3, .16) + vec2(0.891, 0.891);
  float m = texture(uNoise, sp + flow * .16 + vec2(t * .0009, -t * .0013)).r * .66
    + texture(uNoise, sp * 2.07 + flow * .22 + vec2(.31, .67 - t * .0021)).g * .26
    + texture(uNoise, sp * 4.13 + flow * .2 + vec2(.83, .19)).b * .08;
  // They're thickest around the icon, where the ink comes from.
  vec2 sd = (p - uLamp - vec2(110., 70.)) / vec2(560., 400.);
  m += .23 * exp(-dot(sd, sd));
  float pool = smoothstep(.43, .79, m);
  float body = .8 + .2 * fbm(sq * 1.1 + flow * .4 + vec2(0., t * .004));
  float silt = .035 + .085 * smoothstep(.35, .8, fbm(sq * .35 + flow * .6 + vec2(-t * .003, t * .002)));
  float dens = (pool * body + silt) * pow(lc, .7);

  // The icon is the only light in the room. Stirring the water lifts the clouds.
  vec2 rd = p - uLamp;
  float lit = exp(-dot(rd, rd) / (.17 * UNIT * UNIT));
  float stir = clamp(length(D + push * .5) / (.025 * U), 0., 1.);
  dens *= .4 + .85 * lit + .34 * stir + crest * .5 + .68 * swell;
  dens = clamp(dens + crest * .05 + bloom * .58, 0., 1.);

  vec3 col = mix(BG, WINE, dens);
  col += vec3(26., 4., 8.) / 255. * lit * dens;
  col += vec3(34., 5., 10.) / 255. * swell * smoothstep(.05, .48, dens);
  col += vec3(72., 10., 20.) / 255. * bloom * (.35 + .65 * smoothstep(.08, .62, dens));
  float ign = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(.06711056, .00583715))));
  col += (ign - .5) / 255. * smoothstep(0., .04, dens);

  // The ground takes over well before the canvas ends, so there is no seam.
  o = vec4(mix(col, BG, smoothstep(.5, 1., p.y / view.y)), 1.);
}`;

  // Seeded, tileable value noise in four channels. Every visit gets the same water.
  const noise = (size, grid) => {
    const out = new Uint8Array(size * size * 4), ease = t => t * t * t * (t * (t * 6 - 15) + 10);
    let seed = 0x9e3779b9;
    const random = () => {
      seed = seed + 0x6d2b79f5 | 0;
      let t = Math.imul(seed ^ seed >>> 15, 1 | seed);
      t ^= t + Math.imul(t ^ t >>> 7, 61 | t);
      return ((t ^ t >>> 14) >>> 0) / 4294967296;
    };
    for (let c = 0; c < 4; c++) {
      const lattice = Array.from({ length: grid * grid }, random);
      const at = (x, y) => lattice[y % grid * grid + x % grid];
      for (let y = 0; y < size; y++) for (let x = 0; x < size; x++) {
        const gx = x / size * grid, gy = y / size * grid, ix = gx | 0, iy = gy | 0, fx = ease(gx - ix), fy = ease(gy - iy);
        const a = at(ix, iy) + (at(ix + 1, iy) - at(ix, iy)) * fx, b = at(ix, iy + 1) + (at(ix + 1, iy + 1) - at(ix, iy + 1)) * fx;
        out[(y * size + x) * 4 + c] = Math.round((a + (b - a) * fy) * 255);
      }
    }
    return out;
  };

  let loc, field;
  const build = () => {
    const program = gl.createProgram();
    for (const [type, source] of [[gl.VERTEX_SHADER, VERTEX], [gl.FRAGMENT_SHADER, FRAGMENT]]) {
      const shader = gl.createShader(type);
      gl.shaderSource(shader, source);
      gl.compileShader(shader);
      gl.attachShader(program, shader);
      gl.deleteShader(shader);
    }
    gl.linkProgram(program);
    if (!gl.getProgramParameter(program, gl.LINK_STATUS)) return false;
    gl.useProgram(program);
    loc = Object.fromEntries(['uRes', 'uScale', 'uTime', 'uEmerge', 'uLamp', 'uPulses', 'uNoise', 'uField'].map(n => [n, gl.getUniformLocation(program, n)]));
    const texture = (unit, wrap) => {
      const t = gl.createTexture();
      gl.activeTexture(gl.TEXTURE0 + unit);
      gl.bindTexture(gl.TEXTURE_2D, t);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, wrap);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, wrap);
      return t;
    };
    texture(0, gl.REPEAT);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, 128, 128, 0, gl.RGBA, gl.UNSIGNED_BYTE, noise(128, 8));
    field = texture(1, gl.CLAMP_TO_EDGE);
    gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA16F, N, N);
    gl.uniform1i(loc.uNoise, 0);
    gl.uniform1i(loc.uField, 1);
    upload();
    return true;
  };
  const upload = () => gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, N, N, gl.RGBA, gl.FLOAT, cells);

  let w = 1, h = 1, scale = 1, lamp = [0, 0], clock = 0, stirred = -99;
  const fit = () => {
    w = Math.max(1, box.clientWidth);
    h = Math.max(1, box.clientHeight);
    scale = Math.min(Math.min(devicePixelRatio || 1, 1.5) * .5, Math.sqrt(BUDGET / (w * h)));
    const cw = Math.round(w * scale), ch = Math.round(h * scale);
    if (canvas.width !== cw) canvas.width = cw;
    if (canvas.height !== ch) canvas.height = ch;
    const b = box.getBoundingClientRect(), r = icon.getBoundingClientRect();
    lamp = [r.left - b.left + r.width / 2, r.top - b.top + r.height / 2];
  };

  const rings = Array.from({ length: PULSES }, () => ({ x: 0, y: 0, at: -99, strength: 0 })), uniform = new Float32Array(PULSES * 4);
  let next = 0, presses = [];
  const draw = () => {
    if (gl.isContextLost()) return;
    gl.viewport(0, 0, canvas.width, canvas.height);
    gl.uniform2f(loc.uRes, canvas.width, canvas.height);
    gl.uniform1f(loc.uScale, scale);
    gl.uniform1f(loc.uTime, clock);
    gl.uniform1f(loc.uEmerge, 1 - (1 - Math.min(HEAD + clock / BLOOM * (1 - HEAD), 1)) ** 2.4);
    gl.uniform2f(loc.uLamp, lamp[0], lamp[1]);
    rings.forEach((r, i) => uniform.set([r.x, r.y, clock - r.at < PULSE ? clock - r.at : -1, r.strength], i * 4));
    gl.uniform4fv(loc.uPulses, uniform);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
  };

  // Touch the water exactly where the hand is, and smooth only its speed.
  const hand = { x: 0, y: 0, vx: 0, vy: 0, tx: 0, ty: 0, live: false, fresh: false, presence: 0 };
  const stir = dt => {
    const U = Math.min(w, h), k = 1 - Math.exp(-dt / .06);
    hand.presence += (hand.live - hand.presence) * (1 - Math.exp(-dt * 2.5));
    if (hand.fresh) Object.assign(hand, { x: hand.tx, y: hand.ty, vx: 0, vy: 0, fresh: false });
    hand.vx += ((hand.tx - hand.x) / dt / U - hand.vx) * k;
    hand.vy += ((hand.ty - hand.y) / dt / U - hand.vy) * k;
    const g = FEEL.gain * Math.min(1, 3 / Math.max(Math.hypot(hand.vx, hand.vy), 1e-6));
    const seg = [hand.x, hand.y, hand.tx, hand.ty];
    hand.x = hand.tx;
    hand.y = hand.ty;
    presses = presses.filter(p => clock - p.at <= FEEL.press);
    for (const p of presses) p.now = p.rate * Math.sin(Math.PI * (clock - p.at) / FEEL.press) * dt;
    flow(dt, w, h, seg, [hand.vx * g, hand.vy * g, hand.presence * (1 - Math.exp(-dt * FEEL.couple))], presses);
    upload();
  };
  const pulse = (x, y, strength, kick) => {
    if (still.matches) return;
    stirred = clock;
    rings[next] = { x, y, at: clock, strength };
    next = (next + 1) % PULSES;
    presses = [...presses, { x, y, at: clock, now: 0, rate: FEEL.kick * kick * Math.PI / (2 * FEEL.press) }].slice(-4);
  };

  let raf = 0, last = 0, seen = true, alive = build();
  const frame = now => {
    raf = requestAnimationFrame(frame);
    // Idle water drifts too slowly to need every frame.
    const quiet = clock - stirred;
    if (last && quiet > PULSE && now - last < (clock < BLOOM ? 32 : 65)) return;
    const dt = last ? Math.min((now - last) / 1000, .1) : 0;
    last = now;
    clock += dt;
    if (dt > 0 && quiet < 15) stir(Math.min(dt, .05));
    draw();
  };
  const run = () => {
    cancelAnimationFrame(raf);
    raf = last = 0;
    if (!alive) return;
    if (still.matches) {
      cells.fill(0);
      upload();
      clock = 40;
      draw();
    } else if (seen && !document.hidden) raf = requestAnimationFrame(frame);
  };
  const live = on => document.documentElement.toggleAttribute('data-ink', on);
  if (!alive) return live(false), box.remove();

  const spot = e => {
    const b = box.getBoundingClientRect();
    return [e.clientX - b.left, e.clientY - b.top];
  };
  addEventListener('pointermove', e => {
    if (!seen || still.matches || e.pointerType === 'touch') return;
    const [x, y] = spot(e);
    if (y > h) { hand.live = false; return; }
    if (!hand.live) hand.live = hand.fresh = true;
    hand.tx = x;
    hand.ty = y;
    stirred = clock;
  }, { passive: true });
  document.documentElement.addEventListener('pointerleave', () => { hand.live = false; });
  hero.parentElement.addEventListener('click', e => {
    if (e.target.closest('.icon')) pulse(lamp[0], lamp[1], 1.55, 2.6);
    else if (e.target.closest('.hero') && !e.target.closest('a') && getSelection().isCollapsed) pulse(...spot(e), .7, 1.4);
  });

  canvas.addEventListener('webglcontextlost', e => {
    e.preventDefault();
    alive = false;
    cancelAnimationFrame(raf);
    live(false);
    box.classList.remove('on');
  });
  canvas.addEventListener('webglcontextrestored', () => {
    alive = build();
    if (!alive) return;
    live(true);
    box.classList.add('on');
    run();
  });
  new IntersectionObserver(([e]) => { seen = e.isIntersecting; run(); }).observe(box);
  new ResizeObserver(() => { fit(); if (alive) draw(); }).observe(box);
  document.addEventListener('visibilitychange', run);
  still.addEventListener('change', run);

  live(true);
  fit();
  draw();
  requestAnimationFrame(() => box.classList.add('on'));
  run();
})();