// Small windows for the apps, files, links and secrets the launcher opens.
// They float over the page and belong to it.
import { dax } from './dax.js?v=4'
import { flick, motion, weight } from './motion.js?v=4'

const el = (tag, props = {}, ...children) => {
  const node = Object.assign(document.createElement(tag), props)
  node.append(...children)
  return node
}
const svg = markup => new DOMParser().parseFromString(`<svg xmlns="http://www.w3.org/2000/svg" ${markup}</svg>`, 'image/svg+xml').documentElement
const every = (ms, run) => { run(); const id = setInterval(run, ms); return () => clearInterval(id) }
const pad = n => String(n).padStart(2, '0')
const bladePath = 'M-12.5 -1.78 L-11.82 -2.46 H-3.78 L-3.11 -3.07 H-.52 L.1 -2.46 V1.78 L-.58 2.46 H-11.82 L-12.5 1.78ZM1.42 -1.99 H3.58 Q4.10 -.38 5.6 -.38 Q7.1 -.38 7.62 -1.99 H8 C10.35 -1.99 12.35 -1.05 14.1 0 C12.35 1.05 10.35 1.99 7.8 1.99 H1.42 Z'

const demoDocs = {
  'main.blood': {
    title: 'main.blood',
    text: `namespace switchblade\n\npub fn main() -> u8 {\n    provide { std.sys.Host } {\n        let opts = parse_cli(std.os.args())\n        // Stay quiet until someone presses a key.\n        run_launcher(opts)\n    }\n}`,
  },
  'matcher.blood': {
    title: 'matcher.blood',
    text: `/// Bitmask prefilter before scoring a single row.\n@budget(max_heap_allocs: 0)\npub fn matches_mask(hay: u64, needle: u64) -> bool {\n    (hay & needle) == needle\n}\n\n// Fast enough that the keycap is still coming back up.`,
  },
  'shell_mac.m': {
    title: 'shell_mac.m',
    text: `// Thin Cocoa + Metal shell. Blood owns the state.\nstatic void present_panel(NSPanel *panel) {\n    panel.hidesOnDeactivate = NO;\n    panel.level = NSFloatingWindowLevel;\n    [panel makeKeyAndOrderFront:nil];\n}`,
  },
  'README.md': {
    title: 'README.md',
    prose: true,
    text: `Switchblade\n\nA small, sharp launcher for macOS and Linux, written in Blood.\n\n• Opens apps, files, settings and commands\n• Clipboard history, Storage map, Weather, Schedule\n• Plugins compiled to WebAssembly\n\nYou’re reading this inside the launcher running on this page.`,
  },
  'roadmap.md': {
    title: 'roadmap.md',
    prose: true,
    text: `Roadmap\n\n[x] Write a launcher in Blood\n[x] Keep the binary under 10 MB\n[x] Put the real app on the landing page\n[x] Hide a few things for people who poke around\n[ ] Light mode (still in the Trash)\n[ ] Windows installer\n\nPsst: try running Confetti, Open Trash, or Start Screen Saver.`,
  },
  'run': {
    title: 'run',
    text: `#!/usr/bin/env sh\nset -eu\n# Nothing in here runs on your machine.\nprintf 'sharp.\\n'`,
  },
}

const initialTrash = () => [
  ['electron-helper.app', '412 MB'],
  ['old-launcher.app', '286 MB'],
  ['final-final-v2.sketch', '18 MB'],
  ['light-mode.css', '4 KB'],
  ['dock-bounce.plist', '1 KB'],
]

function expandSnippet(template) {
  const now = new Date()
  const plusWeek = new Date(now.getTime() + 7 * 86400000)
  const date = `${now.getFullYear()}-${pad(now.getMonth() + 1)}-${pad(now.getDate())}`
  const day = now.toLocaleDateString(undefined, { weekday: 'long' })
  const time = `${pad(now.getHours())}:${pad(now.getMinutes())}`
  const time12 = now.toLocaleTimeString(undefined, { hour: 'numeric', minute: '2-digit' })
  const nextDate = plusWeek.toLocaleDateString(undefined, { weekday: 'short', month: 'short', day: 'numeric' })
  const filled = template
    .replaceAll('{date format="EEE, MMM d" offset=+1w}', nextDate)
    .replaceAll('{time format="h:mm a"}', time12)
    .replaceAll('{date}', date)
    .replaceAll('{day}', day)
    .replaceAll('{time}', time)
    .replaceAll('{clipboard}', 'https://anoma.ly/switchblade/')
    .replaceAll('{selection}', '')
  const caret = filled.indexOf('{cursor}')
  return caret < 0 ? { text: filled, caret: filled.length } : { text: filled.replace('{cursor}', ''), caret }
}

function notes() {
  const text = el('textarea', { className: 'notes', spellcheck: false, value: 'Things to sharpen: pencils, chives, this sentence.\nThings to leave alone: the dock.' })
  text.setAttribute('aria-label', 'Note')
  const insert = template => {
    const { text: expanded, caret } = expandSnippet(template)
    const prefix = text.value.trim() ? text.value.replace(/\s+$/, '') + '\n\n' : ''
    text.value = prefix + expanded
    const at = prefix.length + caret
    text.setSelectionRange(at, at)
    text.scrollTop = text.scrollHeight
  }
  return { body: text, focus: text, insert }
}

function terminal({ close, launch, flood }) {
  const out = el('pre'), input = el('input', { type: 'text', autocomplete: 'off', spellcheck: false })
  input.setAttribute('aria-label', 'Command')
  input.setAttribute('autocapitalize', 'off')
  const form = el('form', {}, el('span', { textContent: '~ %' }), input), body = el('div', { className: 'term' }, out, form)
  const files = ['Desktop', 'Documents', 'Downloads', 'Library', 'Movies', 'Music', 'Pictures', 'Projects', 'Archive.zip']
  const fortunes = [
    'The fastest feature is the one you left out.',
    'Lowercase b. Always.',
    'Zero allocations is a love language.',
    'Check the Trash before asking for light mode.',
    'Try `define switchblade` in the launcher.',
  ]
  const started = new Date(), past = []
  let at = 0, stuck = false, luck = 0
  const run = line => {
    const trimmed = line.trim()
    if (stuck) {
      if (/^:(q|q!|wq|x)$/.test(trimmed)) { stuck = false; return 'You escaped.' }
      return `E492: Still in vim. Type :q to leave.`
    }
    const [name, ...rest] = trimmed.split(/\s+/), said = rest.join(' ')
    switch (name) {
      case '': return ''
      case 'help': return 'cat  clear  confetti  date  echo  exit  fortune  help  ls  neofetch  open  pwd  switchblade  whoami'
      case 'ls': return /^-[a-z]*a/.test(said) ? ['.  ..  .secret  .zshrc', ...files].join('  ') : files.join('  ')
      case 'pwd': return '/Users/you'
      case 'whoami': return 'you, presumably'
      case 'uname': return 'Switchblade 0.1.0 wasm32 WebGPU'
      case 'date': return new Date().toString().replace(/ \(.+\)$/, '')
      case 'echo': return said.replace(/^(['"])(.*)\1$/, '$2')
      case 'clear': out.replaceChildren(); return null
      case 'exit': close(); return null
      case 'cat': {
        if (!said) return 'Meow.'
        if (said === '.secret') return 'Try: confetti, Open Trash, Lock Screen, Start Screen Saver, or `define blood`.'
        if (said === '.zshrc') return 'alias fast="switchblade"\nexport LIGHT_MODE=0'
        const base = said.split('/').pop()
        if (Object.hasOwn(demoDocs, base)) return demoDocs[base].text
        return `cat: ${said}: it’s a demo, not a disk`
      }
      case 'open': {
        if (!said) return 'usage: open <app>  (Notes, Calculator, Clock, Calendar, Preview, Trash)'
        const target = said.toLowerCase() === 'trash' ? 'cmd:open_trash'
          : ['Notes', 'Calculator', 'Clock', 'Calendar', 'Preview', 'Activity Monitor', 'System Settings', 'Color Picker', 'Dax']
            .find(a => a.toLowerCase() === said.toLowerCase())
        if (target && launch(target)) return ''
        return `The application ${said} can’t be found here.`
      }
      case 'confetti':
      case 'blood': flood(); return 'Watch the top edge.'
      case 'fortune': return fortunes[luck++ % fortunes.length]
      case 'neofetch': return [
        '      /\\      you@switchblade',
        '     / /      ---------------',
        '    / /       App: Switchblade 0.1.0',
        '   /_/        Lang: Blood 0.0.28',
        '  [=]         Host: WebAssembly + WebGPU',
        '              Theme: Dark (non-negotiable)',
      ].join('\n')
      case 'vim':
      case 'vi':
      case 'nvim': stuck = true; return '~\n~\n-- NORMAL --  (type :q to quit)'
      case 'nano': return 'Bold choice. Try Notes instead.'
      case 'sudo': return 'You already have all the power this page can give.'
      case 'rm': return 'rm: nothing here is yours to delete'
      case 'cd': return said ? `cd: ${said}: you’re fine where you are` : ''
      case 'switchblade': return /^(--version|-v)$/.test(said) ? 'switchblade 0.1.0 (web)' : 'It’s the window behind this one. Try switchblade --version.'
      default: return `zsh: command not found: ${name}`
    }
  }
  const print = text => out.append(`${text}\n`)
  print(`Last login: ${started.toDateString()} ${pad(started.getHours())}:${pad(started.getMinutes())}. Type help.`)
  form.addEventListener('submit', e => {
    e.preventDefault()
    const line = input.value
    if (line.trim()) past.push(line)
    at = past.length
    out.append(el('span', { textContent: stuck ? '' : '~ % ' }), `${line}\n`)
    const said = run(line)
    if (said) print(said)
    input.value = ''
    body.scrollTop = body.scrollHeight
  })
  input.addEventListener('keydown', e => {
    const step = { ArrowUp: -1, ArrowDown: 1 }[e.key]
    if (!step) return
    e.preventDefault()
    at = Math.min(past.length, Math.max(0, at + step))
    input.value = past[at] ?? ''
  })
  body.addEventListener('click', () => { if (!getSelection().toString()) input.focus({ preventScroll: true }) })
  return { body, focus: input }
}

function calculator() {
  const out = el('output', { textContent: '0' }), keys = el('div'), body = el('div', { className: 'calc', tabIndex: -1 }, out, keys)
  let shown = '0', held = null, sign = null, fresh = true
  const math = { '+': (a, b) => a + b, '−': (a, b) => a - b, '×': (a, b) => a * b, '÷': (a, b) => a / b }
  const write = value => {
    shown = String(value)
    const n = Number(shown)
    out.textContent = !Number.isFinite(n) ? 'Not a number' : shown.length > 10 ? String(+n.toPrecision(8)) : shown.replace('-', '−')
    out.style.fontSize = out.textContent.length > 8 ? '26px' : ''
  }
  const settle = () => { if (sign && held !== null) write(+math[sign](held, Number(shown)).toPrecision(12)) }
  const press = key => {
    if (/[\d.]/.test(key)) {
      if (fresh) { shown = key === '.' ? '0' : ''; fresh = false }
      if (key === '.' && shown.includes('.')) return
      if (shown.replace(/\D/g, '').length < 12) write(shown === '0' && key !== '.' ? key : shown + key)
    } else if (math[key]) {
      if (!fresh) settle()
      held = Number(shown); sign = key; fresh = true
    } else if (key === '=') { settle(); held = sign = null; fresh = true }
    else if (key === 'C') { held = sign = null; fresh = true; write(0) }
    else if (key === '±') write(-Number(shown))
    else if (key === '%') { write(Number(shown) / 100); fresh = true }
    for (const b of keys.children) b.classList.toggle('on', fresh && b.textContent === sign)
  }
  const names = { C: 'Clear', '±': 'Change sign', '÷': 'Divide', '×': 'Multiply', '−': 'Subtract', '+': 'Add', '=': 'Equals' }
  for (const key of ['C', '±', '%', '÷', '7', '8', '9', '×', '4', '5', '6', '−', '1', '2', '3', '+', '0', '.', '=']) {
    const button = el('button', { type: 'button', textContent: key, className: /[÷×−+=]/.test(key) ? 'op' : key === '0' ? 'wide' : '' })
    if (names[key]) button.setAttribute('aria-label', names[key])
    button.addEventListener('click', () => press(key))
    keys.append(button)
  }
  body.addEventListener('keydown', e => {
    if (e.metaKey || e.ctrlKey || e.altKey) return
    const key = { '/': '÷', '*': '×', '-': '−', Enter: '=', Backspace: 'C', c: 'C' }[e.key] ?? e.key
    if (key === '=' && e.key === 'Enter' && e.target !== body) return
    if (!/^[\d.%=C÷×−+]$/.test(key)) return
    e.preventDefault()
    press(key)
  })
  return { body, focus: body }
}

function clock() {
  const ticks = [...Array(12)].map((_, i) => `<path d="M0 -44V${i % 3 ? -40 : -37}" stroke="${i % 3 ? '#77777C' : '#D6D7DA'}" transform="rotate(${i * 30})"/>`).join('')
  const face = svg(`viewBox="-50 -50 100 100" stroke-linecap="round" stroke-width="2" aria-hidden="true"><circle r="49" fill="rgba(0,0,0,.28)"/>${ticks}<path d="M0 4V-23" stroke="#F1F2F4" stroke-width="3.4"/><path d="M0 4V-34" stroke="#F1F2F4" stroke-width="2.4"/><path d="M0 9V-38" stroke="#FC9382" stroke-width="1.2"/><circle r="2.2" fill="#FC9382"/>`)
  const time = el('p'), zone = el('small', { textContent: Intl.DateTimeFormat().resolvedOptions().timeZone.split('/').pop().replaceAll('_', ' ') })
  const hands = [...face.querySelectorAll('path')].slice(-3)
  const start = () => every(1000, () => {
    const now = new Date(), s = now.getSeconds(), m = now.getMinutes() + s / 60, h = now.getHours() % 12 + m / 60
    ;[h * 30, m * 6, s * 6].forEach((turn, i) => hands[i].setAttribute('transform', `rotate(${turn})`))
    time.textContent = now.toLocaleTimeString()
  })
  return { body: el('div', { className: 'dial' }, face, el('div', {}, time, zone)), start }
}

function monitor({ stats }) {
  const canvas = el('canvas'), c = canvas.getContext('2d'), list = el('dl')
  const rows = ['Launcher', 'Memory', 'One turn', 'Frames drawn'].map(name => {
    const value = el('dd')
    list.append(el('dt', { textContent: name }), value)
    return value
  })
  canvas.setAttribute('role', 'img')
  canvas.setAttribute('aria-label', 'Launcher CPU over the last minute')
  const history = Array(60).fill(0)
  let last = null
  const start = () => {
    last = null
    return every(1000, () => {
      const now = performance.now(), s = stats()
      const load = last ? Math.min(100, Math.max(0, (s.busy - last.busy) / (now - last.now) * 100)) : 0
      last = { busy: s.busy, now }
      history.push(load)
      history.shift()
      rows[0].textContent = `${load.toFixed(1)}% CPU`
      rows[1].textContent = `${(s.bytes / 1048576).toFixed(1)} MB`
      rows[2].textContent = `${s.ms.toFixed(2)} ms`
      rows[3].textContent = s.frames.toLocaleString()
      const k = devicePixelRatio || 1, w = 280, h = 74
      canvas.width = w * k
      canvas.height = h * k
      c.scale(k, k)
      const top = Math.max(10, ...history) * 1.15
      c.beginPath()
      history.forEach((v, i) => c.lineTo(i * w / 59, h - 4 - v / top * (h - 12)))
      c.strokeStyle = '#5BE08A'
      c.lineWidth = 1.6
      c.lineJoin = 'round'
      c.stroke()
      c.lineTo(w, h)
      c.lineTo(0, h)
      c.fillStyle = 'rgba(91,224,138,.14)'
      c.fill()
    })
  }
  return { body: el('div', { className: 'load' }, canvas, list), start }
}

function calendar() {
  const today = new Date(), title = el('strong'), days = el('ol')
  let at = new Date(today.getFullYear(), today.getMonth(), 1)
  const draw = () => {
    title.textContent = at.toLocaleDateString(undefined, { month: 'long', year: 'numeric' })
    const blank = at.getDay(), count = new Date(at.getFullYear(), at.getMonth() + 1, 0).getDate()
    days.replaceChildren(
      ...'SMTWTFS'.split('').map(d => el('li', { className: 'day', textContent: d })),
      ...Array.from({ length: blank }, () => el('li')),
      ...Array.from({ length: count }, (_, i) => {
        const now = i + 1 === today.getDate() && at.getMonth() === today.getMonth() && at.getFullYear() === today.getFullYear()
        const day = el('li', { textContent: i + 1, className: now ? 'now' : '' })
        if (now) day.setAttribute('aria-current', 'date')
        return day
      }),
    )
  }
  const go = (by, text, label) => {
    const button = el('button', { type: 'button', textContent: text })
    button.setAttribute('aria-label', label)
    button.addEventListener('click', () => { at = new Date(at.getFullYear(), at.getMonth() + by, 1); draw() })
    return button
  }
  draw()
  return { body: el('div', { className: 'month' }, el('nav', { ariaLabel: 'Month' }, title, go(-1, '←', 'Previous month'), go(1, '→', 'Next month')), days) }
}

function preferences({ settings }) {
  const row = (name, about, { get, set }) => {
    const box = el('input', { type: 'checkbox', checked: get() })
    box.setAttribute('role', 'switch')
    box.addEventListener('change', () => set(box.checked))
    return el('label', {}, el('span', { textContent: name }, el('small', { textContent: about })), box)
  }
  return {
    body: el('div', { className: 'prefs' },
      row('Ink in the water', 'The red behind the top of this page', settings.ink),
      row('Reduce motion', 'Springs in the launcher and these windows', settings.motion)),
  }
}

function preview() {
  const image = el('img', { src: './icon-512.png', width: 512, height: 512, alt: 'The Switchblade app icon', draggable: false })
  let zoom = 1
  const button = (text, by) => {
    const b = el('button', { type: 'button', textContent: text })
    b.addEventListener('click', () => { zoom = by ? Math.min(4, Math.max(.5, zoom * by)) : 1; image.style.transform = `scale(${zoom})` })
    return b
  }
  return { title: 'icon.png', body: el('div', { className: 'peek' }, el('figure', {}, image), el('div', { className: 'bar2' }, button('Smaller', 1 / 1.4), button('Actual size', 0), button('Larger', 1.4))) }
}

function call({ close, about }) {
  const time = el('small'), mute = el('button', { type: 'button', textContent: 'Mute' }), leave = el('button', { type: 'button', textContent: 'Leave', className: 'leave' })
  const you = el('div', {}, el('i', { textContent: 'You' })), other = el('div', {}, el('i', { textContent: 'A' }))
  const line = el('p', { textContent: 'You’re early. So is Ada.' })
  you.firstChild.style.fontSize = '15px'
  mute.setAttribute('aria-pressed', 'false')
  mute.addEventListener('click', () => {
    const on = mute.getAttribute('aria-pressed') !== 'true'
    mute.setAttribute('aria-pressed', on)
    mute.textContent = on ? 'Unmute' : 'Mute'
    line.textContent = on ? 'Ada can’t hear you. Ada could never hear you.' : 'You’re early. So is Ada.'
  })
  leave.addEventListener('click', close)
  let seconds = 0
  const start = () => every(1000, () => {
    time.textContent = `${Math.floor(seconds / 60)}:${pad(seconds % 60)}`
    other.classList.toggle('talk', seconds % 7 > 3)
    seconds++
  })
  return { title: about, body: el('div', { className: 'call' }, el('div', { className: 'faces' }, other, you), line, time, el('div', { className: 'bar2' }, mute, leave)), start, focus: mute }
}

const sites = {
  g: ['Google', 'https://www.google.com/search?q='],
  gh: ['GitHub', 'https://github.com/search?q='],
  yt: ['YouTube', 'https://www.youtube.com/results?search_query='],
  map: ['Maps', 'https://maps.apple.com/?q='],
  wiki: ['Wikipedia', 'https://en.wikipedia.org/w/index.php?search='],
  mdn: ['MDN', 'https://developer.mozilla.org/en-US/search?q='],
  npm: ['npm', 'https://www.npmjs.com/search?q='],
  rs: ['docs.rs', 'https://docs.rs/releases/search?query='],
  so: ['Stack Overflow', 'https://stackoverflow.com/search?q='],
  x: ['X', 'https://x.com/search?q='],
  docs: ['Blood Docs', 'https://docs.example.com/search?q='],
  board: ['Team Board', 'https://board.example.com/sprint'],
}

function browser({ about }) {
  const [key, rawUrl] = about.split('\t')
  const slug = key.replace(/^ql:/, '')
  const [name, fallback] = sites[slug] ?? ['Browser', 'https://anoma.ly/switchblade/']
  let parsed = null
  try { parsed = new URL(rawUrl || fallback) } catch {}
  const safe = parsed && parsed.protocol === 'https:' && !parsed.hostname.endsWith('.example.com')
  const q = parsed ? (parsed.searchParams.get('q') || parsed.searchParams.get('search_query') || parsed.searchParams.get('search') || parsed.searchParams.get('query') || '') : ''
  const shown = parsed ? parsed.host.replace(/^www\./, '') + parsed.pathname + (q ? `?q=${q}` : '') : name
  const addr = el('div', { className: 'addr' }, el('span', { textContent: shown }))
  if (safe) {
    const link = el('a', { href: parsed.href, target: '_blank', rel: 'noopener noreferrer', textContent: 'Open ↗' })
    addr.append(link)
  }
  const hit = (meta, title, copy) => el('div', { className: 'hit' }, el('small', { textContent: meta }), el('strong', { textContent: title }), el('p', { textContent: copy }))
  let content
  if (slug === 'board') {
    const cols = [
      ['To do', ['Windows installer', 'Sharpen more pencils']],
      ['Doing', ['More plugin examples', 'Hide one more secret']],
      ['Done', ['Ship 0.1.0', 'Interactive page']],
    ]
    const board = el('div', { className: 'board' })
    const render = () => {
      board.replaceChildren(...cols.map(([label, cards], ci) => el('div', { className: 'col' },
        el('h4', { textContent: label }),
        ...cards.map((card, i) => {
          const b = el('button', { type: 'button', textContent: card, title: 'Move to next column' })
          b.addEventListener('click', () => { cards.splice(i, 1); cols[(ci + 1) % 3][1].push(card); render() })
          return b
        }))))
    }
    render()
    content = board
  } else if (slug === 'docs') {
    content = el('div', { className: 'hits' },
      hit('blood · guide', q ? `Results for “${q}”` : 'Blood Language Guide', 'Explicit effects, zero-RC buffers, and a store-backed compiler that emits native binaries and WebAssembly.'),
      hit('std.sys', 'Layers and services', 'Compose services with `layer` and supply them with `provide { ... }`. The demo swaps the OS for this page.'))
  } else if (slug === 'gh') {
    content = el('div', { className: 'hits' },
      hit('anomalyco/switchblade · Blood', q ? `Matches for “${q}”` : 'Switchblade', 'A small, sharp launcher for macOS and Linux. MIT licensed.'),
      hit('anomalyco/blood · Blood', 'The Blood compiler', 'The language behind the launcher currently running in your browser tab.'))
  } else if (slug === 'wiki') {
    content = el('div', { className: 'hits' },
      hit('From Wikipedia, the free encyclopedia', q || 'Switchblade', q ? `In the real app this jumps straight to Wikipedia for “${q}”. Use Open ↗ to read the actual article.` : 'A knife with a sliding or pivoting blade contained in the handle, opened by a spring-loaded button.'))
  } else {
    const label = q || 'switchblade'
    content = el('div', { className: 'hits' },
      hit(`anoma.ly/switchblade · ${name}`, q ? `${label} — ${name}` : `Search ${name}`, q ? `Quicklink ready for “${label}”. On the desktop it opens in your default browser; here you can click Open ↗.` : 'Type a keyword like “g” or “gh” followed by a query to jump straight here.'),
      hit('0.0004 s · zero trackers', 'Did you mean: stay on this page?', 'No request left your browser to draw this window.'))
  }
  return { title: name, key: about, body: el('div', { className: 'web' }, addr, content) }
}

function viewer({ about }) {
  const doc = demoDocs[about]
  return { title: doc.title, key: about, body: el('pre', { className: `doc${doc.prose ? ' prose' : ''}`, textContent: doc.text }) }
}

function trash({ bin }) {
  const list = el('ul'), empty = el('button', { type: 'button', textContent: 'Empty Trash', className: 'leave' })
  const render = () => {
    empty.disabled = bin.items.length === 0
    if (!bin.items.length) list.replaceChildren(el('li', { className: 'empty', textContent: 'Trash is empty.' }))
    else list.replaceChildren(...bin.items.map(([name, size]) => el('li', {}, el('span', { textContent: name }), el('small', { textContent: size }))))
  }
  empty.addEventListener('click', () => { bin.empty(); render() })
  bin.onChange = render
  render()
  return { title: 'Trash', body: el('div', { className: 'bin' }, list, el('div', { className: 'bar2' }, empty)) }
}

function picker({ copy }) {
  const colors = [
    ['Blood', '#C7313A'], ['Ember', '#FC9382'], ['Ink', '#F1F2F4'],
    ['Sky', '#7BB3FF'], ['Mint', '#5BE08A'], ['Panel', '#0F0F0F'],
  ]
  const note = el('small', { textContent: 'Click a swatch to copy its hex.' })
  const grid = el('div', { className: 'grid' }, ...colors.map(([name, hex]) => {
    const chip = el('i')
    chip.style.background = hex
    const b = el('button', { type: 'button', title: name }, chip, el('span', { textContent: hex }))
    b.setAttribute('aria-label', `${name} ${hex}`)
    b.addEventListener('click', async () => { const ok = await copy?.(hex); note.textContent = ok ? `Copied ${hex}` : 'Clipboard access denied' })
    return b
  }))
  return { title: 'Color Picker', body: el('div', { className: 'swatches' }, grid, note) }
}

function transcript() {
  return {
    title: 'Latest Transcript',
    body: el('div', { className: 'lines' },
      el('p', {}, el('b', { textContent: 'Ada' }), 'Wait, is the launcher on the website actually the real app?'),
      el('p', { className: 'you' }, el('b', { textContent: 'You' }), 'Yeah, compiled to WebAssembly with the desktop shaders.'),
      el('p', {}, el('b', { textContent: 'Ada' }), 'And if someone clicks Latest Transcript?'),
      el('p', { className: 'you' }, el('b', { textContent: 'You' }), 'Don’t worry about it.')),
  }
}

const apps = {
  Notes: notes, Terminal: terminal, Calculator: calculator, Clock: clock,
  'Activity Monitor': monitor, Calendar: calendar, 'System Settings': preferences,
  Preview: preview, Call: call, Browser: browser, File: viewer, Trash: trash,
  'Color Picker': picker, Transcript: transcript, Dax: page => dax({ ...page, el, svg }),
}

/** The windows and page-level effects triggered by the launcher. */
export function desk({ from, focus, quiet, touch, settings, stats, copy, mac }) {
  const open = new Map()
  let layer = null, top = 0, count = 0, lastFront = null, veil = null
  const bin = {
    items: initialTrash(),
    onChange: null,
    empty() {
      if (!this.items.length) return 'Trash is already empty'
      this.items = []
      this.onChange?.()
      return 'Trash emptied · 716 MB freed'
    },
  }
  const moves = motion({
    quiet,
    room({ node: { offsetWidth: width, offsetHeight: height } }) {
      const wide = document.documentElement.clientWidth, tall = innerHeight
      return { width, height, left: 8, top: 8, right: Math.max(8, wide - width - 8), bottom: Math.max(8, tall - Math.min(height, tall - 16) - 8) }
    },
    draw({ node }, { x, y, turn, sx, sy, fade }) {
      const level = Math.abs(turn) < .001 && Math.abs(sx - 1) + Math.abs(sy - 1) < .0001
      node.style.transform = `translate(${x.toFixed(2)}px,${y.toFixed(2)}px)${level ? '' : ` rotate(${turn.toFixed(3)}deg) scale(${sx.toFixed(4)},${sy.toFixed(4)})`}`
      node.style.opacity = fade < 1 ? fade.toFixed(3) : ''
    },
    gone(w) {
      if (w.keep) { w.node.hidden = true; return }
      w.end?.()
      w.node.remove()
    },
  })
  /** The way from a window's own place to the launcher, for coming and going. */
  const toward = (w, by) => {
    const box = from.getBoundingClientRect(), { offsetWidth: width, offsetHeight: height } = w.node
    return { x: (box.left + box.width / 2 - w.x - width / 2) * by, y: (box.top + box.height / 2 - w.y - height / 2) * by }
  }
  const raise = w => {
    lastFront = w
    if (w.node.classList.contains('front')) return
    for (const other of open.values()) other.node.classList.toggle('front', other === w)
    w.node.style.zIndex = ++top
  }
  const run = w => { if (!w.stop && w.start && !document.hidden) w.stop = w.start() }
  const rest = w => { w.stop?.(); w.stop = null }
  const shown = w => !w.node.hidden && !w.leaving
  const enter = w => (touch() ? w.node : w.focus ?? w.node).focus({ preventScroll: true })

  function vanish(w, keep) {
    rest(w)
    const inside = w.node.contains(document.activeElement)
    if (!keep) open.delete(w.name)
    w.leaving = true
    w.keep = keep
    w.node.inert = true
    w.node.classList.remove('front', 'held')
    // Minimizing tucks a window into the launcher. Closing drops it.
    moves.hide(w, keep
      ? { ...toward(w, 1), scale: .1, turn: 0, fade: [.5, .95] }
      : { x: 0, y: 34, scale: .8, turn: w.x + w.node.offsetWidth / 2 < innerWidth / 2 ? -2.5 : 2.5, fade: [.1, .85] }, keep)
    if (!inside) return
    const other = [...open.values()].filter(o => o !== w && shown(o)).sort((a, b) => b.node.style.zIndex - a.node.style.zIndex)[0]
    if (other) { raise(other); enter(other) } else focus()
  }

  function appear(w) {
    const minimized = w.node.hidden
    w.leaving = false
    w.node.hidden = false
    w.node.inert = false
    if (minimized) moves.put(w, w.x, w.y)
    const way = toward(w, minimized ? 1 : .45)
    moves.show(w, minimized ? { ...way, scale: .1, turn: 0, fade: [.5, .95] }
      : { ...way, scale: .5, turn: Math.max(-5, Math.min(5, way.x * .04)), fade: [.55, 1] })
    raise(w)
    run(w)
    enter(w)
  }

  function drag(w, handle) {
    handle.addEventListener('pointerdown', e => {
      if (e.button || w.held || w.leaving || e.target.closest('button')) return
      handle.setPointerCapture(e.pointerId)
      w.node.classList.add('held')
      moves.grab(w, e.clientX - w.x - w.node.offsetWidth / 2, e.clientY - w.y - w.node.offsetHeight / 2)
      const grab = [e.clientX - w.x, e.clientY - w.y], trail = []
      const move = m => {
        if (m.pointerId !== e.pointerId || !w.held) return
        const seen = m.getCoalescedEvents?.() ?? []
        for (const s of seen.length ? seen : [m]) trail.push([s.timeStamp, s.clientX, s.clientY])
        if (trail.length > 240) trail.splice(0, 120)
        moves.drag(w, m.clientX - grab[0], m.clientY - grab[1])
      }
      const drop = m => {
        if (m.pointerId !== e.pointerId) return
        for (const [name, run] of listening) handle.removeEventListener(name, run)
        w.node.classList.remove('held')
        // Closing a window takes it out of the hand that was holding it.
        if (w.held) moves.toss(w, m.type === 'pointerup' && !quiet() ? flick(trail, m.timeStamp) : [0, 0])
      }
      const listening = [['pointermove', move], ['pointerup', drop], ['pointercancel', drop]]
      for (const [name, run] of listening) handle.addEventListener(name, run)
    })
  }

  // Confetti in Switchblade floods the screen with crimson from the top, then drains away.
  function flood() {
    document.querySelector('.flood')?.remove()
    const canvas = el('canvas', { className: 'flood' }), c = canvas.getContext('2d')
    const k = Math.min(devicePixelRatio || 1, 2), w = innerWidth, h = innerHeight
    canvas.width = w * k; canvas.height = h * k; c.scale(k, k)
    document.body.append(canvas)
    const cols = Math.max(18, Math.round(w / 46))
    const drips = Array.from({ length: cols + 1 }, (_, i) => ({
      x: i * w / cols,
      speed: .72 + ((i * 37) % 11) / 16,
      delay: ((i * 19) % 7) * .045,
      r: 14 + ((i * 23) % 14),
    }))
    const draw = (lead, tail) => {
      c.clearRect(0, 0, w, h)
      const grad = c.createLinearGradient(0, 0, 0, h)
      grad.addColorStop(0, '#5E0812')
      grad.addColorStop(.55, '#A91524')
      grad.addColorStop(1, '#D92638')
      c.fillStyle = grad
      c.beginPath()
      c.moveTo(0, tail)
      for (let i = 0; i < drips.length; i++) {
        const d = drips[i], y = Math.max(tail, lead(d))
        if (i === 0) c.lineTo(d.x, y)
        else {
          const prev = drips[i - 1], py = Math.max(tail, lead(prev)), mx = (prev.x + d.x) / 2
          c.bezierCurveTo(mx, py, mx, y, d.x, y)
        }
      }
      c.lineTo(w, tail)
      c.closePath()
      c.fill()
      // Subtle glossy highlight along the falling rim.
      c.strokeStyle = 'rgba(255,175,180,.35)'
      c.lineWidth = 2
      c.stroke()
    }
    if (quiet()) {
      draw(d => 18 + d.r * 2.2, 0)
      setTimeout(() => canvas.remove(), 1400)
      return
    }
    const start = performance.now(), dur = 2600
    const frame = now => {
      const t = (now - start) / dur
      if (t >= 1) return canvas.remove()
      const ease = x => x < 0 ? 0 : x > 1 ? 1 : 1 - (1 - x) ** 3
      const tail = t < .42 ? 0 : ((t - .42) / .58) ** 2 * (h + 120)
      draw(d => ease((t - d.delay) / .52 * d.speed) * (h + 120), tail)
      requestAnimationFrame(frame)
    }
    requestAnimationFrame(frame)
  }

  function showVeil(kind) {
    veil?.remove()
    const box = el('div', { className: `veil ${kind}`, tabIndex: -1 })
    box.setAttribute('role', 'dialog')
    box.setAttribute('aria-modal', 'true')
    let stop = null
    const dismiss = () => { stop?.(); box.remove(); if (veil === box) veil = null; focus() }
    if (kind === 'saver') {
      box.setAttribute('aria-label', 'Screen saver')
      const mark = svg(`viewBox="0 0 24 24" fill="currentColor" class="dvd" aria-hidden="true"><path fill-rule="evenodd" transform="translate(12.16 11.84) rotate(-45)" d="${bladePath}"/>`)
      const hint = el('p', { className: 'hint', textContent: 'Click or press any key to wake' })
      box.append(mark, hint)
      let x = innerWidth / 2 - 36, y = innerHeight / 2 - 36, vx = 1.9, vy = 1.45, raf = 0, hits = 0
      const tones = ['#E03542', '#FC9382', '#F1F2F4', '#C7313A']
      const step = () => {
        if (!quiet()) {
          x += vx; y += vy
          let bx = false, by = false
          if (x <= 8 || x >= innerWidth - 80) { vx = -vx; x = Math.max(8, Math.min(innerWidth - 80, x)); bx = true }
          if (y <= 8 || y >= innerHeight - 80) { vy = -vy; y = Math.max(8, Math.min(innerHeight - 80, y)); by = true }
          if (bx || by) mark.style.color = tones[++hits % tones.length]
          if (bx && by) hint.textContent = 'Corner hit. Click or press any key to wake.'
        }
        mark.style.transform = `translate(${x}px,${y}px)`
        if (!quiet()) raf = requestAnimationFrame(step)
      }
      step()
      stop = () => cancelAnimationFrame(raf)
      box.addEventListener('pointerdown', dismiss)
      box.addEventListener('keydown', e => { e.preventDefault(); dismiss() })
    } else if (kind === 'lock') {
      box.setAttribute('aria-label', 'Lock screen')
      const clockEl = el('time'), dateEl = el('div', { className: 'date' })
      const input = el('input', { type: 'password', placeholder: 'Enter anything', autocomplete: 'off' })
      input.setAttribute('aria-label', 'Password')
      const form = el('form', {}, input)
      form.addEventListener('submit', e => { e.preventDefault(); dismiss() })
      box.addEventListener('keydown', e => { if (e.key === 'Escape') dismiss() })
      box.append(el('div', { className: 'lockbox' }, clockEl, dateEl, el('div', { className: 'who', textContent: 'You' }), form, el('small', { textContent: 'Press Return to unlock' })))
      stop = every(1000, () => {
        const now = new Date()
        clockEl.textContent = now.toLocaleTimeString(undefined, { hour: 'numeric', minute: '2-digit' }).replace(/\s?[AP]M$/i, '')
        dateEl.textContent = now.toLocaleDateString(undefined, { weekday: 'long', month: 'long', day: 'numeric' })
      })
      requestAnimationFrame(() => input.focus({ preventScroll: true }))
    } else {
      box.setAttribute('aria-label', 'Sleeping')
      box.append(el('p', { textContent: 'Sleeping. Click or press any key to wake.' }))
      let armed = false
      const timer = setTimeout(() => { armed = true }, 350)
      stop = () => clearTimeout(timer)
      box.addEventListener('pointerdown', dismiss)
      box.addEventListener('pointermove', () => { if (armed) dismiss() })
      box.addEventListener('keydown', e => { e.preventDefault(); dismiss() })
    }
    veil = box
    document.body.append(box)
    if (kind !== 'lock') box.focus({ preventScroll: true })
  }

  function make(name, about) {
    if (!layer) {
      layer = document.body.appendChild(el('div', { className: 'desk' }))
      addEventListener('resize', () => { for (const w of open.values()) if (shown(w)) moves.settle(w) })
      document.addEventListener('visibilitychange', () => { for (const w of open.values()) if (document.hidden) rest(w); else if (shown(w)) run(w) })
      document.addEventListener('pointerdown', e => { if (!e.target.closest('.win')) for (const w of open.values()) w.node.classList.remove('front') }, true)
    }
    const w = { name, ...weight(), stop: null, leaving: false }
    const close = () => vanish(w, false)
    Object.assign(w, apps[name]({ close, about, settings, stats, bin, copy, flood, launch: openTarget, quiet, drift: w.drift, jolt: () => moves.shake(w) }))
    const light = (kind, label, mark, action) => {
      const b = el('button', { type: 'button', className: kind }, svg(`viewBox="0 0 12 12" aria-hidden="true"><path d="${mark}"/>`))
      b.setAttribute('aria-label', label)
      b.addEventListener('click', action)
      return b
    }
    const title = w.title ?? name
    const header = el('header', {}, el('div', { className: 'lights' },
      light('shut', 'Close', 'M4 4L8 8M8 4L4 8', close), light('mini', 'Minimize', 'M3.4 6H8.6', () => vanish(w, true))), el('b', { textContent: title }))
    w.node = el('div', { className: 'win', tabIndex: -1 }, header, el('div', { className: 'body' }, w.body))
    w.node.setAttribute('role', 'dialog')
    w.node.setAttribute('aria-label', title)
    w.node.addEventListener('pointerdown', () => raise(w), true)
    w.node.addEventListener('focusin', () => raise(w))
    w.node.addEventListener('keydown', e => { if (e.key === 'Escape') { e.stopPropagation(); close() } })
    drag(w, header)
    layer.append(w.node)
    open.set(name, w)
    const box = from.getBoundingClientRect(), step = count++ % 6 * 30
    moves.put(w, box.left + Math.max(0, box.width * .42) + step, Math.max(box.top, 0) + 64 + step)
    return w
  }

  function openApp(name, about) {
    if (!Object.hasOwn(apps, name)) return false
    const w = open.get(name)
    if (w && ((name === 'Call' && w.title !== about) || ((name === 'Browser' || name === 'File') && w.key !== about))) {
      rest(w); moves.drop(w); w.node.remove(); open.delete(name)
    }
    const now = open.get(name)
    if (now && shown(now)) { raise(now); enter(now) } else appear(now ?? make(name, about))
    return true
  }

  function openTarget(target, about) {
    if (Object.hasOwn(apps, target)) return openApp(target, about)
    if (target.startsWith('ql:')) return openApp('Browser', target)
    if (target.startsWith('file:')) {
      const base = target.split('/').pop()
      return Object.hasOwn(demoDocs, base) ? openApp('File', base) : false
    }
    switch (target) {
      case 'cmd:confetti': flood(); return true
      case 'cmd:screen_saver': showVeil('saver'); return true
      case 'cmd:lock_screen':
      case 'cmd:log_out': showVeil('lock'); return true
      case 'cmd:sleep':
      case 'cmd:sleep_displays': showVeil('sleep'); return true
      case 'cmd:open_trash': return openApp('Trash')
      case 'cmd:empty_trash': return bin.empty()
      case 'cmd:dark_mode': return 'Light mode is out for sharpening'
      case 'cmd:restart': return `Restarting a web page is just ${mac ? '⌘R' : 'Ctrl+R'}`
      case 'cmd:shut_down': return 'Close the tab whenever you’re ready'
      case 'cmd:show_desktop': {
        const visible = [...open.values()].filter(shown)
        if (visible.length) { visible.forEach(w => vanish(w, true)); return true }
        const hidden = [...open.values()].filter(w => w.node.hidden)
        if (hidden.length) { hidden.forEach(appear); return true }
        return 'No open windows to hide'
      }
      default: return false
    }
  }

  return {
    open: openTarget,
    hasFile: name => Object.hasOwn(demoDocs, name),
    paste(template) {
      openApp('Notes')
      open.get('Notes')?.insert?.(template)
    },
    arrange(label) {
      const visible = [...open.values()].filter(shown)
      const w = (lastFront && shown(lastFront) && lastFront) || visible.sort((a, b) => b.node.style.zIndex - a.node.style.zIndex)[0]
      if (!w) return false
      const wide = document.documentElement.clientWidth, tall = innerHeight
      const ww = w.node.offsetWidth, wh = w.node.offsetHeight, padX = 24, padY = 24
      if (label === 'Left Half' || label === 'First Third' || label === 'Move Left') moves.send(w, padX, (tall - wh) / 2)
      else if (label === 'Right Half' || label === 'Last Third' || label === 'Move Right') moves.send(w, wide - ww - padX, (tall - wh) / 2)
      else if (label === 'Top Half' || label === 'Move Up') moves.send(w, (wide - ww) / 2, padY)
      else if (label === 'Bottom Half' || label === 'Move Down') moves.send(w, (wide - ww) / 2, tall - wh - padY)
      else if (label === 'Top Left Quarter') moves.send(w, padX, padY)
      else if (label === 'Top Right Quarter') moves.send(w, wide - ww - padX, padY)
      else if (label === 'Bottom Left Quarter') moves.send(w, padX, tall - wh - padY)
      else if (label === 'Bottom Right Quarter') moves.send(w, wide - ww - padX, tall - wh - padY)
      else if (label === 'Center' || label === 'Center Third' || label === 'Maximize' || label === 'Almost Maximize' || label === 'Restore') moves.send(w, (wide - ww) / 2, (tall - wh) / 2)
      else return false
      return true
    },
    hide(name) { const w = open.get(name); if (w && shown(w)) vanish(w, true) },
    close(name) { const w = open.get(name); if (w) vanish(w, false) },
    restart(name) {
      const w = open.get(name)
      if (w) vanish(w, false)
      setTimeout(() => appear(open.get(name) ?? make(name)), quiet() ? 0 : 320)
    },
  }
}
