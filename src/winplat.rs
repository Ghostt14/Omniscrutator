// Everything Windows-specific that isn't the Everything search backend
// itself: opening the default browser's default search, detecting its
// name for display, and requesting a native Acrylic/Mica glass backdrop.
// All of it is `#[cfg(windows)]`-gated; non-Windows builds get harmless
// stubs so the rest of the app doesn't need its own cfg branches.

#[cfg(windows)]
mod win {
    use windows_sys::Win32::Foundation::HWND;
    use windows_sys::Win32::System::Registry::{
        RegCloseKey, RegOpenKeyExW, RegQueryValueExW, HKEY, HKEY_CURRENT_USER, KEY_READ,
    };
    use windows_sys::Win32::UI::Shell::ShellExecuteW;
    use windows_sys::Win32::UI::WindowsAndMessaging::SW_SHOWNORMAL;

    fn wide(s: &str) -> Vec<u16> {
        s.encode_utf16().chain(std::iter::once(0)).collect()
    }

    /// Hand `query` straight to the shell as if it had been typed into the
    /// Windows Run box or Explorer's address bar. When the text isn't a
    /// valid file path or URL, Windows' own "search the web" fallback
    /// kicks in: it opens *the user's actual default browser* and searches
    /// with *that browser's own default search engine* -- which is exactly
    /// "use the OS default", no hardcoded search-engine URL needed, and no
    /// way for us to get the engine wrong.
    pub fn open_default_browser_search(query: &str) -> bool {
        let op = wide("open");
        let file = wide(query);
        // SAFETY: all pointers are valid, NUL-terminated UTF-16 buffers that
        // outlive the call; ShellExecuteW does not retain them afterward.
        let result = unsafe {
            ShellExecuteW(
                0 as HWND,
                op.as_ptr(),
                file.as_ptr(),
                std::ptr::null(),
                std::ptr::null(),
                SW_SHOWNORMAL as i32,
            )
        };
        // Per the Win32 docs, a return value greater than 32 means success;
        // anything else (including the common error codes) is a failure.
        (result as isize) > 32
    }

    /// Best-effort: read the registry key Windows itself uses to remember
    /// the user's chosen default browser, and translate the handful of
    /// well-known ProgIds into a friendly name for display. Returns `None`
    /// on anything unexpected rather than guessing.
    pub fn default_browser_name() -> Option<String> {
        const PATH: &str =
            "Software\\Microsoft\\Windows\\Shell\\Associations\\UrlAssociations\\http\\UserChoice";
        let path_w = wide(PATH);
        let value_w = wide("ProgId");

        let mut hkey: HKEY = 0;
        // SAFETY: path_w is a valid NUL-terminated wide string; hkey is
        // written to on success and ignored otherwise.
        let opened = unsafe {
            RegOpenKeyExW(HKEY_CURRENT_USER, path_w.as_ptr(), 0, KEY_READ, &mut hkey)
        };
        if opened != 0 {
            return None;
        }

        let mut buf = [0u16; 256];
        let mut buf_len: u32 = (buf.len() * 2) as u32;
        // SAFETY: buf/buf_len describe a valid, correctly-sized output buffer.
        let queried = unsafe {
            RegQueryValueExW(
                hkey,
                value_w.as_ptr(),
                std::ptr::null(),
                std::ptr::null_mut(),
                buf.as_mut_ptr() as *mut u8,
                &mut buf_len,
            )
        };
        // SAFETY: hkey came from a successful RegOpenKeyExW above.
        unsafe { RegCloseKey(hkey) };
        if queried != 0 {
            return None;
        }

        let len_chars = (buf_len as usize / 2).saturating_sub(1).min(buf.len());
        let prog_id = String::from_utf16_lossy(&buf[..len_chars]);

        Some(match prog_id.as_str() {
            "ChromeHTML" => "Google Chrome".to_string(),
            "MSEdgeHTM" => "Microsoft Edge".to_string(),
            "FirefoxURL" | "FirefoxURL-308046B0AF4A39CB" => "Mozilla Firefox".to_string(),
            "BraveHTML" => "Brave".to_string(),
            "OperaStable" => "Opera".to_string(),
            "AppXq0fevzme2pys62n3e0fbqa7peapykr8v" => "Internet Explorer".to_string(),
            other => other.to_string(), // unknown ProgId -- show it raw rather than hide it
        })
    }

    /// Ask DWM for a translucent Mica/Acrylic backdrop on this window, for
    /// the frosted-glass look. Windows 11 (22621+) only -- on Windows 10 the
    /// call fails harmlessly and the window stays on egui's own semi-
    /// transparent fill colors, which is still *a* glass look, just without
    /// the real live blur-behind.
    pub fn enable_acrylic_backdrop(hwnd: isize) {
        // DWMWA_SYSTEMBACKDROP_TYPE = 38, DWMSBT_TRANSIENTWINDOW (Acrylic) = 3.
        // Not all windows-sys versions name these constants, so they're
        // passed as raw values with the meaning documented right here.
        const DWMWA_SYSTEMBACKDROP_TYPE: u32 = 38;
        const DWMSBT_TRANSIENTWINDOW: i32 = 3;
        let value = DWMSBT_TRANSIENTWINDOW;
        // SAFETY: hwnd is a live window handle for the duration of this call;
        // value is a plain i32 living on the stack. Failure (e.g. on
        // Windows 10) is ignored on purpose -- this is cosmetic, not load-bearing.
        unsafe {
            windows_sys::Win32::Graphics::Dwm::DwmSetWindowAttribute(
                hwnd as HWND,
                DWMWA_SYSTEMBACKDROP_TYPE,
                &value as *const i32 as *const std::ffi::c_void,
                std::mem::size_of::<i32>() as u32,
            );
        }
    }
}

#[cfg(windows)]
pub use win::{default_browser_name, enable_acrylic_backdrop, open_default_browser_search};

#[cfg(not(windows))]
pub fn open_default_browser_search(_query: &str) -> bool {
    false // nothing to open outside Windows in this skeleton
}

#[cfg(not(windows))]
pub fn default_browser_name() -> Option<String> {
    None
}

#[cfg(not(windows))]
#[allow(dead_code)] // only called from a #[cfg(windows)] call site
pub fn enable_acrylic_backdrop(_hwnd: isize) {}
