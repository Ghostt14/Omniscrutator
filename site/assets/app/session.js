// Binds the launcher's Wasm module. Frame memory belongs to the module and can move whenever its
// heap grows, so nothing here keeps a typed array between calls.

/** The desktop window host's entry points. They come with the shared UI library and are never called. */
const unused = [
  'blood_ui_a11y_update', 'blood_ui_font_metrics', 'blood_ui_gpu_fence', 'blood_ui_measure_text', 'blood_ui_poll',
  'blood_ui_poll_live', 'blood_ui_post_event', 'blood_ui_present_frame', 'blood_ui_set_ime_cursor',
  'blood_ui_toggle_fullscreen', 'close', 'fstat', 'lstat', 'open', 'read',
]

const KIND = { tick: 1, move: 3, down: 4, up: 5, scroll: 6, key: 7, text: 8, menu: 9, mods: 14 }
const CONTROL = 307
export const maxInput = 256
// The launcher reads arrows as macOS reports them.
export const KEY = {
  Tab: 9, Enter: 13, Escape: 27, Backspace: 127, ArrowUp: 63232, ArrowDown: 63233, ArrowLeft: 63234, ArrowRight: 63235,
  Delete: 63272, Home: 63273, End: 63275, PageUp: 63276, PageDown: 63277,
}
export const MOD = { cmd: 1, shift: 2, alt: 4, ctrl: 8 }
const PLATFORM = { mac: 0, linux: 1, win: 2 }
const EMITS = ['', 'open', 'copy', 'toast', 'hidden', 'join', 'quit', 'state', 'secret', 'paste']

export async function session(source, {
  measure, present, emit, platform = 'mac', clock = () => performance.now(), wall = () => Date.now(), zone = () => new Date().getTimezoneOffset() * -60,
}) {
  let memory, frames = 0, copyRequested = false
  const events = [], requests = []
  const decode = new TextDecoder(), encode = new TextEncoder()
  const bytes = (at, n) => new Uint8Array(memory.buffer, at, n)
  const view = (at, n) => new DataView(memory.buffer, at, n)
  const env = {
    measure_text: (at, n, size, face) => measure(decode.decode(bytes(at, n)), size / 16, face),
    clock_now: clock,
    clock_wall: wall,
    clock_zone: zone,
    random_fill(at, n) {
      try {
        // getRandomValues accepts at most 64 KiB per call.
        for (let i = 0; i < n; i += 65536) crypto.getRandomValues(bytes(at + i, Math.min(65536, n - i)))
        return 1
      } catch { return 0 }
    },
    poll_events(at, room) {
      const batch = events.splice(0, room), out = view(at, room * 24), now = BigInt(Math.round(clock() * 1e6))
      batch.forEach(([kind, mods, a, b], i) => {
        out.setUint32(i * 24, kind, true)
        out.setUint32(i * 24 + 4, mods, true)
        out.setInt32(i * 24 + 8, a, true)
        out.setInt32(i * 24 + 12, b, true)
        out.setBigUint64(i * 24 + 16, now, true)
      })
      return batch.length
    },
    // Record sizes are in libs/ui/gpu_abi.blood.
    present_frame(quads, nq, strokes, ns, clips, nc, runs, nr, icons, ni, _tris, _nt, _images, _nm, text, size, flags) {
      // Only present the last frame of a batched edit.
      if (events.length) return
      frames++
      present({
        quads: bytes(quads, nq * 80), strokes: bytes(strokes, ns * 64), clips: view(clips, nc * 32),
        runs: view(runs, nr * 64), icons: view(icons, ni * 48), chars: bytes(text, size), active: (flags & 1) === 1,
      })
    },
    emit(kind, at, n) {
      const name = EMITS[kind]
      if (name === 'copy' || name === 'secret') copyRequested = true
      emit(name, decode.decode(bytes(at, n)))
    },
    copy_requested: () => Number(copyRequested),
    panel_height() {},
    take_request(at, room) {
      const next = requests.shift()
      if (!next) return 0
      const json = encode.encode(next)
      if (json.length > room) return 0
      bytes(at, json.length).set(json)
      return json.length
    },
  }
  for (const name of unused) env[name] = () => { throw Error(`${name} has no meaning on a page`) }
  const module = source instanceof WebAssembly.Module ? source : await WebAssembly.compile(source)
  const { exports: wasm } = await WebAssembly.instantiate(module, { env })
  memory = wasm.memory
  wasm.__wasm_call_ctors?.()
  const id = wasm.start(PLATFORM[platform] ?? 0)
  const send = (kind, mods = 0, a = 0, b = 0) => { events.push([kind, mods, Math.round(a), Math.round(b)]) }
  return {
    imports: Object.keys(env),
    get frames() { return frames },
    get bytes() { return memory.buffer.byteLength },
    get pending() { return events.length > 0 },
    step() {
      do {
        copyRequested = false
        wasm.step(id)
      } while (events.length)
    },
    settle: reduced => wasm.settle(id, Number(reduced)),
    tick: () => send(KIND.tick, 0, 1),
    move: (x, y) => send(KIND.move, 0, x * 16, y * 16),
    down: (x, y) => send(KIND.down, 0, x * 16, y * 16),
    up: (x, y) => send(KIND.up, 0, x * 16, y * 16),
    scroll: (x, y) => send(KIND.scroll, 0, x * 16, y * 16),
    key: (code, mods = 0) => send(KIND.key, mods, code),
    mods: mods => send(KIND.mods, mods),
    type(text) {
      if (text.length > maxInput) return false
      for (const c of text) send(KIND.text, 0, 0, c.codePointAt(0))
      return true
    },
    /** The same JSON `switchblade ctl` sends. */
    control(request) { requests.push(JSON.stringify(request)); send(KIND.menu, 0, CONTROL) },
  }
}