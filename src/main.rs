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

fn main() -> eframe::Result<()> {
    install_panic_log();

    // Borderless + transparent, for the glass look -- there's a thin
    // draggable strip drawn at the top of the search bar in app.rs since
    // there's no OS title bar to drag anymore.
    let options = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_inner_size([640.0, 440.0])
            .with_min_inner_size([480.0, 320.0])
            .with_resizable(true)
            .with_decorations(false)
            .with_transparent(true),
        ..Default::default()
    };

    eframe::run_native(
        "Omniscrutator",
        options,
        Box::new(|cc| Ok(Box::new(OmniscrutatorApp::new(cc)))),
    )
}

/// With the console gone, a crash is otherwise completely silent -- the
/// window just never appears and there's nothing to look at to find out
/// why. This writes panics to a plain text log next to the exe instead.
fn install_panic_log() {
    let log_path = std::env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(|d| d.join("omniscrutator_crash.log")));
    std::panic::set_hook(Box::new(move |info| {
        if let Some(path) = &log_path {
            let _ = std::fs::write(path, format!("{info}\n"));
        }
    }));
}
