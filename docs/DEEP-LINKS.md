# Deep links (`switchblade://`)

Switchblade registers the `switchblade://` URL scheme so hotkey tools (Hammerspoon, Karabiner),
Apple Shortcuts, and scripts can open views and trigger built-in commands by stable ID without
relying on fuzzy search ranking.

## Routes

```text
switchblade://search[?q=<text>]
switchblade://mode/<view>[?q=<text>]
switchblade://mode/settings[?tab=<section>]
switchblade://command/<id>
```

Examples:

```sh
# macOS
open "switchblade://search?q=20%25%20off%20150"
open "switchblade://mode/emoji"
open "switchblade://mode/clipboard?q=invoice"
open "switchblade://mode/settings?tab=hotkeys"

# Run a background command without stealing focus from the frontmost app
open -g "switchblade://command/window_maximize"
open -g "switchblade://command/window_left_half"
open -g "switchblade://command/dark_mode"

# Linux (forwards to the running daemon over control.sock, or starts Switchblade)
xdg-open "switchblade://mode/emoji"
switchblade "switchblade://command/window_maximize"
```

```powershell
# Windows (installer registers HKCU\Software\Classes\switchblade; forwards to the running instance, or starts Switchblade)
Start-Process "switchblade://mode/emoji"
switchblade "switchblade://command/window_maximize"
```

## Discovering IDs

List every supported view, built-in command ID, policy, and Settings tab for your platform as JSON
(works whether or not Switchblade is running):

```sh
switchblade commands
```

Command IDs match Switchblade's canonical `cmd:<id>` slugs with the `cmd:` prefix removed (for
example, `cmd:window_maximize` is `switchblade://command/window_maximize`). View names match
`--mode` and `switchblade mode`.

You can also send a URL to a running instance directly and read the JSON outcome:

```sh
switchblade open "switchblade://mode/emoji"
```

## Parsing rules

- **Encoding:** query values use RFC 3986 percent-encoding. Encode spaces as `%20` and `#` as `%23`.
  `+` stays literal so calculator and search queries like `?q=2+2` and `?q=c++` work as typed.
- **Case:** the scheme, route, view name, and command ID are ASCII case-insensitive.
- **Strictness:** URLs are capped at 4096 bytes (`q` at 1024 decoded bytes). Raw whitespace,
  control characters (raw or percent-encoded), invalid `%` escapes, invalid UTF-8, fragments (`#`),
  unknown or duplicate query parameters, and extra path segments are rejected. A single trailing
  slash is allowed.
- **Dev builds:** `Switchblade Dev.app` (`./scripts/build.sh --dev`) registers `switchblade-dev://`
  instead of `switchblade://` so it never takes over your production handler.

## Security model

Any webpage, email, or chat message can open a `switchblade://` link, so Switchblade treats every
URL as untrusted and classifies every view and built-in command with a fail-closed policy:

| Policy | Behavior | Examples |
| --- | --- | --- |
| `open` | Shows the panel on that view or empty editor. Pre-filled `?q=` text is never auto-submitted and does not trigger HTTP, AI, or plugin requests. | `mode/emoji`, `mode/clipboard`, `mode/camera`, `command/search_files`, `command/paste_deck` |
| `run` | Runs immediately without showing the panel or activating Switchblade (preserving frontmost app focus with `open -g`). Only non-destructive, reversible commands with no clipboard write or external launch. | Window tiling (`window_maximize`, `window_left_half`, …), `dark_mode`, `show_desktop`, `hide_other_apps`, `unhide_apps`, `keep_awake`, `hidden_files`, `confetti`, audio volume/mute/device cycling, media playback, `reindex_files`, `reload_apps` |
| `stage` | Opens Root with the command selected and asks you to press Return. Never executes silently and never pre-arms two-step confirmation, so opening the link repeatedly cannot run it. | `sleep`, `sleep_displays`, `lock_screen`, `screen_saver`, `restart`, `shut_down`, `log_out`, `empty_trash`, `eject_disks`, `quit_frontmost_app`, `restart_frontmost_app`, `quit`, `mic_mute`, `dismiss_notifications`, `pick_color`, `screen_ocr`, `media_copy`, `copy_latest_download`, `join_next_meeting`, hotkey/dock/menu-bar toggles |
| `deny` | Refused outright. | `update_install`, `open_latest_download`, `quit-all-apps`, `quit-all-other-apps`, `mode/plugin`, `mode/uninstall` |

User scripts, extensions, WebAssembly plugins, quicklinks, and arbitrary shell commands cannot be
run from `switchblade://`.

For unattended power, lock, or destructive commands from a trusted local script or hotkey tool, use
`switchblade run` over the local same-user control socket instead:

```sh
switchblade run cmd:sleep
switchblade run cmd:lock_screen
```

## Focus preservation on macOS

Use `open -g` for background commands such as window management. Switchblade does not activate
itself when receiving a URL event; it only shows the panel for `open` and `stage` links (or to
show the Accessibility prompt if window management lacks permission). Running `open` without `-g`
asks macOS itself to bring Switchblade forward.
