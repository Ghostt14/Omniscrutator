// Paints the launcher's display list. WebGPU runs the desktop's own shaders for every shape, and
// the browser supplies the two things it does best: text and frosted backdrops.
import { symbol, appIcon } from './icons.js?v=6'

export const width = 750, height = 460
const decoder = new TextDecoder()
const weights = [400, 500, 600, 700, 400, 300, 400, 400, 500, 400, 700, 400, 500, 300]
const sans = '-apple-system, BlinkMacSystemFont, Inter, system-ui, sans-serif'
const mono = 'ui-monospace, "SF Mono", Menlo, "DejaVu Sans Mono", monospace'
const font = (size, face) => `${weights[face] || 400} ${size}px ${face === 4 ? mono : sans}`

// Text is measured where it is drawn, because a canvas inherits its element's numerals.
let metrics
const widths = new Map()
export function measure(text, size, face) {
  const key = `${face}/${size}/${text}`
  let w = widths.get(key)
  if (w === undefined) {
    if (widths.size > 6000) widths.clear()
    metrics.font = font(size, face)
    w = metrics.measureText(text).width
    if (text.length <= 256) widths.set(key, w)
  }
  return w
}

// A label too long for its box ends in an ellipsis, by the same rule as the desktop's text drawing.
const cuts = new Map()
function fit(text, room, size, face) {
  if (text.length <= 3 || room < 48 || measure(text, size, face) <= room + 1) return text
  const key = `${face}/${size}/${room}/${text}`
  let cut = cuts.get(key)
  if (cut === undefined) {
    if (cuts.size > 1000) cuts.clear()
    metrics.font = font(size, face)
    let low = 0, high = text.length
    while (low < high) {
      const mid = (low + high + 1) >> 1
      if (metrics.measureText(text.slice(0, mid) + '…').width <= room) low = mid
      else high = mid - 1
    }
    cut = text.slice(0, low).trimEnd() + '…'
    if (text.length <= 256) cuts.set(key, cut)
  }
  return cut
}

const OVERLAY = 4, FROST = 16, DOWN = 256, UP = 512, CLIP_INDEX = 64, ON_TOP = 128
const QUAD = 80, STROKE = 64, CLIP = 32, RUN = 64, ICON = 48

const half = (data, p) => {
  const n = data.getUint16(p, true), e = (n >> 10) & 31
  return ((n & 1023) + (e ? 1024 : 0)) * 2 ** ((e || 1) - 25)
}

async function gpu(under, over, adapter, lost) {
  const device = await adapter.requestDevice()
  device.lost.then(({ reason }) => { if (reason !== 'destroyed') lost() })
  const code = await Promise.all(['shaders.wgsl?v=6', 'panel.wgsl'].map(async name => {
    const response = await fetch(new URL(name, import.meta.url))
    if (!response.ok) throw Error(`Couldn’t load ${name}`)
    return response.text()
  }))
  const module = device.createShaderModule({ code: code.join('\n') })
  const format = navigator.gpu.getPreferredCanvasFormat(), target = `${format}-srgb`
  const blend = { srcFactor: 'one', dstFactor: 'one-minus-src-alpha' }
  const make = (name, vertex = name) => device.createRenderPipelineAsync({
    layout: 'auto',
    vertex: { module, entryPoint: `${vertex}_vs` },
    // An sRGB target blends in linear light, as the desktop does.
    fragment: { module, entryPoint: `${name}_fs`, targets: [{ format: target, blend: { color: blend, alpha: blend } }] },
  })
  const [quad, stroke, panel] = await Promise.all([make('quad'), make('stroke'), make('panel', 'quad')])
  // The palette is linear Display P3 by the time it reaches an instance.
  const screens = [under, over].map(canvas => {
    const context = canvas.getContext('webgpu')
    context.configure({ device, format, viewFormats: [target], alphaMode: 'premultiplied', colorSpace: 'display-p3' })
    return context
  })
  const uniform = device.createBuffer({ size: 16, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST })
  let room = 0, quads, strokes, clips, shapes, sectors, rim
  const bind = (pipeline, binding, buffer) => device.createBindGroup({
    layout: pipeline.getBindGroupLayout(0),
    entries: [
      { binding: 0, resource: { buffer: uniform } },
      ...(pipeline === panel ? [] : [{ binding: 4, resource: { buffer: clips } }]),
      { binding, resource: { buffer } },
    ],
  })
  function grow(count) {
    if (count <= room) return
    room = Math.max(256, 2 ** Math.ceil(Math.log2(count)))
    for (const old of [quads, strokes, clips]) old?.destroy();
    [quads, strokes, clips] = [QUAD, STROKE, CLIP].map(stride =>
      device.createBuffer({ size: room * stride, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_DST }))
    shapes = bind(quad, 1, quads)
    sectors = bind(stroke, 9, strokes)
    rim = bind(panel, 1, quads)
  }
  let sorted = new Uint8Array(0)
  return (frame, scale) => {
    const nq = frame.quads.byteLength / QUAD, ns = frame.strokes.byteLength / STROKE
    grow(Math.max(nq, ns, frame.clips.byteLength / CLIP))
    if (sorted.length < frame.quads.byteLength) sorted = new Uint8Array(room * QUAD)
    // Overlay quads go last, so each canvas draws one contiguous range.
    const flags = new DataView(frame.quads.buffer, frame.quads.byteOffset, frame.quads.byteLength)
    let base = 0, at = 0
    for (const layer of [0, OVERLAY]) {
      for (let p = 0; p < frame.quads.byteLength; p += QUAD) {
        if ((flags.getUint32(p + 36, true) & OVERLAY) !== layer) continue
        sorted.set(frame.quads.subarray(p, p + QUAD), at)
        at += QUAD
      }
      if (!layer) base = at / QUAD
    }
    device.queue.writeBuffer(uniform, 0, new Float32Array([width, height, scale, 0]))
    device.queue.writeBuffer(quads, 0, sorted, 0, at)
    if (ns) device.queue.writeBuffer(strokes, 0, frame.strokes)
    if (frame.clips.byteLength) device.queue.writeBuffer(clips, 0, frame.clips)
    const encoder = device.createCommandEncoder()
    screens.forEach((screen, top) => {
      const pass = encoder.beginRenderPass({ colorAttachments: [{
        view: screen.getCurrentTexture().createView({ format: target }),
        loadOp: 'clear', storeOp: 'store', clearValue: [0, 0, 0, 0],
      }] })
      if (!top) {
        // The window itself is always the first quad.
        pass.setPipeline(panel)
        pass.setBindGroup(0, rim)
        pass.draw(6, 1)
      }
      pass.setPipeline(quad)
      pass.setBindGroup(0, shapes)
      if (top) { if (nq > base) pass.draw(6, nq - base, 0, base) } else if (base > 1) pass.draw(6, base - 1, 0, 1)
      if (!top && ns) {
        pass.setPipeline(stroke)
        pass.setBindGroup(0, sectors)
        pass.draw(6, ns)
      }
      pass.end()
    })
    device.queue.submit([encoder.finish()])
  }
}

const smooth = t => t * t * (3 - 2 * t)

// Rows dissolve at both ends of a scrolling list. This is scroll_edge_alpha from the shader,
// applied to the text the shader never sees.
function edges(c, [x, y, w, h]) {
  const strip = (from, to, power) => {
    const g = c.createLinearGradient(0, from, 0, to)
    for (let i = 0; i <= 12; i++) g.addColorStop(i / 12, `rgba(0,0,0,${1 - smooth(i / 12) ** power})`)
    c.fillStyle = g
    c.fillRect(x, Math.min(from, to), w, Math.abs(to - from))
  }
  strip(y, y + 22, 2.5)
  strip(y + h, y + h - 14, 1.5)
}

// Storage slides one page over another. Its feathered seam arrives as a tagged clip.
function seam(c, frame) {
  const { clips } = frame
  for (let p = 0; p < clips.byteLength; p += CLIP) {
    if (clips.getFloat32(p + 28, true) !== -1) continue
    const left = clips.getFloat32(p + 16, true), edge = left || clips.getFloat32(p + 20, true), feather = clips.getFloat32(p + 24, true)
    if (!feather) return
    const ramp = (x, end) => {
      if (x === end) return
      const g = c.createLinearGradient(x, 0, end, 0)
      for (let i = 0; i <= 12; i++) g.addColorStop(i / 12, `rgba(0,0,0,${1 - smooth(i / 12)})`)
      c.fillStyle = g
      c.fillRect(Math.min(x, end), 50, Math.abs(x - end), 368)
    }
    const cut = Math.round(edge * 2) / 2
    ramp(0, feather)
    ramp(394, 394 - feather)
    ramp(cut, Math.max(0, cut - feather))
    ramp(cut, Math.min(394, cut + feather))
    return
  }
}

// Rolling digits. Each run is one numeral, blurred by its own speed and masked like a drum.
const cell = document.createElement('canvas')
const wheel = cell.getContext('2d')
const stamps = new Map()
let stampScale = 0
function drum(c, scale, text, color, x, y, top, tall, sigma, alpha) {
  if (stampScale !== scale) {
    stampScale = scale
    stamps.clear()
    cell.width = Math.ceil(32 * scale)
    cell.height = Math.ceil(48 * scale)
  }
  const key = `${c.font}/${color}/${text}`
  let stamp = stamps.get(key)
  if (!stamp) {
    if (stamps.size > 400) stamps.clear()
    stamp = document.createElement('canvas')
    stamp.width = cell.width
    stamp.height = cell.height
    const g = stamp.getContext('2d')
    g.scale(scale, scale)
    g.fillStyle = color
    g.font = c.font
    g.fillText(text, 4, 24)
    stamps.set(key, stamp)
  }
  wheel.setTransform(scale, 0, 0, scale, 0, 0)
  wheel.globalCompositeOperation = 'source-over'
  wheel.clearRect(0, 0, 33, 49)
  wheel.globalCompositeOperation = 'lighter'
  const taps = sigma > .01 ? 8 : 0
  for (let k = -taps; k <= taps; k++) {
    const z = k * .375
    wheel.globalAlpha = taps ? .14980486 * Math.exp(-.5 * z * z) : 1
    wheel.drawImage(stamp, 0, y - top - 24 + z * sigma, stamp.width / scale, stamp.height / scale)
  }
  wheel.globalAlpha = 1
  wheel.globalCompositeOperation = 'destination-in'
  const mask = wheel.createLinearGradient(0, 0, 0, tall)
  for (let i = 0; i <= 32; i++) {
    const v = i / 32, u = Math.min(1, Math.max(0, (Math.min(v, 1 - v) - .02) / .29))
    mask.addColorStop(v, `rgba(0,0,0,${smooth(u) ** 1.65})`)
  }
  wheel.fillStyle = mask
  wheel.fillRect(0, 0, 33, 49)
  c.globalAlpha = alpha
  c.drawImage(cell, x - 4, top, cell.width / scale, cell.height / scale)
}

function labels(c, scale, frame, layer) {
  const lists = new Map()
  const clipOf = (data, p, indexed) => {
    const from = indexed ? frame.clips : data, at = indexed ? data.getUint32(p + 16, true) * CLIP : p + 16
    return [0, 4, 8, 12].map(i => from.getFloat32(at + i, true))
  }
  const enter = clip => {
    c.save()
    if (!clip.some(Boolean)) return
    c.beginPath()
    c.rect(...clip)
    c.clip()
    const [x, y, w, h] = clip
    // The same test the shader makes for a list that ends above the footer.
    if (w >= 260 && y + h >= height - 96 && y + h <= height - 16) lists.set(clip.join(), clip)
  }
  const { runs, icons } = frame
  for (let p = 0; p < runs.byteLength; p += RUN) {
    const align = runs.getUint8(p + 43)
    if ((align & ON_TOP) !== layer) continue
    const f = i => runs.getFloat32(p + i, true), b = i => runs.getUint8(p + i)
    const at = runs.getUint32(p + 32, true), text = decoder.decode(frame.chars.subarray(at, at + runs.getUint32(p + 36, true)))
    const [x, y, w, h] = [f(0), f(4), f(8), f(12)], size = runs.getUint16(p + 40, true) / 16
    const clip = clipOf(runs, p, align & CLIP_INDEX), [, top, , tall] = clip
    const ink = a => `rgba(${b(44)},${b(45)},${b(46)},${a * b(47) / 255})`
    const dx = f(48), dy = f(52), fade = f(60), side = align & 3
    enter(clip)
    c.font = font(size, b(42))
    c.textAlign = ['left', 'center', 'right'][side]
    const left = x + dx + w * side / 2
    let line = y + dy + h / 2 + size * .355
    if (!dy) line = Math.round(line * scale) / scale
    if ((align & 4) && tall > 0) {
      drum(c, scale, text, `rgb(${b(44)},${b(45)},${b(46)})`, left, line, top, tall, fade, b(47) / 255)
    } else {
      c.fillStyle = ink(1)
      if (fade > 0 && tall > 0) {
        const stop = Math.min(.5, fade / tall), g = c.createLinearGradient(0, top, 0, top + tall)
        for (const t of [0, stop, 1 - stop, 1]) g.addColorStop(t, ink(t > 0 && t < 1 ? 1 : 0))
        c.fillStyle = g
      }
      c.fillText(fit(text, w, size, b(42)), left, line)
    }
    c.restore()
  }
  for (let p = 0; p < icons.byteLength; p += ICON) {
    const kind = icons.getUint8(p + 42)
    if ((kind & ON_TOP) !== layer) continue
    const f = i => icons.getFloat32(p + i, true), b = i => icons.getUint8(p + i)
    const at = icons.getUint32(p + 32, true), name = decoder.decode(frame.chars.subarray(at, at + icons.getUint32(p + 36, true)))
    const [x, y, w, h] = [f(0), f(4), f(8), f(12)], size = icons.getUint16(p + 40, true) / 16, what = kind & 63
    if (what === 3) continue
    enter(clipOf(icons, p, kind & CLIP_INDEX))
    const alpha = b(47) / 255
    if (what === 1 || what === 4 || what === 5) {
      c.globalAlpha = alpha || 1
      appIcon(c, what === 5 ? `file.${name}` : name, x, y, w)
    } else {
      c.translate(x + w / 2, y + h / 2)
      if (what === 2) {
        c.globalAlpha = alpha || 1
        c.font = `${(size || h * .8)}px ${sans}`
        c.textAlign = 'center'
        c.fillStyle = '#fff'
        c.fillText(name, 0, (size || h * .8) * .36)
      } else if (what === 0) {
        symbol(c, name, size, `rgba(${b(44)},${b(45)},${b(46)},${alpha})`, (b(43) & 8) !== 0)
      } else {
        // A site's icon. The page never fetches one, so its badge shows what kind of link it is.
        symbol(c, name, w * .54, 'rgba(226,229,234,.92)')
      }
    }
    c.restore()
  }
  if (!layer && lists.size + frame.clips.byteLength) {
    c.save()
    c.globalCompositeOperation = 'destination-out'
    for (const clip of lists.values()) edges(c, clip)
    seam(c, frame)
    c.restore()
  }
}

/** Builds the launcher's layers inside `root` and returns its painter. */
export async function painter(root, adapter, lost) {
  const canvas = () => root.appendChild(document.createElement('canvas'))
  const under = canvas(), text = canvas(), frost = [0, 1].map(() => root.appendChild(document.createElement('div'))), over = canvas(), top = canvas()
  for (const el of root.children) el.setAttribute('aria-hidden', 'true')
  frost.forEach(el => { el.className = 'frost' })
  const all = [under, text, over, top], pens = [text, top].map(el => el.getContext('2d'))
  metrics = pens[0]
  const shapes = await gpu(under, over, adapter, lost)
  let scale = 0
  return {
    resize() {
      const next = Math.min(4, root.clientWidth / width * devicePixelRatio) || 2
      if (next === scale) return false
      scale = next
      for (const el of all) {
        el.width = Math.round(width * scale)
        el.height = Math.round(height * scale)
      }
      return true
    },
    draw(frame) {
      shapes(frame, scale)
      const data = new DataView(frame.quads.buffer, frame.quads.byteOffset, frame.quads.byteLength), wanted = []
      for (let p = 0; p < data.byteLength; p += QUAD) {
        const flags = data.getUint32(p + 36, true)
        if (flags & FROST) wanted.push([p, flags & (UP | DOWN)])
      }
      frost.forEach((el, i) => {
        const [p, edge] = wanted[i] ?? []
        el.hidden = p === undefined
        if (el.hidden) return
        const [x, y, w, h] = [0, 4, 8, 12].map(k => data.getFloat32(p + k, true))
        el.classList.toggle('edge', !!edge)
        el.classList.toggle('up', edge === UP)
        el.style.cssText = `left:${x / 7.5}%;top:${y / 4.6}%;width:${w / 7.5}%;height:${h / 4.6}%;opacity:${half(data, p + 54)};border-radius:${half(data, p + 40) * root.clientWidth / width}px`
      })
      pens.forEach((c, i) => {
        c.setTransform(scale, 0, 0, scale, 0, 0)
        c.clearRect(0, 0, width, height)
        labels(c, scale, frame, i ? ON_TOP : 0)
      })
    },
  }
}