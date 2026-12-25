//! Text helpers shared by the UI: sizes, ages, file kinds and URL encoding.
//! Everything here is platform independent and unit tested.

/// Human readable size: `0 B`, `512 B`, `1.4 KB`, `23 MB`, `1.2 GB`.
pub fn human_size(bytes: u64) -> String {
    if bytes < 1024 {
        return format!("{bytes} B");
    }
    let units = ["KB", "MB", "GB", "TB"];
    let mut value = bytes as f64 / 1024.0;
    let mut unit = 0usize;
    while value >= 1024.0 && unit < units.len() - 1 {
        value /= 1024.0;
        unit += 1;
    }
    if value >= 100.0 {
        format!("{:.0} {}", value, units[unit])
    } else if value >= 10.0 {
        format!("{:.1} {}", value, units[unit])
    } else {
        format!("{:.2} {}", value, units[unit])
    }
}

/// Age of a clipboard entry relative to `now_ms` (Unix milliseconds).
pub fn age(now_ms: u64, then_ms: u64) -> String {
    let secs = now_ms.saturating_sub(then_ms) / 1000;
    if secs < 45 {
        return "just now".to_string();
    }
    let mins = (secs + 30) / 60;
    if mins < 60 {
        return format!("{mins} min ago");
    }
    let hours = mins / 60;
    if hours < 24 {
        return format!("{hours} h ago");
    }
    let days = hours / 24;
    if days < 7 {
        return if days == 1 {
            "1 day ago".to_string()
        } else {
            format!("{days} days ago")
        };
    }
    let weeks = days / 7;
    if days < 30 {
        return if weeks == 1 {
            "1 week ago".to_string()
        } else {
            format!("{weeks} weeks ago")
        };
    }
    let months = days / 30;
    if months < 12 {
        return if months == 1 {
            "1 month ago".to_string()
        } else {
            format!("{months} months ago")
        };
    }
    let years = days / 365;
    if years <= 1 {
        "1 year ago".to_string()
    } else {
        format!("{years} years ago")
    }
}

/// What kind of file this is, for the coloured badge and icon choice.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct FileKind {
    /// Short badge text (`EXE`, `IMG`, `PDF`, ...).
    pub label: &'static str,
    /// Icon asset name in `assets/icons`.
    pub asset: &'static str,
    /// Badge colour as 0xRRGGBB.
    pub color: u32,
}

const C_APP: u32 = 0x7AA2F7;
const C_IMG: u32 = 0x9ECE6A;
const C_VID: u32 = 0xBB9AF7;
const C_AUD: u32 = 0x7DCFFF;
const C_DOC: u32 = 0xF7768E;
const C_XLS: u32 = 0x73DACA;
const C_PPT: u32 = 0xFF9E64;
const C_ZIP: u32 = 0xE0AF68;
const C_CODE: u32 = 0x7DCFFF;
const C_TXT: u32 = 0xC0CAF5;
const C_DIR: u32 = 0xE0AF68;
const C_FILE: u32 = 0x9AA5CE;

fn ext_of(name: &str) -> String {
    match name.rsplit_once('.') {
        Some((_, ext)) => ext.to_ascii_lowercase(),
        None => String::new(),
    }
}

pub fn is_image_name(name: &str) -> bool {
    matches!(
        ext_of(name).as_str(),
        "png" | "jpg" | "jpeg" | "gif" | "webp" | "bmp" | "ico" | "tif" | "tiff"
    )
}

pub fn file_kind(name: &str, is_dir: bool) -> FileKind {
    if is_dir {
        return FileKind { label: "DIR", asset: "file_folder", color: C_DIR };
    }
    let ext = ext_of(name);
    let kind = match ext.as_str() {
        "exe" | "bat" | "cmd" | "lnk" | "com" | "msi" | "appref-ms" | "url" => {
            FileKind { label: "APP", asset: "file_executable", color: C_APP }
        }
        "png" | "jpg" | "jpeg" | "gif" | "webp" | "bmp" | "ico" | "tif" | "tiff" | "svg" => {
            FileKind { label: "IMG", asset: "file_image", color: C_IMG }
        }
        "mp4" | "mkv" | "avi" | "mov" | "webm" | "wmv" | "m4v" | "flv" => {
            FileKind { label: "VID", asset: "file_video", color: C_VID }
        }
        "mp3" | "wav" | "flac" | "ogg" | "m4a" | "aac" | "wma" | "opus" => {
            FileKind { label: "AUD", asset: "file_audio", color: C_AUD }
        }
        "pdf" => FileKind { label: "PDF", asset: "file_pdf", color: C_DOC },
        "doc" | "docx" | "odt" | "rtf" => FileKind { label: "DOC", asset: "file_word", color: C_DOC },
        "xls" | "xlsx" | "ods" | "csv" => FileKind { label: "XLS", asset: "file_excel", color: C_XLS },
        "ppt" | "pptx" | "odp" => FileKind { label: "PPT", asset: "file_powerpoint", color: C_PPT },
        "zip" | "rar" | "7z" | "tar" | "gz" | "bz2" | "xz" | "iso" => {
            FileKind { label: "ZIP", asset: "file_archive", color: C_ZIP }
        }
        "txt" | "md" | "log" | "ini" | "cfg" | "conf" => {
            FileKind { label: "TXT", asset: "file_text", color: C_TXT }
        }
        "rs" | "py" | "js" | "ts" | "tsx" | "jsx" | "c" | "cc" | "cpp" | "h" | "hpp" | "cs"
        | "java" | "go" | "rb" | "php" | "lua" | "sh" | "ps1" | "json" | "xml" | "html" | "htm"
        | "css" | "scss" | "yml" | "yaml" | "toml" | "sql" => {
            FileKind { label: "CODE", asset: "file_code", color: C_CODE }
        }
        _ => FileKind { label: "FILE", asset: "file_file", color: C_FILE },
    };
    kind
}

/// Percent-encodes a query for use in a URL.
pub fn url_encode(text: &str) -> String {
    let mut out = String::with_capacity(text.len() * 2);
    for b in text.bytes() {
        match b {
            b'A'..=b'Z' | b'a'..=b'z' | b'0'..=b'9' | b'-' | b'_' | b'.' | b'~' => {
                out.push(b as char);
            }
            b' ' => out.push('+'),
            _ => out.push_str(&format!("%{:02X}", b)),
        }
    }
    out
}

/// File name part of a full path (`C:\a\b.txt` -> `b.txt`).
pub fn base_name(path: &str) -> &str {
    let trimmed = path.trim_end_matches(['\\', '/']);
    match trimmed.rfind(['\\', '/']) {
        Some(i) => &trimmed[i + 1..],
        None => trimmed,
    }
}

/// Parent folder part of a full path (`C:\a\b.txt` -> `C:\a`).
pub fn parent_path(path: &str) -> &str {
    let trimmed = path.trim_end_matches(['\\', '/']);
    match trimmed.rfind(['\\', '/']) {
        Some(0) => &trimmed[..1],
        Some(i) => {
            if i == 2 && trimmed.as_bytes().get(1) == Some(&b':') {
                &trimmed[..3]
            } else {
                &trimmed[..i]
            }
        }
        None => "",
    }
}

/// First `max_chars` characters of a single line of text, with an ellipsis.
pub fn first_line(text: &str, max_chars: usize) -> String {
    let line = text.lines().find(|l| !l.trim().is_empty()).unwrap_or("").trim();
    let mut out = String::new();
    for (i, ch) in line.chars().enumerate() {
        if i >= max_chars {
            out.push('…');
            break;
        }
        out.push(ch);
    }
    out
}

/// True when the text looks like a single web link.
pub fn looks_like_url(text: &str) -> bool {
    let t = text.trim();
    (t.starts_with("http://") || t.starts_with("https://")) && !t.contains(char::is_whitespace)
}

/// Formats a Windows FILETIME (100 ns ticks since 1601) as Unix milliseconds.
#[allow(dead_code)]
pub fn filetime_to_unix_ms(filetime: u64) -> u64 {
    const EPOCH_DIFF_100NS: u64 = 116_444_736_000_000_000;
    filetime.saturating_sub(EPOCH_DIFF_100NS) / 10_000
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sizes() {
        assert_eq!(human_size(0), "0 B");
        assert_eq!(human_size(999), "999 B");
        assert_eq!(human_size(1024), "1.00 KB");
        assert_eq!(human_size(15 * 1024), "15.0 KB");
        assert_eq!(human_size(150 * 1024), "150 KB");
        assert_eq!(human_size(5 * 1024 * 1024), "5.00 MB");
    }

    #[test]
    fn ages() {
        let now = 1_700_000_000_000u64;
        assert_eq!(age(now, now - 10_000), "just now");
        assert_eq!(age(now, now - 5 * 60_000), "5 min ago");
        assert_eq!(age(now, now - 3 * 3_600_000), "3 h ago");
        assert_eq!(age(now, now - 2 * 86_400_000), "2 days ago");
        assert_eq!(age(now, now - 10 * 86_400_000), "1 week ago");
        assert_eq!(age(now, now - 65 * 86_400_000), "2 months ago");
    }

    #[test]
    fn kinds_and_paths() {
        assert_eq!(file_kind("chrome.exe", false).label, "APP");
        assert_eq!(file_kind("photo.JPG", false).asset, "file_image");
        assert_eq!(file_kind("report.pdf", false).label, "PDF");
        assert_eq!(file_kind("Projects", true).asset, "file_folder");
        assert_eq!(file_kind("data.bin", false).label, "FILE");
        assert_eq!(base_name(r"C:\Users\me\notes.txt"), "notes.txt");
        assert_eq!(parent_path(r"C:\Users\me\notes.txt"), r"C:\Users\me");
        assert_eq!(parent_path(r"C:\notes.txt"), r"C:\");
        assert_eq!(base_name(r"C:\Users\me\Projects\\"), "Projects");
    }

    #[test]
    fn urls_and_filetime() {
        assert_eq!(url_encode("c++ tips & tricks"), "c%2B%2B+tips+%26+tricks");
        assert!(looks_like_url("https://example.com/a"));
        assert!(!looks_like_url("https://example.com has space"));
        // 2023-05-26T00:40:00Z
        assert_eq!(filetime_to_unix_ms(133_295_352_000_000_000), 1_685_061_600_000);
    }
}
