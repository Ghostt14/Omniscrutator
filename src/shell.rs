//! Windows shell integration: opening files and links, revealing items in
//! File Explorer, hotkey text parsing, and the "Start with Windows" entry.

use crate::util::wide;
use windows_sys::Win32::System::Registry::*;
use windows_sys::Win32::UI::Shell::ShellExecuteW;
use windows_sys::Win32::UI::WindowsAndMessaging::SW_SHOWNORMAL;

/// Opens a file, folder or URL with its default handler.
pub fn open_path(path: &str) -> bool {
    let op = wide("open");
    let file = wide(path);
    let r = unsafe {
        ShellExecuteW(
            std::ptr::null_mut(),
            op.as_ptr(),
            file.as_ptr(),
            std::ptr::null(),
            std::ptr::null(),
            SW_SHOWNORMAL,
        )
    };
    (r as isize) > 32
}

pub fn open_url(url: &str) -> bool {
    open_path(url)
}

/// Opens File Explorer with the item selected (folders open directly).
pub fn reveal_in_explorer(path: &str) -> bool {
    if std::fs::metadata(path).map(|m| m.is_dir()).unwrap_or(false) {
        return open_path(path);
    }
    use std::os::windows::process::CommandExt;
    std::process::Command::new("explorer.exe")
        .raw_arg(format!("/select,\"{}\"", path))
        .spawn()
        .is_ok()
}

// ---------------------------------------------------------------------------
// Hotkey text <-> (modifiers, virtual key)
// ---------------------------------------------------------------------------

pub const HOTKEY_OPEN_ID: i32 = 1;
pub const HOTKEY_CLIP_ID: i32 = 2;

/// Parses strings such as `Alt+Space`, `Ctrl+Shift+V` or `F9`.
pub fn hotkey_parse(text: &str) -> Option<(u32, u32)> {
    let parts: Vec<&str> = text.split('+').map(str::trim).filter(|p| !p.is_empty()).collect();
    if parts.is_empty() {
        return None;
    }
    let (mod_parts, key_parts) = parts.split_at(parts.len() - 1);
    let key = key_parts[0];
    let mut mods: u32 = 0;
    for m in mod_parts {
        mods |= match m.to_ascii_lowercase().as_str() {
            "ctrl" | "control" => 0x0002,
            "alt" => 0x0001,
            "shift" => 0x0004,
            "win" | "super" | "cmd" => 0x0008,
            _ => return None,
        };
    }
    let vk = key_name_to_vk(key)?;
    Some((mods, vk))
}

fn key_name_to_vk(key: &str) -> Option<u32> {
    let k = key.trim().to_ascii_lowercase();
    let named: Option<u32> = match k.as_str() {
        "space" => Some(0x20),
        "enter" | "return" => Some(0x0D),
        "tab" => Some(0x09),
        "escape" | "esc" => Some(0x1B),
        "backspace" | "back" => Some(0x08),
        "delete" | "del" => Some(0x2E),
        "insert" | "ins" => Some(0x2D),
        "up" => Some(0x26),
        "down" => Some(0x28),
        "left" => Some(0x25),
        "right" => Some(0x27),
        "home" => Some(0x24),
        "end" => Some(0x23),
        "pageup" | "pgup" => Some(0x21),
        "pagedown" | "pgdn" => Some(0x22),
        _ => None,
    };
    if named.is_some() {
        return named;
    }
    if k.len() == 1 {
        let c = k.chars().next()?.to_ascii_uppercase();
        if c.is_ascii_alphanumeric() {
            return Some(c as u32);
        }
        return None;
    }
    if let Some(rest) = k.strip_prefix('f') {
        if let Ok(n) = rest.parse::<u32>() {
            if (1..=24).contains(&n) {
                return Some(0x70 + n - 1);
            }
        }
    }
    None
}

/// Formats modifiers + virtual key as a hotkey string. Returns `None` for
/// keys that cannot be used as a global shortcut alone (no modifier and not
/// an F-key).
pub fn hotkey_format(mods: u32, vk: u32) -> Option<String> {
    let key = vk_to_name(vk)?;
    let is_fkey = (0x70..=0x87).contains(&vk);
    if mods == 0 && !is_fkey {
        return None;
    }
    let mut parts: Vec<&str> = Vec::new();
    if mods & 0x0002 != 0 {
        parts.push("Ctrl");
    }
    if mods & 0x0001 != 0 {
        parts.push("Alt");
    }
    if mods & 0x0004 != 0 {
        parts.push("Shift");
    }
    if mods & 0x0008 != 0 {
        parts.push("Win");
    }
    parts.push(&key);
    Some(parts.join("+"))
}

fn vk_to_name(vk: u32) -> Option<String> {
    let name = match vk {
        0x20 => "Space".to_string(),
        0x0D => "Enter".to_string(),
        0x09 => "Tab".to_string(),
        0x1B => "Escape".to_string(),
        0x08 => "Backspace".to_string(),
        0x2E => "Delete".to_string(),
        0x2D => "Insert".to_string(),
        0x26 => "Up".to_string(),
        0x28 => "Down".to_string(),
        0x25 => "Left".to_string(),
        0x27 => "Right".to_string(),
        0x24 => "Home".to_string(),
        0x23 => "End".to_string(),
        0x21 => "PageUp".to_string(),
        0x22 => "PageDown".to_string(),
        0x41..=0x5A => ((vk as u8) as char).to_string(),
        0x30..=0x39 => ((vk as u8) as char).to_string(),
        0x70..=0x87 => format!("F{}", vk - 0x70 + 1),
        _ => return None,
    };
    Some(name)
}

// ---------------------------------------------------------------------------
// Start with Windows (HKCU Run key)
// ---------------------------------------------------------------------------

const RUN_KEY: &str = r"Software\Microsoft\Windows\CurrentVersion\Run";
const RUN_VALUE: &str = "Omniscrutator";

unsafe fn reg_get_hkcu(subkey: &str, value: &str) -> Option<String> {
    let mut hkey: HKEY = std::ptr::null_mut();
    let sub = wide(subkey);
    if RegOpenKeyExW(HKEY_CURRENT_USER, sub.as_ptr(), 0, KEY_READ, &mut hkey) != 0 {
        return None;
    }
    let name = wide(value);
    let mut ty: u32 = 0;
    let mut len: u32 = 0;
    let mut ok = false;
    if RegQueryValueExW(hkey, name.as_ptr(), std::ptr::null(), &mut ty, std::ptr::null_mut(), &mut len) == 0
        && len > 0
        && ty == REG_SZ
    {
        let mut buf = vec![0u16; (len as usize + 1) / 2 + 1];
        let mut len2 = (buf.len() * 2) as u32;
        if RegQueryValueExW(
            hkey,
            name.as_ptr(),
            std::ptr::null(),
            &mut ty,
            buf.as_mut_ptr() as *mut u8,
            &mut len2,
        ) == 0
        {
            let units = len2 as usize / 2;
            let end = buf[..units.min(buf.len())].iter().position(|&c| c == 0).unwrap_or(units.min(buf.len()));
            let text = String::from_utf16_lossy(&buf[..end]);
            RegCloseKey(hkey);
            return Some(text);
        }
    }
    let _ = &mut ok;
    RegCloseKey(hkey);
    None
}

pub fn startup_enabled() -> bool {
    unsafe { reg_get_hkcu(RUN_KEY, RUN_VALUE).is_some() }
}

pub fn set_startup(enabled: bool) -> bool {
    let Ok(exe) = std::env::current_exe() else {
        return false;
    };
    let sub = wide(RUN_KEY);
    let value = wide(RUN_VALUE);
    let mut hkey: HKEY = std::ptr::null_mut();
    let opened = unsafe {
        RegOpenKeyExW(HKEY_CURRENT_USER, sub.as_ptr(), 0, KEY_SET_VALUE | KEY_QUERY_VALUE, &mut hkey)
    };
    if opened != 0 {
        return false;
    }
    let ok = if enabled {
        let data = format!("\"{}\"", exe.to_string_lossy());
        let w = wide(&data);
        unsafe {
            RegSetValueExW(hkey, value.as_ptr(), 0, REG_SZ, w.as_ptr() as *const u8, (w.len() * 2) as u32) == 0
        }
    } else {
        let r = unsafe { RegDeleteValueW(hkey, value.as_ptr()) };
        r == 0 || r == 2
    };
    unsafe {
        RegCloseKey(hkey);
    }
    ok
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn hotkey_round_trip() {
        assert_eq!(hotkey_parse("Alt+Space"), Some((0x0001, 0x20)));
        assert_eq!(hotkey_parse("ctrl+shift+v"), Some((0x0006, 0x56)));
        assert_eq!(hotkey_parse("F9"), Some((0, 0x78)));
        assert_eq!(hotkey_parse("nonsense"), None);
        assert_eq!(hotkey_format(0x0001, 0x20).as_deref(), Some("Alt+Space"));
        assert_eq!(hotkey_format(0x0006, 0x56).as_deref(), Some("Ctrl+Shift+V"));
        assert_eq!(hotkey_format(0x0007, 0x20).as_deref(), Some("Ctrl+Alt+Shift+Space"));
        assert_eq!(hotkey_format(0, 0x20), None);
        assert_eq!(hotkey_format(0, 0x78).as_deref(), Some("F9"));
        let (m, v) = hotkey_parse(&hotkey_format(0x0001 | 0x0004, 0x20).unwrap()).unwrap();
        assert_eq!((m, v), (0x0005, 0x20));
    }
}
