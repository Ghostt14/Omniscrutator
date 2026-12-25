# Omniscrutator

A fast, light launcher for Windows: Everything file search, calculator, web
search in your default browser and clipboard history — in one small native
window.

Rewritten from scratch in Rust with plain Win32 + GDI+ (no egui, no wgpu, no
WebView). One `omniscrutator.exe` of a few MB; idle means "hidden in the
tray", so it uses almost no RAM or CPU until you press the hotkey.

## Features

- **File search with Everything** — talks to a running [Everything](https://www.voidtools.com/)
  directly over its window-message IPC (`EVERYTHING_TASKBAR_NOTIFICATION` +
  `WM_COPYDATA`). **No `Everything64.dll` is needed** and no SDK download.
  - Falls back to `es.exe` if it is installed, then to a small built-in
    Start Menu app index, so apps still open when Everything is not running.
- **Math** — type `2*(3+4)`, `sqrt(2)`, `12%7`, `2^10` … and press Enter to
  copy the result.
- **Web search** — every search also offers "Search the web for …" (Bing),
  opened in your default browser.
- **Clipboard history** — records copied text, links, files and images
  (PNG or DIB saved as PNG). Deduplicates, caps the size, respects
  `ExcludeClipboardContentFromMonitorProcessing` / `CanIncludeInClipboardHistory`,
  and ignores copies that Omniscrutator itself makes.
- **Preview pane** — press `Tab` to show a preview to the right of the
  results: image thumbnails, file path and size, clipboard text or image, with
  clickable action buttons. `Ctrl+Enter` copies the file path (or clip
  content), `Ctrl+E` shows the file in File Explorer.
- **Tray icon** with menu, single instance, optional Start with Windows.
- **Settings page** (gear icon): change the two global hotkeys by pressing
  keys, toggle clipboard history, clear it, change history size and result
  count, see Everything connection status.

## Keys

| Key | Action |
| --- | --- |
| `Alt+Space` | Show / hide the launcher (configurable) |
| `Alt+Shift+Space` | Show / hide clipboard history (configurable) |
| type | Search files, apps, math, web; with an empty box it lists clipboard history |
| `↑` `↓` `PgUp` `PgDn` `Home` `End` (in the box) | Move selection / edit text |
| `Enter` | Open file/command, copy math result or clipboard item |
| `Ctrl+Enter` | Copy file path / link / clip content |
| `Ctrl+E` | Show the file in File Explorer (opens links) |
| `Tab` | Toggle the preview pane |
| `Ctrl+Delete` | Remove the selected clipboard item |
| `Ctrl+V` | Paste text into the search box (single line) |
| `Esc` | Close, or go back from Settings |

Mouse works too: click a row to run it, hover to select, right-click the tray
icon for the menu.

## Data

Everything is stored in `%LOCALAPPDATA%\Omniscrutator\`:

- `settings.json` — hotkeys and options
- `clipboard.json` — clipboard history
- `clip\clip_<id>.png` — copies of images that were on the clipboard

## Build

Requirements: Rust (stable) and the MSVC toolchain on Windows.

```powershell
cargo build --release
```

The binary is `target\release\omniscrutator.exe`. It runs from any folder
(single exe, assets and fonts are embedded).

Cross-check from Linux: `cargo check --target x86_64-pc-windows-msvc`
(`rustup target add x86_64-pc-windows-msvc`).

On non-Windows hosts only the platform-independent modules (search protocol,
ranking, clipboard model, settings, math) are compiled and tested:

```bash
cargo test
```

## Status and limits

- The search protocol encoders/parsers follow the public Everything IPC header
  (`Everything_IPC.h`) and are covered by unit tests, but the app has not been
  run on a Windows machine in this workspace: window behaviour, GDI+ drawing,
  clipboard capture and the Everything handshake are checked by compilation
  only. Test it on Windows and report what does not work.
- Everything v2 queries are tried first, then v1 queries; both require
  Everything 1.4.1 or newer to be running.
- Start with Windows writes `HKCU\Software\Microsoft\Windows\CurrentVersion\Run\Omniscrutator`.
