//! Omniscrutator: a fast, light launcher for Windows.
//!
//! The binary is a native Win32 + GDI+ app (no web view, no GPU layer). On
//! non-Windows hosts only the pure logic modules are built and tested.

#![cfg_attr(all(windows, not(test)), windows_subsystem = "windows")]
// On non-Windows hosts only the pure modules are built; some of their helpers
// are used only by the Windows UI code.
#![cfg_attr(not(windows), allow(dead_code))]

mod format;
mod history;
mod mathexpr;
mod search;
mod settings;

#[cfg(windows)]
mod app;
#[cfg(windows)]
mod clipboard;
#[cfg(windows)]
mod gfx;
#[cfg(windows)]
mod ipc;
#[cfg(windows)]
mod shell;
#[cfg(windows)]
mod thumbs;
#[cfg(windows)]
mod ui;
#[cfg(windows)]
mod util;

#[cfg(windows)]
fn main() {
    use crate::util::wide;
    use windows_sys::Win32::UI::WindowsAndMessaging::{FindWindowW, PostMessageW};

    const WM_APP_SHOW: u32 = 0x8000 + 12;

    unsafe {
        // One instance per user session: a second launch wakes the first
        // window instead of starting a second tray icon.
        let class = wide(crate::app::APP_CLASS);
        let hwnd = FindWindowW(class.as_ptr(), std::ptr::null());
        if !hwnd.is_null() {
            PostMessageW(hwnd, WM_APP_SHOW, 0, 0);
            return;
        }
        crate::app::run();
    }
}

#[cfg(not(windows))]
fn main() {
    println!("Omniscrutator is a Windows app. Build it on Windows or with the x86_64-pc-windows-msvc target.");
}
