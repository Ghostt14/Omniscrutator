// Dax, after Wooly Willy. Drag the magnet to grow and comb his hair, and the razor to take it off.
// Hair is stored in head space, so it goes wherever his head does. Throwing the window throws him too.
import { chart, EYE, normal, own, sculpt, skull, trace } from './head.js?v=4'
import { eyes, hair, link, screenOf, skin } from './dax-gl.js?v=4'

const { abs, cos, exp, hypot, max, min, PI, random, sin, sqrt, tanh } = Math
const clamp = (v, lo, hi) => min(hi, max(lo, v))
const jitter = (n = 1) => (random() - .5) * 2 * n
const unit = ([x, y, z]) => { const l = hypot(x, y, z) || 1; return [x / l, y / l, z / l] }

const FAR = 5.4, TALL = 1.36                       // camera distance, and half the view's height at his head
const HAIR = 16, MOST = 42000                      // floats per hair, and how many he can have
const LOOSE = 1400, FLOOR = -1.24                   // clippings in the window, and where they land
const ACROSS = 96, DOWN = 64                       // the grid that remembers how thick the hair is
const PACKED = 5400                                // hairs per square unit before the magnet only makes them longer
const PX = 125                                     // window pixels in one unit

const art = {
  hair: 'M4.2 2.6V8.2A3.8 3.8 0 0 0 11.8 8.2V2.6H9.3V8.2A1.3 1.3 0 0 1 6.7 8.2V2.6ZM4.2 5H6.7M9.3 5H11.8',
  razor: 'M3 2.6H13V5.4H3ZM8 5.4V7.2M6.9 7.2H9.1L8.7 13.6H7.3Z',
}
// Held by the pointer, drawn with the working end at the origin.
const tools = {
  hair: '<g transform="rotate(38)"><path d="M-15 6V25A15 15 0 0 0 15 25V6H6V25A6 6 0 0 1 -6 25V6Z" fill="#D3242F"/><path d="M-13 12V25A13 13 0 0 0 -4 36.5" fill="none" stroke="#FF8A84" stroke-width="2" stroke-linecap="round" opacity=".7"/><path d="M-15 1H-6V11H-15ZM6 1H15V11H6Z" fill="#E9EBEF"/><path d="M-15 11H-6M6 11H15" stroke="#7D1218" stroke-width="1"/></g>',
  razor: '<g transform="rotate(-24)"><path d="M-3.5 8H3.5L5 52A5 5 0 0 1 -5 52Z" fill="#C7313A"/><path d="M-1.5 14L-2.5 50" stroke="#FF8A84" stroke-width="1.6" stroke-linecap="round" opacity=".7"/><rect x="-17" y="-5" width="34" height="13" rx="3.5" fill="#E9EBEF"/><path d="M-14 -1.5H14M-14 1.5H14" stroke="#6E737D" stroke-width="1.3"/><rect x="-17" y="5" width="34" height="3.5" rx="1.7" fill="#3A3D44"/></g>',
}

export function dax({ el, svg, quiet, drift, jolt }) {
  const canvas = el('canvas'), stage = el('div', { className: 'stage' }), shade = el('i')
  const held = svg('viewBox="-60 -60 120 120" class="held" aria-hidden="true">')
  canvas.setAttribute('role', 'img')
  canvas.setAttribute('aria-label', 'Dax’s floating head. Drag to add hair or shave it off.')
  stage.append(shade, canvas, held)
  const picks = ['hair', 'razor'].map(name => {
    const b = el('button', { type: 'button', title: name === 'hair' ? 'Magnet' : 'Razor' }, svg(`viewBox="0 0 16 16" aria-hidden="true"><path d="${art[name]}"/>`))
    b.setAttribute('aria-label', name === 'hair' ? 'Magnet, adds hair' : 'Razor, shaves it')
    b.addEventListener('click', () => pick(name))
    return b
  })
  const shake = el('button', { type: 'button', textContent: 'Shake', title: 'Shake it all off' })
  const body = el('div', { className: 'dax' }, stage, el('div', { className: 'bar2' }, el('div', { className: 'picks' }, ...picks), shake))
  const gl = canvas.getContext('webgl2', { alpha: true, antialias: true })
  if (!gl) return { body: el('p', { textContent: 'Dax needs WebGL to come out.' }) }

  const { face, ear, at } = sculpt(), born = own(at)
  const buffer = (data, kind = gl.ARRAY_BUFFER, use = gl.STATIC_DRAW) => { const b = gl.createBuffer(); gl.bindBuffer(kind, b); gl.bufferData(kind, data, use); return b }
  const array = (setup) => { const v = gl.createVertexArray(); gl.bindVertexArray(v); setup(); gl.bindVertexArray(null); return v }
  const floats = (i, size, stride, offset, each = 0) => { gl.enableVertexAttribArray(i); gl.vertexAttribPointer(i, size, gl.FLOAT, false, stride * 4, offset * 4); gl.vertexAttribDivisor(i, each) }
  const solid = mesh => array(() => {
    buffer(mesh.points)
    floats(0, 3, 9, 0); floats(1, 3, 9, 3); floats(2, 3, 9, 6)
    buffer(mesh.faces, gl.ELEMENT_ARRAY_BUFFER)
  })
  const strands = data => {
    let store
    const vao = array(() => { store = buffer(data, gl.ARRAY_BUFFER, gl.DYNAMIC_DRAW); for (let i = 0; i < 4; i++) floats(i, 4, HAIR, i * 4, 1) })
    return { vao, store }
  }
  const skinned = link(gl, skin), haired = link(gl, hair), eyed = link(gl, eyes), faceArray = solid(face), earArray = solid(ear), blank = gl.createVertexArray()

  // Every hair: root and length, normal and birth, direction and seed, then curl, width, kind and
  // which of his own hairs it is.
  const hairs = new Float32Array(MOST * HAIR), cells = new Uint16Array(MOST), growing = strands(hairs)
  const clips = new Float32Array(LOOSE * HAIR), loose = strands(clips), flying = Array(LOOSE).fill(null)
  let count = 0, low = MOST, high = 0, next = 0, clock = 0

  // Skin under thick hair is darker, and a shaved patch keeps a little stubble.
  const thick = new Float32Array(ACROSS * DOWN), stubble = new Float32Array(ACROSS * DOWN), area = new Float32Array(ACROSS * DOWN), middle = new Float32Array(ACROSS * DOWN * 3)
  for (let i = 0; i < DOWN; i++) for (let j = 0; j < ACROSS; j++) {
    const k = i * ACROSS + j, a = PI * (i / DOWN) ** 1.45, b = PI * ((i + 1) / DOWN) ** 1.45, [x, y, z] = at((j + .5) / ACROSS, (i + .5) / DOWN)
    area[k] = max(.0002, (cos(a) - cos(b)) * 2 * PI / ACROSS * (x * x + y * y + z * z) * 1.12)
    middle.set([x, y, z], k * 3)
  }
  const cell = (x, y, z) => { const [u, v] = chart(x, y, z); return min(DOWN - 1, v * DOWN | 0) * ACROSS + min(ACROSS - 1, u * ACROSS | 0) }
  const texels = new Uint8Array(ACROSS * DOWN), cover = gl.createTexture()
  gl.bindTexture(gl.TEXTURE_2D, cover)
  gl.texImage2D(gl.TEXTURE_2D, 0, gl.R8, ACROSS, DOWN, 0, gl.RED, gl.UNSIGNED_BYTE, null)
  for (const [k, v] of [[gl.TEXTURE_MIN_FILTER, gl.LINEAR], [gl.TEXTURE_MAG_FILTER, gl.LINEAR], [gl.TEXTURE_WRAP_S, gl.REPEAT], [gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE]]) gl.texParameteri(gl.TEXTURE_2D, k, v)
  let patchy = true
  function shadeSkin() {
    patchy = false
    const read = (i, j) => { const k = clamp(i, 0, DOWN - 1) * ACROSS + (j + ACROSS) % ACROSS; return 1 - exp(-(thick[k] / area[k] * .0016 + stubble[k])) }
    for (let i = 0; i < DOWN; i++) for (let j = 0; j < ACROSS; j++)
      texels[i * ACROSS + j] = 255 * (read(i, j) * .4 + (read(i - 1, j) + read(i + 1, j) + read(i, j - 1) + read(i, j + 1)) * .15)
    gl.bindTexture(gl.TEXTURE_2D, cover)
    gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1)
    gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, ACROSS, DOWN, gl.RED, gl.UNSIGNED_BYTE, texels)
  }

  const touched = i => { low = min(low, i); high = max(high, i + 1) }
  function plant(root, up, dir, length, { curl = .003, width = 1, kind = 0, home = 0, wait = 0 } = {}) {
    if (count === MOST) return
    const i = count++, k = cell(...root)
    hairs.set([...root, length, ...up, quiet() ? -9 : clock + wait, ...dir, random(), curl, width, kind, home], i * HAIR)
    cells[i] = k
    thick[k]++
    patchy = true
    touched(i)
  }
  function pluck(i) {
    thick[cells[i]]--
    patchy = true
    if (i !== --count) { hairs.copyWithin(i * HAIR, count * HAIR, (count + 1) * HAIR); cells[i] = cells[count]; touched(i) }
  }
  const replant = (n, wait) => { const h = born[n]; plant(h.root, h.normal, h.dir, h.length, { ...h, home: n + 1, wait }) }

  // His head hangs on springs. \`lag\` is how far his hair trails behind it.
  const head = { x: 0, y: 0, vx: 0, vy: 0, yaw: 0, pitch: 0, roll: 0, vYaw: 0, vPitch: 0, vRoll: 0 }
  const lag = [0, 0, 0], lagV = [0, 0, 0], twist = [0, 0]
  let turn = [1, 0, 0, 0, 1, 0, 0, 0, 1], spinYaw = 0, spinV = 0, tip = 0, windX = 0, windY = 0, pushX = 0, pushY = 0, stir = 0, fright = 0
  let mode = 'hair', pointer = null, pressed = false, orbit = false, near = 0, hit = null, was = null, gaze = [0, 0, 2], glance = 0, blink = 0, nextBlink = 2, squint = 0, shedding = 0, moved = 0, rested = 0
  const magnet = [0, 0, 0, 0], lead = [0, 0]

  const world = p => { const [a, b, c, d, e, f, g, h, i] = turn, [x, y, z] = p; return [a * x + b * y + c * z, d * x + e * y + f * z, g * x + h * y + i * z] }
  const local = p => { const [a, b, c, d, e, f, g, h, i] = turn, [x, y, z] = p; return [a * x + d * y + g * z, b * x + e * y + h * z, c * x + f * y + i * z] }
  const place = p => { const q = world(p); return [q[0] + head.x, q[1] + head.y, q[2]] }
  const wide = () => canvas.clientWidth / canvas.clientHeight || 1
  /** A ray through a point on the canvas, in head space. */
  const ray = (px, py) => {
    const d = unit([px * TALL * wide() / FAR, py * TALL / FAR, -1])
    return [local([-head.x, -head.y, FAR]), local(d), d]
  }
  const onScreen = ([x, y, z]) => { const k = FAR / (FAR - z) / TALL; return [x * k / wide(), y * k] }

  function clip(from, dir, length, vx, vy) {
    if (quiet()) return
    const [x, y, z] = from
    flying[next] = { x, y, z: clamp(z, -.5, .55), vx: vx + jitter(.55), vy: vy + .35 + random() * .7, vz: jitter(.4), dir, axis: unit([jitter(), jitter(), jitter()]), spin: jitter(13), length: min(.3, length), seed: random(), rest: false, age: 0 }
    next = (next + 1) % LOOSE
  }
  /** Cuts one hair at \`keep\` of its length, or off entirely. The rest falls. */
  function cut(i, keep, vx = 0, vy = 0) {
    const p = i * HAIR, length = hairs[p + 3], dir = [hairs[p + 8], hairs[p + 9], hairs[p + 10]], root = [hairs[p], hairs[p + 1], hairs[p + 2]]
    const up = world([hairs[p + 4], hairs[p + 5], hairs[p + 6]])
    if (length * (1 - keep) > .02 && random() < .75) clip(place(root.map((v, k) => v + dir[k] * length * (keep + 1) / 2)), world(dir), length * (1 - keep), vx + up[0] * .7, vy + up[1] * .5)
    if (keep) { hairs[p + 3] = length * keep; touched(i) } else { stubble[cells[i]] = min(.34, stubble[cells[i]] + .03); pluck(i) }
  }

  function comb(dt, rays) {
    const [vx, vy] = lead, speed = hypot(vx, vy), flow = local([vx, vy, 0]), brisk = tanh(speed * .9)
    // New hair takes root under the magnet, until there is no more room for it.
    if (rays) for (let n = min(46, 1700 * dt + random()); n > 1; n--) {
      const r = sqrt(random()) * .185, a = random() * 2 * PI, back = random()
      const p = trace(...ray(pointer.x - pointer.dx * back + cos(a) * r / TALL / wide(), pointer.y - pointer.dy * back + sin(a) * r / TALL))
      if (!p) continue
      const k = cell(...p)
      if (thick[k] > area[k] * PACKED) continue
      // Hair on the eyes would stay in the air when he blinks.
      if (hypot(abs(p[0]) - EYE.x, p[1] - EYE.y) < .115 && p[2] > .3) continue
      const up = normal(...p), along = flow.map(v => v / (speed || 1) * brisk)
      plant(p, up, unit(up.map((v, i) => v * (.75 - .3 * brisk) + along[i] * .95 + jitter(.24))), .075 + random() * .07, { width: .8 + random() * .5, curl: .002 + random() * .004 })
    }
    // Hair already there leans into the stroke and grows toward the magnet.
    const c = hit ?? was
    if (!c) return
    const reach = hit ? .23 : .34, lift = [magnet[0], magnet[1], magnet[2]]
    for (let i = 0; i < count; i++) {
      const p = i * HAIR, dx = hairs[p] - c[0], dy = hairs[p + 1] - c[1], dz = hairs[p + 2] - c[2], d = dx * dx + dy * dy + dz * dz
      if (d > reach * reach) continue
      const f = 1 - d / (reach * reach), k = 1 - exp(-dt * f * (2 + 9 * brisk))
      let to = unit([lift[0] - hairs[p], lift[1] - hairs[p + 1], lift[2] - hairs[p + 2]])
      to = to.map((v, j) => v * (.55 - .4 * brisk) + hairs[p + 4 + j] * .38 + flow[j] / (speed || 1) * brisk * 1.1)
      const [x, y, z] = unit([0, 1, 2].map(j => hairs[p + 8 + j] * (1 - k) + (to[j] + jitter(.12)) * k))
      hairs[p + 8] = x; hairs[p + 9] = y; hairs[p + 10] = z
      hairs[p + 3] += dt * f * (.34 + .5 * brisk) * max(0, 1 - hairs[p + 3] / .95) * (.6 + hairs[p + 11] * .8)
      touched(i)
    }
  }

  function shave() {
    const w = wide(), r = .125 / TALL, ax = pointer.x - pointer.dx, ay = pointer.y - pointer.dy, bx = pointer.x - ax, by = pointer.y - ay, span = bx * bx * w * w + by * by || 1e-9
    const under = ([x, y]) => {
      const t = clamp(((x - ax) * bx * w * w + (y - ay) * by) / span, 0, 1)
      return hypot((x - ax - bx * t) * w, y - ay - by * t) < r
    }
    const front = hit ? world(hit)[2] : 0, travel = hypot(bx * w, by), [a, b, c, d, e, f, g, h, j] = turn
    for (let i = count - 1; i >= 0; i--) {
      const p = i * HAIR, x = hairs[p], y = hairs[p + 1], z = hairs[p + 2], length = hairs[p + 3], k = FAR / (FAR - g * x - h * y - j * z) / TALL
      // Too far from the blade to matter, even at full length.
      const offX = (a * x + b * y + c * z + head.x) * k - pointer.x * w, offY = (d * x + e * y + f * z + head.y) * k - pointer.y, reach = r + length / TALL * 1.3 + travel
      if (offX * offX + offY * offY > reach * reach) continue
      const root = [x, y, z], q = place(root), s = onScreen(q), up = world([hairs[p + 4], hairs[p + 5], hairs[p + 6]]), facing = up[2] + up[0] * -q[0] * .19 + up[1] * -q[1] * .19
      if (facing > -.1 && under(s)) { cut(i, 0, lead[0] * .3, lead[1] * .3); continue }
      if (length < .05) continue
      const dir = [hairs[p + 8], hairs[p + 9], hairs[p + 10]], hang = 1 - exp(-length * 2.6), fall = local([lag[0], -1 + lag[1], lag[2]])
      const mid = root.map((v, k) => v + dir[k] * length * .5), end = unit(dir.map((v, k) => v * (1 - hang * .7) + fall[k] * hang))
      for (const keep of [.5, .85]) {
        const at = place(keep === .5 ? mid : mid.map((v, k) => v + end[k] * length * .35))
        if (at[2] > front - .3 && under(onScreen(at))) { cut(i, length * keep < .07 ? 0 : keep, lead[0] * .3, lead[1] * .3); break }
      }
    }
    if (hit) for (let k = 0; k < stubble.length; k++) {
      if (!stubble[k]) continue
      if (hypot(middle[k * 3] - hit[0], middle[k * 3 + 1] - hit[1], middle[k * 3 + 2] - hit[2]) < .14) { stubble[k] = stubble[k] < .01 ? 0 : stubble[k] * .985; patchy = true }
    }
  }

  const heap = new Float32Array(56)
  function tumble(dt) {
    let live = 0
    const side = TALL * wide() * .96, kicked = hypot(pushX, pushY) > 26
    heap.fill(0)
    for (const f of flying) if (f?.rest) heap[clamp((f.x / side + 1) * 28 | 0, 0, 55)]++
    const pulling = pressed && mode === 'hair' && !orbit && pointer
    const mx = pulling ? pointer.x * TALL * wide() : 0, my = pulling ? pointer.y * TALL : 0
    flying.forEach((f, i) => {
      const p = i * HAIR
      if (!f) { clips[p + 3] = 0; return }
      live++
      const lx = mx - f.x, ly = my - f.y, l = hypot(lx, ly), drawn = pulling && l < .62
      if (f.rest && (kicked || drawn)) f.rest = false
      if (!f.rest) {
        f.vx += (-pushX * .55 - f.vx * 1.5) * dt
        f.vy += (-pushY * .55 - 5.2 - f.vy * 1.5) * dt
        f.vz -= f.vz * 1.5 * dt
        if (drawn) { const k = 26 * (1 - l / .62) * dt / (l + .05); f.vx += lx * k; f.vy += ly * k + 5.2 * dt; f.vx *= exp(-dt * 4); f.vy *= exp(-dt * 4) }
        f.x += f.vx * dt; f.y += f.vy * dt; f.z += f.vz * dt
        if (abs(f.x) > side) { f.x = clamp(f.x, -side, side); f.vx *= -.4 }
        if (f.y > TALL) { f.y = TALL; f.vy *= -.3 }
        const a = f.spin * dt, [ux, uy, uz] = f.axis, [x, y, z] = f.dir, c = cos(a), s = sin(a), dot = (ux * x + uy * y + uz * z) * (1 - c)
        f.dir = unit([x * c + (uy * z - uz * y) * s + ux * dot, y * c + (uz * x - ux * z) * s + uy * dot, z * c + (ux * y - uy * x) * s + uz * dot])
        // Filings that reach the magnet over his head take hold again.
        if (drawn && l < .12 && hit && count < MOST) {
          const up = normal(...hit), root = trace(...ray(pointer.x + jitter(.05), pointer.y + jitter(.05)))
          if (root) { plant(root, up, unit(up.map(v => v + jitter(.4))), f.length); flying[i] = null; clips[p + 3] = 0; return }
        }
        const floor = FLOOR + min(.12, heap[clamp((f.x / side + 1) * 28 | 0, 0, 55)] * .0022) + f.seed * .012
        if (f.y < floor) {
          f.y = floor
          if (abs(f.vy) < .9 && !kicked) { f.rest = true; f.dir = unit([f.dir[0] + (f.seed - .5) * .4, clamp(f.dir[1], -1, 1) * .1, f.dir[2]]) } else { f.vy *= -.22; f.vx *= .6; f.spin *= .5 }
        }
      }
      clips.set([f.x, f.y, f.z, f.length, 0, 0, 1, -9, ...f.dir, f.seed, .004, 1, 3, 0], p)
    })
    return live
  }

  function steer(dt) {
    // Speed of the window, in his units. Its changes are what he feels.
    const wx = drift.vx / PX, wy = -drift.vy / PX, soft = 1 - exp(-dt / .012)
    pushX += (clamp((wx - windX) / dt, -240, 240) - pushX) * soft
    pushY += (clamp((wy - windY) / dt, -240, 240) - pushY) * soft
    stir = stir * exp(-dt * 2.4) + hypot(wx - windX, wy - windY)
    windX = wx; windY = wy
    fright += (clamp((stir - 14) / 30, 0, 1) - fright) * (1 - exp(-dt * 9))
    const busy = pressed && !orbit
    if (pressed) rested = clock
    if (!orbit) {
      spinYaw += spinV * dt
      spinV *= exp(-dt * 3.2)
      // Left alone for a while, he turns back to face the front.
      if (clock - rested > 3.5) {
        const front = Math.round(spinYaw / (2 * PI)) * 2 * PI, ease = exp(-dt * 2.4 * min(1, clock - rested - 3.5))
        spinYaw = front + (spinYaw - front) * ease
        tip *= ease
      }
    }
    const look = pointer && !busy ? pointer : null
    if (look) { moved = clock; glance = 1 }
    const toYaw = busy ? head.yaw - spinYaw : pointer ? clamp(pointer.x, -1.6, 1.6) * .3 : sin(clock * .37) * .16
    const toPitch = busy ? head.pitch - tip : pointer ? clamp(-pointer.y, -1.5, 1.5) * .17 : sin(clock * .53) * .05
    const spring = (at, speed, to, w, z, push = 0) => { const v = head[speed] + (w * w * (to - head[at]) - 2 * z * w * head[speed] + push) * dt; head[speed] = v; head[at] += v * dt }
    const n = 3, step = dt / n, full = dt
    dt = step
    for (let i = 0; i < n; i++) {
      spring('x', 'vx', sin(clock * .7) * .018, 8, .3, -pushX * .3)
      spring('y', 'vy', .12 + sin(clock * 1.25) * .032, 8, .3, -pushY * .3)
      spring('yaw', 'vYaw', toYaw + spinYaw, 7.5, .5, busy ? lead[0] * 2.2 : pushX * -.12)
      spring('pitch', 'vPitch', toPitch + tip, 7.5, .5, busy ? -lead[1] * 1.6 : pushY * .16)
      spring('roll', 'vRoll', sin(clock * .9) * .022 - clamp(drift.turn, -8, 8) * .02, 7.5, .26, pushX * .3)
      const drag = [-pushX * .16 - head.vx * 1.5, -pushY * .1 - head.vy * 1.5, 0]
      for (let k = 0; k < 3; k++) { lagV[k] += (-170 * lag[k] - 7 * lagV[k] + drag[k] * 9) * step; lag[k] = clamp(lag[k] + lagV[k] * step, -1.5, 1.5) }
    }
    head.x = clamp(head.x, -.5, .5); head.y = clamp(head.y, -.35, .5)
    head.roll = clamp(head.roll, -.7, .7)
    twist[0] += (clamp(-head.vYaw * .1, -.5, .5) - twist[0]) * (1 - exp(-full * 12))
    twist[1] += (clamp(-head.vPitch * .1, -.5, .5) - twist[1]) * (1 - exp(-full * 12))
  }
  function pose() {
    const a = cos(head.yaw), b = sin(head.yaw), c = cos(head.pitch), d = sin(head.pitch), e = cos(head.roll), f = sin(head.roll)
    // Yaw, then pitch, then roll, as rows.
    const m = [a, 0, b, d * b, c, -d * a, -c * b, d, c * a]
    turn = [e * m[0] - f * m[3], e * m[1] - f * m[4], e * m[2] - f * m[5], f * m[0] + e * m[3], f * m[1] + e * m[4], f * m[2] + e * m[5], m[6], m[7], m[8]]
  }

  function aim(dt) {
    if (pointer) {
      const k = dt ? 1 - exp(-dt / .03) : 1
      lead[0] += ((dt ? pointer.dx * TALL * wide() / dt : 0) - lead[0]) * k
      lead[1] += ((dt ? pointer.dy * TALL / dt : 0) - lead[1]) * k
      const [o, d] = ray(pointer.x, pointer.y)
      hit = trace(o, d)
      if (hit) was = hit
      const float = hit ? normal(...hit).map((v, i) => hit[i] + v * .2) : o.map((v, i) => v + d[i] * (FAR - .45))
      for (let i = 0; i < 3; i++) magnet[i] = float[i]
    } else { hit = null; lead[0] = lead[1] = 0 }
    const want = pointer?.over && mode === 'hair' && !orbit ? pressed ? 1 : .4 : 0
    near = magnet[3] += (want - magnet[3]) * (dt ? 1 - exp(-dt * 14) : 1)
    // He watches whatever is in front of him, and looks around when nothing is.
    const busy = pointer && clock - moved < 6
    const to = busy ? local([pointer.x * TALL * wide() - head.x, pointer.y * TALL - head.y, pointer.over ? 1.5 : 2.4]) : [sin(clock * .61) * .9, sin(clock * .43) * .3, 2.6]
    for (let i = 0; i < 3; i++) gaze[i] += (to[i] - gaze[i]) * (dt ? 1 - exp(-dt * 13) : 1)
    if (clock > nextBlink) { blink = 1; nextBlink = clock + 1.6 + random() * 4.2 }
    blink = quiet() ? 0 : max(0, blink - dt * 7)
    const poked = pressed && !orbit && hit && hypot(abs(hit[0]) - EYE.x, hit[1] - EYE.y - .06) < .24 && hit[2] > .3
    squint += ((poked ? 1 : 0) - squint) * (dt ? 1 - exp(-dt * 18) : 1)
  }

  function shed(dt) {
    if (stir > 44 && !shedding) for (let i = count - 1; i >= 0; i--) if (!hairs[i * HAIR + 14] && random() < dt * 5) cut(i, 0, -pushX * .012, -pushY * .012)
    if (!shedding) return
    // Everything he wasn't born with comes off, and whatever he has lost grows back.
    const last = (shedding -= dt) <= 0
    for (let i = count - 1; i >= 0; i--) if (!hairs[i * HAIR + 14] && (last || random() < dt * 9)) cut(i, 0, -pushX * .012, -pushY * .012)
    if (!last) return
    shedding = 0
    restore()
  }
  function restore() {
    const kept = new Set()
    for (let i = 0; i < count; i++) {
      const p = i * HAIR, h = born[hairs[p + 15] - 1]
      kept.add(hairs[p + 15])
      hairs[p + 3] = h.length
      hairs.set(h.dir, p + 8)
    }
    low = 0; high = count
    for (let n = 0; n < born.length; n++) if (!kept.has(n + 1)) replant(n, random() * .45)
    stubble.fill(0)
    patchy = true
  }

  function draw() {
    const k = min(devicePixelRatio || 1, 2) , w = Math.round(canvas.clientWidth * k), h = Math.round(canvas.clientHeight * k)
    if (!w || !h) return
    if (canvas.width !== w || canvas.height !== h) { canvas.width = w; canvas.height = h }
    if (patchy) shadeSkin()
    if (high > low) {
      gl.bindBuffer(gl.ARRAY_BUFFER, growing.store)
      gl.bufferSubData(gl.ARRAY_BUFFER, low * HAIR * 4, hairs, low * HAIR, (min(high, count) - low) * HAIR || HAIR)
      low = MOST; high = 0
    }
    gl.viewport(0, 0, w, h)
    gl.clearColor(0, 0, 0, 0)
    gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT)
    gl.enable(gl.DEPTH_TEST)
    const rows = [0, 3, 6, 1, 4, 7, 2, 5, 8].map(i => turn[i])
    const use = ({ program, at }, all) => {
      gl.useProgram(program)
      const set = { uTurn: rows, uAt: [head.x, head.y, 0], uLens: screenOf(FAR, TALL, wide()), uScared: fright, ...all }
      for (const [name, v] of Object.entries(set)) {
        if (at[name] === undefined) continue
        if (typeof v === 'number') gl.uniform1f(at[name], v)
        else if (v.length === 9) gl.uniformMatrix3fv(at[name], false, v)
        else gl[`uniform${v.length}fv`](at[name], v)
      }
    }
    gl.activeTexture(gl.TEXTURE0)
    gl.bindTexture(gl.TEXTURE_2D, cover)
    use(skinned, { uSide: 1 })
    gl.bindVertexArray(faceArray)
    gl.drawElements(gl.TRIANGLES, face.faces.length, gl.UNSIGNED_SHORT, 0)
    gl.bindVertexArray(earArray)
    for (const side of [1, -1]) { use(skinned, { uSide: side }); gl.drawElements(gl.TRIANGLES, ear.faces.length, gl.UNSIGNED_SHORT, 0) }
    gl.bindVertexArray(blank)
    const shut = max(squint * .92, blink > .5 ? (1 - blink) * 2 : blink * 2)
    for (const side of [1, -1]) {
      const from = [EYE.x * side, EYE.y, EYE.z], see = unit(gaze.map((v, i) => v - from[i]))
      const across = clamp(Math.atan2(see[0], see[2]), -.62, .62), up = clamp(Math.asin(see[1]), -.36, .36)
      use(eyed, { uEye: [...from, EYE.r], uGaze: [sin(across) * cos(up), sin(up), cos(across) * cos(up)], uShut: shut * (1 - fright * .4) })
      gl.drawArrays(gl.TRIANGLES, 0, 40 * 28 * 6)
    }
    const drape = local([lag[0], -1 + lag[1], lag[2]])
    use(haired, { uTime: clock, uDown: drape, uTwist: twist, uMagnet: magnet, uLoose: 0, uFine: 2 * TALL / h })
    gl.bindVertexArray(growing.vao)
    gl.drawArraysInstanced(gl.TRIANGLE_STRIP, 0, 14, count)
    if (lying) {
      gl.bindBuffer(gl.ARRAY_BUFFER, loose.store)
      gl.bufferSubData(gl.ARRAY_BUFFER, 0, clips)
      use(haired, { uTurn: [1, 0, 0, 0, 1, 0, 0, 0, 1], uAt: [0, 0, 0], uTime: clock, uDown: [0, -1, 0], uTwist: [0, 0], uMagnet: [0, 0, 0, 0], uLoose: 1, uFine: 2 * TALL / h })
      gl.bindVertexArray(loose.vao)
      gl.drawArraysInstanced(gl.TRIANGLE_STRIP, 0, 14, LOOSE)
    }
    gl.bindVertexArray(null)
    shade.style.transform = `translateX(${(head.x * PX).toFixed(1)}px) scale(${(1.05 - head.y * .9).toFixed(3)})`
    if (pointer) held.style.transform = `translate(${pointer.px}px,${pointer.py}px) rotate(${clamp(lead[0] * 5, -16, 16).toFixed(1)}deg) scale(${pressed ? .94 : 1})`
  }

  let frame = 0, last = 0, lying = 0, awake = false
  function tick(now) {
    frame = 0
    const still = quiet(), dt = clamp((now - last) / 1000, .001, 1 / 24)
    last = now
    clock += dt
    if (still) { Object.assign(head, { x: 0, y: .12, vx: 0, vy: 0, yaw: spinYaw, pitch: tip, roll: 0, vYaw: 0, vPitch: 0, vRoll: 0 }); lag.fill(0); twist.fill(0); fright = blink = 0; flying.fill(null) }
    else steer(dt)
    pose()
    aim(still && !pressed ? 0 : dt)
    if (pressed && !orbit && pointer) mode === 'hair' ? comb(dt, true) : shave()
    if (pointer) { if (abs(pointer.dx) + abs(pointer.dy) > 0) moved = clock; pointer.dx = pointer.dy = 0 }
    shed(dt)
    lying = still ? 0 : tumble(dt)
    draw()
    // With reduced motion he only moves when he is touched.
    if (awake && (!still || pressed || shedding)) request()
  }
  const request = () => { if (awake && !frame) { if (quiet()) last = performance.now() - 16; frame = requestAnimationFrame(tick) } }

  function pick(name) {
    mode = name
    picks.forEach((b, i) => b.setAttribute('aria-pressed', String(['hair', 'razor'][i] === name)))
    held.replaceChildren(...svg(`>${tools[name]}`).childNodes)
    request()
  }
  shake.addEventListener('click', () => {
    if (quiet()) { for (let i = count - 1; i >= 0; i--) if (!hairs[i * HAIR + 14]) pluck(i); restore(); return request() }
    shedding = .5
    spinV = 0
    spinYaw -= Math.round(spinYaw / (2 * PI)) * 2 * PI
    head.yaw -= Math.round(head.yaw / (2 * PI)) * 2 * PI
    spinYaw = 0
    jolt()
  })

  const point = (e, over) => {
    const box = canvas.getBoundingClientRect(), px = e.clientX - box.left, py = e.clientY - box.top
    const x = px / box.width * 2 - 1, y = 1 - py / box.height * 2
    pointer = { x, y, px, py, over, dx: (pointer?.dx ?? 0) + x - (pointer?.x ?? x), dy: (pointer?.dy ?? 0) + y - (pointer?.y ?? y) }
    request()
  }
  let finger = null
  canvas.addEventListener('pointerdown', e => {
    if (e.button || finger !== null) return
    finger = e.pointerId
    canvas.setPointerCapture(finger)
    pointer = null
    point(e, true)
    pose()
    // Well clear of his head, a drag turns him around instead. Close to it, the stroke just started early.
    const out = hypot(pointer.x * wide(), pointer.y) || 1, closer = max(0, 1 - .2 / out)
    orbit = !trace(...ray(pointer.x, pointer.y)) && !trace(...ray(pointer.x * closer, pointer.y * closer)) && !nearHair()
    pressed = true
    was = null
    spinV = 0
    stage.classList.toggle('turning', orbit)
    stage.classList.add('on')
    moved = clock
  })
  /** Whether the pointer is over hair that hangs clear of his head. */
  const nearHair = () => {
    for (let i = 0; i < count; i += 3) {
      const p = i * HAIR, s = onScreen(place([0, 1, 2].map(k => hairs[p + k] + hairs[p + 8 + k] * hairs[p + 3] * .8)))
      if (hypot((s[0] - pointer.x) * wide(), s[1] - pointer.y) < .1) return true
    }
    return false
  }
  canvas.addEventListener('pointermove', e => {
    if (finger !== null && e.pointerId !== finger) return
    const from = pointer
    point(e, true)
    if (!pressed) stage.classList.toggle('on', e.pointerType !== 'touch')
    if (orbit && from) {
      const dx = (pointer.x - from.x) * wide() * 1.5
      spinYaw += dx
      spinV = clamp(spinV * .6 + dx * 18, -5, 5)
      tip = clamp(tip - (pointer.y - from.y) * 1.1, -.7, .7)
    }
  })
  const lift = e => {
    if (e.pointerId !== finger) return
    finger = null
    pressed = orbit = false
    stage.classList.remove('turning')
    if (e.pointerType === 'touch') { stage.classList.remove('on'); pointer = null }
    request()
  }
  canvas.addEventListener('pointerup', lift)
  canvas.addEventListener('pointercancel', lift)
  canvas.addEventListener('pointerleave', () => { if (!pressed) { stage.classList.remove('on'); if (pointer) pointer.over = false } })
  const watch = e => { if (!quiet() && e.pointerType !== 'touch' && e.target !== canvas && !pressed) point(e, false) }

  for (let n = 0; n < born.length; n++) replant(n, .12 + random() * .5 + (1 - born[n].root[1]) * .12)
  pick('hair')
  return {
    body,
    start() {
      awake = true
      last = performance.now()
      windX = drift.vx / PX; windY = -drift.vy / PX
      document.addEventListener('pointermove', watch, { passive: true })
      request()
      return () => { awake = false; cancelAnimationFrame(frame); frame = 0; document.removeEventListener('pointermove', watch) }
    },
    end: () => gl.getExtension('WEBGL_lose_context')?.loseContext(),
  }
}