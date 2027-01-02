// Gives the small windows some weight. Each one has a velocity, a tilt and a way in and out, and a
// single loop moves them all. The loop stops as soon as everything has come to rest.

const GLIDE = .28          // seconds for a thrown window to lose about two thirds of its speed
const FASTEST = 4200       // px/s
const DRAG = 130           // px/s lost every second, so a slow slide stops instead of creeping
const EDGE = { w: 34, z: .34 }, EASED = { w: 26, z: 1 }
const SNAP = { w: 15, z: .78 }, SHAKE = { w: 36, z: .13 }
const TILT = { w: 17, z: .46 }, LIFT = { w: 24, z: .72 }, DENT = { w: 38, z: .38 }
const OPEN = { w: 17, z: .6 }, SHUT = { w: 27, z: 1 }, TUCK = { w: 17, z: 1 }

const clamp = (v, lo, hi) => Math.min(hi, Math.max(lo, v))
const pull = (x, v, to, { w, z }) => w * w * (to - x) - 2 * z * w * v

/** Speed at release in px/s, from the last 80 ms of [time, x, y] samples. Later samples count for
 *  more, and a pause before letting go reads as a stop. */
export function flick(trail, now) {
  const near = trail.filter(([t]) => now - t <= 80 && t <= now)
  if (near.length < 2) return [0, 0]
  const last = near.at(-1)
  if (now - last[0] > 24) near.push([now, last[1], last[2]])
  if (near.at(-1)[0] - near[0][0] < 6) return [0, 0]
  let n = 0, t0 = 0, x0 = 0, y0 = 0
  const heft = t => 1 - .75 * (now - t) / 80
  for (const [t, x, y] of near) { const k = heft(t); n += k; t0 += k * t; x0 += k * x; y0 += k * y }
  t0 /= n; x0 /= n; y0 /= n
  let tt = 0, tx = 0, ty = 0
  for (const [t, x, y] of near) { const k = heft(t), d = t - t0; tt += k * d * d; tx += k * d * (x - x0); ty += k * d * (y - y0) }
  if (!tt) return [0, 0]
  const vx = tx / tt * 1000, vy = ty / tt * 1000, speed = Math.hypot(vx, vy)
  if (speed < 90) return [0, 0]
  const k = Math.min(1, FASTEST / speed)
  return [vx * k, vy * k]
}

/** The state one window needs. `drift` is what its contents can feel. */
export const weight = () => ({
  x: 0, y: 0, vx: 0, vy: 0, turn: 0, spin: 0, lift: 0, liftV: 0, dent: 0, dentV: 0, flat: 0,
  p: 1, pv: 0, open: true, shut: SHUT, away: { x: 0, y: 0, scale: 1, turn: 0, fade: [0, 1] },
  held: false, grip: { x: 0, y: 0 }, goal: null, struck: false, softX: false, softY: false, still: true,
  drift: { vx: 0, vy: 0, turn: 0 },
})

/** `room(w)` returns the window's size and the range its corner may rest in, `quiet` turns motion off,
 *  `draw(w, pose)` puts it on the page and `gone(w)` runs once it has finished leaving. */
export function motion({ room, quiet, draw, gone }) {
  const awake = new Set()
  let frame = 0, last = 0

  const lean = (w, sx, sy) => {
    const a = w.turn * Math.PI / 180, c = Math.cos(a), s = Math.sin(a), { x, y } = w.grip
    return [x - (c * sx * x - s * sy * y), y - (s * sx * x + c * sy * y)]
  }
  const scales = w => {
    const up = 1 + .014 * w.lift
    return [up * (1 - (w.flat ? -.45 : 1) * w.dent), up * (1 - (w.flat ? 1 : -.45) * w.dent)]
  }
  function pose(w) {
    const e = 1 - w.p, [sx, sy] = scales(w), [lx, ly] = lean(w, sx, sy), [from, to] = w.away.fade
    // Past open, the window swells a little instead of overshooting its whole trip.
    const size = e > 0 ? w.away.scale ** e : 1 - e * .34
    return {
      x: w.x + lx + w.away.x * (e > 0 ? e : e * .3), y: w.y + ly + w.away.y * (e > 0 ? e ** 1.35 : e * .3),
      turn: w.turn + w.away.turn * e, sx: sx * size, sy: sy * size,
      fade: 1 - clamp((e - from) / (to - from), 0, 1),
    }
  }

  function axis(w, at, speed, soft, lo, hi, goal, h) {
    let x = w[at], v = w[speed]
    if (goal !== undefined) v += pull(x, v, goal, w.goal) * h
    else {
      v *= Math.exp(-h / GLIDE)
      v -= Math.sign(v) * Math.min(Math.abs(v), DRAG * h)
      const wall = x < lo ? lo : x > hi ? hi : x
      if (wall !== x) {
        if (!w[soft] && !w.struck && Math.abs(v) > 160 && (x < lo) === (v < 0)) {
          w.struck = true
          w.flat = at === 'y' ? 1 : 0
          w.dentV += Math.min(1.7, Math.abs(v) * .0009)
        }
        v += pull(x, v, wall, w[soft] ? EASED : EDGE) * h
      } else w[soft] = false
    }
    w[at] = x + v * h
    w[speed] = v
  }

  function advance(w, dt) {
    const { width, height, left, right, top, bottom } = room(w)
    const steps = Math.max(1, Math.ceil(dt / .004)), h = dt / steps
    const wasX = w.x, wasY = w.y
    if (w.held) {
      // The pointer owns the position. Only its speed is worked out here, for the tilt.
      const k = 1 - Math.exp(-dt / .035)
      w.vx += ((w.x - w.fromX) / dt - w.vx) * k
      w.vy += ((w.y - w.fromY) / dt - w.vy) * k
    }
    const reach = Math.hypot(width, height) / 2 || 1
    for (let i = 0; i < steps; i++) {
      if (!w.held) {
        axis(w, 'x', 'vx', 'softX', left, right, w.goal?.x, h)
        axis(w, 'y', 'vy', 'softY', top, bottom, w.goal?.y, h)
        if (w.x >= left && w.x <= right && w.y >= top && w.y <= bottom) w.struck = false
      }
      // The body trails the hand, so it swings about the point where it was picked up.
      const swing = w.goal?.w === SHAKE.w ? w.vx * .0022 : (w.grip.x * w.vy - w.grip.y * w.vx) / reach * .0032
      w.spin += pull(w.turn, w.spin, 3.4 * Math.tanh(swing / 3.4), TILT) * h; w.turn += w.spin * h
      w.liftV += pull(w.lift, w.liftV, w.held ? 1 : 0, LIFT) * h; w.lift += w.liftV * h
      w.dentV += pull(w.dent, w.dentV, 0, DENT) * h; w.dent += w.dentV * h
      w.pv += pull(w.p, w.pv, w.open ? 1 : 0, w.open ? OPEN : w.shut) * h; w.p += w.pv * h
    }
    w.fromX = w.x; w.fromY = w.y
    w.drift.vx = w.held ? w.vx : (w.x - wasX) / dt
    w.drift.vy = w.held ? w.vy : (w.y - wasY) / dt
    w.drift.turn = w.turn
    const inside = w.x >= left - .4 && w.x <= right + .4 && w.y >= top - .4 && w.y <= bottom + .4
    const there = w.goal ? Math.abs(w.x - w.goal.x) + Math.abs(w.y - w.goal.y) < .4 : inside || w.held
    return !(Math.hypot(w.vx, w.vy) < (w.held ? 1 : 5) && there && Math.abs(w.turn) < .03 && Math.abs(w.spin) < .4 &&
      Math.abs(w.lift - (w.held ? 1 : 0)) < .01 && Math.abs(w.liftV) < .05 && Math.abs(w.dent) < .0006 && Math.abs(w.dentV) < .02 &&
      (w.open ? Math.abs(w.p - 1) < .0015 && Math.abs(w.pv) < .02 : w.p < .03))
  }

  /** Puts a window exactly where it was heading and lets it go still. */
  function rest(w) {
    awake.delete(w)
    const { left, right, top, bottom } = room(w)
    if (w.goal) { w.x = w.goal.x; w.y = w.goal.y }
    if (!w.held) { w.x = Math.round(clamp(w.x, left, right)); w.y = Math.round(clamp(w.y, top, bottom)) }
    Object.assign(w, { vx: 0, vy: 0, turn: 0, spin: 0, lift: w.held && !quiet() ? 1 : 0, liftV: 0, dent: 0, dentV: 0, p: w.open ? 1 : 0, pv: 0, goal: null, softX: false, softY: false, struck: false, still: true })
    w.drift.vx = w.drift.vy = w.drift.turn = 0
    if (w.open) draw(w, pose(w))
    else gone(w)
  }

  function tick(now) {
    frame = 0
    const dt = clamp((now - last) / 1000, .001, 1 / 30)
    last = now
    for (const w of [...awake]) {
      if (quiet() || !advance(w, dt)) rest(w)
      else draw(w, pose(w))
    }
    if (awake.size) frame = requestAnimationFrame(tick)
  }
  function wake(w) {
    if (quiet()) return rest(w)
    if (w.still) { w.still = false; w.fromX = w.x; w.fromY = w.y }
    awake.add(w)
    if (!frame) { last = performance.now(); frame = requestAnimationFrame(tick) }
  }

  return {
    get busy() { return awake.size > 0 },
    /** Places a window without moving it there. */
    put(w, x, y) {
      const { left, right, top, bottom } = room(w)
      w.x = Math.round(clamp(x, left, right)); w.y = Math.round(clamp(y, top, bottom))
      Object.assign(w, { vx: 0, vy: 0, goal: null })
      draw(w, pose(w))
    },
    /** Springs a window to a new place, dropping any throw it was in. */
    send(w, x, y) {
      const { left, right, top, bottom } = room(w)
      if (w.held) return
      w.goal = { x: Math.round(clamp(x, left, right)), y: Math.round(clamp(y, top, bottom)), ...SNAP }
      wake(w)
    },
    /** Shakes a window in place. */
    shake(w) {
      if (w.held || quiet()) return
      w.goal = { x: Math.round(w.goal?.x ?? w.x), y: Math.round(w.goal?.y ?? w.y), ...SHAKE }
      w.vx += 1900; w.vy -= 420
      wake(w)
    },
    /** Picks a window up at a point measured from its center. It stops dead under the hand. */
    grab(w, x, y) {
      const e = Math.max(0, 1 - w.p), [sx, sy] = scales(w), [ox, oy] = lean(w, sx, sy)
      w.grip = { x, y }
      const [nx, ny] = lean(w, sx, sy)
      w.x += ox - nx + w.away.x * e
      w.y += oy - ny + w.away.y * e ** 1.35
      w.away.x = w.away.y = 0
      Object.assign(w, { held: true, goal: null, vx: 0, vy: 0, struck: false, fromX: w.x, fromY: w.y })
      wake(w)
    },
    /** Follows the hand, with some give past the edges of the screen. */
    drag(w, x, y) {
      const { left, right, top, bottom } = room(w)
      const give = d => quiet() ? 0 : 30 * (1 - 1 / (d / 60 + 1))
      w.x = x < left ? left - give(left - x) : x > right ? right + give(x - right) : x
      w.y = y < top ? top - give(top - y) : y > bottom ? bottom + give(y - bottom) : y
      wake(w)
    },
    /** Lets go, at whatever speed the hand was moving. */
    toss(w, [vx, vy]) {
      const { left, right, top, bottom } = room(w)
      Object.assign(w, { held: false, vx, vy, softX: w.x < left || w.x > right, softY: w.y < top || w.y > bottom })
      wake(w)
    },
    /** Eases a window back onto a screen that has just changed size. */
    settle(w) { if (!w.held) { w.goal = null; w.softX = w.softY = true; wake(w) } },
    /** Brings a window in from `away`, an offset, scale, turn and stretch to fade over. One that was
     *  still on its way out turns around where it is. */
    show(w, away) {
      if (w.still || w.p < .03) { w.away = away; w.p = 0; w.pv = 0 }
      w.open = true
      if (quiet()) return rest(w)
      draw(w, pose(w))
      wake(w)
    },
    /** Sends a window off, toward the launcher when `tuck` is set. One that was still arriving goes
     *  back the way it came. */
    hide(w, away, tuck) {
      if (w.p > .97) w.away = away
      Object.assign(w, { open: false, held: false, goal: null, shut: tuck ? TUCK : SHUT, p: Math.min(1, w.p) })
      wake(w)
    },
    /** Forgets a window that was taken away without an exit. */
    drop(w) { awake.delete(w) },
  }
}