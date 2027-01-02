// Storage, live: the same rings, springs and rolling digits as the app, drawn over its own capture.
// The header and footer are the capture's own pixels, and the capture stands in if this can't run.
(() => {
  const app = document.querySelector('#app'), tab = document.querySelector('#v4'), poster = app.querySelector('img.s4');
  const canvas = document.createElement('canvas'), ctx = canvas.getContext('2d');
  if (!ctx) return;

  // The demo's folders: name, GB, items inside, and what's in them.
  const HOME = ['Home', 274, 612942, [
    ['Library', 96, 392001, [
      ['Application Support', 42, 148332, [['Media', 23], ['Editors', 12], ['Browsers', 7]]],
      ['Developer', 23, 121837, [
        ['Simulators', 10.8, 58204, [['iOS', 7.1], ['watchOS', 2.3], ['tvOS', 1.4]]],
        ['Derived Data', 5.8, 41377, [['Vamp', 3.2], ['Atlas', 1.5], ['Orbit', 1.1]]],
        ['Archives', 3.6, 9812, [['December', 1.9], ['November', 1.1], ['October', .6]]],
        ['Device Support', 2.1, 11926, [['iPhone', 1.6], ['iPad', .5]]],
        ['Documentation', .7, 518, [['Swift', .7]]]]],
      ['Caches', 18, 96410, [['Builds', 12.3], ['Previews', 5.7]]],
      ['Containers', 9.2, 21574, [['Mail', 6.1], ['Maps', 3.1]]],
      ['Logs', 3.8, 3848, [['Diagnostic Reports', 3.4], ['Install', .4]]]]],
    ['Movies', 58, 412, [
      ['Footage', 30, 287, [['Day 1', 12.4], ['Day 2', 10.6], ['Day 3', 7]]],
      ['Studio.mov', 18.6],
      ['Exports', 9.4, 124, [['Trailer.mov', 6.2], ['Stills', 3.2]]]]],
    ['Projects', 43, 188214, [
      ['Builds', 24, 96120, [['Release', 14.2], ['Debug', 9.8]]],
      ['Sources', 15, 71840, [['Vamp', 8], ['Atlas', 4.4], ['Orbit', 2.6]]],
      ['Packages', 4, 20254, [['Registry', 2.6], ['Checkouts', 1.4]]]]],
    ['Pictures', 32, 21406, [
      ['Photo Library', 26.8, 20118, [['Originals', 19.2], ['Previews', 5.1], ['Database', 2.5]]],
      ['Edits', 5.2, 1288, [['Portraits', 3.1], ['Landscapes', 2.1]]]]],
    ['Downloads', 18, 1284, [['Installer.dmg', 11.2], ['Assets', 6.8, 1283, [['Textures', 4.2], ['Fonts', 2.6]]]]],
    ['Music', 12, 3420, [['Albums', 12, 3420, [['Lossless', 8.1], ['Live', 3.9]]]]],
    ['Documents', 8.6, 6118, [['Work', 8.6, 6118, [['Clients', 5.2], ['Archive', 2.4], ['Invoices', 1]]]]],
    ['Desktop', 4.8, 86, [['Capture.mov', 4.8]]],
    ['Archive.zip', 1.6]]];
  const COLORS = [[140, 177, 249], [91, 199, 203], [123, 201, 130], [214, 169, 58], [240, 147, 114], [236, 138, 181], [207, 146, 234], [168, 165, 249], [88, 192, 242]];
  const PANEL = [15, 15, 15], EMPTY = [41, 42, 43];
  const TITLE = '#F4F7FB', TEXT = '#DFE3E8', HEAD = '#E5E8EC', QUIET = '#B5BBC2', LIFTED = '#C3C9D1';
  const X = 563, Y = 232, HUB = 65, SPLIT = 112, EDGE = 149, TURN = Math.PI * 2;
  const LIST = 394, TOP = 94, ROW = 35;
  const SANS = '-apple-system, BlinkMacSystemFont, Inter, system-ui, sans-serif';

  const clamp = t => Math.min(Math.max(t, 0), 1), smooth = t => (t = clamp(t), t * t * (3 - 2 * t)), mix = (a, b, t) => a + (b - a) * t;
  // The app mixes light, not sRGB bytes, so a dimmed slice is a solid color worked out the same way.
  const linear = v => (v /= 255) <= .04045 ? v / 12.92 : ((v + .055) / 1.055) ** 2.4;
  const dim = (c, a) => c.map((v, i) => {
    const l = linear(PANEL[i]) + (linear(v) - linear(PANEL[i])) * a;
    return Math.round(255 * (l <= .0031308 ? l * 12.92 : 1.055 * l ** (1 / 2.4) - .055));
  });
  const rgb = (c, a = 1) => `rgba(${c[0]},${c[1]},${c[2]},${a})`;
  const size = gb => gb < 1 ? `${Math.round(gb * 1000)} MB` : `${gb.toFixed(1)} GB`;

  // Every spring is critically damped: it settles in about `d` seconds and never overshoots.
  const rest = x => ({ x, v: 0, to: x });
  const still = matchMedia('(prefers-reduced-motion: reduce)');
  const spring = (s, d, dt, eps) => {
    if (still.matches) { s.x = s.to; s.v = 0; }
    if (s.x === s.to && !s.v) return false;
    const w = TURN / d, y = s.x - s.to, c = s.v + w * y, e = Math.exp(-w * dt);
    s.x = s.to + (y + c * dt) * e;
    s.v = (s.v - w * c * dt) * e;
    if (Math.abs(s.x - s.to) < eps && Math.abs(s.v) < eps * w) { s.x = s.to; s.v = 0; return false; }
    return true;
  };
  const eased = (t, d) => t <= 0 ? 0 : 1 - (1 + TURN / d * t) * Math.exp(-TURN / d * t);

  // Type. Digits sit in equal cells so nothing shifts while they turn.
  const type = (weight, px, track = 0) => {
    ctx.font = `${weight} ${px}px ${SANS}`;
    if ('letterSpacing' in ctx) ctx.letterSpacing = `${track}px`;
  };
  const text = (s, x, y, fill, align = 'left') => {
    ctx.fillStyle = fill;
    ctx.textAlign = align;
    ctx.fillText(s, x, y);
  };
  const cell = (c, digit) => c >= '0' && c <= '9' ? digit : ctx.measureText(c).width;
  const number = (s, right, y, fill) => {
    const cut = s.indexOf(' '), digit = ctx.measureText('0').width;
    let x = right - ctx.measureText(s.slice(cut)).width;
    text(s.slice(cut), x, y, fill);
    for (let i = cut - 1; i >= 0; i--) {
      const w = cell(s[i], digit);
      x -= w;
      text(s[i], x + w / 2, y, fill, 'center');
    }
  };

  // Digits live on reels, addressed from the right. A new reading takes over at the old position
  // and speed, by the shorter way round. A place that comes or goes opens or closes its own width.
  class Roll {
    constructor(px, weight, track, baseline, fill) { Object.assign(this, { px, weight, track, baseline, fill, cols: [], unit: '', now: '' }); }
    set(s, snap) {
      if (s === this.now && !snap) return;
      const cut = s.indexOf(' '), n = s.slice(0, cut), unit = s.slice(cut);
      if (snap || unit !== this.unit) this.cols = [];
      snap ||= unit !== this.unit;
      this.now = s;
      this.unit = unit;
      for (let i = 0; i < Math.max(n.length, this.cols.length); i++) {
        const c = n[n.length - 1 - i], d = c >= '0' && c <= '9' ? +c : null, col = this.cols[i];
        if (c === undefined) col.open.to = 0;
        else if (!col || !col.open.x) this.cols[i] = { c, open: { x: snap ? 1 : 0, v: 0, to: 1 }, reel: d === null ? null : rest(d) };
        else {
          col.c = c;
          col.open.to = 1;
          if (d !== null) col.reel.to = d + 10 * Math.round((col.reel.x - d) / 10);
        }
      }
    }
    step(dt) {
      let moving = false;
      for (const c of this.cols) {
        if (spring(c.open, .34, dt, .002)) moving = true;
        if (c.reel && spring(c.reel, .5, dt, .004)) moving = true;
      }
      while (this.cols.length && !this.cols.at(-1).open.x && !this.cols.at(-1).open.to) this.cols.pop();
      return moving;
    }
    draw(cx, alpha) {
      type(this.weight, this.px, this.track);
      const { px, baseline: y, fill } = this, digit = ctx.measureText('0').width, unit = ctx.measureText(this.unit).width;
      const widths = this.cols.map(c => cell(c.c, digit));
      const wide = this.cols.reduce((sum, c, i) => sum + widths[i] * c.open.x, unit);
      let x = cx + wide / 2 - unit - .17;
      ctx.globalAlpha = alpha;
      text(this.unit, x, y, fill);
      const mid = y - px * .355, reach = px * .79, pitch = px * 1.11;
      let turning = false;
      this.cols.forEach((c, i) => {
        x -= widths[i];
        const at = x + widths[i] / 2, open = c.open.x, lift = (1 - open) * .88 * px;
        if (!open) return;
        if (!c.reel || (c.reel.x === c.reel.to && open === 1)) {
          ctx.globalAlpha = alpha * open;
          text(c.reel ? ((c.reel.to % 10) + 10) % 10 : c.c, at, y, fill, 'center');
          return;
        }
        turning = true;
        ctx.save();
        ctx.beginPath();
        ctx.rect(at - digit / 2 - 1, mid - reach, digit + 2, reach * 2);
        ctx.clip();
        // A nine-millisecond exposure, spread along the direction of travel.
        const speed = Math.abs(c.reel.v), exposure = speed * 1.11 * 9 / 3464, blur = smooth((speed - 1) / 4) * exposure / Math.hypot(1, exposure / .132) * px;
        const taps = blur > .12 ? [[-1.5, .13], [-.75, .23], [0, .28], [.75, .23], [1.5, .13]] : [[0, 1]];
        const base = Math.floor(c.reel.x);
        if (taps.length > 1) ctx.globalCompositeOperation = 'lighter';
        for (let k = -1; k < 3; k++) {
          const dy = (k - (c.reel.x - base)) * pitch + lift;
          if (Math.abs(dy) > pitch + blur * 3 || (lift && base + k < Math.floor(Math.min(c.reel.x, c.reel.to)))) continue;
          for (const [off, weight] of taps) {
            ctx.globalAlpha = alpha * open * weight;
            text(((base + k) % 10 + 10) % 10, at, y + dy + off * blur, fill, 'center');
          }
        }
        ctx.restore();
      });
      ctx.globalAlpha = 1;
      if (!turning) return;
      // Feather the window's top and bottom into the panel.
      for (const s of [-1, 1]) {
        const g = ctx.createLinearGradient(0, mid + s * reach, 0, mid + s * reach * .62);
        g.addColorStop(0, rgb(PANEL));
        g.addColorStop(1, rgb(PANEL, 0));
        ctx.fillStyle = g;
        ctx.fillRect(cx - wide / 2 - 2, mid + (s < 0 ? -reach : reach * .62), wide + 4 - unit, reach * .38);
      }
    }
  }

  // One page per folder. Angles are shares of a turn from twelve o'clock.
  const page = (node, up = null, from = null) => {
    const total = node[1], rows = node[3], bands = [];
    let at = 0;
    for (const [row, item] of rows.entries()) {
      const end = Math.min(1, at + item[1] / total);
      if (end - at < .012) break;
      const band = { row, a: at, b: end, color: COLORS[row], glow: rest(.83), kids: [] };
      let k = at;
      for (const [child, part] of (item[3] ?? []).entries()) {
        const stop = Math.min(end, k + part[1] / total);
        if (stop - k < .007) break;
        band.kids.push({ child, a: k, b: stop, glow: rest(.83 * (child % 2 ? .59 : .78)) });
        k = stop;
      }
      bands.push(band);
      at = end;
    }
    return { node, up, from, rows, bands, filled: at, sel: 0, picked: false };
  };

  let here = page(HOME), nav = null, waiting = null, later = null, hover = null, aim = null, born = -1;
  const hub = new Roll(19, 500, 0, 231.25, TEXT), count = new Roll(12, 400, 0, 404, QUIET);
  const cursor = { turn: rest(0), span: rest(0), r: rest(0), g: rest(0), b: rest(0), on: rest(0) };
  let caption = { now: '', old: '', at: -1 };

  let raf = 0, last = 0, clock = 0, seen = false, due = tab.checked;

  // A drill is one number, `d`: 0 is the folder's parent, 1 is the folder. Going back replays the
  // same geometry from the pose on screen, over less time when there's less way to go.
  const depth = () => nav ? mix(nav.d0, nav.to, nav.p) : 1;
  const turn = to => {
    const d0 = depth(), way = Math.abs(to - d0);
    Object.assign(nav, { d0, to, p: 0, at: clock, d: .68 * Math.sqrt(way) });
    here = to ? nav.deep : nav.parent;
    hover = aim = later = null;
    if (still.matches) nav = null;
    kick();
  };
  const open = (row, child) => {
    let item = here.rows[row];
    if (child != null && item[3][child][3]) item = item[3][child];
    else {
      if (!item[3]) return false;
      if (child != null) child = null;
    }
    if (nav) {
      if (!nav.to && nav.deep.node === item) turn(1);
      else waiting = () => open(row, child);
      return true;
    }
    here.sel = row;
    nav = { parent: here, deep: page(item, here, { row, child: child ?? null }), d0: 0, to: 0, p: 0 };
    turn(1);
    return true;
  };
  const back = () => {
    if (!here.up) return false;
    if (nav && !nav.to) waiting = back;
    else {
      if (!nav) nav = { parent: here.up, deep: here, d0: 1, to: 1, p: 0 };
      nav.parent.picked = false;
      turn(0);
    }
    return true;
  };
  const select = row => {
    here.sel = Math.min(Math.max(row, 0), here.rows.length - 1);
    here.picked = true;
    hover = null;
    kick();
  };

  const lights = dt => {
    let moving = false;
    for (const b of here.bands) {
      const hot = hover?.row === b.row, chosen = b.row === here.sel;
      const a = hot || chosen && !hover ? 1 : hover ? .53 : here.picked ? .66 : chosen ? 1 : .83;
      b.glow.to = a;
      if (spring(b.glow, .15, dt, .002)) moving = true;
      for (const k of b.kids) {
        k.glow.to = a * (hot && hover.child === k.child ? 1 : k.child % 2 ? .59 : .78);
        if (spring(k.glow, .15, dt, .002)) moving = true;
      }
    }
    const b = here.bands[here.sel], c = cursor;
    c.on.to = b ? 1 : 0;
    if (b) {
      const mid = (b.a + b.b) / 2, goal = [mid + Math.round(c.turn.x - mid), b.b - b.a, ...b.color];
      [c.turn, c.span, c.r, c.g, c.b].forEach((s, i) => {
        s.to = goal[i];
        if (!c.on.x) Object.assign(s, rest(s.to));
        else if (spring(s, .22, dt, i > 1 ? .2 : .00015)) moving = true;
      });
    }
    return spring(c.on, .15, dt, .002) || moving;
  };

  const step = dt => {
    let moving = false;
    clock += dt;
    if (nav) {
      nav.p = eased(clock - nav.at, nav.d);
      moving = true;
      if (nav.p > .9998) {
        nav = null;
        const go = waiting;
        waiting = null;
        if (go) go();
        else if (later) point(later);
        later = null;
      }
    }
    if (lights(dt)) moving = true;
    const part = hover && here.rows[hover.row], shown = !hover && aim === 'hub' && here.up ? ['Go back', here.node[1]]
      : part ? (hover.child != null ? part[3][hover.child] : part) : here.picked ? here.rows[here.sel] : here.node;
    // Reading another folder is direct, so its size lands at once. Only a new page rolls.
    const snap = still.matches || !hub.now || !nav && here === shownPage && shown[0] !== caption.now;
    hub.set(size(shown[1]), snap);
    count.set(`${here.node[2].toLocaleString('en-US')} items`, still.matches || !count.now);
    if (shown[0] !== caption.now) caption = { now: shown[0], old: snap ? '' : caption.now, at: clock };
    shownPage = here;
    if (hub.step(dt)) moving = true;
    if (count.step(dt)) moving = true;
    if (caption.old && clock - caption.at < .2) moving = true;
    if (born >= 0) {
      if (clock - born < .9) moving = true;
      else born = -1;
    }
    return moving;
  };
  let shownPage = here;

  // An annular sector with round corners and the same narrow gutter along its whole edge.
  const sector = (a, b, inner, edge, color, alpha) => {
    const span = b - a, wide = edge - inner;
    if (wide < .07 || span <= 0) return;
    const gap = clamp((1 - span) * inner * TURN / 2), room = inner * span * TURN / 2 - gap;
    alpha *= clamp(wide / 2) * clamp(room);
    if (alpha < .002) return;
    ctx.fillStyle = rgb(dim(color, Math.min(alpha, 1)));
    ctx.beginPath();
    if (span > .99999) {
      ctx.arc(X, Y, edge, 0, TURN);
      ctx.arc(X, Y, inner, TURN, 0, true);
      return ctx.fill();
    }
    const c = Math.min(Math.max(.01, Math.min(3.25 * gap, room)), wide / 2), k = c * .5523;
    const from = (a - .25) * TURN, to = (b - .25) * TURN;
    // Points are placed by radius and by distance in from a side, `s` being the near side or the far one.
    const at = (r, inset, s) => {
      const t = s ? to - Math.asin(Math.min((gap + inset) / r, 1)) : from + Math.asin(Math.min((gap + inset) / r, 1));
      return [X + r * Math.cos(t), Y + r * Math.sin(t)];
    };
    const swing = (r, s) => s ? to - Math.asin(Math.min((gap + c) / r, 1)) : from + Math.asin(Math.min((gap + c) / r, 1));
    ctx.moveTo(...at(edge - c, 0, 0));
    ctx.bezierCurveTo(...at(edge - c + k, 0, 0), ...at(edge, c - k, 0), ...at(edge, c, 0));
    if (swing(edge, 1) > swing(edge, 0)) ctx.arc(X, Y, edge, swing(edge, 0), swing(edge, 1));
    ctx.bezierCurveTo(...at(edge, c - k, 1), ...at(edge - c + k, 0, 1), ...at(edge - c, 0, 1));
    ctx.lineTo(...at(inner + c, 0, 1));
    ctx.bezierCurveTo(...at(inner + c - k, 0, 1), ...at(inner, c - k, 1), ...at(inner, c, 1));
    if (swing(inner, 1) > swing(inner, 0)) ctx.arc(X, Y, inner, swing(inner, 1), swing(inner, 0), true);
    ctx.bezierCurveTo(...at(inner, c - k, 0), ...at(inner + c - k, 0, 0), ...at(inner + c, 0, 0));
    ctx.fill();
  };

  const rings = (p, fan, rim) => {
    for (const b of p.bands) {
      sector(b.a * fan, b.b * fan, HUB, mix(HUB, SPLIT - 2, fan), b.color, b.glow.x * clamp(fan * 2));
      for (const k of b.kids) sector(k.a * fan, k.b * fan, SPLIT, mix(SPLIT, EDGE, rim), b.color, k.glow.x * clamp(rim * 2));
    }
    if (p.filled < .991) sector(p.filled * fan, fan, HUB, mix(HUB, SPLIT - 2, fan), EMPTY, fan);
  };

  // The parent ring closes into the hub, the folder's children take the space it leaves and the
  // next level opens outside them. Boundaries that don't move join the ones that do smoothly.
  const zoom = d => {
    const { parent, deep } = nav, { row, child } = deep.from, band = parent.bands[row];
    const span = child == null ? band : band.kids[child], { a: from, b: to } = span;
    const inner = mix(SPLIT, HUB, d), edge = mix(EDGE, SPLIT - 2, d);
    const press = (gap, extent) => {
      const reach = extent * d * (1 - d);
      if (gap >= reach) return 0;
      const t = (reach - gap) / (2 * reach);
      return 2 * reach * t * t * t * (1 - .5 * t);
    };
    const angle = t => {
      if (t <= from) { const e = mix(from, 0, d); return Math.min(t, e) - press(Math.abs(t - e), from); }
      if (t >= to) { const e = mix(to, 1, d); return Math.max(t, e) + press(Math.abs(t - e), 1 - to); }
      return mix(t, (t - from) / (to - from), d);
    };
    const seam = room => 2 * smooth(room / 8);
    for (const b of parent.bands) {
      sector(angle(b.a), angle(b.b), HUB, inner - seam(inner - HUB), b.color, b.glow.x);
      for (const k of b.kids) if (b !== band || child != null && k !== span) sector(angle(k.a), angle(k.b), inner, edge, b.color, k.glow.x);
    }
    if (parent.filled < .991) sector(angle(parent.filled), 1, HUB, inner - seam(inner - HUB), EMPTY, 1);
    const parts = child == null ? band.kids : [span], n = Math.max(parts.length, deep.bands.length);
    let start = angle(from), old = from, next = 0;
    for (let i = 0; i < n; i++) {
      const k = parts[i], b = deep.bands[i];
      if (k) old = k.b;
      if (b) next = b.b;
      const end = mix(old, next, d), color = b ? band.color.map((v, j) => mix(v, b.color[j], d)) : band.color;
      const level = b ? b.glow.x : 0;
      sector(start, end, inner, edge, color, mix(k ? k.glow.x : level, level, d));
      if (b) for (const kid of b.kids) sector(kid.a, kid.b, edge + seam(EDGE - edge), EDGE, b.color, kid.glow.x);
      start = end;
    }
    if (next < .991) sector(start, angle(to), inner, edge, EMPTY, d);
  };

  const row = (p, i, y, alpha) => {
    const [name, gb, , inside] = p.rows[i], on = i === p.sel, cy = y + ROW / 2;
    ctx.globalAlpha = alpha;
    if (on) {
      ctx.fillStyle = '#252526';
      ctx.beginPath();
      ctx.roundRect(12, y, 370, ROW, 12);
      ctx.fill();
    }
    ctx.fillStyle = rgb(COLORS[i]);
    ctx.beginPath();
    ctx.arc(28, cy, 4.15, 0, TURN);
    ctx.fill();
    type(500, 14);
    text(name, 43, cy + 5, on ? TITLE : TEXT);
    type(400, 13);
    number(size(gb), 352.87, cy + 4.25, on ? LIFTED : QUIET);
    if (inside) {
      ctx.strokeStyle = on ? '#91969E' : '#848A8F';
      ctx.lineWidth = 1.55;
      ctx.lineCap = ctx.lineJoin = 'round';
      ctx.beginPath();
      ctx.moveTo(364.4, cy - 4.1);
      ctx.lineTo(368.3, cy);
      ctx.lineTo(364.4, cy + 4.1);
      ctx.stroke();
    }
    ctx.globalAlpha = 1;
  };
  const line = (p, i, dx, alpha) => {
    if (i) { if (i <= p.rows.length) { ctx.translate(dx, 0); row(p, i - 1, TOP + (i - 1) * ROW, alpha); ctx.translate(-dx, 0); } return; }
    ctx.globalAlpha = alpha;
    type(600, 16, -.06);
    text(p.node[0], 19 + dx, 79, HEAD);
    ctx.globalAlpha = 1;
  };
  const list = () => {
    if (!nav) {
      for (let i = 0; i <= here.rows.length; i++) {
        const t = born < 0 ? 1 : eased(clock - born - Math.min(i * .035, .105), .32);
        ctx.save();
        ctx.translate(0, (1 - t) * 7);
        line(here, i, 0, t);
        ctx.restore();
      }
      return;
    }
    // Parent and child share one edge. The child crosses the whole list and the parent gives way
    // by a third, underneath it. Each line follows the one above.
    const d = clamp((depth() - .015) / .97), LAG = .3;
    for (let i = 0; i < 10; i++) {
      const t = smooth(d * (1 + LAG) - LAG * i / 9), edge = LIST * (1 - t), top = i ? TOP + (i - 1) * ROW : 60, tall = i ? ROW : 32;
      const soft = 16 * smooth(t / .1) * smooth((1 - t) / .1);
      const strip = (x, w, draw) => {
        if (w <= 0) return;
        ctx.save();
        ctx.beginPath();
        ctx.rect(x, top, w, tall);
        ctx.clip();
        draw();
        if (soft) {
          const lead = x ? 1 : -1, g = ctx.createLinearGradient(edge, 0, edge + lead * soft, 0);
          g.addColorStop(0, rgb(PANEL));
          g.addColorStop(1, rgb(PANEL, 0));
          ctx.fillStyle = g;
          ctx.fillRect(edge - (lead < 0 ? soft : 0), top, soft, tall);
        }
        ctx.restore();
      };
      if (t < 1) strip(0, edge, () => line(nav.parent, i, -LIST / 3 * t, 1 - .34 * t));
      if (t > 0) strip(edge, LIST - edge, () => line(nav.deep, i, edge, smooth(5 * t)));
    }
  };

  // Files have fewer keys than folders. This is the same corner of the app with a file selected.
  const chrome = new Image(), keys = new Image();
  chrome.src = poster.src;
  keys.src = new URL('./assets/storage-file.webp', document.baseURI).href;

  const draw = () => {
    ctx.setTransform(canvas.width / 750, 0, 0, canvas.width / 750, 0, 0);
    ctx.imageSmoothingQuality = 'high';
    ctx.clearRect(0, 0, 750, 460);
    ctx.drawImage(chrome, 0, 0, 750, 460);
    ctx.fillStyle = rgb(PANEL);
    ctx.fillRect(3, 58, 744, 356);
    ctx.textBaseline = 'alphabetic';
    list();

    const age = born < 0 ? 9 : clock - born, fan = age > .9 ? 1 : eased(age, .46), rim = age > .9 ? 1 : eased(age - .07, .46), ink = age > .9 ? 1 : eased(age - .035, .32);
    const c = cursor, span = clamp(c.span.x) * fan;
    const inset = span >= .9999 ? 0 : Math.min(span * .38, 3 / (TURN * 60.75)), half = span / 2 - inset;
    const mark = c.on.x * clamp(span * TURN * 60.75 / 3) * ink;
    if (mark > .001) {
      const mid = c.turn.x * fan;
      ctx.strokeStyle = rgb([c.r.x, c.g.x, c.b.x].map(Math.round), mark);
      ctx.lineWidth = 2.24;
      ctx.lineCap = 'round';
      ctx.beginPath();
      ctx.arc(X, Y, 60.75, (mid - half - .25) * TURN, (mid + half - .25) * TURN);
      ctx.stroke();
    }
    if (nav) zoom(depth());
    else rings(here, fan, rim);

    hub.draw(X, ink);
    type(400, 12);
    const f = caption.old ? smooth((clock - caption.at) / .2) : 1;
    if (f < 1) { ctx.globalAlpha = ink * (1 - f); text(caption.old, X, 252.5, QUIET, 'center'); }
    ctx.globalAlpha = ink * f;
    text(caption.now, X, 252.5, QUIET, 'center');
    count.draw(X, ink);
    ctx.globalAlpha = 1;

    if (!here.rows[here.sel][3]) ctx.drawImage(keys, 345, 422, 185, 32);
  };

  const showing = () => tab.checked && seen && !document.hidden;
  const frame = now => {
    raf = 0;
    const dt = last ? Math.min((now - last) / 1000, .05) : 0;
    last = now;
    const moving = step(dt);
    draw();
    if (moving && showing()) raf = requestAnimationFrame(frame);
    else last = 0;
  };
  const kick = () => { if (!raf && showing()) raf = requestAnimationFrame(frame); };

  // Left alone, it shows itself once. Any touch hands it over.
  let demo = null;
  const stop = () => { if (demo) { demo.forEach(clearTimeout); demo = []; } };
  const show = () => {
    if (demo || still.matches || !showing()) return;
    demo = [[1150, () => select(1)], [1600, () => select(2)], [2250, () => { select(0); here.picked = false; }], [3050, () => open(0)],
      [4700, () => select(1)], [5150, () => select(2)], [6500, back]].map(([ms, go]) => setTimeout(go, ms));
  };
  const enter = () => {
    due = tab.checked && !seen;
    if (!tab.checked) return stop();
    if (!still.matches) born = clock;
    last = 0;
    draw();
    kick();
    show();
  };

  const name = document.createElement('p');
  name.className = 'vh';
  name.setAttribute('aria-live', 'polite');
  const say = () => {
    const item = here.rows[here.sel];
    name.textContent = `${item[0]}, ${size(item[1])}${item[3] ? ', folder' : ''}, in ${here.node[0]}`;
  };

  const pick = (x, y) => {
    if (y > 12 && y < 44 && x > 14 && x < 42) return 'chevron';
    if (y > 424 && y < 452 && x > 344 && x < 424 && here.rows[here.sel][3]) return 'explore';
    if (x >= 12 && x < 382) {
      const i = Math.floor((y - TOP) / ROW);
      return y >= TOP && i < here.rows.length ? { row: i, child: null } : null;
    }
    const dx = x - X, dy = y - Y, r = Math.hypot(dx, dy);
    if (r < HUB - 6) return 'hub';
    if (r < HUB || r > EDGE) return null;
    const t = (Math.atan2(dx, -dy) / TURN + 1) % 1, b = here.bands.find(b => t >= b.a && t < b.b);
    if (!b) return null;
    if (r < SPLIT) return { row: b.row, child: null };
    const k = b.kids.find(k => t >= k.a && t < k.b);
    return k ? { row: b.row, child: k.child } : null;
  };
  const at = e => {
    const b = canvas.getBoundingClientRect(), s = 750 / b.width;
    return pick((e.clientX - b.left) * s, (e.clientY - b.top) * s);
  };
  const point = hit => {
    aim = typeof hit === 'string' ? hit : null;
    const part = hit?.row != null && here.rows[hit.row], inner = part && hit.child != null ? part[3][hit.child] : part;
    canvas.style.cursor = part ? inner[3] || part[3] ? 'pointer' : '' : hit === 'chevron' || hit === 'explore' || hit === 'hub' && here.up ? 'pointer' : '';
    // Nothing is under the pointer until the page has landed.
    later = nav ? part && hit : null;
    if (nav) return;
    const next = part ? hit : null;
    if (next) { here.sel = next.row; here.picked = true; }
    if (next?.row !== hover?.row || next?.child !== hover?.child || !next) { hover = next; kick(); }
  };
  canvas.addEventListener('pointermove', e => { if (e.pointerType !== 'touch') { stop(); point(at(e)); } });
  canvas.addEventListener('pointerleave', () => { aim = later = null; if (hover) { hover = null; kick(); } });
  canvas.addEventListener('pointerdown', stop);
  canvas.addEventListener('click', e => {
    stop();
    const hit = at(e);
    if (hit === 'chevron') { if (!back()) document.querySelector('#v1').click(); }
    else if (hit === 'hub') back();
    else if (hit === 'explore') open(here.sel);
    else if (hit) { if (!nav) here.picked = true; if (!open(hit.row, hit.child)) { select(hit.row); } }
    kick();
    say();
  });
  addEventListener('keydown', e => {
    if (!tab.checked || e.metaKey || e.ctrlKey || e.altKey) return;
    const mine = document.activeElement === canvas;
    let used = true;
    if (e.key === 'Escape' && (mine || document.activeElement === document.body || document.activeElement === tab)) used = back();
    else if (!mine) return;
    else if (e.key === 'ArrowDown') select(here.sel + 1);
    else if (e.key === 'ArrowUp') select(here.sel - 1);
    else if (e.key === 'Enter') { here.picked = true; open(here.sel); }
    else used = false;
    if (!used) return;
    stop();
    e.preventDefault();
    say();
  });

  // Take the capture's place once its pixels are ready.
  Promise.all([chrome.decode(), keys.decode()]).then(() => {
    canvas.className = 's4';
    canvas.tabIndex = 0;
    canvas.setAttribute('role', 'application');
    canvas.setAttribute('aria-label', 'Storage. Up and Down choose a folder, Return opens it and Escape goes back.');
    poster.replaceWith(canvas);
    app.append(name);
    app.querySelector('p.s4').textContent = 'See what fills your disk. Pick a folder to open it, and the center to go back.';

    document.querySelectorAll('input[name=view]').forEach(v => v.addEventListener('change', enter));
    new IntersectionObserver(([e]) => {
      seen = e.intersectionRatio >= .3;
      if (!seen) stop();
      else if (due) enter();
      else kick();
    }, { threshold: [0, .3] }).observe(canvas.parentElement);
    document.addEventListener('visibilitychange', () => { if (document.hidden) stop(); else kick(); });
    new ResizeObserver(() => {
      const w = Math.round(canvas.clientWidth * Math.min(devicePixelRatio || 1, 3));
      if (!w) return;
      canvas.width = w;
      canvas.height = Math.round(w * 460 / 750);
      draw();
    }).observe(canvas);
    document.fonts?.addEventListener('loadingdone', () => { if (tab.checked) draw(); });
    step(0);
  }, () => {});
})();
