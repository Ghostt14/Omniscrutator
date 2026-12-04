// Everything Windows-specific that isn't the Everything search backend
// itself: opening the default browser's default search, detecting its
// name for display, and requesting a native Acrylic/Mica glass backdrop.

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

    pub fn open_default_browser_search(query: &str) -> bool {
        let op = wide("open");
        let file = wide(query);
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
        (result as isize) > 32
    }

    pub fn default_browser_name() -> Option<String> {
        const PATH: &str =
            "Software\\Microsoft\\Windows\\Shell\\Associations\\UrlAssociations\\http\\UserChoice";
        let path_w = wide(PATH);
        let value_w = wide("ProgId");

        let mut hkey: HKEY = 0;
        let opened = unsafe {
            RegOpenKeyExW(HKEY_CURRENT_USER, path_w.as_ptr(), 0, KEY_READ, &mut hkey)
        };
        if opened != 0 {
            return None;
        }

        let mut buf = [0u16; 256];
        let mut buf_len: u32 = (buf.len() * 2) as u32;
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
            other => other.to_string(),
        })
    }

    pub fn enable_acrylic_backdrop(hwnd: isize) {
        const DWMWA_SYSTEMBACKDROP_TYPE: u32 = 38;
        const DWMSBT_TRANSIENTWINDOW: i32 = 3;
        let value = DWMSBT_TRANSIENTWINDOW;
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
    false
}

#[cfg(not(windows))]
pub fn default_browser_name() -> Option<String> {
    None
}

#[cfg(not(windows))]
#[allow(dead_code)]
pub fn enable_acrylic_backdrop(_hwnd: isize) {}
