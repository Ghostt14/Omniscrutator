//! Image thumbnails for the preview pane, decoded with GDI+ (already linked
//! for drawing, so no extra image decoders or libraries are needed).

use crate::util::wide;
use std::path::Path;
use windows_sys::Win32::Graphics::GdiPlus::*;

/// A decoded thumbnail bitmap. Freed on drop.
pub struct Thumb {
    pub bmp: *mut GpBitmap,
    pub w: u32,
    pub h: u32,
}

impl Drop for Thumb {
    fn drop(&mut self) {
        if !self.bmp.is_null() {
            unsafe {
                GdipDisposeImage(self.bmp as *mut GpImage);
            }
            self.bmp = std::ptr::null_mut();
        }
    }
}

/// Reads the pixel size of an image file without keeping it decoded.
pub fn image_dims(path: &Path) -> Option<(u32, u32)> {
    let w = wide(&path.to_string_lossy());
    let mut bmp: *mut GpBitmap = std::ptr::null_mut();
    if unsafe { GdipCreateBitmapFromFile(w.as_ptr(), &mut bmp) } != 0 || bmp.is_null() {
        return None;
    }
    let (mut iw, mut ih) = (0u32, 0u32);
    let ok = unsafe {
        GdipGetImageWidth(bmp as *mut GpImage, &mut iw);
        GdipGetImageHeight(bmp as *mut GpImage, &mut ih);
        GdipDisposeImage(bmp as *mut GpImage);
        true
    };
    if ok && iw > 0 && ih > 0 {
        Some((iw, ih))
    } else {
        None
    }
}

/// Loads a thumbnail of an image file that fits inside `max_w` x `max_h`.
pub fn load_thumbnail(path: &Path, max_w: u32, max_h: u32) -> Option<Thumb> {
    if !path.is_file() {
        return None;
    }
    let w = wide(&path.to_string_lossy());
    let mut bmp: *mut GpBitmap = std::ptr::null_mut();
    if unsafe { GdipCreateBitmapFromFile(w.as_ptr(), &mut bmp) } != 0 || bmp.is_null() {
        return None;
    }
    let (mut iw, mut ih) = (0u32, 0u32);
    unsafe {
        GdipGetImageWidth(bmp as *mut GpImage, &mut iw);
        GdipGetImageHeight(bmp as *mut GpImage, &mut ih);
    }
    if iw == 0 || ih == 0 {
        unsafe {
            GdipDisposeImage(bmp as *mut GpImage);
        }
        return None;
    }
    // Scale target so the requested box keeps the aspect ratio.
    let scale = (max_w as f32 / iw as f32).min(max_h as f32 / ih as f32).min(1.0);
    let tw = ((iw as f32 * scale).round() as u32).max(1);
    let th = ((ih as f32 * scale).round() as u32).max(1);
    let mut thumb: *mut GpImage = std::ptr::null_mut();
    let ok = unsafe {
        GdipGetImageThumbnail(bmp as *mut GpImage, tw, th, &mut thumb, 0, std::ptr::null_mut())
    } == 0
        && !thumb.is_null();
    unsafe {
        GdipDisposeImage(bmp as *mut GpImage);
    }
    if !ok {
        return None;
    }
    let (mut rw, mut rh) = (0u32, 0u32);
    unsafe {
        GdipGetImageWidth(thumb, &mut rw);
        GdipGetImageHeight(thumb, &mut rh);
    }
    Some(Thumb { bmp: thumb as *mut GpBitmap, w: rw.max(1), h: rh.max(1) })
}
