# Syncing Switchblade settings as dotfiles

Switchblade keeps editable settings and private runtime state in different places on purpose. The
first is text you can version-control and share; the second holds your clipboard, what you search
for, and credentials (including plugin secrets), and must never leave the machine.

This guide says what belongs in a dotfiles repo, what needs a review before it goes in, and what to
gitignore. If you are migrating from Raycast first, read
[Migrating from Raycast](MIGRATING-FROM-RAYCAST.md), then come back here.

## The three storage roots

| Root | `SWITCHBLADE_HOME` set | What lives there | Sync? |
| --- | --- | --- | --- |
| `~/.config/switchblade` | `$SWITCHBLADE_HOME/config` | Hand-editable TSVs and TOML, scripts, extension manifests, installed plugins, one secret-bearing file (`gif.tsv`) | Mostly yes |
| `~/.local/share/switchblade` | `$SWITCHBLADE_HOME/share` | Clipboard history, scratchpad, usage, plugin state and secrets, local caches, the control socket | **Never** |
| `~/.cache/switchblade/<sub>` | `$SWITCHBLADE_HOME/cache/<sub>` | Disposable network and artwork caches | **Never** |

`SWITCHBLADE_HOME` moves all three under one directory (the control socket then sits at
`$SWITCHBLADE_HOME/control.sock`). It is what the test suite and `--demo` runs use to stay
isolated; it is also a convenient way to keep a portable install on a USB stick or in a VM.

Nothing in `~/.config/switchblade` is executable code by itself except the scripts you put in
`scripts/`, extension `argv` programs you point at, and sandboxed WebAssembly modules (`*.wasm`)
installed under `extensions/<slug>/`. Everything else is declarative text.

## Safe to keep in dotfiles

All paths below are under `~/.config/switchblade`.

| File | Format | Holds | Reloaded |
| --- | --- | --- | --- |
| `quicklinks.tsv` | `keyword\tname\turl\tsymbol\tapp` (symbol and app optional), `-keyword` removals, `#` comments | Your diff over the ten built-in quicklinks | On summon |
| `snippets.tsv` | `SWITCHBLADE_SNIPPETS_V1` header then `keyword\tname\tsymbol\tcontent` | Text templates | On summon |
| `emoji-combos.tsv` | `SWITCHBLADE_EMOJI_COMBOS_V1` header then `glyphs\tname` | Saved emoji combos | At boot |
| `emoji-favorites.tsv` | `SWITCHBLADE_EMOJI_FAVORITES_V1` header then one escaped glyph per line | Favorite emojis | At boot |
| `widgets.tsv` | `SWITCHBLADE_WIDGETS_V1` then `PRICE\t<symbol>` and `SLOT\t<slug>\t0\|1` | Root widget strip order, enabled flags and chosen ticker | At boot |
| `glass.tsv` | Glass preset parameters | Chosen Liquid Glass preset | At boot |
| `glass-presets.tsv` | `GLASS_PRESETS_V1` header then one named preset per line | Saved named Glass Studio presets (up to 64; legacy `glass-custom-1.tsv` through `glass-custom-6.tsv` are imported only when `glass-presets.tsv` does not exist) | At boot |
| `theme.toml` | Flat TOML (also accepts `[colors]` and `[theme]` tables) | Optional runtime color overrides (and `follow_omarchy` on Linux) | On summon |
| `window-layouts.tsv` | `SWITCHBLADE_WIN_LAYOUTS_V1` header then `L` and `S` rows (app identifiers and relative frames, no titles or PIDs) | Saved named Switch Window layouts (macOS) | Lazily on first use |
| `scripts/` | Flat folder of executable files | Script Commands | At boot, or `switchblade run cmd:reload_scripts` |
| `extensions/<slug>/switchblade.toml` | Extension manifest (legacy name `manifest.toml` also read) | Tier 0 (`schema = 1`) extensions including AI `prompt` commands, and `schema = 2` plugin manifests | On summon |
| `extensions/<slug>/*.wasm` | WebAssembly 2.0 module (typically `plugin.wasm`) | `schema = 2` plugin code; sync or reinstall with `switchblade ext install` (see [PLUGINS.md](PLUGINS.md)) | On summon |
| `providers.d/*.toml` | Extension provider manifests | Pack-provided commands | On summon |
| `weather.tsv` | City on line 1, then optional `units\tF\|C` and `coords\tlat\tlon[\tlabel]` rows | Weather location and chosen temperature unit | At boot |
| `gifs/` | `.gif` files, or `gifs/*.gif` plus `gifs.tsv` (`file\ttags\tsource`) | The default GIF library (or point your per-machine `gif.tsv` at a clone of a shared GIF repo) | Each time GIF opens |
| `overrides.tsv` | `# switchblade-overrides v2` then tagged rows | Settings, pins, aliases, hotkeys, hidden items, extension switches, fallback commands | At boot — **sync with review** |

Two caveats:

- `snippets.tsv` and `weather.tsv` are the two config files most likely to contain private detail
  (personal signatures, internal URLs, the city you live in). They are safe to sync in a **private**
  repo; review them before pushing to a public one.
- `scripts/` relies on the executable bit, so use a dotfiles flow that preserves file modes (plain
  Git does; some copy-based exporters do not). `chmod +x` after applying if in doubt.

## `overrides.tsv`: sync with review

`overrides.tsv` mixes portable preferences with machine-specific bindings. Sync it if you want your
settings to follow you, but read the diff before you commit, and know which rows are personal.

| Tag | Row | Portable? |
| --- | --- | --- |
| `K` | Summon hotkey: chord slug (`cmd+space`, `opt+space`, `ctrl+space`, `cmd+shift+space`, `f13`, and so on), double-tap modifier (`double-cmd`, `double-opt`, `double-ctrl`, `double-shift`), `copilot`, or `custom` with mods and keycode | Machine-specific (depends on OS, layout, and Spotlight) |
| `KO` | Override a Windows-owned summon hotkey (`1` when on; omitted when off) | Machine-specific (Windows only) |
| `D`, `B` | Dock icon / menu bar icon | Yes |
| `MN` | Meeting reminders | Yes |
| `MM`, `ML`, `MH`, `MT`, `MK` | Menu bar meeting countdown: enabled, lead minutes before start, when to hide after start, hide titles, only meetings with join links | Yes |
| `C`, `AP` | Accent preset index, appearance mode | Yes |
| `N`, `Y` | App icon finish, Thread variant | Yes |
| `Z` | UI scale | Yes |
| `DC` | Default currency (ISO fiat code for conversions without a target) | Yes |
| `CH` | Record calculator history (`0` when off; omitted when on) | Yes |
| `ET` | Default emoji skin tone (`light`, `medium-light`, `medium`, `medium-dark`, `dark`) | Yes |
| `Q`, `QW` | Snippet auto-expand (macOS, Windows) | Yes |
| `CT` | `⌘Tab` window switcher | Yes |
| `HK` | Hyperkey: on, which key, Shift, what a quick tap sends | Yes (macOS and Windows) |
| `HV` | Toggle app visibility when pressing its global hotkey again | Yes between Macs (macOS only) |
| `WG`, `WA`, `WC` | Window gaps, Almost Maximize size (`60`, `70`, `80`; default `90` omitted), half-window cycling (`displays` or `none`; default `sizes` omitted) | Yes |
| `XE` | Switched-off extension packs and commands | Yes |
| `FB` | Fallback commands, in order | Yes |
| `FS` | Files and folders in Root search (`0` when off; Search Files still shows them) | Yes |
| `SP` | Index executables on `$PATH` as Script Commands (`1` when on; omitted when off; user scripts in `scripts/` always load) | Yes between Linux machines (Linux only) |
| `S` | Screen-share privacy | Yes |
| `U` | Auto-updates | Machine-specific (a shared Mac may want this on) |
| `V`, `CS`, `IS`, `LP`, `R`, `M`, `MB`, `E` | Clipboard enabled, clipboard in Root search, ignore secrets (`0` when off), link previews, retention, max items, max storage size (preset index), Return action | Yes |
| `CE` | Encrypt clipboard history at rest (`1` when on; omitted when off) | Machine-specific (requires a local OS secret store key; enable per machine) |
| `F`, `L`, `T`, `G` | Panel startup and Labs toggles (compact panel, expand spring, hide row types, inline ghost; legacy `GM` is ignored on read and no longer written) | Yes |
| `W` | Onboarding completed | Machine-specific (a fresh Mac should see the tour) |
| `CO` | Contacts view opened once (no contact data is stored) | Machine-specific |
| `SG` | Search Screenshots grid view (`1` for grid, omitted for list) | Yes between Macs (macOS only) |
| `P` | Pinned items (`app:`, `cmd:`, `file:`, …) | Partly — paths differ per machine |
| `A` | Aliases (1..16 lowercase bytes) | Partly — `app:` and `file:` keys hold paths |
| `X` | Hidden apps and excluded file/folder paths (folders exclude descendants recursively) | Partly |
| `H` | Global hotkeys: `mods`, **macOS virtual keycode**, label | macOS-specific, and `app:` paths inside are absolute |
| `I`, `J` | Clipboard-ignored app identifiers and text patterns | Machine-specific |
| `FI` | Extra folders indexed for file search alongside home (`~/` or absolute, not `/` or the system drive root like `C:\`) | Partly — `~/` paths are portable; absolute paths differ per machine |
| `FG` | File-search ignore glob patterns (separate from Clipboard `J` rows) | Yes (unless anchored to an absolute path) |

Notes:

- `H` rows encode a hardware keycode and the chord's glyph label, so they are not interchangeable
  between macOS and Linux. On Linux, bind chords in your compositor instead.
- `XE` and `FB` rows name extension commands and quicklinks by key; a machine without that pack or
  quicklink keeps the row, and it has no effect there.
- A running app rewrites the whole file from memory whenever you toggle a setting, pin an item, or
  change a hotkey. **Never edit or pull `overrides.tsv` while Switchblade is running.**

## Never sync

### Secrets

| File | Why |
| --- | --- |
| `~/.config/switchblade/gif.tsv` | GIF settings (`library`, `max_kb`, `provider`, `klipy_key`, `giphy_key`, tab-separated, written `0600`). Stores `klipy_key` and `giphy_key` API keys in plain text |
| `gif.tsv.tmp.*` | Atomic-write staging file; may hold GIF API keys mid-write |

Configure `gif.tsv` per machine as well, and keep it gitignored even
if you only set `library` and `max_kb` today so adding a Klipy or Giphy API key later cannot leak it.

### Private local state

Everything under `~/.local/share/switchblade` is private by design — `0600` files in a `0700`
directory — and all of it is off-limits:

| File | Why syncing it is a bad idea |
| --- | --- |
| `clipboard.tsv` | Full clipboard history: copied text, rich text, OCR text, link-preview metadata, tokens, links, code. Password-manager app identifiers are skipped by default, but plenty of secrets are copied outside one. When **Encrypt Clipboard History** (`clipboard.encrypt`) is on, stored as an AES-256-GCM `SBCE1` envelope using a 32-byte key in the local OS secret store |
| `clip-images/` | Screenshots and images captured from the clipboard (also stored as AES-256-GCM `SBCE1` envelopes when `clipboard.encrypt` is on) |
| `usage.tsv` | Launch frecency **and the search queries you typed** (query affinity) |
| `weather-cache.tsv` | Cached forecast payload and coordinates |
| `calc-history.tsv` | Calculator history: what you computed |
| `rates-cache.tsv` | Cached currency and crypto rates |
| `price-cache.tsv` | Last successful equity price for the Price widget |
| `translator.tsv` | The Translator's last source and target languages, plus the optional `apple-on-device` policy |
| `hyperkey-restore.json` | The undo for a live Caps Lock remap, replayed after a crash; on another machine it would restore the wrong thing |
| `scratchpad.md` | Persistent quick-note scratchpad text (private `0600` user note) |
| `last-seen-version` | Last launched Switchblade version, used to decide whether to show the What's New notice on upgrade |
| `rollout-seed` | Per-install `0..99` auto-update rollout bucket |
| `timers.tsv` | Live countdown state, including what each timer was for |
| `audio-ignored.tsv` | Ignored audio devices, stored as opaque UID hashes for this machine's hardware |
| `plugin-<slug>.secrets` | Scoped secret store for `schema = 2` WebAssembly plugins (atomic `0600` file, not yet in the OS keychain) |
| `plugin-<slug>.kv` | Per-plugin key-value store for `schema = 2` WebAssembly plugins |
| `plugin-<slug>.log` | Per-plugin runtime logs for `schema = 2` WebAssembly plugins |
| `catalog.tsv` | Machine-local app scan cache with absolute app paths |
| `control.sock` | Live Unix control socket (`0600`) and its `*.tmp.*` staging files |
| `*.tmp.*` | Atomic-rename staging files for any of the above |

When **Encrypt Clipboard History** is enabled, the 32-byte master key lives only in the local OS
secret store (macOS Keychain, Windows Credential Manager, or Linux Secret Service via `libsecret`,
under service `anomaly.switchblade.clipboard`, scoped per custom `SWITCHBLADE_HOME`). Encrypted
`clipboard.tsv` and `clip-images/` files cannot be decrypted on another machine or from a backup
without that key; if the key is missing or locked, Switchblade leaves the encrypted files intact and
locked without falling back to plaintext. Turning encryption off rewrites the files to plaintext
only while unlocked and keeps the key in the OS secret store so older encrypted backups on the same
machine stay readable (and re-enabling reuses it). While encryption is on, Quick Look on clipboard
images and background OCR on newly captured images are skipped so no plaintext temporary files are
written to disk; existing OCR text remains encrypted inside `clipboard.tsv`.

`switchblade ext remove <slug> --purge` deletes a plugin's `.kv`, `.secrets`, and `.log` files along
with its directory under `extensions/`.

### Disposable caches

| Path | Why |
| --- | --- |
| `~/.cache/switchblade/link-previews/` | Fetched URL preview images (cleared and skipped while `clipboard.encrypt` is on; metadata stays encrypted inside `clipboard.tsv`) |
| `~/.cache/switchblade/media-art/` | Now Playing artwork |
| `~/.cache/switchblade/gif-work/` | Temporary GIF processing directories |

The dev loop can also write `dev-session.tsv` at the root of a custom `SWITCHBLADE_HOME` (or at
`--dev-session PATH`): a snapshot of the panel's UI state used to survive reloads. It is a dev
artifact, never configuration.

None of these are needed to rebuild a machine; deleting them costs a refetch.

## A `.gitignore` for `~/.config/switchblade`

```gitignore
# Secrets and atomic-write staging files — never commit
gif.tsv
gif.tsv.tmp.*
*.tmp.*
.DS_Store

# Uncomment in a public dotfiles repo if you want to keep machine paths and your city private
# overrides.tsv
# weather.tsv

# Optional: snippets often contain personal signatures or internal URLs
# snippets.tsv
```

## Dotfiles tooling rules

### Symlinks are refused

Switchblade deliberately will not follow symlinked configuration where following one would let
another process change what it executes or trusts:

- `extensions/<slug>` entries that are symlinks are skipped, and `providers.d/*.toml` symlinks are
  skipped. Extension manifests are opened with `O_NOFOLLOW`, so a symlinked manifest fails with
  `ext.trust.unreadable`. Symlinked `.wasm` modules are also refused, and `switchblade ext install`
  and `ext remove` refuse a symlinked `extensions/` or `extensions/<slug>` directory.

So **do not** use a per-file symlink manager (GNU Stow per-file links, Nix Home Manager
`xdg.configFile` pointing into `/nix/store`) for `extensions/` or `providers.d/`. Materialize real
files there instead: a Git checkout directly in `~/.config/switchblade`, a bare-repo worktree
(`yadm`), `chezmoi`, or a single directory-level symlink of `~/.config/switchblade` into your repo
with real subdirectories and regular files inside. That one link is enough: Switchblade writes its own config files inside it normally.

`scripts/` tolerates symlinks, but many dotfiles managers convert the executable bit poorly; verify
with `ls -l` after applying.

### Permissions that are checked

- Extension manifests must be regular files owned by you (or root), not world-writable, and not
  group-writable by a group you are not in — `0644` or `0600` both pass.
- An extension's `argv` executable must have no group/world write bits: `0755` or `0700` passes,
  `0775` fails.
- Script Commands must be regular files with the executable bit.
- A `0600` manifest for a pack carrying a secret is a good default; the file is read-only to
  Switchblade either way.

## Pulling changes on a second machine

| What changed | What to do |
| --- | --- |
| `quicklinks.tsv`, `snippets.tsv`, `theme.toml`, `extensions/`, `providers.d/` | Nothing (reloaded on the next summon) |
| `scripts/` | `switchblade run cmd:reload_scripts` (or restart) |
| `overrides.tsv`, `widgets.tsv`, `glass*.tsv`, `window-layouts.tsv`, `weather.tsv`, `emoji-combos.tsv`, `emoji-favorites.tsv` | `switchblade quit` first, then pull, then relaunch |

The boot-only files are held in memory from launch, so pulling them under a running app either does
nothing or gets overwritten the next time the app saves. Quitting first avoids both.

## Verify after syncing

```sh
switchblade ext validate ~/.config/switchblade/extensions/<slug>/switchblade.toml --json
switchblade ext list --json
switchblade status
switchblade quicklinks list
switchblade snippets list
```

`ext validate` reports parse diagnostics with line numbers; `ext list --json` shows every command
the packs contributed; `switchblade status` prints counts so a sync that silently dropped rows is visible.

## Checklist

- [ ] `gif.tsv` is gitignored and set per machine.
- [ ] `~/.local/share/switchblade` (including `plugin-*.secrets`) and `~/.cache/switchblade` are outside the repo entirely.
- [ ] `extensions/` and `providers.d/` contain real files, not per-file symlinks.
- [ ] `scripts/` files are executable in Git (`100755`).
- [ ] `overrides.tsv` was reviewed for absolute paths, keycodes and pins.
- [ ] Pulling boot-only files happens with Switchblade quit.
