# Themes (`theme.toml`)

Switchblade reads optional color overrides from `~/.config/switchblade/theme.toml`
(or `$SWITCHBLADE_HOME/config/theme.toml`). When the file is absent, the built-in
dark, light, and Glass presets apply unchanged.

Custom themes are ignored in `--demo` and headless runs. They are reloaded at
launch, whenever user config reloads, and on each summon, without restarting the
app or modifying `glass.tsv`.

## Example

Every key is optional. Omitted keys inherit from the active built-in preset.
Keys may live at the top level or under `[colors]` or `[theme]`.

```toml
appearance = "dark"

surface = "#1e1e2e"
surface_elevated = "#313244"
text = "#cdd6f4"
text_muted = "#a6adc8"
accent = "#fab387"
accent_text = "#1e1e2e"
selection = "#45475a"
border = "#cdd6f429"
success = "#a6e3a1"
warning = "#f9e2af"
danger = "#f38ba8"
```

## Keys

Color values use `#RRGGBB` or `#RRGGBBAA` hex strings. With `#RRGGBB`, `surface`
keeps the active Glass preset's opacity; with `#RRGGBBAA`, the alpha byte sets
the opacity directly. Unknown keys, other TOML tables, and malformed lines or
hex values are ignored so a bad edit never breaks the UI.

| Key | Value | Applies to |
| --- | --- | --- |
| `appearance` | `"dark"` or `"light"` | Base polarity and built-in Glass preset form (otherwise derived from `surface` or Settings) |
| `follow_omarchy` | `true` or `false` | Linux only; see below |
| `surface` | hex | Panel background and base/sunken surfaces |
| `surface_elevated` | hex | Raised surfaces, cards, overlays, popovers, and keycaps |
| `text` | hex | Titles and primary text |
| `text_muted` | hex | Secondary and faint text |
| `accent` | hex | Solid accent fills, accent text, links, focus ring, controls, and caret |
| `accent_text` | hex | Text and icons drawn on solid accent surfaces |
| `selection` | hex | Selected row pill and text selection highlight |
| `border` | hex | Panel rim, dividers, and borders |
| `success` | hex | Positive status text and signals |
| `warning` | hex | Warning status text and signals |
| `danger` | hex | Destructive/error text and signals |

## Omarchy on Linux

On Linux, when `theme.toml` does not exist, Switchblade automatically checks the
active Omarchy theme directory (no hook required):

1. `$XDG_STATE_HOME/omarchy/current/theme` (default `~/.local/state/omarchy/current/theme`)
2. `$XDG_CONFIG_HOME/omarchy/current/theme` (default `~/.config/omarchy/current/theme`)

In the first matching directory, it reads `switchblade.toml` (same format as
`theme.toml`) if present, otherwise `colors.toml`. From `colors.toml`, it maps
`mode`, `background`, `foreground`, `accent`, `selection` (or
`selection_background`), and ANSI `color1`/`color2`/`color3`/`color8`, and
derives `surface_elevated`, `border`, `accent_text`, and (when `color8` is
absent) `text_muted`.

Precedence:

- **No `theme.toml`:** follows the active Omarchy theme automatically.
- **Explicit `theme.toml`:** replaces Omarchy with your file. To keep the
  built-in Switchblade colors on Omarchy, write `follow_omarchy = false`.
- **Layering:** add `follow_omarchy = true` in `theme.toml` to keep following
  Omarchy while overriding only the keys you list.