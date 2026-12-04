// `windows_subsystem = "windows"` removes the console window that a plain
// `cargo build` otherwise pops up on Windows. It's a no-op elsewhere.
#![windows_subsystem = "windows"]

mod app;
mod everything;
mod mathexpr;
mod settings;
mod winplat;

use app::OmniscrutatorApp;
use std::io::Write;
use std::sync::Arc;

fn main() -> eframe::Result<()> {
    install_panic_log();

    // THE ACTUAL BUG from last time: `egui_wgpu`'s default adapter request
    // hardcodes `force_fallback_adapter: false`, so it only ever considers
    // real GPU adapters -- if the machine has no usable GPU driver (which
    // your crash log confirmed: both the wgpu *and* the OpenGL/glow paths
    // failed with "no suitable adapter"/"requires opengl 2.0+", pointing at
    // something like the generic "Microsoft Basic Display Adapter" with no
    // real driver behind it), `request_adapter` comes back empty even
    // though Windows' own software adapter (WARP, built into Windows itself
    // since Vista -- no extra install) is sitting right there, enumerable,
    // just never considered.
    //
    // The fix: supply a custom `native_adapter_selector` (new in egui 0.3x)
    // that looks at *every* enumerated adapter -- hardware or software --
    // and picks the best one available instead of only hardware. A software
    // adapter renders slower, but "slow" beats "nothing", and on a machine
    // that already has no real GPU path, this is likely the only way the
    // window appears at all.
    let mut wgpu_setup = egui_wgpu::WgpuSetupCreateNew::without_display_handle();
    wgpu_setup.instance_descriptor.backends = wgpu::Backends::all();
    wgpu_setup.native_adapter_selector = Some(Arc::new(|adapters, _surface| {
        log_line(&format!(
            "wgpu adapters found: {}",
            adapters
                .iter()
                .map(|a| format!("{:?}", a.get_info()))
                .collect::<Vec<_>>()
                .join(", ")
        ));
        adapters
            .iter()
            .find(|a| a.get_info().device_type != wgpu::DeviceType::Cpu)
            .or_else(|| adapters.first()) // no real GPU? take the software one (e.g. WARP) instead of nothing
            .cloned()
            .ok_or_else(|| "No wgpu adapters enumerated at all".to_string())
    }));
    let mut wgpu_options = egui_wgpu::WgpuConfiguration::default();
    wgpu_options.wgpu_setup = egui_wgpu::WgpuSetup::CreateNew(wgpu_setup);

    match eframe::run_native(
        "Omniscrutator",
        make_options(eframe::Renderer::Wgpu, wgpu_options),
        Box::new(|cc| Ok(Box::new(OmniscrutatorApp::new(cc)))),
    ) {
        Ok(()) => Ok(()),
        Err(wgpu_err) => {
            log_line(&format!("wgpu renderer failed to start even with the software-adapter fallback: {wgpu_err}\nFalling back to the OpenGL (glow) renderer..."));
            match eframe::run_native(
                "Omniscrutator",
                make_options(eframe::Renderer::Glow, egui_wgpu::WgpuConfiguration::default()),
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

fn make_options(renderer: eframe::Renderer, wgpu_options: egui_wgpu::WgpuConfiguration) -> eframe::NativeOptions {
    eframe::NativeOptions {
        renderer,
        wgpu_options,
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
/// console gone, this is the only place startup failures are visible.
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
