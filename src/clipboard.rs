//! Native Windows clipboard access for the clipboard history: reading copied
//! text, links, files and images, and writing a history entry back to the
//! clipboard.

use crate::format;
use crate::history::ClipBody;
use crate::thumbs;
use crate::util::wide;
use std::ffi::c_void;
use std::path::Path;
use std::time::{Duration, SystemTime, UNIX_EPOCH};
use windows_sys::core::GUID;
use windows_sys::Win32::Foundation::*;
use windows_sys::Win32::Graphics::Gdi::*;
use windows_sys::Win32::Graphics::GdiPlus::*;
use windows_sys::Win32::System::DataExchange::*;
use windows_sys::Win32::System::Memory::*;
use windows_sys::Win32::UI::Shell::{DragQueryFileW, HDROP};

const CF_UNICODETEXT: u32 = 13;
const CF_DIB: u32 = 8;
const CF_DIBV5: u32 = 17;
const CF_HDROP: u32 = 15;

pub fn now_ms() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_millis() as u64).unwrap_or(0)
}

/// Current clipboard sequence number; changes after every clipboard update.
pub fn sequence() -> u32 {
    unsafe { GetClipboardSequenceNumber() }
}

fn open_retry() -> bool {
    for _ in 0..8 {
        if unsafe { OpenClipboard(std::ptr::null_mut()) } != 0 {
            return true;
        }
        std::thread::sleep(Duration::from_millis(10));
    }
    false
}

fn reg_format(name: &str) -> u32 {
    let w = wide(name);
    unsafe { RegisterClipboardFormatW(w.as_ptr()) }
}

unsafe fn get_handle(fmt: u32) -> Option<HANDLE> {
    let h = GetClipboardData(fmt);
    if h.is_null() {
        None
    } else {
        Some(h)
    }
}

unsafe fn global_bytes(handle: HANDLE) -> Option<Vec<u8>> {
    let h = handle as HGLOBAL;
    let ptr = GlobalLock(h);
    if ptr.is_null() {
        return None;
    }
    let size = GlobalSize(h);
    let out = if size > 0 {
        std::slice::from_raw_parts(ptr as *const u8, size).to_vec()
    } else {
        Vec::new()
    };
    GlobalUnlock(h);
    Some(out)
}

unsafe fn global_wide_text(handle: HANDLE) -> Option<String> {
    let h = handle as HGLOBAL;
    let ptr = GlobalLock(h);
    if ptr.is_null() {
        return None;
    }
    let size = GlobalSize(h) / 2;
    let units = std::slice::from_raw_parts(ptr as *const u16, size);
    let end = units.iter().position(|&c| c == 0).unwrap_or(units.len());
    let out = String::from_utf16_lossy(&units[..end]);
    GlobalUnlock(h);
    Some(out)
}

fn hglobal_from_bytes(bytes: &[u8]) -> HGLOBAL {
    unsafe {
        let h = GlobalAlloc(GMEM_MOVEABLE, bytes.len().max(1));
        if h.is_null() {
            return std::ptr::null_mut();
        }
        let p = GlobalLock(h);
        if p.is_null() {
            GlobalFree(h);
            return std::ptr::null_mut();
        }
        std::ptr::copy_nonoverlapping(bytes.as_ptr(), p as *mut u8, bytes.len());
        GlobalUnlock(h);
        h
    }
}

fn fnv1a(bytes: &[u8]) -> u64 {
    let mut hash: u64 = 0xcbf2_9ce4_8422_2325;
    for &b in bytes {
        hash ^= b as u64;
        hash = hash.wrapping_mul(0x0000_0100_0000_01b3);
    }
    hash
}

unsafe fn wptr_to_string(p: *const u16) -> String {
    if p.is_null() {
        return String::new();
    }
    let mut len = 0usize;
    while *p.add(len) != 0 && len < 512 {
        len += 1;
    }
    String::from_utf16_lossy(std::slice::from_raw_parts(p, len))
}

fn png_encoder_clsid() -> Option<GUID> {
    unsafe {
        let (mut num, mut size) = (0u32, 0u32);
        if GdipGetImageEncodersSize(&mut num, &mut size) != 0 || size == 0 || num == 0 {
            return None;
        }
        let mut buf = vec![0u8; size as usize];
        if GdipGetImageEncoders(num, size, buf.as_mut_ptr() as *mut ImageCodecInfo) != 0 {
            return None;
        }
        let infos = std::slice::from_raw_parts(buf.as_ptr() as *const ImageCodecInfo, num as usize);
        for info in infos {
            if wptr_to_string(info.MimeType) == "image/png" {
                return Some(info.Clsid);
            }
        }
        None
    }
}

fn is_png(bytes: &[u8]) -> bool {
    bytes.len() >= 8 && bytes[..8] == [0x89, b'P', b'N', b'G', 0x0D, 0x0A, 0x1A, 0x0A]
}

fn save_png_bytes(clip_dir: &Path, image_file: &str, bytes: &[u8]) -> Option<ClipBody> {
    std::fs::create_dir_all(clip_dir).ok()?;
    let path = clip_dir.join(image_file);
    std::fs::write(&path, bytes).ok()?;
    let (w, h) = thumbs::image_dims(&path)?;
    let mut hash = fnv1a(bytes);
    if hash == 0 {
        hash = 1;
    }
    Some(ClipBody::Image { file: image_file.to_string(), w, h, hash })
}

/// Converts a clipboard DIB (`CF_DIB` / `CF_DIBV5`) to a PNG file.
unsafe fn save_dib_as_png(clip_dir: &Path, image_file: &str, bytes: &[u8]) -> Option<ClipBody> {
    if bytes.len() < 40 {
        return None;
    }
    let rd_u32 = |o: usize| -> u32 {
        u32::from_le_bytes([bytes[o], bytes[o + 1], bytes[o + 2], bytes[o + 3]])
    };
    let bi_size = rd_u32(0) as usize;
    let bi_width = rd_u32(4) as i32;
    let bi_height = rd_u32(8) as i32;
    let bit_count = u16::from_le_bytes([bytes[14], bytes[15]]) as u32;
    let compression = rd_u32(16);
    let clr_used = rd_u32(32);
    let header = bi_size.max(40);
    if bi_width <= 0 || bi_height == 0 || header > bytes.len() {
        return None;
    }
    let masks = if compression == BI_BITFIELDS && bi_size == 40 { 12 } else { 0 };
    let palette = if bit_count <= 8 {
        (if clr_used != 0 { clr_used } else { 1 << bit_count }) as usize * 4
    } else {
        0
    };
    let bits_off = header + masks + palette;
    if bits_off >= bytes.len() {
        return None;
    }
    let hdc = GetDC(std::ptr::null_mut());
    let hbm = CreateDIBitmap(
        hdc,
        bytes.as_ptr() as *const BITMAPINFOHEADER,
        CBM_INIT as u32,
        bytes.as_ptr().add(bits_off) as *const c_void,
        bytes.as_ptr() as *const BITMAPINFO,
        DIB_RGB_COLORS,
    );
    ReleaseDC(std::ptr::null_mut(), hdc);
    if hbm.is_null() {
        return None;
    }
    let mut bmp: *mut GpBitmap = std::ptr::null_mut();
    let made = GdipCreateBitmapFromHBITMAP(hbm, std::ptr::null_mut(), &mut bmp) == 0 && !bmp.is_null();
    DeleteObject(hbm);
    if !made {
        return None;
    }
    let png = png_encoder_clsid();
    let result = (|| -> Option<ClipBody> {
        let clsid = png?;
        std::fs::create_dir_all(clip_dir).ok()?;
        let path = clip_dir.join(image_file);
        let wpath = wide(&path.to_string_lossy());
        if GdipSaveImageToFile(bmp as *mut GpImage, wpath.as_ptr(), &clsid, std::ptr::null()) != 0 {
            return None;
        }
        let (w, h) = thumbs::image_dims(&path)?;
        let saved = std::fs::read(&path).ok()?;
        let mut hash = fnv1a(&saved);
        if hash == 0 {
            hash = 1;
        }
        Some(ClipBody::Image { file: image_file.to_string(), w, h, hash })
    })();
    GdipDisposeImage(bmp as *mut GpImage);
    if result.is_none() {
        let _ = std::fs::remove_file(clip_dir.join(image_file));
    }
    result
}

unsafe fn read_hdrop(handle: HANDLE) -> Option<Vec<String>> {
    let count = DragQueryFileW(handle as HDROP, 0xFFFF_FFFF, std::ptr::null_mut(), 0);
    if count == 0 {
        return None;
    }
    let mut out = Vec::with_capacity(count as usize);
    for i in 0..count {
        let len = DragQueryFileW(handle as HDROP, i, std::ptr::null_mut(), 0) as usize;
        if len == 0 {
            continue;
        }
        let mut buf = vec![0u16; len + 1];
        let got = DragQueryFileW(handle as HDROP, i, buf.as_mut_ptr(), (len + 1) as u32) as usize;
        out.push(String::from_utf16_lossy(&buf[..got.min(len)]));
    }
    if out.is_empty() {
        None
    } else {
        Some(out)
    }
}

/// Reads the clipboard and turns it into a history entry. `image_file` is the
/// PNG file name (inside `clip_dir`) to use when the clipboard holds an image.
/// Returns `None` when the clipboard has nothing usable or the source app
/// marked the content as private.
pub fn capture(clip_dir: &Path, image_file: &str) -> Option<ClipBody> {
    if !open_retry() {
        return None;
    }
    let out = unsafe { capture_open(clip_dir, image_file) };
    unsafe {
        CloseClipboard();
    }
    out
}

unsafe fn capture_open(clip_dir: &Path, image_file: &str) -> Option<ClipBody> {
    // Respect apps that ask clipboard tools not to record their data
    // (password managers and the like).
    let excl = reg_format("ExcludeClipboardContentFromMonitorProcessing");
    if excl != 0 && IsClipboardFormatAvailable(excl) != 0 {
        return None;
    }
    let can_include = reg_format("CanIncludeInClipboardHistory");
    if can_include != 0 && IsClipboardFormatAvailable(can_include) != 0 {
        if let Some(h) = get_handle(can_include) {
            if let Some(bytes) = global_bytes(h) {
                if bytes.len() >= 4 && u32::from_le_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]) == 0 {
                    return None;
                }
            }
        }
    }
    // 1. Files.
    if IsClipboardFormatAvailable(CF_HDROP) != 0 {
        if let Some(h) = get_handle(CF_HDROP) {
            if let Some(paths) = read_hdrop(h) {
                return Some(ClipBody::Files(paths));
            }
        }
    }
    // 2. Images: raw PNG first, then DIB converted through GDI+.
    for name in ["PNG", "image/png"] {
        let fmt = reg_format(name);
        if fmt != 0 && IsClipboardFormatAvailable(fmt) != 0 {
            if let Some(h) = get_handle(fmt) {
                if let Some(bytes) = global_bytes(h) {
                    if is_png(&bytes) {
                        if let Some(body) = save_png_bytes(clip_dir, image_file, &bytes) {
                            return Some(body);
                        }
                    }
                }
            }
        }
    }
    let dib_fmt = if IsClipboardFormatAvailable(CF_DIB) != 0 {
        Some(CF_DIB)
    } else if IsClipboardFormatAvailable(CF_DIBV5) != 0 {
        Some(CF_DIBV5)
    } else {
        None
    };
    if let Some(fmt) = dib_fmt {
        if let Some(h) = get_handle(fmt) {
            if let Some(bytes) = global_bytes(h) {
                if let Some(body) = save_dib_as_png(clip_dir, image_file, &bytes) {
                    return Some(body);
                }
            }
        }
    }
    // 3. Text.
    if IsClipboardFormatAvailable(CF_UNICODETEXT) != 0 {
        if let Some(h) = get_handle(CF_UNICODETEXT) {
            if let Some(text) = global_wide_text(h) {
                if text.trim().is_empty() {
                    return None;
                }
                let mut s = text;
                if s.chars().count() > 200_000 {
                    s = s.chars().take(200_000).collect::<String>();
                    s.push('…');
                }
                return Some(if format::looks_like_url(&s) {
                    ClipBody::Link(s)
                } else {
                    ClipBody::Text(s)
                });
            }
        }
    }
    None
}

/// Reads plain text from the clipboard (used by Ctrl+V in the search box).
pub fn read_text() -> Option<String> {
    if !open_retry() {
        return None;
    }
    let out = unsafe {
        if IsClipboardFormatAvailable(CF_UNICODETEXT) != 0 {
            get_handle(CF_UNICODETEXT).and_then(|h| global_wide_text(h))
        } else {
            None
        }
    };
    unsafe {
        CloseClipboard();
    }
    out.filter(|t| !t.is_empty())
}

/// Writes a history entry back to the clipboard.
pub fn write_body(body: &ClipBody, clip_dir: &Path) -> bool {
    if !open_retry() {
        return false;
    }
    let ok = unsafe { write_open(body, clip_dir) };
    unsafe {
        CloseClipboard();
    }
    ok
}

unsafe fn set_data(fmt: u32, bytes: &[u8]) -> bool {
    let h = hglobal_from_bytes(bytes);
    if h.is_null() {
        return false;
    }
    if SetClipboardData(fmt, h as HANDLE).is_null() {
        GlobalFree(h);
        return false;
    }
    true
}

unsafe fn write_open(body: &ClipBody, clip_dir: &Path) -> bool {
    EmptyClipboard();
    match body {
        ClipBody::Text(s) | ClipBody::Link(s) => {
            let mut bytes = Vec::with_capacity((s.len() + 1) * 2);
            for u in s.encode_utf16() {
                bytes.extend_from_slice(&u.to_le_bytes());
            }
            bytes.extend_from_slice(&0u16.to_le_bytes());
            set_data(CF_UNICODETEXT, &bytes)
        }
        ClipBody::Files(paths) if !paths.is_empty() => {
            let mut bytes: Vec<u8> = Vec::new();
            // DROPFILES: pFiles (offset of the file list), pt, fNC, fWide.
            bytes.extend_from_slice(&20u32.to_le_bytes());
            bytes.extend_from_slice(&0i32.to_le_bytes());
            bytes.extend_from_slice(&0i32.to_le_bytes());
            bytes.extend_from_slice(&0i32.to_le_bytes());
            bytes.extend_from_slice(&1i32.to_le_bytes());
            for p in paths {
                for u in p.encode_utf16() {
                    bytes.extend_from_slice(&u.to_le_bytes());
                }
                bytes.extend_from_slice(&0u16.to_le_bytes());
            }
            bytes.extend_from_slice(&0u16.to_le_bytes());
            set_data(CF_HDROP, &bytes)
        }
        ClipBody::Image { file, .. } => {
            let path = clip_dir.join(file);
            let wpath = wide(&path.to_string_lossy());
            let mut bmp: *mut GpBitmap = std::ptr::null_mut();
            if GdipCreateBitmapFromFile(wpath.as_ptr(), &mut bmp) != 0 || bmp.is_null() {
                return false;
            }
            let (mut w, mut h) = (0u32, 0u32);
            GdipGetImageWidth(bmp as *mut GpImage, &mut w);
            GdipGetImageHeight(bmp as *mut GpImage, &mut h);
            let mut hbm: HBITMAP = std::ptr::null_mut();
            let made = GdipCreateHBITMAPFromBitmap(bmp, &mut hbm, 0xFFFF_FFFF) == 0 && !hbm.is_null();
            GdipDisposeImage(bmp as *mut GpImage);
            if !made || w == 0 || h == 0 {
                return false;
            }
            let hdc = GetDC(std::ptr::null_mut());
            let mut bmi: BITMAPINFO = std::mem::zeroed();
            bmi.bmiHeader.biSize = std::mem::size_of::<BITMAPINFOHEADER>() as u32;
            bmi.bmiHeader.biWidth = w as i32;
            bmi.bmiHeader.biHeight = h as i32;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            let mut pixels = vec![0u8; (w as usize) * (h as usize) * 4];
            let lines = GetDIBits(
                hdc,
                hbm,
                0,
                h,
                pixels.as_mut_ptr() as *mut c_void,
                &mut bmi,
                DIB_RGB_COLORS,
            );
            ReleaseDC(std::ptr::null_mut(), hdc);
            DeleteObject(hbm);
            if lines == 0 {
                return false;
            }
            let hdr_len = std::mem::size_of::<BITMAPINFOHEADER>();
            let mut dib = Vec::with_capacity(hdr_len + pixels.len());
            let hdr = std::slice::from_raw_parts(
                &bmi.bmiHeader as *const BITMAPINFOHEADER as *const u8,
                hdr_len,
            );
            dib.extend_from_slice(hdr);
            dib.extend_from_slice(&pixels);
            set_data(CF_DIB, &dib)
        }
        _ => false,
    }
}

/// Deletes saved clipboard images that no history entry references anymore.
pub fn cleanup_images(clip_dir: &Path, keep: &[&str]) {
    let entries = match std::fs::read_dir(clip_dir) {
        std::result::Result::Ok(e) => e,
        std::result::Result::Err(_) => return,
    };
    for entry in entries.flatten() {
        let name = entry.file_name().to_string_lossy().to_string();
        if name.starts_with("clip_") && name.ends_with(".png") && !keep.contains(&name.as_str()) {
            let _ = std::fs::remove_file(entry.path());
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn png_signature_and_hash() {
        assert!(is_png(&[0x89, b'P', b'N', b'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0]));
        assert!(!is_png(b"not a png"));
        assert_ne!(fnv1a(b"a"), fnv1a(b"b"));
        assert_ne!(fnv1a(b""), 0);
    }
}
