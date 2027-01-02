// Dax's head, sculpted in code. One distance function describes the shape, and the mesh, the hair
// roots and the pointer all read from it. Up is y, he looks along z, and his head is 2 units tall.
const { abs, cos, exp, max, min, PI, random, sin, sqrt } = Math

const blend = (a, b, k) => { const h = max(k - abs(a - b), 0) / k; return min(a, b) - h * h * k * .25 }
const carve = (a, b, k) => -blend(-a, b, k)
const ball = (x, y, z, r) => sqrt(x * x + y * y + z * z) - r
const egg = (x, y, z, a, b, c) => {
  const p = x / a, q = y / b, r = z / c, near = sqrt(p * p + q * q + r * r), u = p / a, v = q / b, w = r / c
  return near ? near * (near - 1) / sqrt(u * u + v * v + w * w) : -min(a, b, c)
}
const rod = (x, y, z, ax, ay, az, bx, by, bz, ra, rb) => {
  const dx = bx - ax, dy = by - ay, dz = bz - az
  const t = max(0, min(1, ((x - ax) * dx + (y - ay) * dy + (z - az) * dz) / (dx * dx + dy * dy + dz * dz)))
  return ball(x - ax - dx * t, y - ay - dy * t, z - az - dz * t, ra + (rb - ra) * t)
}

export const EYE = { x: .265, y: .085, z: .505, r: .152 }

/** Distance to the head, without its ears and eyes. */
export function skull(x, y, z) {
  x = abs(x)
  let d = egg(x, y - .3, z + .07, .69, .7, .8)
  d = blend(d, egg(x, y + .33, z - .1, .53, .67, .59), .3)
  d = blend(d, ball(x - .19, y + .6, z - .2, .315), .2)
  if (z < 0) return d
  d = blend(d, ball(x - .35, y + .07, z - .44, .2), .2)
  d = blend(d, ball(x, y + .82, z - .44, .19), .22)
  d = blend(d, rod(x, y, z, .12, .275, .68, .4, .285, .54, .07, .06), .13)
  d = carve(d, ball(x - EYE.x, y - EYE.y, z - .8, .195), .1)
  d = blend(d, rod(x, y, z, 0, .2, .675, 0, -.15, .85, .052, .085), .1)
  d = blend(d, ball(x, y + .185, z - .875, .09), .06)
  d = blend(d, ball(x - .092, y + .215, z - .775, .066), .045)
  d = carve(d, ball(x - .046, y + .286, z - .83, .026), .03)
  d = blend(d, rod(x, y, z, 0, -.49, .668, .165, -.488, .588, .034, .02), .035)
  d = blend(d, rod(x, y, z, 0, -.588, .655, .135, -.54, .598, .052, .03), .035)
  return d
}

// The ear, around its own center and tipped out from the head.
export const EAR = { x: .7, y: -.08, z: -.04 }
function ear(x, y, z) {
  const c = .79, s = .613, u = x * c - z * s, w = x * s + z * c
  let d = egg(u, y - .02, w, .062, .225, .15)
  d = blend(d, egg(u + .01, y + .17, w - .04, .05, .09, .075), .06)
  d = carve(d, egg(u - .066, y - .035, w - .022, .05, .145, .078), .035)
  return blend(d, egg(u - .02, y + .03, w - .1, .035, .05, .035), .03)
}

const slope = (f, x, y, z) => {
  const e = .002, a = f(x + e, y - e, z - e), b = f(x - e, y - e, z + e), c = f(x - e, y + e, z - e), d = f(x + e, y + e, z + e)
  const nx = a - b - c + d, ny = -a - b + c + d, nz = -a + b - c + d, l = sqrt(nx * nx + ny * ny + nz * nz) || 1
  return [nx / l, ny / l, nz / l]
}
export const normal = (x, y, z) => slope(skull, x, y, z)

/** The first place a ray meets the head, or null. */
export function trace([ox, oy, oz], [dx, dy, dz]) {
  let t = -(ox * dx + oy * dy + oz * dz) - 1.4
  const end = t + 2.8
  for (let i = 0; i < 56 && t < end; i++) {
    const d = skull(ox + dx * t, oy + dy * t, oz + dz * t)
    if (d < .0015) return [ox + dx * t, oy + dy * t, oz + dz * t]
    t += d * .92
  }
  return null
}

// Rays from the middle of the head find its surface. The rings close on the nose, so the face gets
// the most detail. Both halves match, so only one is measured.
const RINGS = 124, SPOKES = 176, WARP = 1.45
function shell(f, from, rings, spokes, warp, start) {
  const across = spokes + 1, points = new Float32Array((rings + 1) * across * 9)
  const put = (i, j, v) => points.set(v, (i * across + j) * 9)
  const mirrored = from.x === 0
  for (let i = 0; i <= rings; i++) {
    const a = PI * (i / rings) ** warp, sa = sin(a), ca = cos(a)
    let r = start
    for (let j = 0; j <= (mirrored ? spokes / 2 : spokes); j++) {
      const p = 2 * PI * j / spokes, dx = sa * sin(p), dy = sa * cos(p), dz = ca
      r = start
      for (let k = 0; k < 40; k++) {
        const d = f(from.x + dx * r, from.y + dy * r, from.z + dz * r)
        if (abs(d) < .0004) break
        r -= d * .9
      }
      const x = from.x + dx * r, y = from.y + dy * r, z = from.z + dz * r, [nx, ny, nz] = slope(f, x, y, z)
      let shade = 0
      for (const h of [.03, .08, .18]) shade += max(0, h - f(x + nx * h, y + ny * h, z + nz * h)) / h
      const open = max(0, 1 - shade * .5)
      put(i, j, [x, y, z, nx, ny, nz, open, j / spokes, i / rings])
      if (mirrored) put(i, spokes - j, [-x, y, z, -nx, ny, nz, open, 1 - j / spokes, i / rings])
    }
  }
  const faces = new Uint16Array(rings * spokes * 6)
  for (let i = 0, k = 0; i < rings; i++) for (let j = 0; j < spokes; j++) {
    const a = i * across + j, b = a + across
    faces.set([a, b, a + 1, a + 1, b, b + 1], k)
    k += 6
  }
  return { points, faces, across, rings }
}

/** Builds the meshes. `at(u, v)` reads the head's surface back out of its mesh. */
export function sculpt() {
  const face = shell(skull, { x: 0, y: -.02, z: 0 }, RINGS, SPOKES, WARP, 1.35)
  const side = shell(ear, { x: -.02, y: 0, z: 0 }, 40, 48, 1, .4)
  for (let p = 0; p < side.points.length; p += 9) {
    side.points[p] += EAR.x; side.points[p + 1] += EAR.y; side.points[p + 2] += EAR.z
    side.points[p + 7] = side.points[p + 8] = -1
  }
  const at = (u, v) => {
    const i = min(RINGS - 1, v * RINGS | 0), j = min(SPOKES - 1, u * SPOKES | 0), fi = v * RINGS - i, fj = u * SPOKES - j, out = []
    const q = face.points, a = (i * face.across + j) * 9, b = a + 9, c = a + face.across * 9, d = c + 9
    for (let k = 0; k < 6; k++) out.push((q[a + k] * (1 - fj) + q[b + k] * fj) * (1 - fi) + (q[c + k] * (1 - fj) + q[d + k] * fj) * fi)
    return out
  }
  return { face, ear: side, at }
}

/** Where a point on the head falls in the mesh's own coordinates. */
export function chart(x, y, z) {
  y += .02
  const r = sqrt(x * x + y * y + z * z) || 1, turn = Math.atan2(x, y) / (2 * PI)
  return [turn < 0 ? turn + 1 : turn, (Math.acos(max(-1, min(1, z / r))) / PI) ** (1 / WARP)]
}

const ramp = (a, b, x) => { const t = max(0, min(1, (x - a) / (b - a))); return t * t * (3 - 2 * t) }
const jitter = (n = 1) => (random() - .5) * 2 * n

/** How much beard grows at a point, from 0 to 1. */
function beard(x, y, z) {
  const s = abs(x)
  // The cheek line runs from the sideburn down to the corner of the mustache.
  const line = -.345 + .13 * ramp(.24, .44, s) + .27 * ramp(.46, .6, s)
  const cheek = ramp(line + .035, line - .035, y) * ramp(-.2, -.1, z + max(0, -y - .5) * .5)
  const lip = ramp(.31, .22, s) * ramp(-.262 - s * .16, -.3 - s * .16, y)
  const mouth = ramp(1.12, .92, sqrt((x / .165) ** 2 + ((y + .545) / .068) ** 2))
  return max(s > .2 ? cheek : max(lip, y < -.4 ? cheek : 0), 0) * (1 - mouth)
}
function brow(x, y, z) {
  const s = abs(x)
  if (z < .3 || s < .075 || s > .5) return 0
  const mid = .272 + .038 * ramp(.08, .3, s) - .05 * ramp(.38, .5, s), tall = .044 * ramp(.075, .14, s) * (1 - .62 * ramp(.33, .5, s))
  return ramp(1, .6, abs(y - mid) / (tall + .001))
}

/** The hair he came with: a list of { root, normal, dir, length, curl, width, kind }. */
export function own(at) {
  const hairs = []
  const sow = (count, where, make) => {
    for (let tries = 0; count > 0 && tries < 900000; tries++) {
      const a = Math.acos(1 - 2 * random()), [x, y, z, nx, ny, nz] = at(random(), (a / PI) ** (1 / WARP))
      if (random() > where(x, y, z)) continue
      count--
      hairs.push(make(x, y, z, nx, ny, nz))
    }
  }
  sow(13000, beard, (x, y, z, nx, ny, nz) => {
    const s = abs(x), side = x < 0 ? -1 : 1
    const chin = ramp(-.5, -.95, y) * ramp(.62, .2, s), stache = y > -.5 && s < .26 ? 1 : 0, burn = ramp(-.35, -.05, y)
    const length = stache ? .085 + random() * .04 : (.075 + .085 * chin + .045 * ramp(-.35, -.7, y)) * (1 - .45 * burn) * (.75 + random() * .5)
    const lift = stache ? .5 : .62
    return {
      root: [x, y, z], normal: [nx, ny, nz], kind: 1, length, curl: stache ? .005 : .008 + .009 * chin, width: .8 + random() * .5,
      dir: [nx * lift + side * (stache ? .55 * min(1, s * 9) : .1) + jitter(.28), ny * lift - (stache ? .6 : .75) + jitter(.28), nz * lift + jitter(.28)],
    }
  })
  sow(1500, brow, (x, y, z, nx, ny, nz) => {
    const s = abs(x), side = x < 0 ? -1 : 1, rise = .5 - 1.05 * ramp(.1, .42, s)
    return {
      root: [x, y, z], normal: [nx, ny, nz], kind: 2, length: .055 + random() * .035, curl: .001, width: .75 + random() * .4,
      dir: [nx * .34 + side * .9 + jitter(.12), ny * .34 + rise * .62 + jitter(.12), nz * .34 + jitter(.1)],
    }
  })
  for (const h of hairs) { const l = Math.hypot(...h.dir) || 1; h.dir = h.dir.map(v => v / l) }
  return hairs
}