# Extensions

Switchblade extensions are plain `switchblade.toml` manifests (Tier 0: no store, no custom views).
A pack contributes commands to Root search and can open a URL, run a direct `argv` program or
a short AppleScript. For sandboxed WebAssembly plugins
(`schema = 2`), see [PLUGINS.md](PLUGINS.md).

## Discovery

| Location | Notes |
| --- | --- |
| `~/.config/switchblade/extensions/<slug>/switchblade.toml` | one pack per folder |
| `~/.config/switchblade/providers.d/*.toml` | provider manifests |
| `/Library/Application Support/Switchblade/providers.d/*.toml` (macOS) or `/usr/share/switchblade/providers.d/*.toml` (Linux) | system-wide providers |
| `<App>.app/Contents/Resources/switchblade.toml` (macOS) | shipped with an installed app |
| `<app>.desktop.switchblade.toml` (Linux) | next to an installed app's `.desktop` file |

A `manifest.toml` also loads from `~/.config/switchblade/extensions/<slug>/` when no
`switchblade.toml` loads from that folder, and `providers.d` accepts any `*.toml` file name. An app
manifest must use the exact file name above.

## Speedtest (macOS)

Enable **Speedtest** in Settings › Extensions, then search for **Run Speedtest**. The built-in
command prefers `/usr/bin/networkQuality`. On macOS it checks option support with help
only, then reads `--json` progress and final events or the older tool’s terminal redraws
and summary. If the Apple tool is absent, it runs a bare `speedtest` from the extension
search path (Ookla or Python speedtest-cli). Review any CLI terms in Terminal first.
If neither executable is available, the command stays hidden. The test uses internet
bandwidth and has a two-minute host deadline.

Download, upload and idle latency appear as the tool reports them. The count reflects
readings available, not time remaining. Some tools report idle latency only at the end.
Missing final measurements are marked unavailable. Apple may report the client network
(ASN) and an endpoint hostname; otherwise the panel identifies Apple as the test provider.
Ookla and speedtest-cli can report the ISP, server operator and server city. Switchblade
doesn't infer a city, display IP addresses or contact a separate lookup service.

Use ⌘R to run again, ⌘C to copy only the displayed measurements,
⌘K for actions or Esc to return to search. Hiding the launcher keeps the result. Leaving
during a test lets it finish in the background; reopening the command while it runs rejoins it.

## Manifest

```toml
schema = 1
slug = "demo-pack"
title = "Demo Pack"
icon = "puzzlepiece.extension.fill"
tint = "accent"

[[commands]]
name = "open-site"
title = "Open Demo Site"
icon = "globe"
tint = "blue"
url = "https://example.com/?q={arg}"
arg = "Search query"
```

- `schema = 1` is required; `slug` matches `[a-z0-9][a-z0-9_-]*`.
- Each `[[commands]]` needs `name` and `title`, plus exactly one target: `url` (RFC-3986
  placeholders `{arg}`, `{query}`, `{selection}`, `{clipboard}`), `argv` (direct arguments, never a
  shell string), `applescript`.
- A command that expands `{arg}` / `{query}` (or a named `{<name>}`) **must declare its argument**,
  or the placeholder expands to an empty string and pressing `↵` never prompts for it.
  `arg = "Search query"` is shorthand for a single argument named `arg` with that placeholder;
  the explicit form gives it a name, placeholder, and optionality:

  ```toml
  [[commands]]
  name = "search-site"
  title = "Search Demo Site"
  url = "https://example.com/?q={q}"

  [[commands.arguments]]
  name = "q"
  placeholder = "Search query"
  optional = false
  ```

  `{arg}`, `{query}`, and `{<name>}` all expand the typed text, a command declares at most one
  argument, and a required one (`optional = false`) opens the argument prompt on `↵` / `⇥`.
  `optional = true` lets `↵` run immediately; in `argv`, a standalone `{arg}` element becomes its own
  argument, and an empty optional argument drops that element plus a directly preceding `--flag`.
  `{selection}` and `{clipboard}` need no declaration.
- `icon` (root and per command) and `symbol` are aliases. A command icon overrides the pack icon,
  and omitting both falls back to `puzzlepiece.extension.fill`. When Switchblade finds the app,
  Settings › Extensions shows its icon on the pack even when switched off. Command rows in Root
  and Settings badge that icon with the command symbol. Root omits the right-hand pack name
  when it shows the app icon. Without an app icon, the symbol fills the tile and the pack name
  stays visible. You can search by pack name either way.
  macOS renders every catalog name as its SF Symbol; Linux draws only part of the catalog
  (see [Icons on Linux](#icons-on-linux)).
- `tint` accepts `accent`, `green`, `amber`, `red`, `blue`, `purple`, `teal`, or `gray`.
- `[capabilities]` declares `exec`, `network`, `clipboard_write`, and `sensitive`; none is required
  for a URL-only pack. `exec`, `network`, and `clipboard_write` are advisory for now.
  `sensitive = true` is enforced: the pack's commands are kept out of launch and query history and
  get no frecency boost in ranking, and a manifest shipped with an installed app loads only if that
  app passes code-signature and quarantine verification, even when the pack only opens URLs. The same
  check applies to any app-shipped manifest with `argv` or `applescript` commands.

## CLI

```sh
switchblade ext icons              # every built-in icon name, one per line
switchblade ext icons --json       # {"ok":true,"data":{"count":230,"icons":[...]}}
switchblade ext validate ~/.config/switchblade/extensions/demo-pack
switchblade ext validate ./switchblade.toml --json
switchblade ext list               # discovered packs and commands
switchblade ext list --demo --json # synthetic packs for demos and tests
```

## Icons on Linux

The catalog and the validation warning are the same on macOS and Linux, but the rendering is not.
macOS draws each name as the real SF Symbol. Linux has no SF Symbols, so Switchblade draws icons
from a smaller built-in vector set and picks the drawing by matching part of the name. A catalog
name therefore always validates, yet on Linux it can look different from macOS:

- **Generic placeholder.** A name with no Linux drawing shows a rounded square with a centre dot.
  50 of the 230 catalog names (about 22%) have no Linux drawing, including
  `puzzlepiece.extension.fill`, `wifi`, `keyboard`, and `photo`.
  Because `puzzlepiece.extension.fill` is the default, packs and commands that omit `icon` all
  show the same placeholder on Linux.
- **Shared drawings.** Names in one family often share a drawing: `.fill`, `.circle`, `.square`,
  and badge variants usually draw the base glyph. Among weather icons, `sun.*`, `moon.*`, and
  `cloud.*` with sun, rain, snow, bolt, or fog have distinct drawings, while `cloud.moon.fill`
  draws the same plain cloud as `cloud.fill`, `cloud.drizzle.fill`, `cloud.heavyrain.fill`,
  `cloud.rain.fill`, and `cloud.sleet.fill` share the rain cloud, and `moon.stars.fill` and
  `moon.zzz.fill` share the filled crescent with `moon.fill`.
- **Mismatched drawings.** A few names match another family by substring and draw that glyph
  instead, for example `shippingbox` (pin), `dock.rectangle` (document), and
  `wand.and.stars` (star).

If a pack should look right on Linux, set an explicit `icon` from the names that have their own
matching drawing there:

`app.badge` · `arrow.2.squarepath` · `arrow.right` · `arrow.up.right` · `backward.fill` · `book` ·
`bubble.left` · `calendar` · `checkmark` · `checkmark.circle` ·
`chevron.left.forwardslash.chevron.right` · `clock` · `cloud.fill` · `command` · `cpu` ·
`doc.on.clipboard` · `doc.on.doc` · `doc.text` · `equal` · `exclamationmark.triangle.fill` · `eye` ·
`face.smiling` · `folder` · `forward.fill` · `gearshape` · `globe` · `heart` · `link` · `lock.fill` ·
`macwindow` · `magnifyingglass` · `music.note` · `pause.fill` · `person.crop.circle.fill` · `pin` ·
`play.circle.fill` · `play.fill` · `plus.circle` · `slider.horizontal.3` · `speaker.slash.fill` ·
`speaker.wave.2.fill` · `square.grid.2x2` · `star` · `terminal` · `textformat` · `timer` · `trash` ·
`video.fill` · `xmark`

## Built-in icon names

The 230 names below are built-in SF Symbols from Switchblade's own UI (a curated list, not every
symbol the app draws), alphabetically sorted. macOS
renders all of them; see [Icons on Linux](#icons-on-linux) for what Linux draws.

`accessibility` · `airplayaudio` · `airpodspro` · `app.badge`
`app.badge.checkmark` · `arrow.2.squarepath` · `arrow.clockwise` · `arrow.clockwise.circle`
`arrow.counterclockwise` · `arrow.counterclockwise.circle` · `arrow.down.circle` · `arrow.down.circle.fill`
`arrow.down.doc` · `arrow.down.to.line` · `arrow.left` · `arrow.left.and.right`
`arrow.left.arrow.right` · `arrow.right` · `arrow.right.circle.fill` · `arrow.triangle.2.circlepath` · `arrow.triangle.branch`
`arrow.up.and.down.circle` · `arrow.up.and.down.text.horizontal` · `arrow.up.forward.app` · `arrow.up.right`
`arrow.up.right.square` · `backward.end.fill` · `backward.fill` · `battery.100`
`bell.badge.fill` · `bolt.fill` · `bolt.slash.fill` · `book`
`book.closed` · `book.closed.fill` · `bookmark.fill` · `bubble.left`
`bubble.left.and.text.bubble.right` · `bubble.left.fill` · `cable.connector` · `calendar`
`camera` · `camera.fill` · `camera.viewfinder` · `character.cursor.ibeam`
`chart.line.uptrend.xyaxis` · `checkmark` · `checkmark.circle` · `checkmark.circle.fill`
`checkmark.seal.fill` · `checkmark.shield.fill` · `chevron.left` · `chevron.left.forwardslash.chevron.right`
`chevron.right` · `circle.fill` · `circle.lefthalf.filled` · `clock`
`clock.arrow.circlepath` · `clock.badge.checkmark` · `clock.fill` · `cloud.bolt.rain.fill`
`cloud.drizzle.fill` · `cloud.fill` · `cloud.fog.fill` · `cloud.heavyrain.fill`
`cloud.moon.fill` · `cloud.rain.fill` · `cloud.sleet.fill` · `cloud.snow.fill`
`cloud.sun` · `cloud.sun.fill` · `command` · `command.square`
`computermouse.fill` · `cpu` · `cpu.fill` · `curlybraces`
`display` · `doc.on.clipboard` · `doc.on.clipboard.fill` · `doc.on.doc`
`doc.text` · `doc.text.magnifyingglass` · `dock.rectangle` · `dot.radiowaves.left.and.right`
`equal` · `exclamationmark.circle.fill` · `exclamationmark.triangle.fill` · `externaldrive.badge.checkmark`
`eye` · `eye.fill` · `eye.slash` · `eye.slash.circle`
`eyedropper.halffull` · `face.smiling` · `face.smiling.inverse` · `folder`
`folder.badge.gearshape` · `folder.fill` · `forward.end.fill` · `forward.fill`
`gear` · `gearshape` · `gearshape.fill` · `globe`
`hand.point.up.left.fill` · `hand.raised.fill` · `hand.raised.slash` · `hand.wave.fill`
`headphones` · `heart` · `hourglass` · `internaldrive.fill`
`key` · `key.fill` · `keyboard` · `keyboard.badge.eye`
`link` · `link.badge.plus` · `list.bullet` · `location.fill`
`lock.fill` · `lock.shield` · `lock.shield.fill` · `macwindow`
`macwindow.on.rectangle` · `magnifyingglass` · `map` · `menubar.rectangle`
`mic.fill` · `minus.circle` · `minus.rectangle` · `moon.fill`
`moon.stars.fill` · `moon.zzz.fill` · `music.note` · `network` · `newspaper`
`number` · `number.square` · `paintbrush.fill` · `paintpalette`
`paintpalette.fill` · `pause.fill` · `pencil` · `person.2.crop.square.stack.fill`
`person.2.fill` · `person.crop.circle.fill` · `photo` · `photo.fill`
`pin` · `pin.fill` · `pin.slash` · `play.circle.fill`
`play.fill` · `play.rectangle` · `playpause.fill` · `plus`
`plus.bubble` · `plus.circle` · `plus.circle.fill` · `power`
`printer.fill` · `puzzlepiece.extension.fill` · `qrcode.viewfinder` · `questionmark.bubble`
`quote.bubble` · `record.circle` · `rectangle.dashed` · `rectangle.dashed.badge.record`
`rectangle.expand.vertical` · `rectangle.stack.badge.minus` · `return` · `safari`
`scissors` · `server.rack` · `shippingbox` · `slider.horizontal.3`
`speaker.minus` · `speaker.minus.fill` · `speaker.plus` · `speaker.plus.fill`
`speaker.slash` · `speaker.slash.fill` · `speaker.wave.1.fill` · `speaker.wave.2`
`speaker.wave.2.fill` · `speaker.wave.3.fill` · `square.and.arrow.down` · `square.and.pencil`
`square.grid.2x2` · `square.grid.2x2.fill` · `square.stack.3d.up` · `square.stack.3d.up.fill`
`star` · `star.fill` · `stop.circle` · `stop.circle.fill`
`sun.max.fill` · `terminal` · `terminal.fill` · `text.badge.xmark`
`text.cursor` · `text.insert` · `text.line.first.and.arrowtriangle.forward` · `text.quote`
`text.viewfinder` · `textformat` · `textformat.size` · `textformat.size.larger`
`textformat.size.smaller` · `thermometer.medium` · `timer` · `touchid`
`trash` · `trash.fill` · `tray.full` · `video.fill`
`video.slash` · `video.slash.fill` · `viewfinder` · `wand.and.stars`
`waveform` · `waveform.circle` · `wifi` · `wrench.and.screwdriver`
`xmark` · `xmark.bin` · `xmark.circle` · `xmark.square`
