//! Drawing code: turns app state into pixels with `gfx` primitives and
//! records clickable regions in `app.hits` (logical dp coordinates).

use crate::app::*;
use crate::format;
use crate::gfx::{self, Face, Gfx};
use crate::history::ClipBody;
use crate::ipc::BackendStatus;

/// Margin in dp reserved around the panel for the soft drop shadow.
pub(crate) const SHADOW: f32 = 22.0;

// Palette (dark, one blue accent).
const C_TEXT: u32 = 0xE9EDF7;
const C_TEXT2: u32 = 0xAAB3C8;
const C_MUTED: u32 = 0x747D92;
const C_ACCENT: u32 = 0x7AA2F7;
const C_GREEN: u32 = 0x9ECE6A;
const C_RED: u32 = 0xF7768E;
const C_YELLOW: u32 = 0xE0AF68;
const C_PURPLE: u32 = 0xBB9AF7;
const C_PANEL_TOP: u32 = 0x1D212C;
const C_PANEL_BOT: u32 = 0x14161E;

type HitRect = (f32, f32, f32, f32, Hit);

pub fn draw(app: &mut App, g: &Gfx, lw: f32, lh: f32) {
    if (app.scale - 1.0).abs() > 0.001 {
        g.scale_world(app.scale);
    }
    let m = SHADOW * app.scale;
    g.translate(m, m);
    // Soft shadow, then the rounded panel and its subtle border.
    g.soft_shadow(0.0, 0.0, lw, lh, PANEL_RADIUS, 16.0, 0.62);
    g.fill_round(0.0, 0.0, lw, lh, PANEL_RADIUS, gfx::rgb(C_PANEL_BOT, 1.0));
    {
        let st = g.save_state();
        g.clip_corners(0.0, 0.0, lw, lh, PANEL_RADIUS, PANEL_RADIUS, PANEL_RADIUS, PANEL_RADIUS);
        g.gradient_v(0.0, 0.0, lw, lh, gfx::rgb(C_PANEL_TOP, 1.0), gfx::rgb(C_PANEL_BOT, 1.0));
        g.restore_state(st);
    }
    g.stroke_round(0.5, 0.5, lw - 1.0, lh - 1.0, PANEL_RADIUS - 0.5, gfx::white(0.10), 1.0);

    if app.view == View::Settings {
        draw_settings(app, g, lw, lh);
    } else {
        draw_main(app, g, lw, lh);
    }
}

// ---------------------------------------------------------------------------
// Main views: search, clipboard, preview pane, footer
// ---------------------------------------------------------------------------

fn draw_main(app: &mut App, g: &Gfx, lw: f32, lh: f32) {
    draw_bar(app, g, lw, false);
    let body_y = BAR_H;
    let body_h = lh - BAR_H - FOOTER_H;
    let list_w = if app.preview_open { LIST_W } else { lw };
    draw_list(app, g, body_y, body_h, list_w);
    if app.preview_open {
        draw_preview(app, g, LIST_W, body_y, PANE_W, body_h);
    }
    draw_footer(app, g, lw, lh, list_w);
}

fn draw_bar(app: &mut App, g: &Gfx, lw: f32, settings_mode: bool) {
    g.fill_rect(0.0, BAR_H - 1.0, lw, 1.0, gfx::white(0.06));
    if settings_mode {
        let (bx, by, bs) = (16.0, 13.0, 36.0);
        let hovered = app.hover == Some(Hit::Back);
        if hovered {
            g.fill_round(bx, by, bs, bs, 10.0, gfx::white(0.09));
        }
        g.draw_icon("caretLeft", bx + 10.0, by + 10.0, 16.0, C_TEXT2, 0.95);
        app.hits.push((bx, by, bs, bs, Hit::Back));
        g.text("Settings", Face::SB, 17.0, gfx::rgb(C_TEXT, 1.0), 62.0, 0.0, lw - 260.0, BAR_H, 0, 1, false);
        g.text("Omniscrutator 0.2.0", Face::R, 12.0, gfx::rgb(C_MUTED, 1.0), lw - 230.0, 0.0, 214.0, BAR_H, 2, 1, false);
        return;
    }

    g.draw_icon("magnifyingGlass", 20.0, 21.0, 20.0, C_TEXT2, 0.9);
    let text_x = 52.0;
    let right = lw - 56.0;
    let field_w = (right - text_x).max(10.0);
    let q = &app.query;
    let mut caret_x = text_x;
    if q.is_empty() {
        let placeholder = if app.view == View::Clipboard {
            "Search clipboard history…"
        } else {
            "Search files, apps and the web…"
        };
        let st = g.save_state();
        g.clip_rect(text_x, 0.0, field_w, BAR_H);
        g.text_typo(placeholder, Face::M, 18.0, gfx::white(0.28), text_x, 16.0, 4000.0, 32.0, 0);
        g.restore_state(st);
    } else {
        let mut c = app.cursor.min(q.len());
        while c > 0 && !q.is_char_boundary(c) {
            c -= 1;
        }
        let prefix_w = g.typo_width(&q[..c], Face::M, 18.0);
        let over = (text_x + prefix_w - (right - 4.0)).max(0.0);
        caret_x = text_x + prefix_w - over;
        let st = g.save_state();
        g.clip_rect(text_x, 0.0, field_w, BAR_H);
        g.text_typo(q, Face::M, 18.0, gfx::rgb(C_TEXT, 1.0), text_x - over, 16.0, 8000.0, 32.0, 0);
        g.restore_state(st);
    }
    if app.caret_on && app.capturing.is_none() {
        g.fill_round(caret_x - 0.5, 19.0, 2.0, 24.0, 1.0, gfx::rgb(C_ACCENT, 0.95));
    }
    // Gear button
    let (gx, gy, gs) = (lw - 46.0, 13.0, 36.0);
    let hovered = app.hover == Some(Hit::Gear);
    if hovered {
        g.fill_round(gx, gy, gs, gs, 10.0, gfx::white(0.09));
    }
    g.draw_icon("gearSix", gx + 9.0, gy + 9.0, 18.0, if hovered { C_TEXT } else { C_TEXT2 }, 0.9);
    app.hits.push((gx, gy, gs, gs, Hit::Gear));
}

fn draw_list(app: &mut App, g: &Gfx, body_y: f32, body_h: f32, lw: f32) {
    if app.results.is_empty() {
        draw_empty(app, g, lw, body_y, body_h);
        return;
    }
    let start = app.scroll.min(app.results.len());
    let end = (start + MAX_VISIBLE_ROWS).min(app.results.len());
    for i in start..end {
        let y = body_y + (i - start) as f32 * ROW_H;
        let selected = i == app.selected;
        let hovered = app.hover == Some(Hit::Row(i));
        if selected {
            g.fill_round(10.0, y + 2.0, lw - 20.0, ROW_H - 4.0, 11.0, gfx::rgb(C_ACCENT, 0.15));
            g.fill_round(10.0, y + 13.0, 3.0, ROW_H - 26.0, 1.5, gfx::rgb(C_ACCENT, 0.95));
        } else if hovered {
            g.fill_round(10.0, y + 2.0, lw - 20.0, ROW_H - 4.0, 11.0, gfx::white(0.05));
        }
        draw_row(app, g, &app.results[i], 10.0, y, lw - 20.0, selected);
        app.hits.push((0.0, y, lw, ROW_H, Hit::Row(i)));
    }
    if app.results.len() > MAX_VISIBLE_ROWS {
        let track_x = lw - 6.0;
        let track_y = body_y + 8.0;
        let track_h = body_h - 16.0;
        let visible = MAX_VISIBLE_ROWS as f32;
        let total = app.results.len() as f32;
        let thumb_h = (track_h * visible / total).max(24.0).min(track_h);
        let max_scroll = (app.results.len() - MAX_VISIBLE_ROWS) as f32;
        let t = if max_scroll > 0.0 {
            (app.scroll as f32 / max_scroll).clamp(0.0, 1.0)
        } else {
            0.0
        };
        let thumb_y = track_y + (track_h - thumb_h) * t;
        g.fill_round(track_x, thumb_y, 3.0, thumb_h, 1.5, gfx::white(0.18));
    }
}

fn draw_row(app: &App, g: &Gfx, row: &Row, x: f32, y: f32, w: f32, selected: bool) {
    let yc = y + ROW_H / 2.0;
    let tx = x + 58.0;
    let right = x + w - 12.0;
    let title_color = gfx::rgb(if selected { 0xF5F8FF } else { C_TEXT }, 1.0);
    let (ix, iy) = (x + 12.0, y + 9.0);

    let (badge_label, badge_color): (&str, u32) = match row {
        Row::Math { .. } => ("MATH", C_ACCENT),
        Row::Command(_) => ("CMD", C_PURPLE),
        Row::File(h) => {
            let k = format::file_kind(&h.name, h.is_dir);
            (k.label, k.color)
        }
        Row::Web { .. } => ("WEB", C_ACCENT),
        Row::Clip(id) => match app.clip.get(*id) {
            Some(e) => e.body.badge(),
            None => ("CLIP", C_TEXT2),
        },
    };
    let badge_left = draw_badge(g, right, yc, badge_label, badge_color);
    let title_w = (badge_left - 10.0 - tx).max(20.0);
    let sub_w = (right - tx).max(20.0);

    let (title, subtitle): (String, String) = match row {
        Row::Math { text } => {
            g.fill_round(ix, iy, 34.0, 34.0, 10.0, gfx::rgb(C_ACCENT, 0.18));
            g.text("=", Face::MonoB, 19.0, gfx::rgb(C_ACCENT, 1.0), ix, iy - 1.0, 34.0, 34.0, 1, 1, false);
            (text.clone(), "Math result · Enter to copy".to_string())
        }
        Row::Command(cmd) => {
            let (icon, title) = match cmd {
                Cmd::Settings => ("gearSix", "Open Settings"),
                Cmd::Clipboard => ("clockCounterClockwise", "Open Clipboard History"),
                Cmd::Quit => ("signOut", "Quit Omniscrutator"),
            };
            g.fill_round(ix, iy, 34.0, 34.0, 10.0, gfx::white(0.06));
            g.draw_icon(icon, ix + 9.0, iy + 9.0, 16.0, C_TEXT2, 0.95);
            (title.to_string(), "Command".to_string())
        }
        Row::File(hit) => {
            let k = format::file_kind(&hit.name, hit.is_dir);
            g.draw_asset(k.asset, ix, iy, 34.0, 34.0);
            (hit.name.clone(), format::parent_path(&hit.full_path).to_string())
        }
        Row::Web { .. } => {
            let q = format::first_line(&app.query, 48);
            g.fill_round(ix, iy, 34.0, 34.0, 10.0, gfx::rgb(C_ACCENT, 0.16));
            g.draw_icon("globe", ix + 8.0, iy + 8.0, 18.0, C_ACCENT, 0.95);
            (
                format!("Search the web for \"{q}\""),
                "Bing · opens in your default browser".to_string(),
            )
        }
        Row::Clip(id) => {
            let Some(entry) = app.clip.get(*id) else {
                return;
            };
            let (icon, color) = match &entry.body {
                ClipBody::Text(_) => ("textT", C_TEXT2),
                ClipBody::Link(_) => ("link", C_ACCENT),
                ClipBody::Files(_) => ("files", C_YELLOW),
                ClipBody::Image { .. } => ("image", C_GREEN),
            };
            g.fill_round(ix, iy, 34.0, 34.0, 10.0, gfx::white(0.06));
            g.draw_icon(icon, ix + 9.0, iy + 9.0, 16.0, color, 0.95);
            let age = format::age(app.now_ms, entry.ts);
            match &entry.body {
                ClipBody::Text(t) => (format::first_line(t, 140), format!("Text · {age}")),
                ClipBody::Link(t) => (format::first_line(t, 140), format!("Link · {age}")),
                ClipBody::Files(paths) => {
                    let first = paths.first().map(|p| format::base_name(p)).unwrap_or("Files");
                    let title = if paths.len() > 1 {
                        format!("{first}  +{} more", paths.len() - 1)
                    } else {
                        first.to_string()
                    };
                    let sub = format!(
                        "{} file{} · {age}",
                        paths.len(),
                        if paths.len() == 1 { "" } else { "s" }
                    );
                    (title, sub)
                }
                ClipBody::Image { w, h, .. } => {
                    (format!("Image {w}×{h}"), format!("Image · {age}"))
                }
            }
        }
    };

    g.text(&title, Face::M, 15.0, title_color, tx, y + 6.0, title_w, 22.0, 0, 1, true);
    g.text(&subtitle, Face::R, 12.0, gfx::rgb(C_TEXT2, 0.68), tx, y + 26.0, sub_w, 18.0, 0, 1, true);
}

fn draw_badge(g: &Gfx, right: f32, cy: f32, label: &str, color: u32) -> f32 {
    let tw = g.typo_width(label, Face::MonoB, 9.0);
    let w = (tw + 14.0).max(32.0);
    let h = 18.0;
    let x = right - w;
    let y = cy - h / 2.0;
    g.fill_round(x, y, w, h, 6.0, gfx::rgb(color, 0.16));
    g.text(label, Face::MonoB, 9.0, gfx::rgb(color, 0.95), x, y, w, h, 1, 1, false);
    x
}

fn draw_empty(app: &App, g: &Gfx, lw: f32, body_y: f32, body_h: f32) {
    let q = app.query.trim();
    let (icon, title, sub) = if app.view == View::Clipboard || q.is_empty() {
        if app.view == View::Search && !app.settings.clipboard_enabled {
            (
                "clockCounterClockwise",
                "Clipboard history is off".to_string(),
                "Turn it on in Settings to keep what you copy.".to_string(),
            )
        } else if q.is_empty() {
            (
                "clockCounterClockwise",
                "No clipboard items yet".to_string(),
                "Copy text, links, files or images and they show up here.".to_string(),
            )
        } else {
            (
                "magnifyingGlass",
                format!("No clipboard items match \"{}\"", truncate_chars(q, 32)),
                "Try a different word.".to_string(),
            )
        }
    } else {
        (
            "magnifyingGlass",
            "No results".to_string(),
            "Type to search files, apps and the web.".to_string(),
        )
    };
    let cx = lw / 2.0;
    let cy = body_y + body_h * 0.40;
    g.fill_circle(cx, cy, 27.0, gfx::white(0.05));
    g.stroke_round(cx - 27.0, cy - 27.0, 54.0, 54.0, 27.0, gfx::white(0.07), 1.0);
    g.draw_icon(icon, cx - 11.0, cy - 11.0, 22.0, C_TEXT2, 0.75);
    g.text(&title, Face::SB, 14.5, gfx::rgb(C_TEXT, 0.95), 0.0, cy + 38.0, lw, 22.0, 1, 1, true);
    g.text(&sub, Face::R, 12.5, gfx::rgb(C_MUTED, 1.0), 0.0, cy + 60.0, lw, 20.0, 1, 1, true);
}

fn draw_footer(app: &mut App, g: &Gfx, lw: f32, lh: f32, list_w: f32) {
    let fy = lh - FOOTER_H;
    g.fill_rect(0.0, fy, lw, 1.0, gfx::white(0.06));
    let cy = fy + FOOTER_H / 2.0;
    let mut x = 16.0;
    if let Some(f) = &app.flash {
        let msg = f.text.clone();
        g.draw_icon("check", x, cy - 7.0, 14.0, C_GREEN, 0.95);
        x += 20.0;
        g.text(&msg, Face::M, 12.0, gfx::rgb(C_GREEN, 0.95), x, fy, list_w - 40.0, FOOTER_H, 0, 1, true);
    } else {
        let hints = hints_for(app);
        for (key, label) in hints {
            if x > list_w - 40.0 {
                break;
            }
            x = draw_hint(g, x, cy, key, label);
        }
    }
    if app.view == View::Search && !app.query.trim().is_empty() {
        let (txt, color) = status_text(&app.status);
        let tw = g.measure(&txt, Face::R, 11.5);
        let sx = lw - 14.0 - tw;
        if sx > x + 4.0 {
            g.fill_circle(sx - 8.0, cy, 3.0, gfx::rgb(color, 0.95));
            g.text(&txt, Face::R, 11.5, gfx::rgb(C_MUTED, 1.0), sx - 2.0, fy, tw + 8.0, FOOTER_H, 0, 1, false);
        }
    }
}

fn hints_for(app: &App) -> Vec<(&'static str, &'static str)> {
    let q_empty = app.query.trim().is_empty();
    match app.view {
        View::Settings => vec![("Esc", "Back")],
        View::Clipboard => {
            if app.results.is_empty() {
                vec![("Esc", "Close")]
            } else {
                vec![
                    ("↑↓", "Move"),
                    ("Enter", "Copy"),
                    ("Tab", "Preview"),
                    ("Ctrl+Del", "Delete"),
                    ("Esc", "Close"),
                ]
            }
        }
        View::Search => {
            if q_empty {
                if app.results.is_empty() {
                    vec![("Esc", "Close")]
                } else {
                    vec![("↑↓", "Move"), ("Enter", "Copy"), ("Tab", "Preview"), ("Esc", "Close")]
                }
            } else {
                vec![("↑↓", "Move"), ("Enter", "Open"), ("Ctrl+Enter", "Copy path"), ("Tab", "Preview")]
            }
        }
    }
}

fn status_text(status: &BackendStatus) -> (String, u32) {
    if status.connected {
        if status.via_es {
            ("Everything · es.exe".to_string(), C_GREEN)
        } else if let Some((a, b, c, d)) = status.version {
            (format!("Everything {a}.{b}.{c}.{d}"), C_GREEN)
        } else {
            ("Everything connected".to_string(), C_GREEN)
        }
    } else {
        ("Everything offline".to_string(), C_YELLOW)
    }
}

fn draw_hint(g: &Gfx, x: f32, cy: f32, key: &str, label: &str) -> f32 {
    let kw = g.typo_width(key, Face::Mono, 9.5) + 11.0;
    let kh = 19.0;
    let ky = cy - kh / 2.0;
    g.fill_round(x, ky, kw, kh, 5.0, gfx::white(0.075));
    g.stroke_round(x + 0.5, ky + 0.5, kw - 1.0, kh - 1.0, 5.0, gfx::white(0.11), 1.0);
    g.text(key, Face::Mono, 9.5, gfx::rgb(C_TEXT2, 0.95), x, ky, kw, kh, 1, 1, false);
    let nx = x + kw + 4.0;
    let lw = g.typo_width(label, Face::M, 11.5);
    g.text_typo(label, Face::M, 11.5, gfx::rgb(C_TEXT2, 0.80), nx, cy - 9.0, lw + 20.0, 18.0, 0);
    nx + lw + 11.0
}

// ---------------------------------------------------------------------------
// Preview pane
// ---------------------------------------------------------------------------

fn draw_preview(app: &mut App, g: &Gfx, px: f32, py: f32, pw: f32, ph: f32) {
    g.fill_rect(px, py, 1.0, ph, gfx::white(0.07));
    let mut hits: Vec<HitRect> = Vec::new();
    {
        let Some(pv) = app.preview.as_ref() else {
            let cy = py + ph / 2.0;
            g.text("Select an item to preview", Face::R, 13.0, gfx::rgb(C_MUTED, 1.0), px, cy - 12.0, pw, 24.0, 1, 1, false);
            return;
        };
        let ix = px + 20.0;
        let iw = pw - 40.0;
        let mut y = py + 16.0;

        // Title: up to two lines.
        let title_lines = g.wrap(&pv.title, Face::SB, 16.0, iw, 2);
        for line in &title_lines {
            g.text(line, Face::SB, 16.0, gfx::rgb(C_TEXT, 1.0), ix, y, iw, 22.0, 0, 1, true);
            y += 22.0;
        }
        // Meta line.
        g.text(&pv.meta, Face::R, 12.0, gfx::rgb(C_MUTED, 1.0), ix, y, iw, 18.0, 0, 1, true);
        y += 24.0;

        // Media card or text card.
        match pv.kind {
            PreviewKind::Thumb => {
                let ch = 156.0;
                g.fill_round(ix, y, iw, ch, 12.0, gfx::white(0.04));
                g.stroke_round(ix + 0.5, y + 0.5, iw - 1.0, ch - 1.0, 12.0, gfx::white(0.06), 1.0);
                if let Some(th) = &pv.thumb {
                    let box_w = iw - 16.0;
                    let box_h = ch - 16.0;
                    let sc = (box_w / th.w as f32).min(box_h / th.h as f32);
                    let dw = (th.w as f32 * sc).max(1.0);
                    let dh = (th.h as f32 * sc).max(1.0);
                    let dx = ix + 8.0 + (box_w - dw) / 2.0;
                    let dy = y + 8.0 + (box_h - dh) / 2.0;
                    g.draw_bitmap_round(th.bmp as *mut std::ffi::c_void, th.w, th.h, dx, dy, dw, dh, 6.0);
                } else if pv.icon_asset.starts_with("file_") {
                    g.draw_asset(pv.icon_asset, ix + iw / 2.0 - 38.0, y + ch / 2.0 - 38.0, 76.0, 76.0);
                } else {
                    g.draw_icon(pv.icon_asset, ix + iw / 2.0 - 30.0, y + ch / 2.0 - 30.0, 60.0, pv.badge.1, 0.95);
                }
                y += ch + 10.0;
            }
            PreviewKind::Text => {
                let body = pv.body_text.as_deref().unwrap_or("");
                let mono = pv.badge.0 == "WEB";
                let face = if mono { Face::Mono } else { Face::R };
                let size = if mono { 11.0 } else { 12.5 };
                let line_h = if mono { 16.0 } else { 18.5 };
                let pad: f32 = 12.0;
                let max_h: f32 = 176.0;
                let max_lines = (((max_h - pad * 2.0) / line_h).floor() as usize).max(1);
                let lines = g.wrap(body, face, size, iw - pad * 2.0, max_lines);
                let ch = (lines.len().max(1) as f32 * line_h + pad * 2.0).min(max_h);
                g.fill_round(ix, y, iw, ch, 12.0, gfx::white(0.04));
                g.stroke_round(ix + 0.5, y + 0.5, iw - 1.0, ch - 1.0, 12.0, gfx::white(0.06), 1.0);
                let st = g.save_state();
                g.clip_rect(ix + 4.0, y + 4.0, iw - 8.0, ch - 8.0);
                if pv.badge.0 == "MATH" {
                    g.text(body, Face::MonoB, 24.0, gfx::rgb(C_ACCENT, 1.0), ix + pad, y, iw - pad * 2.0, ch, 1, 1, true);
                } else {
                    let text_color = if mono || pv.badge.0 == "LINK" {
                        gfx::rgb(C_ACCENT, 0.92)
                    } else {
                        gfx::rgb(C_TEXT2, 0.95)
                    };
                    let mut ly = y + pad - 1.0;
                    for line in &lines {
                        g.text_typo(line, face, size, text_color, ix + pad, ly, iw - pad * 2.0, line_h, 0);
                        ly += line_h;
                    }
                }
                g.restore_state(st);
                y += ch + 10.0;
            }
        }

        // Full path for files and images.
        if !pv.path.is_empty() {
            let plines = g.wrap(&pv.path, Face::Mono, 10.0, iw, 2);
            for line in &plines {
                g.text_typo(line, Face::Mono, 10.0, gfx::rgb(C_MUTED, 1.0), ix, y, iw, 14.0, 0);
                y += 14.0;
            }
            y += 4.0;
        }

        // Action buttons, anchored to the bottom of the pane.
        let n = pv.actions.len() as f32;
        if n > 0.0 {
            let ah = n * 36.0 - 4.0;
            let mut ay = (y + 6.0).max(py + ph - 14.0 - ah);
            for act in &pv.actions {
                let hovered = app.hover == Some(Hit::PvAction(act.id));
                g.fill_round(ix, ay, iw, 32.0, 9.0, if hovered { gfx::white(0.10) } else { gfx::white(0.045) });
                g.stroke_round(
                    ix + 0.5,
                    ay + 0.5,
                    iw - 1.0,
                    31.0,
                    9.0,
                    gfx::white(if hovered { 0.16 } else { 0.08 }),
                    1.0,
                );
                if act.icon.starts_with("file_") {
                    g.draw_asset(act.icon, ix + 9.0, ay + 7.0, 18.0, 18.0);
                } else {
                    g.draw_icon(act.icon, ix + 10.0, ay + 8.0, 16.0, C_ACCENT, 0.95);
                }
                let key_w = keycap_width(g, &act.key);
                let label_w = (iw - 40.0 - key_w - 10.0).max(20.0);
                g.text(&act.label, Face::M, 12.5, gfx::rgb(C_TEXT, 0.95), ix + 32.0, ay, label_w, 32.0, 0, 1, true);
                draw_keycap_right(g, ix + iw - 8.0, ay + 16.0, &act.key);
                hits.push((ix, ay, iw, 32.0, Hit::PvAction(act.id)));
                ay += 36.0;
            }
        }
    }
    app.hits.extend(hits);
}

fn keycap_width(g: &Gfx, key: &str) -> f32 {
    let mut w = 0.0;
    for (i, part) in key.split('+').enumerate() {
        if i > 0 {
            w += 3.0;
        }
        w += g.typo_width(part, Face::Mono, 9.5) + 10.0;
    }
    w
}

fn draw_keycap_right(g: &Gfx, right: f32, cy: f32, key: &str) {
    let parts: Vec<&str> = key.split('+').collect();
    let mut x = right;
    for part in parts.iter().rev() {
        let kw = g.typo_width(part, Face::Mono, 9.5) + 10.0;
        let kh = 18.0;
        x -= kw;
        let ky = cy - kh / 2.0;
        g.fill_round(x, ky, kw, kh, 5.0, gfx::white(0.085));
        g.stroke_round(x + 0.5, ky + 0.5, kw - 1.0, kh - 1.0, 5.0, gfx::white(0.12), 1.0);
        g.text(part, Face::Mono, 9.5, gfx::rgb(C_TEXT2, 0.95), x, ky, kw, kh, 1, 1, false);
        x -= 3.0;
    }
}

// ---------------------------------------------------------------------------
// Settings view
// ---------------------------------------------------------------------------

fn draw_settings(app: &mut App, g: &Gfx, lw: f32, lh: f32) {
    draw_bar(app, g, lw, true);
    let fy = lh - FOOTER_H;
    g.fill_rect(0.0, fy, lw, 1.0, gfx::white(0.06));

    let x = 16.0;
    let w = lw - 32.0;
    let row_x = x + 16.0;
    let row_w = w - 32.0;
    let control_right = x + w - 16.0;
    let mut y = BAR_H + 12.0;
    let mut hits: Vec<HitRect> = Vec::new();

    // ---- Shortcuts card ----
    let sc_h = if app.hotkey_err.is_some() { 142.0 } else { 114.0 };
    draw_card(g, x, y, w, sc_h);
    let r1 = y + 8.0;
    g.text("Open Omniscrutator", Face::M, 14.0, gfx::rgb(C_TEXT, 1.0), row_x, r1, row_w - 200.0, 22.0, 0, 1, false);
    g.text(
        "Show or hide the search window from any app",
        Face::R,
        12.0,
        gfx::rgb(C_MUTED, 1.0),
        row_x,
        r1 + 22.0,
        row_w - 200.0,
        18.0,
        0,
        1,
        true,
    );
    draw_hotkey_button(app, g, control_right, r1 + 27.0, HotkeySlot::Open, &mut hits);
    g.fill_rect(row_x, y + 60.0, row_w, 1.0, gfx::white(0.05));
    let r2 = y + 66.0;
    g.text("Clipboard history", Face::M, 14.0, gfx::rgb(C_TEXT, 1.0), row_x, r2, row_w - 200.0, 22.0, 0, 1, false);
    g.text(
        "Open the clipboard history directly",
        Face::R,
        12.0,
        gfx::rgb(C_MUTED, 1.0),
        row_x,
        r2 + 22.0,
        row_w - 200.0,
        18.0,
        0,
        1,
        true,
    );
    draw_hotkey_button(app, g, control_right, r2 + 27.0, HotkeySlot::Clipboard, &mut hits);
    if let Some(err) = &app.hotkey_err {
        g.text(err, Face::R, 11.5, gfx::rgb(C_RED, 0.95), row_x, y + 114.0, row_w, 22.0, 0, 1, true);
    }
    y += sc_h + 12.0;

    // ---- Clipboard card ----
    let cl_h = 166.0;
    draw_card(g, x, y, w, cl_h);
    let a = y + 10.0;
    g.text("Save clipboard history", Face::M, 14.0, gfx::rgb(C_TEXT, 1.0), row_x, a, row_w - 180.0, 22.0, 0, 1, false);
    g.text(
        "Keep copied text, links, files and images",
        Face::R,
        12.0,
        gfx::rgb(C_MUTED, 1.0),
        row_x,
        a + 22.0,
        row_w - 180.0,
        18.0,
        0,
        1,
        true,
    );
    {
        let hovered = app.hover == Some(Hit::ToggleClipboard);
        let cy = a + 26.0;
        let on = app.settings.clipboard_enabled;
        let (tx0, ty0, tw, th) = draw_toggle(g, control_right, cy, on, hovered);
        hits.push((tx0 - 4.0, ty0 - 4.0, tw + 8.0, th + 8.0, Hit::ToggleClipboard));
    }
    g.fill_rect(row_x, y + 60.0, row_w, 1.0, gfx::white(0.05));
    let b = y + 68.0;
    g.text("History size", Face::M, 14.0, gfx::rgb(C_TEXT, 1.0), row_x, b, row_w - 220.0, 22.0, 0, 1, false);
    g.text(
        "Maximum number of saved items",
        Face::R,
        12.0,
        gfx::rgb(C_MUTED, 1.0),
        row_x,
        b + 22.0,
        row_w - 220.0,
        18.0,
        0,
        1,
        true,
    );
    {
        let cy = b + 26.0;
        let value = app.settings.clipboard_limit.to_string();
        let hm = app.hover == Some(Hit::ClipMinus);
        let hp = app.hover == Some(Hit::ClipPlus);
        draw_stepper(g, control_right, cy, &value, hm, hp, Hit::ClipMinus, Hit::ClipPlus, &mut hits);
    }
    g.fill_rect(row_x, y + 118.0, row_w, 1.0, gfx::white(0.05));
    let c = y + 126.0;
    g.text("Clear history", Face::M, 14.0, gfx::rgb(C_TEXT, 1.0), row_x, c, row_w - 160.0, 22.0, 0, 1, false);
    g.text(
        "Remove all saved clipboard items and images",
        Face::R,
        12.0,
        gfx::rgb(C_MUTED, 1.0),
        row_x,
        c + 22.0,
        row_w - 160.0,
        18.0,
        0,
        1,
        true,
    );
    {
        let hovered = app.hover == Some(Hit::ClrClip);
        let tw = g.typo_width("Clear", Face::M, 12.0) + 26.0;
        let (bx, by, bw, bh) = draw_button(g, control_right - tw, c + 26.0, "Clear", BtnStyle::Danger, hovered);
        hits.push((bx, by, bw, bh, Hit::ClrClip));
    }
    y += cl_h + 12.0;

    // ---- General card ----
    let ge_h = 116.0;
    draw_card(g, x, y, w, ge_h);
    let d = y + 10.0;
    g.text("Start with Windows", Face::M, 14.0, gfx::rgb(C_TEXT, 1.0), row_x, d, row_w - 180.0, 22.0, 0, 1, false);
    g.text(
        "Open Omniscrutator in the tray when you sign in",
        Face::R,
        12.0,
        gfx::rgb(C_MUTED, 1.0),
        row_x,
        d + 22.0,
        row_w - 180.0,
        18.0,
        0,
        1,
        true,
    );
    {
        let hovered = app.hover == Some(Hit::ToggleStartup);
        let cy = d + 26.0;
        let on = crate::shell::startup_enabled();
        let (tx0, ty0, tw, th) = draw_toggle(g, control_right, cy, on, hovered);
        hits.push((tx0 - 4.0, ty0 - 4.0, tw + 8.0, th + 8.0, Hit::ToggleStartup));
    }
    g.fill_rect(row_x, y + 60.0, row_w, 1.0, gfx::white(0.05));
    let e = y + 68.0;
    g.text("Results per search", Face::M, 14.0, gfx::rgb(C_TEXT, 1.0), row_x, e, row_w - 220.0, 22.0, 0, 1, false);
    g.text(
        "Maximum file results requested from Everything",
        Face::R,
        12.0,
        gfx::rgb(C_MUTED, 1.0),
        row_x,
        e + 22.0,
        row_w - 220.0,
        18.0,
        0,
        1,
        true,
    );
    {
        let cy = e + 26.0;
        let value = app.settings.max_results.to_string();
        let hm = app.hover == Some(Hit::MaxMinus);
        let hp = app.hover == Some(Hit::MaxPlus);
        draw_stepper(g, control_right, cy, &value, hm, hp, Hit::MaxMinus, Hit::MaxPlus, &mut hits);
    }
    y += ge_h + 12.0;

    // ---- Everything card ----
    let ev_h = 84.0;
    draw_card(g, x, y, w, ev_h);
    g.text("Everything search", Face::M, 14.0, gfx::rgb(C_TEXT, 1.0), row_x, y + 12.0, row_w - 260.0, 22.0, 0, 1, false);
    let (stxt, scolor) = status_text(&app.status);
    let detail = if app.status.connected {
        format!("{stxt} · {}", app.status.detail)
    } else {
        app.status.detail.clone()
    };
    g.fill_circle(row_x + 4.0, y + 50.0, 3.5, gfx::rgb(scolor, 0.95));
    g.text(&detail, Face::R, 12.0, gfx::rgb(C_TEXT2, 0.78), row_x + 14.0, y + 38.0, row_w - 260.0, 36.0, 0, 1, true);
    {
        let mut bx = control_right;
        let cy = y + ev_h / 2.0;
        let h_check = app.hover == Some(Hit::RetryEv);
        let tw = g.typo_width("Check again", Face::M, 12.0) + 26.0;
        bx -= tw;
        let (r_x, r_y, r_w, r_h) = draw_button(g, bx, cy, "Check again", BtnStyle::Normal, h_check);
        hits.push((r_x, r_y, r_w, r_h, Hit::RetryEv));
        if !app.status.connected {
            let h_get = app.hover == Some(Hit::DownloadEv);
            let tw2 = g.typo_width("Get Everything", Face::M, 12.0) + 26.0;
            bx -= 8.0 + tw2;
            let (g_x, g_y, g_w, g_h) = draw_button(g, bx, cy, "Get Everything", BtnStyle::Accent, h_get);
            hits.push((g_x, g_y, g_w, g_h, Hit::DownloadEv));
        }
    }
    // Footer
    let fcy = fy + FOOTER_H / 2.0;
    if let Some(f) = &app.flash {
        let msg = f.text.clone();
        g.draw_icon("check", 16.0, fcy - 7.0, 14.0, C_GREEN, 0.95);
        g.text(&msg, Face::M, 12.0, gfx::rgb(C_GREEN, 0.95), 36.0, fy, lw - 72.0, FOOTER_H, 0, 1, true);
    } else {
        draw_hint(g, 16.0, fcy, "Esc", "Back");
    }
    let note = "Changes are saved automatically";
    let nw = g.measure(note, Face::R, 11.5);
    g.text(note, Face::R, 11.5, gfx::rgb(C_MUTED, 0.9), lw - 14.0 - nw - 8.0, fy, nw + 12.0, FOOTER_H, 0, 1, false);

    app.hits.extend(hits);
}

fn draw_card(g: &Gfx, x: f32, y: f32, w: f32, h: f32) {
    g.fill_round(x, y, w, h, 14.0, gfx::white(0.035));
    g.stroke_round(x + 0.5, y + 0.5, w - 1.0, h - 1.0, 14.0, gfx::white(0.07), 1.0);
}

fn draw_hotkey_button(app: &App, g: &Gfx, right: f32, cy: f32, slot: HotkeySlot, hits: &mut Vec<HitRect>) {
    let active = app.capturing == Some(slot);
    let hit = match slot {
        HotkeySlot::Open => Hit::HotOpen,
        HotkeySlot::Clipboard => Hit::HotClip,
    };
    let hovered = app.hover == Some(hit.clone());
    let text = if active {
        "Press keys…".to_string()
    } else {
        match slot {
            HotkeySlot::Open => app.settings.hotkey_open.clone(),
            HotkeySlot::Clipboard => app.settings.hotkey_clipboard.clone(),
        }
    };
    let w = 180.0;
    let h = 34.0;
    let x = right - w;
    let y = cy - h / 2.0;
    let border = if active {
        gfx::rgb(C_ACCENT, 0.9)
    } else if hovered {
        gfx::white(0.24)
    } else {
        gfx::white(0.12)
    };
    let bg = if active {
        gfx::rgb(C_ACCENT, 0.16)
    } else if hovered {
        gfx::white(0.08)
    } else {
        gfx::white(0.04)
    };
    g.fill_round(x, y, w, h, 9.0, bg);
    g.stroke_round(x + 0.5, y + 0.5, w - 1.0, h - 1.0, 9.0, border, 1.0);
    let fg = if active { gfx::rgb(C_ACCENT, 0.95) } else { gfx::rgb(C_TEXT, 0.95) };
    g.text(&text, Face::Mono, 11.5, fg, x, y, w, h, 1, 1, false);
    hits.push((x, y, w, h, hit));
}

fn draw_toggle(g: &Gfx, right: f32, cy: f32, on: bool, hovered: bool) -> (f32, f32, f32, f32) {
    let w = 42.0;
    let h = 24.0;
    let x = right - w;
    let y = cy - h / 2.0;
    if on {
        g.fill_round(x, y, w, h, h / 2.0, gfx::rgb(C_ACCENT, if hovered { 1.0 } else { 0.92 }));
        g.fill_circle(x + w - h / 2.0, cy, 8.0, gfx::white(0.98));
    } else {
        g.fill_round(x, y, w, h, h / 2.0, gfx::white(if hovered { 0.17 } else { 0.11 }));
        g.fill_circle(x + h / 2.0, cy, 8.0, gfx::rgb(0xB8C0D4, 0.95));
    }
    (x, y, w, h)
}

#[allow(clippy::too_many_arguments)]
fn draw_stepper(
    g: &Gfx,
    right: f32,
    cy: f32,
    value: &str,
    hover_minus: bool,
    hover_plus: bool,
    hit_minus: Hit,
    hit_plus: Hit,
    hits: &mut Vec<HitRect>,
) {
    let bw = 28.0;
    let bh = 28.0;
    let by = cy - bh / 2.0;
    let plus_x = right - bw;
    let vw = 46.0;
    let vx = plus_x - vw;
    let minus_x = vx - bw;
    g.fill_round(minus_x, by, bw, bh, 8.0, gfx::white(if hover_minus { 0.12 } else { 0.05 }));
    g.fill_round(plus_x, by, bw, bh, 8.0, gfx::white(if hover_plus { 0.12 } else { 0.05 }));
    g.text("−", Face::MonoB, 14.0, gfx::rgb(C_TEXT2, 0.95), minus_x, by, bw, bh, 1, 1, false);
    g.text(value, Face::MonoB, 12.5, gfx::rgb(C_TEXT, 1.0), vx, by, vw, bh, 1, 1, false);
    g.text("+", Face::MonoB, 14.0, gfx::rgb(C_TEXT2, 0.95), plus_x, by, bw, bh, 1, 1, false);
    hits.push((minus_x, by, bw, bh, hit_minus));
    hits.push((plus_x, by, bw, bh, hit_plus));
}

#[derive(Clone, Copy)]
enum BtnStyle {
    Normal,
    Accent,
    Danger,
}

fn draw_button(g: &Gfx, x: f32, cy: f32, label: &str, style: BtnStyle, hovered: bool) -> (f32, f32, f32, f32) {
    let tw = g.typo_width(label, Face::M, 12.0);
    let w = tw + 26.0;
    let h = 30.0;
    let y = cy - h / 2.0;
    let (bg, border, fg) = match style {
        BtnStyle::Normal => (
            gfx::white(if hovered { 0.12 } else { 0.06 }),
            gfx::white(0.10),
            gfx::rgb(C_TEXT, 0.95),
        ),
        BtnStyle::Accent => (
            gfx::rgb(C_ACCENT, if hovered { 0.30 } else { 0.18 }),
            gfx::rgb(C_ACCENT, 0.55),
            gfx::rgb(0xA9C4FF, 1.0),
        ),
        BtnStyle::Danger => (
            gfx::rgb(C_RED, if hovered { 0.28 } else { 0.15 }),
            gfx::rgb(C_RED, 0.45),
            gfx::rgb(C_RED, 0.95),
        ),
    };
    g.fill_round(x, y, w, h, 9.0, bg);
    g.stroke_round(x + 0.5, y + 0.5, w - 1.0, h - 1.0, 9.0, border, 1.0);
    g.text(label, Face::M, 12.0, fg, x, y, w, h, 1, 1, false);
    (x, y, w, h)
}

fn truncate_chars(s: &str, max: usize) -> String {
    if s.chars().count() <= max {
        s.to_string()
    } else {
        let mut out: String = s.chars().take(max.saturating_sub(1)).collect();
        out.push('…');
        out
    }
}
