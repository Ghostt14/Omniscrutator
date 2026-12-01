// `windows_subsystem = "windows"` is the fix for "double-clicking shows a
// cmd window": a plain `cargo build` produces a console-subsystem binary on
// Windows by default, which pops an empty console alongside (or, if the GUI
// fails to start, instead of) the real window. This line removes that
// console entirely. It's a no-op on every other OS.
#![windows_subsystem = "windows"]

mod app;
mod everything;
mod mathexpr;
mod settings;
mod winplat;

use app::OmniscrutatorApp;
use std::io::Write;

fn main() -> eframe::Result<()> {
    install_panic_log();

    // Try the DirectX (wgpu) renderer first -- more broadly compatible on
    // Windows than OpenGL -- and if it fails for any reason, fall back to
    // OpenGL (glow) instead of just dying silently. Both renderer backends
    // are compiled in (see Cargo.toml) specifically so this fallback is
    // possible; "nothing appears, process exits after a few seconds" with
    // no console is *exactly* what a renderer/adapter init failure looks
    // like from the outside, so this is the most direct fix for that.
    match eframe::run_native(
        "Omniscrutator",
        make_options(eframe::Renderer::Wgpu),
        Box::new(|cc| Ok(Box::new(OmniscrutatorApp::new(cc)))),
    ) {
        Ok(()) => Ok(()),
        Err(wgpu_err) => {
            log_line(&format!("wgpu renderer failed to start: {wgpu_err}\nFalling back to the OpenGL (glow) renderer..."));
            match eframe::run_native(
                "Omniscrutator",
                make_options(eframe::Renderer::Glow),
                Box::new(|cc| Ok(Box::new(OmniscrutatorApp::new(cc)))),
            ) {
                Ok(()) => Ok(()),
                Err(glow_err) => {
                    log_line(&format!("glow renderer also failed to start: {glow_err}"));
                    Err(glow_err)
                }
            }
        }
    }
}

fn make_options(renderer: eframe::Renderer) -> eframe::NativeOptions {
    eframe::NativeOptions {
        renderer,
        viewport: egui::ViewportBuilder::default()
            .with_inner_size([640.0, 440.0])
            .with_min_inner_size([480.0, 320.0])
            .with_resizable(true)
            .with_decorations(false)
            .with_transparent(true),
        ..Default::default()
    }
}

fn log_path() -> Option<std::path::PathBuf> {
    std::env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(|d| d.join("omniscrutator_crash.log")))
}

/// Append a line to the crash/diagnostic log next to the exe. With the
/// console gone (see `windows_subsystem` above), this is the *only* place
/// startup failures are visible -- check this file first if the window
/// still doesn't appear.
fn log_line(msg: &str) {
    if let Some(path) = log_path() {
        if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open(path) {
            let _ = writeln!(f, "{msg}");
        }
    }
}

fn install_panic_log() {
    std::panic::set_hook(Box::new(move |info| {
        log_line(&format!("panic: {info}"));
    }));
}
