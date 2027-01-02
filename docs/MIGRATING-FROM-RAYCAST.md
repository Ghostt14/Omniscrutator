# Migrating from Raycast or Alfred

On macOS, search for **Import from Raycast or Alfred** in Switchblade. Choose a single export:

- In Raycast, run **Export Snippets** or **Export Quicklinks** and select the resulting JSON file,
  or choose a Raycast 2.x `.rayconfig` backup from **Export Settings & Data** (up to 8 MiB
  compressed / 16 MiB decompressed). For an encrypted Raycast 2.x backup, Switchblade prompts for
  your passphrase, decrypts it in memory without saving the passphrase or decrypted archive, and
  lets you review before writing. Legacy encrypted Raycast 1.x `.rayconfig` backups are not
  supported; export plain JSON from Raycast instead.
- In Alfred, export a snippet collection and select its `.alfredsnippets` file.

Review the names, keywords and previews. Switchblade shows why it will skip a row, including
keyword conflicts and unsupported placeholders. It suggests keywords for Quicklinks that have
none and preserves named browsers such as Safari. The importer skips app paths and links
outside HTTP and HTTPS. You can add local paths and app-scheme links, or choose an installed app,
in the Quicklink editor (or via Phase D).
A snippet with a keyword that starts or ends in whitespace is skipped so it won't expand
before you finish typing. Alfred snippets with automatic expansion turned off import without
a keyword. Automatic snippet expansion, if enabled, applies to eligible imported keywords too.

**Cancel** leaves your lists unchanged. **Import** appends the ready entries. To reverse the
latest batch before quitting or importing another file, open **Snippets** or **Quicklinks** and
choose **⌘K → Undo Last Import**. An intervening edit to that file blocks undo so you keep the edit.

You can also start from the ⌘K menu in Snippets, Quicklinks, or Clipboard (for a clipboard-only
import from a Raycast 2.x `.rayconfig`), or run `switchblade import backup.rayconfig --clipboard-only --password-stdin --dry-run`
from a terminal (drop `--dry-run` to apply). Clipboard import preserves pins, copy timestamps, text,
links, and existing local PNG image references (with OCR text when present), deduplicates without
removing existing pins, and warns when current retention or item/storage limits will drop older
unpinned clips. Missing image files, non-PNG images, and copied-file entries are skipped and counted;
source app metadata is not carried in Raycast 2.x clipboard exports, and imported PNGs reference
their existing local files rather than being copied.

The rest of this guide covers manual and agent-assisted migration, including scripts, aliases and shortcuts.

## Templates

Use `{argument name="Name"}` wherever a snippet or Quicklink should ask for text.
For example:

- Snippet: `Hi {argument name="Name"}, let’s meet {argument name="When" default="tomorrow"}.`
- Quicklink: `https://github.com/{argument name="Owner"}/{argument name="Repo"}/issues?q={query}`

Use **Tab** and **Shift-Tab** to move between fields, **Return** to submit and **Escape**
to cancel. Repeating a name reuses the answer. You can use up to three distinct names.
Fields are required unless you give them a default or add `optional`, as in
`{argument name="Note" optional}`. Use the launcher to run a snippet that asks for input;
typing its keyword in another app won't open the form.

Alfred collection prefixes and suffixes are included in active keywords. Snippets with
automatic expansion turned off import without a trigger. On macOS, the first 512 eligible
keywords can expand automatically. You can still find every snippet by name.

## What moves, and to where

| Raycast | Switchblade | Target |
| --- | --- | --- |
| Snippets (keyword + text) | Snippets | `~/.config/switchblade/snippets.tsv` or `switchblade snippets add` |
| Quicklinks | Quicklinks | `~/.config/switchblade/quicklinks.tsv` or `switchblade quicklinks add` |
| Script Commands | Script Commands | `~/.config/switchblade/scripts/` (flat, executable) |
| Command aliases | Aliases | `overrides.tsv` `A` rows, or `⌘K` → **Set Alias** |
| Command hotkeys | Global shortcuts | Settings › **Hotkeys**, `⌘K` → **Configure Hotkey**, or `overrides.tsv` `H` rows |
| Summon hotkey | Summon chord | Settings › **Hotkeys**, `switchblade config set summon_hotkey <chord>`, or `overrides.tsv` `K` row |
| Toggle app visibility | Toggle App Visibility (macOS, off by default) | Settings › **Hotkeys**, or `switchblade config set hotkey_toggle_visibility true` |
| Hyper Key | Hyperkey (macOS, Windows) | Settings › Hotkeys › **Hyperkey** |
| Fallback commands | Fallback Commands | Settings › Search › **Fallback Commands** |
| Clipboard history | Built in: `⌘⇧V` | Import from a Raycast 2.x `.rayconfig` via Clipboard **⌘K → Import Clipboard History…** or `switchblade import <file> --clipboard-only --password-stdin` (pinned/unpinned text, links, and existing local PNGs; Raycast 1.x exports do not include clipboard history) |
| File search actions | Built in (includes **Paste File** and **Copy Name** in `⌘K` on file and folder results) | Nothing to migrate |
| Search Screenshots | Built in (macOS; includes **Move to Trash**, `⌘⌫`) | Nothing to migrate |
| Emoji picker | Built in: `⌘⇧E` | Nothing to migrate |
| Calculator / conversions | Built into Root search | Nothing to migrate |
| Window management | Built in (macOS, Windows; Linux on X11, Hyprland or sway) | Rebind its hotkeys |
| Reset window position | **Reset Switchblade Window Position** | Nothing to migrate |
| Translate, System Monitor, Contacts, Search Menu Items, Bluetooth | Built in (the last three on macOS, Windows; on Windows, Bluetooth shows paired devices and battery only, with no connect or disconnect) | Nothing to migrate |
| Cloud Sync | Dotfiles | See [SYNC.md](SYNC.md) |
| Store extensions | No equivalent | Rebuild as a Script Command, extension pack, or WebAssembly plugin, or keep Raycast for it |

A Raycast **store extension** (TypeScript) cannot be converted mechanically. If you cannot live
without one, port its commands into a Tier 0 Switchblade extension manifest (`switchblade.toml`),
build a `schema = 2` WebAssembly plugin ([PLUGINS.md](PLUGINS.md)), or wrap its CLI in a Script
Command. Treat that as new work, not migration.

## Step 0 — Export from Raycast

Do this yourself; it takes about a minute.

1. **Snippets** — run Raycast's **Export Snippets** command. It saves a plain JSON file (by default
   into `~/Downloads`) shaped roughly like:

   ```json
   [{ "name": "Email Sign-off", "text": "Thanks,\nAlex", "keyword": ";sig" }]
   ```

2. **Quicklinks** — run **Export Quicklinks**. Again plain JSON, roughly:

   ```json
   [{ "name": "Linear", "link": "https://linear.app/acme/search?q={Query}", "icon": "linear" }]
   ```

   Inspect the actual keys before trusting them; Raycast has changed export field names between
   versions. The agent should read the files, not assume.

3. **Script Commands** — note every folder listed under Raycast **Settings → Extensions → Script
   Commands**. Those folders are the scripts.

4. **Aliases and hotkeys** — Raycast has no export for these. Either screenshot/paste the lists from
   **Settings → Extensions**, or let the agent ask you for them one by one. Each entry needs: the
   Raycast command or app it is bound to, the alias text, and the chord (`⌘⇧L`, `⌥⌘A`, …).

5. **Clipboard history and full backups (optional).** Run Raycast's **Export Settings & Data** to
   save a Raycast 2.x `.rayconfig` backup (plain or passphrase-encrypted, up to 8 MiB compressed /
   16 MiB decompressed). Switchblade imports snippets, quicklinks, and clipboard history from it
   (see above). It records script *directory paths*, not the script files, so still copy your
   Script Command folders from item 3. Legacy encrypted Raycast 1.x `.rayconfig` backups are not
   supported; export plain JSON instead.

6. **Skip the `ray` CLI.** It is for developing TypeScript Store extensions (`build`, `develop`,
   `lint`, `publish`, `migrate`). It does not export snippets, quicklinks, aliases, hotkeys, or
   scripts.

## Step 1 — Hand an agent this prompt

```text
You are migrating my Raycast setup to Switchblade. Read docs/MIGRATING-FROM-RAYCAST.md in the
Switchblade repository and follow its protocol exactly.

My exports:
  - Snippets:   ~/Downloads/raycast-snippets.json
  - Quicklinks: ~/Downloads/raycast-quicklinks.json
  - Scripts:    ~/Developer/raycast-scripts/        (and any other Script Command folders below)

Ask me for aliases and hotkeys before Phase F. Do not invent keys or chords, do not run anything
against --demo or --headless-daemon, and quit Switchblade before you touch overrides.tsv.

When you are done, print the skipped/degraded report from the end of that document.
```

## Step 2 — The protocol

Order matters. Phases C–E can write config while Switchblade is stopped; Phase F *must* happen
while it is stopped; Phase G checks the result.

### Phase A — Discover exact keys, then quit

Switchblade identifies rows by a stable `key`, and aliases and hotkeys bind to that key, not to a
title. Find the keys first, with Switchblade running:

```sh
switchblade search "safari"        # JSON rows: {kind,title,subtitle,url,copy_text,key}
switchblade search "snippets"
```

Use `search`, never `run`: `switchblade run "Safari"` would actually launch something.

When Switchblade is not running, `switchblade search` still answers from the config files, but only over
built-in commands, quicklinks and snippets: no apps, scripts, extension commands, System Settings
panes or aliases. Search for those keys before you quit.

Then stop the app:

```sh
switchblade quit
switchblade status            # expect "running":false
```

If Switchblade is already stopped, `switchblade quit` changes nothing: it prints
`{"ok":false,"error":"Switchblade is not running — …"}` and exits 1.

With no `--socket` flag and no running app, the `switchblade` CLI falls back to **offline mode**: it
reads and writes `~/.config/switchblade` directly. That is what makes bulk migration possible
without the GUI. Two rules:

- Never point `--socket` at anything for migration; an explicit socket disables the offline
  fallback and the call fails.
- Never migrate against `--demo` or `--headless-daemon`. Those daemons accept mutations, reply
  `{"ok":true}`, and persist nothing because they are not live.

### Phase B — Seed `snippets.tsv` before adding anything

On a first launch with no `snippets.tsv`, Switchblade loads six demo snippets (`;date`,
`;standup`, `;sig`, `;bug`, `;meet`, `;due`), and the first offline `snippets add` writes them
to disk alongside your data. Prevent that:

```sh
mkdir -p ~/.config/switchblade
[ -f ~/.config/switchblade/snippets.tsv ] || printf 'SWITCHBLADE_SNIPPETS_V1\n' > ~/.config/switchblade/snippets.tsv
```

### Phase C — Snippets

**In the launcher**, run **Create Snippet** or press ⌘N in Snippets. Select a snippet and
press ⌘E to edit its unexpanded text. Name and text are required; the keyword and symbol are
optional. Click a placeholder to insert it, use ⇧↵ for a new line, ↵ to save or Esc to cancel.
**New from Clipboard** in Snippets’ ⌘K menu and **Save as Snippet** in Clipboard open the same form.

**Through the control CLI** for single-line snippets without tabs:

```sh
switchblade snippets add ";sig" "Email Sign-off" "Thanks so much,"
switchblade snippets list
```

The `content` argument is everything from the fourth token on, joined with single spaces. That is
fine for one-liners; for multi-line or tab-containing content send raw JSON with `switchblade ctl` (single-quote the whole
request so the shell leaves the escapes alone) or call MCP `switchblade_snippets_add`:

```sh
switchblade ctl '{"op":"snippets.add","keyword":";sig","name":"Email Sign-off","content":"Thanks so much,\n\nAlex"}'
switchblade ctl '{"op":"snippets.add","name":"Standup","content":"Yesterday:\n-\n\nToday:\n-\n\nBlockers:\n- None"}'
```

An empty or missing `keyword` makes Switchblade generate `;` + the first word (up to 12 characters,
lowercased), so a Raycast snippet with no keyword still lands as something you can type.

**Or rewrite `snippets.tsv` wholesale**, which is faster for dozens of snippets:

```text
SWITCHBLADE_SNIPPETS_V1
# keyword<TAB>name<TAB>symbol<TAB>content
;sig<TAB>Email Sign-off<TAB>signature<TAB>Thanks,\n\nAlex
```

- Four columns: `keyword`, `name`, `symbol`, `content`.
- Empty `symbol` becomes `text.quote`; valid SF Symbol names look best.
- Escape `\`, tab, LF and CR as `\\`, `\t`, `\n`, `\r` in **every** column.
- A row without a name is dropped. Lines starting with `#` are comments.
- Raw tabs left inside `content` are tolerated and kept as tabs.

**Placeholders.** The launcher recognizes the following tokens. Unknown tokens stay literal
in manually entered snippets. The importer flags unsupported placeholders for review.

| Raycast | Switchblade | Notes |
| --- | --- | --- |
| `{date}` | `{date}` | `yyyy-MM-dd` |
| `{time}` | `{time}` | `HH:mm`, 24-hour |
| `{day}` | `{day}` | Weekday name (`EEEE`) |
| `{datetime}` | `{date} {time}` | Rewrite it |
| `{date format="…"}`, `{time format="…"}` | Same | Unicode (UTS #35) pattern letters `y M d E H h m s a`; quote text with `'…'` |
| `{date offset="+3d"}` | Same | `+`/`-`, 1–6 digits, then `m`, `h`, `d`, `w`, `M` (months) or `y`, case-sensitive; quotes optional; combines with `format` |
| `{clipboard}` | `{clipboard}` | Latest clip only: `{clipboard offset=1}` stays literal, so report it |
| `{selection}` | `{selection}` | Text selected in the frontmost app, empty if none |
| `{cursor}` | `{cursor}` | The caret lands there after expansion; only the first one counts |
| `{uuid}` | *(delete)* | Keep Raycast for generated values |
| `{argument name="…"}` | Same | Prompts on use. Give anonymous arguments a name before importing. |
| `{snippet name="…"}` | *(inline the text)* | Expansion is one level deep |

Auto-expansion of typed keywords is on by default (`Q` in `overrides.tsv`), needs macOS
Accessibility permission, and accepts keywords of 2–32 UTF-16 code units. Short keywords still work
when searched in Root or the Snippets view.

### Phase D — Quicklinks

```sh
switchblade quicklinks add "lin" "https://linear.app/acme/search?q={query}" --name "Linear" --symbol "link"
switchblade quicklinks add "fig" "https://www.figma.com/files/search?q={query}" --name "Figma" --app "Google Chrome"
switchblade quicklinks list
switchblade quicklinks remove "x"       # writes a "-x" removal for a built-in
```

Bulk equivalent, `~/.config/switchblade/quicklinks.tsv`:

```text
# keyword<TAB>name<TAB>url<TAB>optional SF Symbol<TAB>optional app
# -keyword on its own line removes a built-in: this drops the X shortcut…
-x
# …this adds a Linear search…
lin<TAB>Linear<TAB>https://linear.app/acme/search?q={query}<TAB>link
# …and this one always opens in Chrome (leave the symbol column empty for the default globe)
fig<TAB>Figma<TAB>https://www.figma.com/files/search?q={query}<TAB><TAB>Google Chrome
```

The file is a *diff* over the ten built-ins — `g`, `gh`, `yt`, `map`, `wiki`, `mdn`, `npm`,
`rs`, `so`, `x` — so only new or changed links need a row, and `-keyword` removes one of those
ten. Removing something you added yourself just drops its row. In the file an unknown `-keyword`
is silently ignored; `switchblade quicklinks remove` for a keyword in neither list fails with
`quicklink not found`. A `-` line carries no other columns, and comments are full lines only: a
trailing `# note` on a data row is not a comment and lands in that row's last column (the symbol or
the app).

Conversion rules:

- `http://` and `https://` URLs, plain local file and folder paths, and safe app URL schemes are
  all allowed when added with `switchblade quicklinks add`, in `quicklinks.tsv`, or in the
  Quicklink editor (only the file importer skips links outside HTTP and HTTPS).
  - **Local paths:** `~`, `~/...`, and POSIX `/...` (not `//...`), plus `~\...`, `C:\...`, `C:/...`,
    and `\\server\share` on Windows. Relative paths and `file://` URLs are rejected; rewrite a
    `file://` URL as a plain path.
  - **App URL schemes:** `mailto:`, `tel:`, `shortcuts://`, `raycast://`, and other custom RFC 3986
    schemes (2 to 64 characters, non-empty body, no spaces or control characters, under 4,096
    bytes).
  - **Blocked schemes:** `file:`, script/code-execution and browser-internal schemes (such as
    `javascript:`, `data:`, `vbscript:`, `applescript:`, `osascript:`, `cmd:`, `powershell:`,
    `shell:`, `blob:`, `about:`, `jar:`, `jnlp:`, `chrome:`, `ms-*`, and `microsoft-edge*`),
    remote-access and network-mount schemes (such as `ssh:`, `sftp:`, `ftp:`, `smb:`, `cifs:`,
    `afp:`, `nfs:`, `dav:`, `vnc:`, `rdp:`, `telnet:`, and `ldap:`), and `switchblade:` /
    `switchblade-runas:`. Skip those and suggest a Script Command instead.
- Raycast's "open with" app becomes the fifth column (`--app` in `switchblade quicklinks add`): an app name or path such as
  `Safari`, `Firefox` or `/Applications/Arc.app` (on Linux, a desktop file name). It cannot start
  with `-`. A blank app uses the default browser or app for the target.
- A keyword is required, cannot contain spaces, and cannot start with `-` or `#`.
- The keyword is what you type. A Raycast alias on a quicklink becomes its keyword, or an `A` row
  for `ql:<keyword>` (Phase F) when you want both.
- Use `{query}` for Raycast's `{Query}` and anonymous `{argument}`. Keep named fields in the
  path and query string. Switchblade percent-encodes each answer for URLs and substitutes it
  literally for local file paths. If you combine them, enter the search query first, then fill in
  the named fields.
- Search shortcuts you built in Raycast become ordinary quicklink rows here. Add or remove rows
  rather than looking for a separate settings screen.

### Phase E — Script Commands

Copy the scripts into the flat folder and make them executable:

```sh
mkdir -p ~/.config/switchblade/scripts
cp ~/Developer/raycast-scripts/*.sh ~/.config/switchblade/scripts/
chmod +x ~/.config/switchblade/scripts/*
```

Scanner rules, so flatten accordingly:

- The scan is **non-recursive**. Raycast category folders (`Developer/`, `Productivity/`) must be
  flattened.
- Dotfiles are skipped. Regular files only. The executable bit is required.
- Duplicate file names are de-duplicated by **lowercased filename**; two `deploy.sh` files cannot
  coexist. Rename one.
- Libraries and helper modules that are not commands should move out of `scripts/` (for example
  into `~/.config/switchblade/scripts/.lib/`, which is skipped, or outside the folder entirely).
- Headers are read from the first 30 lines / 2,048 bytes of a text file up to 256 KiB with no NUL
  bytes. That is enough for standard Raycast headers.

**Standard Raycast headers are parsed natively — no rewrite needed:**

| Header | Switchblade behaviour |
| --- | --- |
| `@raycast.title` | Row title (falls back to the file name) |
| `@raycast.description` / `subtitle` | Row subtitle |
| `@raycast.packageName`, `keywords`, `alias` | Search keywords |
| `@raycast.currentDirectoryPath` (`cwd`) | Working directory, `~` expanded |
| `@raycast.mode compact` | Default; toasts the first output line |
| `@raycast.mode inline` | Same as `compact` |
| `@raycast.mode silent` | Speaks only on failure |
| `@raycast.mode fullOutput` | Opens a scrollable monospaced output view (copy with `⌘C` / `Ctrl+C`, close with `Esc`); does not overwrite the clipboard |
| `@raycast.needsConfirmation true` | Arms a two-step `Press ↵ again to run …` confirmation before running (same 5-second window as destructive system commands) |
| `@raycast.argument1`..`argument3` | Prompts for up to three `text` or masked `password` arguments (supports `placeholder`, `optional`, `percentEncoded`, or plain text), passed directly as `$1`..`$3` (`$1` also in `$SWITCHBLADE_ARG`) |
| Dropdown arguments | Ignored |
| `@raycast.icon` / `@switchblade.icon` (and `iconDark`) | SF Symbol name or local image file path (relative to the script, `~`, or absolute): `png`, `jpg`, `jpeg`, `webp`, `gif`, plus `ico` on macOS/Windows and `icns` on macOS. Remote URLs are rejected; emoji and `.svg` fall back to `terminal.fill` |

Switchblade adds two headers of its own:

- `@switchblade.mode paste` pastes trimmed stdout into the app underneath.
- `@switchblade.input selection` (or `clipboard`) pipes the selection (falling back to the clipboard)
  or the clipboard into the script on stdin, and sets `$SWITCHBLADE_SELECTION` when text is selected.

Execution sandbox, so scripts behave differently than under Raycast:

- 15-second wall clock, `SIGTERM` then `SIGKILL`.
- 32 KiB of combined stdout/stderr is kept.
- Child environments drop `SSH_AUTH_SOCK`, `SSH_AGENT_PID`, every `OPENCODE_*` variable, and any
  variable ending in `_PASSWORD`, `_PASSWD`, `_SECRET`, `_TOKEN`, `_API_KEY`, `_APIKEY` or
  `_KEY`. A script that relied on an inherited secret must read the Keychain
  (`security find-generic-password`) or a private file instead.
- TypeScript/JavaScript commands only run if they have a `#!/usr/bin/env node` (or similar) shebang
  and are executable.

If you add or change scripts while Switchblade is running, ask it to rescan:
`switchblade run cmd:reload_scripts`.

### Phase F — Aliases and hotkeys

There is no CLI subcommand for aliases or custom per-item hotkeys, and `overrides.tsv` is read **only at
boot** (the summon hotkey and `hotkey_toggle_visibility` can be changed live with
`switchblade config set`). The app also rewrites the whole file from memory on any setting
toggle, pin, alias or hotkey change, so edit it with Switchblade quit (Phase A) or you will lose the
edit. For a handful of entries, the app's own editors are simpler: `⌘K` → **Set Alias** and `⌘K` →
**Configure Hotkey** on a Root row, with Settings › Search › **Aliases** listing aliases and
Settings › **Hotkeys** listing bound hotkeys plus unbound **Built-in Commands** marked `Unset` below
them. Filter the Hotkeys tab by name, then click an `Unset` row, press Return, or choose `⌘K` →
**Configure Hotkey** to record a chord. On a bound item, open ⌘K and choose **Edit Alias** or
**Change Hotkey**. **Delete Alias** and **Delete Hotkey** remove just that binding immediately,
including from either Settings list.

Pressing a bound view hotkey again while that view is showing hides the panel (including Search Files
and Search Screenshots). Pressing `Esc` on a view opened directly by a hotkey (once any overlays,
sub-pages, and query text are cleared) closes the panel, and the next summon opens Root. On macOS,
enable **Toggle App Visibility** in Settings › **Hotkeys** (off by default; config key
`hotkey_toggle_visibility`) to hide the frontmost app when you press its global hotkey again.

In the alias popover, Return saves, Esc cancels, and ⌘⌫ removes an existing alias. Aliases appear as
badges beside their titles in Root and in the Aliases list.

`~/.config/switchblade/overrides.tsv` keeps `# switchblade-overrides v2` on line 1. Preserve every
row you do not mean to change.

**Key formats** (what a row binds to):

| Key | Binds to |
| --- | --- |
| `app:/Applications/Safari.app` | An app by absolute `.app` path (Linux: `.desktop` path) |
| `cmd:clipboard`, `cmd:snippets`, `cmd:translate`, `cmd:window_left_half`, `cmd:window_maximize`, … | A built-in command by slug (`switchblade search` shows each one's `key`) |
| `snip:;sig` | A snippet by lowercased keyword |
| `script:deploy.sh` | A Script Command by lowercased file name |
| `ext:<pack-slug>/<command-name>` | A command from an extension pack |
| `ql:<keyword>` | A quicklink by lowercased keyword |
| `pane:<slug>`, `file:/absolute/path` | Pins; aliases only in part (below) — no hotkeys |

**Alias rows** — `A<TAB><alias><TAB><key>`:

- Each alias is trimmed and lowercased and must be 1..16 **bytes**; anything longer is silently
  dropped. An item can have multiple aliases (one `A` row per alias, or comma-separated in the
  alias popover), and each alias belongs to one item (if a later row assigns an existing alias to
  another key, that key takes it over).
- Aliases work for `app:`, `cmd:`, `snip:`, `script:`, `ext:` and `ql:` keys, the rows
  **Set Alias** offers.
- A `pane:` alias works only by hand in this file and only when it is at least two characters.
- A `file:` alias only lifts a file the search already found by its name (three or more characters
  typed), so it is no shortcut to a file. Pin the file, or alias a Script Command that opens it.

```text
A	term	app:/System/Applications/Utilities/Terminal.app
A	ip	script:local-ip.sh
A	sig	snip:;sig
```

**Hotkey rows** — `H<TAB><key><TAB><mods><TAB><mac_keycode><TAB><label>`:

- `mods` bits: `1` = `⌘`, `2` = `⇧`, `4` = `⌥`, `8` = `⌃`; `13` is ⌃⌥⌘, the Hyperkey chord. Use
  at least one of `⌘`, `⌥` or `⌃`; only F1–F20 may bind bare or with `⇧` alone. The recorder refuses
  anything else, so do not write it by hand.
- `label` is display text only; write the glyphs in `⌃⌥⌘⇧` order followed by the uppercase key,
  `Space` or the key's label below, with `✦` in place of `⌃⌥⌘` (the app rewrites `⌃⌥⌘` to `✦`).
  Raycast's Hyper Key (⌃⌥⌘⇧) chords become `mods` `15`, label `✦⇧K`; turn on Settings › Hotkeys ›
  **Hyperkey** with Shift to keep pressing them with one key.
- Hotkeys target `app:`, `cmd:`, `ql:`, `snip:`, `script:` and `ext:` only. Not panes or files.
  A hotkey on a command of a pack switched off in Settings › Extensions stays unregistered.
- macOS: up to 64 custom chords. On Linux, the built-in Summon Hotkey uses X11 or a Wayland
  `GlobalShortcuts` portal that assigns keys (`Alt+Space` by default); on Hyprland (whose portal
  does not assign keys) or when the portal is unavailable, bind a
  compositor shortcut to `switchblade --toggle` (summon), or bind custom chords to
  `switchblade run "<target>"` when the target is a built-in
  command (`cmd:clipboard`, `cmd:processes`, or its title, "Clipboard"), an extension command
  (`ext:<pack-slug>/<command-name>`), or anything a normal search ranks first — an app title, a
  script title, a snippet keyword, an alias.
- `switchblade run` and `switchblade mode` are **silent by default**: they never show a hidden panel. Add
  `--reveal` when the target needs the window, and leave it off when it does not:

  | Target | Bind | Why |
  | --- | --- | --- |
  | A built-in view (`cmd:clipboard`, `cmd:processes`, `cmd:timers`, `cmd:audio`, `cmd:weather`, `cmd:dictionary`, `cmd:settings`, `cmd:snippets`, `cmd:edit_quicklinks`) | `switchblade run "cmd:clipboard" --reveal`, or by mode name: `switchblade mode clipboard --reveal` | Without `--reveal` the view is selected inside the hidden panel, the reply says `"visible":false` and nothing opens. |
  | A script or extension command that asks for an argument | `switchblade run "Deploy" --reveal` | The argument prompt is staged in the launcher; while it is hidden there is nowhere to type. |
  | A script whose result you want to read (`compact`, the default, or `fullOutput`) | `switchblade run "Local IP" --reveal` | The result toast is drawn in the panel. Only a failure summons the panel on its own. |
  | An app, a snippet, a no-argument script you only need to run (`silent`, `paste`), a command with no view (`cmd:audio_mute`, `cmd:media_play_pause`) | `switchblade run "Safari"`, `switchblade run ";sig"`, `switchblade run "Flush DNS"`, `switchblade run "cmd:audio_mute"` | These act without the launcher. `--reveal` would only summon a panel you did not ask for. |

- `switchblade run` resolves **exact** keys only for `cmd:` and `ext:`. Any other prefixed key is
  handed to the normal search as plain text, so the row you meant is not guaranteed to win and a
  fallback command (Search Files, Define, Google, then GitHub, unless you changed them) can open instead:
  `switchblade run "script:flush-dns.sh"` tends to search the web for that literal string
  rather than run the script. Bind the title or alias instead —
  `switchblade run "Flush DNS"`. The same applies to `snip:;sig` (use `;sig`) and
  `app:/Applications/Safari.app` (use `Safari`).

On macOS the Hyperkey switch turns on only after the event tap is running and connected keyboards
report the selected remap. If it says **Not active**, check the message under Quick Press. Press
**⌘R** to retry after granting access or reconnecting a keyboard, or **Turn Off** to cancel the
saved request. Switchblade also rechecks automatically. Disabling or quitting restores the original
mapping; after a crash, the next launch checks the undo before applying your saved choice.

Example rows:

```text
H	app:/Applications/Safari.app	5	0	⌥⌘A
H	cmd:clipboard	3	9	⌘⇧V
H	script:flush-dns.sh	12	2	⌃⌥D
H	cmd:window_left_half	13	123	✦←
H	cmd:translate	0	111	F12
```

- `5` = `⌘` + `⌥`, keycode `0` = `A` → `⌥⌘A`.
- `3` = `⌘` + `⇧`, keycode `9` = `V` → `⌘⇧V`.
- `12` = `⌃` + `⌥`, keycode `2` = `D` → `⌃⌥D`.
- `13` = `⌃⌥⌘`, keycode `123` = `←` → `✦←`.
- `0` = no modifier, keycode `111` = `F12` → `F12`.

**ANSI keycodes** for `mac_keycode`:

```text
a  0     s  1     d  2     f  3     h  4     g  5     z  6     x  7
c  8     v  9     b 11     q 12     w 13     e 14     r 15     y 16
t 17     1 18     2 19     3 20     4 21     6 22     5 23     = 24
9 25     7 26     - 27     8 28     0 29     ] 30     o 31     u 32
[ 33     i 34     p 35     l 37     j 38     ' 39     k 40     ; 41
\ 42     , 43     / 44     n 45     m 46     . 47     ` 50     Space 49
```

Other keys, with their labels:

```text
← 123    → 124    ↓ 125    ↑ 126    ↵ Return 36    ⌫ Delete 51    ⌦ Forward Delete 117
Home 115    End 119    PgUp 116    PgDn 121
F1 122   F2 120   F3 99    F4 118   F5 96    F6 97    F7 98    F8 100   F9 101   F10 109
F11 103  F12 111  F13 105  F14 107  F15 113  F16 106  F17 64   F18 79   F19 80   F20 90
```

**Unsupported chords** — do not force these into `H` rows; report them so the user can pick
another chord, or record one in `⌘K` → **Configure Hotkey**: Tab, Escape, media keys, and `⌘` alone
with a reserved key. The reserved `⌘` keys are `q w h m c v x z a k p y t f r d n e s o u j g ,` and
`1`–`9`.

Press a shortcut to save it. With Hyperkey active, hold the configured key and press another
key. The star represents ⌃⌥⌘; Include Shift adds ⇧. If another Switchblade item owns the chord,
Return **replaces** its assignment. Esc cancels. Reserved or external shortcuts need a different
chord. To clear an existing shortcut in the editor, press ⌫ or click **Delete**.

Settings › **Hotkeys** keeps uninstalled apps searchable by name. **Not installed** bindings
stay saved but unregistered until the app returns at the same path. Select a row and press
⌘⌫ or choose ⌘K → **Delete Hotkey** to forget it, even while filtering.

**Summon chord:** set live or offline with `switchblade config set summon_hotkey <chord>`
(`auto`, `cmd+space`, `opt+space`, `alt+space`, `ctrl+space`, `super+space`, or a custom chord such
as `cmd+shift+space`), or write `K<TAB><chord>` in `overrides.tsv` while quit. Omit the row (or set
`auto`) for automatic selection: `⌘Space` on macOS when Spotlight does not hold it, otherwise
`⌥Space`, and `Alt+Space` on Windows and Linux.

### Phase G — Relaunch and verify

```sh
open -a Switchblade              # macOS
# switchblade --background &    # Linux

switchblade status
switchblade quicklinks list
switchblade snippets list
switchblade search "<an alias or script title>"
switchblade inspect --mode snippets
```

`inspect` returns the semantic UI tree with exact rects and an `audit_warnings` array; it is a
read-only sanity check that the Snippets/Quicklinks lists actually look right.

For an agent that speaks MCP instead of shell, register `switchblade mcp` as a stdio server (JSON-RPC
2.0, protocol `2024-11-05`). It exposes `switchblade_status`, `switchblade_search`,
`switchblade_import`, `switchblade_config_list` / `_get` / `_set` / `_reset`,
`switchblade_quicklinks_list` / `_add` / `_remove`, and `switchblade_snippets_list` / `_add` /
`_remove` (24 tools total; see [site/skill.md](../site/skill.md)). The add tools take the same
arguments as the CLI subcommands: `{"name","content","keyword"?}` and
`{"keyword","url","name"?,"symbol"?,"app"?,"orig_keyword"?}`.

## What to report

Have the agent finish with a short report, because silent loss is the failure mode:

```text
Migrated
  snippets:    <n> of <n>
  quicklinks:  <n> of <n>   (<n> new, <n> built-ins removed)
  scripts:     <n> of <n>   (<n> renamed to avoid duplicate names)
  aliases:     <n>
  hotkeys:     <n>

Skipped (with reason)
  - <raycast item>: <reason>

Needs a human
  - <raycast item>: <what is ambiguous>
```

Typical "needs a human" entries: Quicklinks with more than three named fields, Quicklinks with blocked URL schemes or relative paths, snippets with
`{uuid}` or `{clipboard offset=…}`, hotkeys on Tab, Escape or media keys, and scripts that need an inherited secret.

## Troubleshooting

- **`switchblade` says the socket cannot be reached.** The app is quit *and* you passed
  `--socket`. Drop `--socket` for offline config writes.
- **`switchblade` says "Switchblade is not running".** `run`, `quit`, `mode`, `show`,
  `inspect` and `toast` need a live app; offline mode only serves config reads/writes, a limited
  search (commands, quicklinks, snippets), status, and the active tab.
- **`snippets.tsv` suddenly has `;date`, `;standup`, `;sig`, `;bug`, `;meet` and `;due`.** The demo set was
  written because the file did not exist. Delete those rows or reseed with the header first.
- **Scripts do not appear.** Not executable, in a subfolder, a dotfile, a duplicate lowercased
  filename, or added while live without `switchblade run cmd:reload_scripts`.
- **An alias does nothing.** Longer than 16 bytes, a `key` that does not exist (check with
  `switchblade search`), or a `pane:` or `file:` key (see Phase F).
- **A hotkey does nothing.** `overrides.tsv` changed while the app was running, the chord is
  reserved by macOS, Switchblade or another app, the target type does not take hotkeys, or its
  extension is switched off. Settings › **Hotkeys** lists every chord and what else answers to it.

For which files are safe to keep in version control after the migration, read
[Syncing Settings as Dotfiles](SYNC.md).
