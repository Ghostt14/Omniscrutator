#!/usr/bin/env bun
// Drives the committed launcher through the page's own binding, without a browser.
// Run `bun tools/web/check.mjs` after `build.sh`.
import { readFileSync } from 'node:fs'
import { session, KEY, MOD } from '../../site/assets/app/session.js'
globalThis.Path2D ??= class {}
const { known } = await import('../../site/assets/app/icons.js')
const { flick, motion, weight } = await import('../../site/assets/app/motion.js')
const { chart, normal, own, sculpt, skull, trace } = await import('../../site/assets/app/head.js')

const wasm = new WebAssembly.Module(readFileSync(new URL('../../site/assets/app/switchblade.wasm', import.meta.url)))
const decoder = new TextDecoder()
let now = 1000, failed = 0
const ok = (pass, what, detail = '') => { if (!pass) failed++; console.log(`${pass ? 'ok  ' : 'FAIL'} ${what}${pass ? '' : ` ${detail}`}`) }

async function open(reduced = false, platform = 'mac') {
  const heard = [], unknown = new Set()
  let frame
  const app = await session(wasm, {
    platform,
    clock: () => now,
    wall: () => Date.UTC(2026, 11, 28, 18, 5),
    zone: () => -5 * 3600,
    measure: (text, size) => text.length * size * .52,
    emit: (kind, text) => heard.push([kind, text]),
    present(f) {
      const name = (view, p) => {
        const at = view.getUint32(p + 32, true), size = view.getUint32(p + 36, true)
        if (at + size > f.chars.length) throw RangeError('Text runs past the frame’s buffer')
        return decoder.decode(f.chars.subarray(at, at + size))
      }
      const box = (view, p) => [0, 4, 8, 12].map(i => view.getFloat32(p + i, true))
      const runs = [], icons = []
      for (let p = 0; p < f.runs.byteLength; p += 64) runs.push([name(f.runs, p), ...box(f.runs, p)])
      for (let p = 0; p < f.icons.byteLength; p += 48) {
        const icon = name(f.icons, p), kind = f.icons.getUint8(p + 42) & 63
        icons.push(icon)
        if ((kind === 0 || kind > 5) && !known(icon)) unknown.add(icon)
      }
      const qv = new DataView(f.quads.buffer, f.quads.byteOffset, f.quads.byteLength), carets = []
      for (let p = 0; p < f.quads.byteLength; p += 80) {
        const x = qv.getFloat32(p, true), y = qv.getFloat32(p + 4, true), w = qv.getFloat32(p + 8, true), h = qv.getFloat32(p + 12, true)
        if (y < 40 && w > 0.5 && w <= 3 && h >= 14 && h <= 32) carets.push(x)
      }
      frame = { runs, icons, carets, quads: f.quads.length / 80, strokes: f.strokes.length / 64, active: f.active, text: runs.map(r => r[0]).join('\n') }
    },
  })
  app.settle(reduced)
  const run = (turns = 30) => { for (let i = 0; i < turns; i++) { now += 16.7; app.tick(); app.step() } return frame }
  return {
    app, heard, unknown, run,
    key(code, mods) { app.key(code, mods); return run() },
    type(text) { app.type(text); return run() },
    mode(mode) { app.control({ op: 'mode', mode }); return run() },
    click(text) {
      const row = run(1).runs.find(r => r[0].includes(text))
      if (!row) throw Error(`Nothing on screen says ${text}`)
      const at = [row[1] + 6, row[2] + row[4] / 2]
      app.move(...at); app.step(); app.down(...at); app.up(...at)
      return run()
    },
    said: kind => heard.filter(h => h[0] === kind).map(h => h[1]),
    clear() { heard.length = 0 },
  }
}

const page = await open()
const wants = WebAssembly.Module.imports(wasm).map(i => i.name).sort()
ok(wants.every(name => page.app.imports.includes(name)), 'every import is bound', wants.filter(name => !page.app.imports.includes(name)))
ok(WebAssembly.Module.imports(wasm).every(i => i.module === 'env' && i.kind === 'function'), 'imports are functions in env')

const expected = { root: 'Notes', clipboard: '9 items', storage: 'Projects', weather: 'San Francisco', schedule: 'Tomorrow' }
for (const [mode, text] of Object.entries(expected)) {
  const frame = page.mode(mode)
  ok(frame.quads > 2 && frame.runs.length > 8 && frame.text.includes(text), `${mode} draws`, JSON.stringify(frame.text.slice(0, 200)))
}

page.mode('root')
page.clear()
page.app.control({ op: 'mode', mode: 'storage' })
const first = new Set()
let scanning = 0, done = 0
for (let i = 0; i < 150; i++) {
  const { text, runs } = page.run(1)
  if (!text.includes('Scan complete')) { scanning++; first.add(runs.filter(r => r[1] < 200 && r[2] > 80 && r[2] < 130).map(r => r[0]).join()) }
  if (text.includes('Scan complete')) done++
}
ok(scanning * 16.7 > 1200 && scanning * 16.7 < 1900, `the scan is staged over ${(scanning * 16.7 / 1000).toFixed(1)} s`)
ok(first.size > 1, 'folders change rank during the scan', [...first])
ok(done > 20 && page.run(60).text.includes('Scan complete'), 'the scan finishes once')
const states = page.said('state').map(s => s.split('\t')[2]).join('')
ok(/^0?1+0+$/.test(states), 'the scan is reported once', states)
ok(page.run(60).active === false, 'Storage comes to rest')
page.key(KEY.Enter)
ok(page.said('state').at(-1).split('\t')[3] === '1', 'Return opens a folder')
page.key(KEY.ArrowRight); page.app.key(KEY.Escape); page.run(3); page.app.key(KEY.Enter)
ok(page.run(60).quads > 2, 'reversing a zoom halfway holds together')

for (const [query, answer] of [['20% off 150', '120'], ['72 F to C', '22.2222'], ['3pm pst in est', '6:00 PM'], ['oklch(55% 0.186 23)', '#C7313A']]) {
  page.mode('root')
  const frame = page.type(query)
  ok(frame.runs.some(r => r[0].includes(answer)), `${query} is ${answer}`, frame.text)
}
page.mode('root')
ok(page.type('trm').icons.some(i => i.endsWith('Terminal.app')), 'search is forgiving')

page.mode('root'); page.clear()
page.key(KEY.ArrowDown); page.key(KEY.Enter)
ok(page.said('open').join() === 'Terminal', '↓ chooses the next row', JSON.stringify(page.heard))
page.app.control({ op: 'show' }); page.run(); page.mode('root'); page.clear()
page.key(KEY.Enter)
ok(page.said('open').join() === 'Notes' && page.said('hidden').length === 1, 'Return on Notes opens it', JSON.stringify(page.heard))
page.app.control({ op: 'show' }); page.run()
page.clear(); page.type('terminal'); page.key(KEY.Enter)
ok(page.said('open').join() === 'Terminal', 'Return on Terminal opens it', JSON.stringify(page.heard))
page.app.control({ op: 'show' }); page.run()
for (const name of ['System Settings', 'Activity Monitor', 'Calendar', 'Calculator', 'Clock', 'Preview', 'Dax']) {
  page.mode('root'); page.clear(); page.type(name)
  // Schedule outranks the Calendar app it stands in for.
  if (name === 'Calendar') page.key(KEY.ArrowDown)
  page.key(KEY.Enter)
  ok(page.said('open').join() === name, `Return on ${name} opens it`, JSON.stringify(page.heard))
  page.app.control({ op: 'show' }); page.run()
}

page.mode('root'); page.clear()
page.app.move(300, 200); page.app.scroll(0, -600)
const listed = page.run().runs.map(r => r[0])
ok(listed.indexOf('Dax') > listed.indexOf('Preview') && listed.includes('Preview'), 'Dax comes after the apps in the still', listed)
page.mode('root')
ok(page.type('beard').icons.some(i => i.endsWith('Dax.app')), 'Dax answers to beard')

page.mode('root'); page.clear()
page.key(107, MOD.cmd)
ok(page.said('state').at(-1).split('\t')[1] === '1', '⌘K opens Actions')
const menu = page.type('hide')
page.key(KEY.Enter)
ok(page.said('toast').some(t => t.startsWith('Hid ')), 'Actions filters and runs Hide', JSON.stringify(page.heard) + menu.text)

page.mode('clipboard'); page.clear(); page.key(KEY.Enter)
ok(page.said('copy').length === 1 && page.said('copy')[0].length > 0, 'Return on a clip copies it', JSON.stringify(page.heard))
page.app.control({ op: 'show' }); page.run()
ok(page.mode('schedule').text.includes('1:20 PM'), 'Schedule uses the visitor’s time zone', page.run(1).text)
page.clear(); page.key(KEY.ArrowDown); page.key(KEY.Enter)
ok(page.said('join').length === 1, 'Return on a meeting joins it', JSON.stringify(page.heard))

// The browser must not copy the previous selection when a click changes rows.
const picked = await open()
picked.mode('clipboard'); picked.clear()
picked.click('feat(clipboard)')
ok(picked.said('copy').join() === 'https://github.com/anomalyco/switchblade/pull/42', 'clicking a different clip copies that clip')
picked.mode('emoji'); picked.clear(); picked.key(KEY.Enter)
ok(picked.said('copy').length === 1 && /\p{Extended_Pictographic}/u.test(picked.said('copy')[0]), 'a demo emoji paste copies its glyph')

// A clip also has a “Copied” timestamp. Check the footer independently of the metadata.
const confirmed = frame => frame.runs.some(([s, , y]) => y >= 400 && /^(Copied|Pasted)\b/.test(s))
const waiting = await open()
waiting.mode('clipboard')
waiting.clear()
waiting.app.key(KEY.Enter)
const started = waiting.run(1)
ok(waiting.said('copy').length === 1 && waiting.said('toast').length === 0 &&
  !confirmed(started), 'no success message while a browser copy is pending')
waiting.app.control({ op: 'toast', message: 'Clipboard access denied' })
ok(waiting.run(1).text.includes('Clipboard access denied') && waiting.said('toast').join() === 'Clipboard access denied',
  'a rejected clipboard write only reports the error')
waiting.clear()
waiting.app.key(KEY.Enter)
waiting.run(1)
waiting.app.control({ op: 'toast', message: 'Copied to clipboard' })
ok(waiting.run(1).text.includes('Copied to clipboard') && waiting.said('toast').join() === 'Copied to clipboard',
  'the browser can confirm a successful retry')
waiting.mode('root'); waiting.type('pw'); waiting.clear()
waiting.app.key(KEY.Enter)
ok(!confirmed(waiting.run(1)) && waiting.said('toast').length === 0 &&
  waiting.said('secret').length === 1, 'the password action waits for the browser too')

// Never print a generated password, including on failure.
const secrets = await open()
function generated(query, channel) {
  secrets.mode('root'); secrets.clear()
  secrets.type(query); secrets.key(KEY.Enter)
  return secrets.said(channel).at(-1)
}
const password = generated('pw', 'secret'), fresh = generated('pw', 'secret')
ok(password?.length === 20 && fresh?.length === 20 && password !== fresh, 're-entering the password generator uses fresh browser randomness')
secrets.key(KEY.Enter)
ok(secrets.said('secret').length === 2 && !secrets.said('copy').length &&
  !secrets.heard.some(([kind, text]) => kind !== 'secret' && text.includes(fresh)), 'passwords only reach the dedicated clipboard event')
const uuid = generated('uuid', 'copy')
ok(uuid?.length === 36 && generated('uuid', 'copy') !== uuid, 're-entering the UUID generator gives a different UUID')

// A browser that refuses randomness must never fall back to a repeatable credential.
const locked = await open()
const random = crypto.getRandomValues
try {
  crypto.getRandomValues = () => { throw Error('unavailable') }
  for (const query of ['pw', 'uuid']) {
    locked.mode('root'); locked.clear()
    locked.type(query); locked.key(KEY.Enter)
    ok(!locked.said('secret').length && !locked.said('copy').length, `${query} stops if the browser cannot supply randomness`)
  }
} finally { crypto.getRandomValues = random }

const spoken = await open()
const last = () => spoken.said('state').at(-1)?.split('\t').slice(5).join(' ')
spoken.mode('root'); spoken.key(KEY.ArrowDown)
ok(last()?.includes('Terminal'), 'keyboard selection names the selected app')
spoken.key(107, MOD.cmd); spoken.type('hide')
ok(last()?.includes('Hide'), 'filtering Actions names the matching command')
spoken.mode('root'); spoken.type('20% off 150')
ok(last()?.includes('120'), 'inline answers are spoken')
spoken.mode('storage'); spoken.app.settle(true)
ok(spoken.run(3).text.includes('Scan complete') && last()?.includes('Home'), 'turning on reduced motion finishes an in-progress scan')
const prior = spoken.said('state').at(-1)
spoken.key(KEY.ArrowDown)
ok(!!last() && spoken.said('state').at(-1) !== prior, 'moving in Storage describes the next item')
spoken.mode('weather')
ok(last()?.includes('San Francisco'), 'Weather describes the city')
spoken.mode('schedule')
ok(last()?.includes('Birthday'), 'Schedule describes the selected event')

const bounded = await open()
bounded.mode('root')
ok(!bounded.app.type('x'.repeat(64000)) && !bounded.app.pending, 'large pastes are refused before queuing any input')
const drawn = bounded.app.frames
bounded.app.type('a'.repeat(90)); bounded.app.step()
ok(!bounded.app.pending && bounded.app.frames === drawn + 1, 'a batched edit presents a single frame')

// A long wander, for traps, reads past a buffer and symbols nobody has drawn.
let seed = 7
const pick = n => (seed = (seed * 1103515245 + 12345) & 0x7fffffff) % n
for (const mode of ['root', 'clipboard', 'storage', 'weather', 'schedule', 'emoji', 'windows', 'monitor', 'audio', 'timers', 'translate', 'settings']) {
  page.mode(mode)
  for (let i = 0; i < 120; i++) {
    const [x, y] = [pick(750), pick(460)]
    ;[() => page.app.key([KEY.ArrowDown, KEY.ArrowUp, KEY.ArrowLeft, KEY.ArrowRight, KEY.Enter, KEY.Escape, KEY.Tab, KEY.Backspace][pick(8)]),
      () => { page.app.move(x, y); page.app.step(); page.app.down(x, y); page.app.up(x, y) },
      () => page.app.move(x, y), () => page.app.scroll(0, pick(80) - 40), () => page.app.type('aeios 12'[pick(8)]), () => page.app.key(107, MOD.cmd)][pick(6)]()
    page.run(2)
    page.app.control({ op: 'show' })
  }
}
ok(true, `wandered through ${page.app.frames} frames`)
ok(!page.unknown.size, 'every symbol has a drawing', [...page.unknown])

// Dictionary suggestion clicks move the caret to the end of the new word, and back restores it.
const dict = await open(true)
dict.mode('root'); dict.type('define notes')
const miss = dict.key(KEY.Enter)
const beforeCaret = miss.carets[0]
const drilled = dict.click('ephemeral')
const afterCaret = drilled.carets[0]
ok(afterCaret > beforeCaret + 30, 'clicking a dictionary suggestion moves the caret to the end', `${beforeCaret} -> ${afterCaret}`)
const back = dict.key(91, MOD.cmd)
ok(Math.abs(back.carets[0] - beforeCaret) < 1, 'going back in dictionary moves the caret back', `${afterCaret} -> ${back.carets[0]} (expected ${beforeCaret})`)
dict.mode('root'); dict.type('define switchblade')
ok(dict.key(KEY.Enter).text.includes('Lowercase b') || dict.run(2).text.includes('typing inside one right now'), 'demo dictionary defines switchblade')

// Quicklinks carry their resolved URL, and snippets emit a paste payload for Notes.
const extra = await open(true)
extra.mode('root'); extra.clear(); extra.type('g notes'); extra.key(KEY.Enter)
ok(extra.said('open').join() === 'ql:g\thttps://www.google.com/search?q=notes', 'quicklink emits its resolved URL', JSON.stringify(extra.said('open')))
extra.app.control({ op: 'show' }); extra.run()
extra.mode('root'); extra.clear(); extra.type('Meeting Notes'); extra.key(KEY.Enter)
ok(extra.said('paste').length === 1 && extra.said('paste')[0].startsWith('Meeting Notes\t'), 'snippet emits a paste payload', JSON.stringify(extra.heard))
ok(extra.said('toast').at(-1) === 'Pasted into Notes', 'snippet toast stays Pasted into Notes', JSON.stringify(extra.said('toast')))

// Shortcut labels match the visitor's OS: ⌘/⌥ on macOS, Ctrl/Alt on Windows and Linux.
for (const os of ['mac', 'win', 'linux']) {
  const host = await open(true, os)
  const root = host.mode('root')
  const actions = host.key(107, MOD.cmd)
  const labels = new Set([...root.runs, ...actions.runs].map(r => r[0]))
  if (os === 'mac') {
    ok(labels.has('⌘') && labels.has('⌥') && !labels.has('Ctrl') && !labels.has('Alt'), 'macOS demo shows ⌘ and ⌥ keys', [...labels])
  } else {
    ok(labels.has('Ctrl') && labels.has('Alt') && !labels.has('⌘') && !labels.has('⌥'), `${os} demo shows Ctrl and Alt keys`, [...labels])
  }
  ok(!host.unknown.size, `${os} demo symbols all have drawings`, [...host.unknown])
}

const calm = await open(true)
calm.app.control({ op: 'mode', mode: 'storage' })
const calmFrame = calm.run(3)
ok(calmFrame.text.includes('Scanned just now') && calm.said('state').every(s => s.split('\t')[2] === '0'), 'reduced motion skips the staged scan')
// The windows, on a 1200 by 800 page with a clock that only moves when asked.
let paint = null, time = 0, gentle = false
globalThis.requestAnimationFrame = run => { paint = run; return 1 }
const realNow = performance.now
performance.now = () => time
const gone = [], range = { width: 320, height: 240, left: 8, top: 8, right: 872, bottom: 552 }
const moves = motion({ room: () => range, quiet: () => gentle, draw: (w, pose) => { w.pose = pose }, gone: w => gone.push(w) })
const drop = (x, y) => { const w = weight(); moves.put(w, x, y); return w }
const frames = (n, each) => { for (let i = 0; i < n && paint; i++) { const run = paint; paint = null; time += 1000 / 60; run(time); each?.() } }
const finite = w => Object.values(w.pose).every(Number.isFinite)
const swipe = (vx, vy, hold = 0) => flick(Array.from({ length: 10 }, (_, i) => [i * 8, i * .008 * vx, i * .008 * vy]), 72 + hold)

const [fast, down] = swipe(1500, -600)
ok(Math.abs(fast - 1500) < 1 && Math.abs(down + 600) < 1, 'a flick keeps the speed of the hand', `${fast}, ${down}`)
ok(swipe(1500, 0, 90).join() === '0,0' && swipe(40, 0).join() === '0,0', 'a pause or a nudge drops a window in place')
ok(Math.hypot(...swipe(30000, 30000)) < 4201, 'a throw has a top speed')

const thrown = drop(100, 200)
moves.grab(thrown, 0, -102); moves.toss(thrown, [1200, 0])
let farthest = 0, tilted = 0
frames(6)
const caught = { ...thrown.pose }
moves.grab(thrown, 90, -100)
moves.drag(thrown, thrown.x, thrown.y); frames(1)
ok(Math.hypot(thrown.pose.x - caught.x, thrown.pose.y - caught.y) < 1.5, 'catching a window in flight doesn’t move it', `${caught.x} -> ${thrown.pose.x}`)
moves.toss(thrown, [4200, 1500])
frames(400, () => { farthest = Math.max(farthest, thrown.pose.x); tilted = Math.max(tilted, Math.abs(thrown.pose.turn)) })
ok(!moves.busy && !paint, 'the loop stops once a throw is over')
ok(farthest > 872 && farthest < 990 && thrown.x <= 872 && thrown.y <= 552, 'a hard throw gives at the edge and comes back', `${farthest}`)
ok(tilted > 1 && tilted < 5 && thrown.pose.turn === 0 && thrown.pose.sx === 1 && Number.isInteger(thrown.pose.x), 'a window tilts in flight and lands level', `${tilted}`)

moves.grab(thrown, 0, -102); moves.toss(thrown, [-2000, 0]); frames(3)
moves.send(thrown, 24, 280); frames(400)
ok(thrown.x === 24 && thrown.y === 280 && !moves.busy, 'snapping takes over from a throw')
moves.shake(thrown); frames(3)
const shook = Math.abs(thrown.pose.x - 24)
frames(400)
ok(shook > 10 && thrown.x === 24 && !moves.busy, 'a shaken window ends where it began', `${shook}`)

const away = { x: -200, y: 60, scale: .5, turn: -4, fade: [.55, 1] }, tuck = { x: -300, y: 40, scale: .1, turn: 0, fade: [.5, .95] }
const popped = drop(400, 300)
let swell = 0, leap = 0
const follow = () => {
  if (follow.last) leap = Math.max(leap, Math.abs(popped.pose.sx - follow.last.sx), Math.abs(popped.pose.fade - follow.last.fade) / 3)
  follow.last = { ...popped.pose }
  swell = Math.max(swell, popped.pose.sx)
}
moves.show(popped, away)
ok(popped.pose.fade === 0 && popped.pose.sx === .5, 'a window starts small and clear')
frames(9, follow); moves.hide(popped, tuck, true); frames(4, follow); moves.show(popped, away); frames(300, follow)
ok(leap < .16 && popped.pose.fade === 1 && !gone.length && !moves.busy, 'reopening a window on its way out turns it around smoothly', `${leap}`)
ok(swell > 1.005 && swell < 1.06, 'a window springs a little past open', `${swell}`)
moves.hide(popped, tuck, true); frames(300)
ok(gone.length === 1 && gone[0] === popped && !moves.busy && finite(popped), 'a window is only put away once it has left')

gentle = true
const calmWindow = drop(100, 100)
moves.show(calmWindow, away)
ok(calmWindow.pose.fade === 1 && calmWindow.pose.sx === 1 && !moves.busy, 'reduced motion opens a window at once')
moves.grab(calmWindow, 0, -100); moves.drag(calmWindow, 5000, 100)
ok(calmWindow.x === 872 && calmWindow.pose.sx === 1 && calmWindow.pose.turn === 0, 'reduced motion drags without tilt or give')
moves.toss(calmWindow, [3000, 0]); moves.hide(calmWindow, tuck, true)
ok(gone.length === 2 && !moves.busy && !paint, 'reduced motion closes a window at once')
performance.now = realNow

const bust = sculpt(), { points } = bust.face, came = own(bust.at)
let off = 0
for (let p = 0; p < points.length; p += 9) off = Math.max(off, Math.abs(skull(points[p], points[p + 1], points[p + 2])) || 0)
ok(points.every(Number.isFinite) && bust.ear.points.every(Number.isFinite) && off < .02, 'the mesh of Dax’s head sits on its shape', `${off}`)
const nose = trace([0, -.17, 5], [0, 0, -1]), [u, v] = chart(...nose), found = bust.at(u, v)
ok(nose[2] > .9 && normal(...nose)[2] > .8 && Math.hypot(...nose.map((n, i) => found[i] - n)) < .02, 'a ray finds his nose, and so does the mesh', `${nose} ${found}`)
ok(trace([1.2, 0, 5], [0, 0, -1]) === null, 'a ray past his ear misses')
ok(came.filter(h => h.kind === 1).length === 13000 && !came.some(h => h.root[1] > .4), 'he has a beard and nothing on top')
process.exit(failed ? 1 : 0)