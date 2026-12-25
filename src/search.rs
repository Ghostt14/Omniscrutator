//! Everything search protocol helpers and result ranking.
//!
//! Omniscrutator talks to a running Everything client directly over its
//! window-message IPC (`EVERYTHING_TASKBAR_NOTIFICATION` + `WM_COPYDATA`),
//! the same protocol the official SDK DLL wraps. That means no DLL download
//! is needed. The byte layouts below come from Everything's public IPC
//! header (`Everything_IPC.h`).
//!
//! This module is pure so the encoders and parsers can be unit tested on
//! any platform.

use crate::format;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FileHit {
    pub name: String,
    pub full_path: String,
    pub is_dir: bool,
}

/// `dwData` for a Unicode version-2 query.
pub const IPC_QUERY2W: u32 = 18;
/// `dwData` for a Unicode version-1 query (Everything older than 1.4.1).
pub const IPC_QUERYW: u32 = 2;
/// Request flags: file name and path.
pub const REQUEST_NAME_PATH: u32 = 0x0000_0001 | 0x0000_0002;
/// Sort: name ascending (always instant in Everything).
pub const SORT_NAME_ASCENDING: u32 = 1;
/// Everything window class.
pub const IPC_WINDOW_CLASS: &str = "EVERYTHING_TASKBAR_NOTIFICATION";
/// `WM_USER`, used for the version/option messages.
pub const EVERYTHING_WM_IPC: u32 = 0x0400;

/// Builds a version-2 Unicode query: seven `u32` fields, then the
/// NUL-terminated UTF-16 search text.
pub fn encode_query2(search: &str, reply_hwnd: u32, reply_id: u32, max: u32) -> Vec<u8> {
    let mut out = Vec::with_capacity(28 + (search.len() + 1) * 2);
    for field in [
        reply_hwnd,
        reply_id,
        0, // search flags: no case/whole-word/path/regex
        0, // offset
        max,
        REQUEST_NAME_PATH,
        SORT_NAME_ASCENDING,
    ] {
        out.extend_from_slice(&field.to_le_bytes());
    }
    push_wide_nul(&mut out, search);
    out
}

/// Builds a version-1 Unicode query: five `u32` fields, then the
/// NUL-terminated UTF-16 search text.
pub fn encode_query1(search: &str, reply_hwnd: u32, reply_id: u32, max: u32) -> Vec<u8> {
    let mut out = Vec::with_capacity(20 + (search.len() + 1) * 2);
    for field in [reply_hwnd, reply_id, 0, 0, max] {
        out.extend_from_slice(&field.to_le_bytes());
    }
    push_wide_nul(&mut out, search);
    out
}

fn push_wide_nul(out: &mut Vec<u8>, text: &str) {
    for unit in text.encode_utf16() {
        out.extend_from_slice(&unit.to_le_bytes());
    }
    out.extend_from_slice(&0u16.to_le_bytes());
}

fn u32_at(data: &[u8], at: usize) -> Option<u32> {
    let s = data.get(at..at + 4)?;
    Some(u32::from_le_bytes([s[0], s[1], s[2], s[3]]))
}

fn wide_at(data: &[u8], at: usize, units: usize) -> Option<String> {
    let bytes = units.checked_mul(2)?;
    let end = at.checked_add(bytes)?;
    if end > data.len() {
        return None;
    }
    let v: Vec<u16> = data[at..end]
        .chunks_exact(2)
        .map(|c| u16::from_le_bytes([c[0], c[1]]))
        .collect();
    Some(String::from_utf16_lossy(&v))
}

fn wide_z_at(data: &[u8], at: usize) -> Option<String> {
    if at >= data.len() {
        return None;
    }
    let mut units: Vec<u16> = Vec::new();
    let mut p = at;
    loop {
        let s = data.get(p..p + 2)?;
        let u = u16::from_le_bytes([s[0], s[1]]);
        if u == 0 {
            break;
        }
        units.push(u);
        p += 2;
        if units.len() > 32_768 {
            return None;
        }
    }
    Some(String::from_utf16_lossy(&units))
}

/// Length-prefixed UTF-16 string: `u32` character count (without the
/// terminator), the characters, then one NUL unit.
fn read_lpwstr(data: &[u8], p: &mut usize) -> Option<String> {
    let len = u32_at(data, *p)? as usize;
    let start = p.checked_add(4)?;
    let text = wide_at(data, start, len)?;
    *p = start.checked_add((len + 1) * 2)?;
    if *p > data.len() {
        return None;
    }
    Some(text)
}

fn join_path(path: &str, name: &str) -> String {
    if path.is_empty() {
        name.to_string()
    } else if path.ends_with('\\') || path.ends_with('/') || name.starts_with('\\') {
        format!("{path}{name}")
    } else {
        format!("{path}\\{name}")
    }
}

/// Parses a version-2 result list (`EVERYTHING_IPC_LIST2`) that was requested
/// with `REQUEST_NAME_PATH`.
pub fn parse_list2(data: &[u8]) -> Option<Vec<FileHit>> {
    if data.len() < 20 {
        return None;
    }
    let numitems = u32_at(data, 4)? as usize;
    let request_flags = u32_at(data, 12)?;
    if request_flags & 0x1 == 0 {
        return None;
    }
    let has_path = request_flags & 0x2 != 0;
    let slots = (data.len() - 20) / 8;
    let count = numitems.min(slots).min(200_000);
    let mut out = Vec::with_capacity(count.min(1024));
    for i in 0..count {
        let base = 20 + i * 8;
        let flags = u32_at(data, base)?;
        let data_off = u32_at(data, base + 4)? as usize;
        let mut p = data_off;
        let name = read_lpwstr(data, &mut p)?;
        let path = if has_path { read_lpwstr(data, &mut p)? } else { String::new() };
        if name.is_empty() {
            continue;
        }
        let full_path = join_path(&path, &name);
        out.push(FileHit { name, full_path, is_dir: flags & 0x1 != 0 });
    }
    Some(out)
}

/// Parses a version-1 result list (`EVERYTHING_IPC_LISTW`).
pub fn parse_listw(data: &[u8]) -> Option<Vec<FileHit>> {
    if data.len() < 28 {
        return None;
    }
    let numitems = u32_at(data, 20)? as usize;
    let slots = (data.len() - 28) / 12;
    let count = numitems.min(slots).min(200_000);
    let mut out = Vec::with_capacity(count.min(1024));
    for i in 0..count {
        let base = 28 + i * 12;
        let flags = u32_at(data, base)?;
        let name_off = u32_at(data, base + 4)? as usize;
        let path_off = u32_at(data, base + 8)? as usize;
        let name = wide_z_at(data, name_off)?;
        let path = wide_z_at(data, path_off).unwrap_or_default();
        if name.is_empty() {
            continue;
        }
        let full_path = join_path(&path, &name);
        out.push(FileHit { name, full_path, is_dir: flags & 0x1 != 0 });
    }
    Some(out)
}

fn is_abs_path(s: &str) -> bool {
    s.starts_with("\\\\")
        || s.starts_with("//")
        || (s.len() >= 3 && s.as_bytes()[1] == b':' && (s.as_bytes()[2] == b'\\' || s.as_bytes()[2] == b'/'))
}

fn hit_from_full_path(full: &str) -> FileHit {
    let full = full.trim().to_string();
    let name = format::base_name(&full).to_string();
    let is_dir = full.ends_with('\\') || full.ends_with('/');
    FileHit { name, full_path: full.trim_end_matches(['\\', '/']).to_string(), is_dir }
}

/// Parses the JSON produced by `es.exe -export-json` / `-json`. The shape
/// varies with the ES version and the columns it prints, so every common
/// key is accepted.
pub fn parse_es_json(text: &str) -> Vec<FileHit> {
    let trimmed = text.trim().trim_start_matches('\u{feff}');
    if trimmed.is_empty() {
        return Vec::new();
    }
    let Ok(value) = serde_json::from_str::<serde_json::Value>(trimmed) else {
        return Vec::new();
    };
    let Some(items) = value.as_array() else {
        return Vec::new();
    };
    let mut out = Vec::new();
    for item in items {
        if let Some(obj) = item.as_object() {
            let s = |key: &str| obj.get(key).and_then(|v| v.as_str()).map(str::to_string);
            let filename = s("filename").or_else(|| s("name"));
            let path = s("path");
            let full = s("full_path").or_else(|| s("full_path_and_name"));
            let hit = if let Some(f) = full.filter(|f| !f.is_empty()) {
                Some(hit_from_full_path(&f))
            } else {
                match (filename, path.filter(|p| !p.is_empty())) {
                    (Some(f), _) if is_abs_path(&f) => Some(hit_from_full_path(&f)),
                    (Some(f), Some(p)) => {
                        let full_path = join_path(&p, &f);
                        Some(FileHit { name: f, full_path, is_dir: false })
                    }
                    (Some(f), None) => Some(FileHit { full_path: f.clone(), name: f, is_dir: false }),
                    _ => None,
                }
            };
            if let Some(hit) = hit {
                if !hit.name.is_empty() {
                    out.push(hit);
                }
            }
        } else if let Some(full) = item.as_str() {
            let hit = hit_from_full_path(full);
            if !hit.name.is_empty() {
                out.push(hit);
            }
        }
    }
    out
}

/// Default browser search URL for a query (Bing, the Windows default).
pub fn web_search_url(query: &str) -> String {
    format!("https://www.bing.com/search?q={}", format::url_encode(query.trim()))
}

/// Sorts Everything hits so exact and prefix name matches come first, then
/// apps, then other files, then folders. Removes duplicate paths.
pub fn rank_hits(hits: &mut Vec<FileHit>, query: &str) {
    let q = query.trim().to_lowercase();
    let mut seen = std::collections::HashSet::with_capacity(hits.len());
    hits.retain(|h| seen.insert(h.full_path.to_lowercase()));
    hits.sort_by_key(|h| {
        let name = h.name.to_lowercase();
        let name_rank = if q.is_empty() {
            1u8
        } else if name == q {
            0
        } else if name.starts_with(&q) {
            1
        } else {
            2
        };
        let kind_rank = if h.is_dir {
            4u8
        } else {
            let ext = name.rsplit_once('.').map(|(_, e)| e).unwrap_or("");
            match ext {
                "exe" | "lnk" | "bat" | "cmd" | "url" | "appref-ms" => 1,
                "png" | "jpg" | "jpeg" | "gif" | "webp" | "bmp" | "pdf" | "doc" | "docx" | "txt"
                | "md" | "xls" | "xlsx" | "ppt" | "pptx" | "zip" | "mp4" | "mkv" | "mp3" => 2,
                _ => 3,
            }
        };
        (name_rank, kind_rank, name.len(), name)
    });
}

/// Fuzzy score for the built-in app index. Higher is better; `None` means no
/// match. Empty query matches everything.
pub fn app_score(query: &str, name: &str) -> Option<i32> {
    let q = query.trim().to_lowercase();
    let n = name.to_lowercase();
    if q.is_empty() {
        return Some(100);
    }
    if n == q {
        return Some(2000);
    }
    if n.starts_with(&q) {
        return Some(1500 - n.len().min(200) as i32);
    }
    // Word boundary start (after a space, dash, underscore or dot).
    let bytes = n.as_bytes();
    for (i, _) in n.match_indices(&q) {
        if i > 0 {
            let prev = bytes[i - 1];
            if prev == b' ' || prev == b'-' || prev == b'_' || prev == b'.' {
                return Some(1200 - i.min(200) as i32);
            }
        }
    }
    if let Some(i) = n.find(&q) {
        return Some(900 - i.min(300) as i32);
    }
    // Subsequence match, penalising gaps.
    let mut from = 0usize;
    let mut gaps = 0i32;
    for ch in q.chars() {
        let rest = n.get(from..)?;
        let idx = rest.find(ch)?;
        gaps += idx.min(20) as i32;
        from += idx + ch.len_utf8();
    }
    Some(400 - gaps.min(300))
}

/// Searches a pre-built list of shortcuts/apps.
pub fn search_apps(entries: &[FileHit], query: &str, max: usize) -> Vec<FileHit> {
    if query.trim().is_empty() {
        return entries.iter().take(max).cloned().collect();
    }
    let mut scored: Vec<(i32, usize, FileHit)> = entries
        .iter()
        .enumerate()
        .filter_map(|(i, e)| app_score(query, &e.name).map(|s| (s, i, e.clone())))
        .collect();
    scored.sort_by(|a, b| b.0.cmp(&a.0).then(a.1.cmp(&b.1)));
    scored.into_iter().take(max).map(|(_, _, e)| e).collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn put_u32(v: &mut Vec<u8>, x: u32) {
        v.extend_from_slice(&x.to_le_bytes());
    }

    fn put_lpwstr(v: &mut Vec<u8>, s: &str) -> u32 {
        let off = v.len() as u32;
        let units: Vec<u16> = s.encode_utf16().collect();
        put_u32(v, units.len() as u32);
        for u in &units {
            v.extend_from_slice(&u.to_le_bytes());
        }
        v.extend_from_slice(&0u16.to_le_bytes());
        off
    }

    #[test]
    fn query2_layout() {
        let bytes = encode_query2("abc", 0x1234, 77, 50);
        assert_eq!(&bytes[0..4], &0x1234u32.to_le_bytes());
        assert_eq!(&bytes[4..8], &77u32.to_le_bytes());
        assert_eq!(&bytes[16..20], &50u32.to_le_bytes());
        assert_eq!(&bytes[20..24], &REQUEST_NAME_PATH.to_le_bytes());
        assert_eq!(&bytes[24..28], &SORT_NAME_ASCENDING.to_le_bytes());
        assert_eq!(bytes.len(), 28 + 4 * 2);
        assert_eq!(u16::from_le_bytes([bytes[28], bytes[29]]), b'a' as u16);
        assert_eq!(&bytes[bytes.len() - 2..], &[0, 0]);
    }

    #[test]
    fn list2_round_trip() {
        // Header + 2 items + data.
        let mut data = Vec::new();
        put_u32(&mut data, 2); // totitems
        put_u32(&mut data, 2); // numitems
        put_u32(&mut data, 0); // offset
        put_u32(&mut data, REQUEST_NAME_PATH); // request_flags
        put_u32(&mut data, SORT_NAME_ASCENDING);
        let items_at = data.len();
        put_u32(&mut data, 0); // item 0 flags not used yet
        put_u32(&mut data, 0); // item 0 data offset placeholder
        put_u32(&mut data, 1); // item 1 flags: folder
        put_u32(&mut data, 0);
        let d0 = put_lpwstr(&mut data, "notes.txt");
        put_lpwstr(&mut data, r"C:\Users\me");
        let d1 = put_lpwstr(&mut data, "Projects");
        put_lpwstr(&mut data, r"C:\Users\me");
        data[items_at + 4..items_at + 8].copy_from_slice(&d0.to_le_bytes());
        data[items_at + 12..items_at + 16].copy_from_slice(&d1.to_le_bytes());

        let hits = parse_list2(&data).expect("parse");
        assert_eq!(hits.len(), 2);
        assert_eq!(hits[0].name, "notes.txt");
        assert_eq!(hits[0].full_path, r"C:\Users\me\notes.txt");
        assert!(!hits[0].is_dir);
        assert_eq!(hits[1].name, "Projects");
        assert_eq!(hits[1].full_path, r"C:\Users\me\Projects");
        assert!(hits[1].is_dir);
    }

    #[test]
    fn list2_rejects_garbage() {
        assert!(parse_list2(&[]).is_none());
        assert!(parse_list2(&[0u8; 24]).is_none());
    }

    #[test]
    fn listw_parse() {
        let mut data = Vec::new();
        for v in [0u32, 0, 1, 0, 0, 1, 0] {
            put_u32(&mut data, v);
        }
        // item: flags, filename_offset, path_offset
        put_u32(&mut data, 0);
        put_u32(&mut data, 0);
        put_u32(&mut data, 0);
        let name_off = data.len() as u32;
        for u in "report.pdf".encode_utf16() {
            data.extend_from_slice(&u.to_le_bytes());
        }
        data.extend_from_slice(&0u16.to_le_bytes());
        let path_off = data.len() as u32;
        for u in r"D:\docs".encode_utf16() {
            data.extend_from_slice(&u.to_le_bytes());
        }
        data.extend_from_slice(&0u16.to_le_bytes());
        data[28 + 4..28 + 8].copy_from_slice(&name_off.to_le_bytes());
        data[28 + 8..28 + 12].copy_from_slice(&path_off.to_le_bytes());
        let hits = parse_listw(&data).expect("parse");
        assert_eq!(hits.len(), 1);
        assert_eq!(hits[0].full_path, r"D:\docs\report.pdf");
        assert!(!hits[0].is_dir);
    }

    #[test]
    fn es_json_shapes() {
        let a = r#"[{"filename":"C:\\Windows\\notepad.exe","size":"1234"}]"#;
        let hits = parse_es_json(a);
        assert_eq!(hits[0].name, "notepad.exe");
        assert_eq!(hits[0].full_path, r"C:\Windows\notepad.exe");

        let b = r#"[{"name":"chrome.exe","path":"C:\\Program Files\\Google\\Chrome"}]"#;
        let hits = parse_es_json(b);
        assert_eq!(hits[0].full_path, r"C:\Program Files\Google\Chrome\chrome.exe");

        let c = r#"[{"full_path":"D:\\a\\b.txt"}]"#;
        assert_eq!(parse_es_json(c)[0].name, "b.txt");

        assert!(parse_es_json("").is_empty());
        assert!(parse_es_json("not json").is_empty());
    }

    #[test]
    fn ranking_prefers_exact_and_prefix() {
        let mut hits = vec![
            FileHit { name: "mynotes.txt".into(), full_path: r"C:\mynotes.txt".into(), is_dir: false },
            FileHit { name: "notes".into(), full_path: r"C:\notes".into(), is_dir: true },
            FileHit { name: "notes.txt".into(), full_path: r"C:\notes.txt".into(), is_dir: false },
            FileHit { name: "notes-app.exe".into(), full_path: r"C:\notes-app.exe".into(), is_dir: false },
        ];
        rank_hits(&mut hits, "notes");
        assert_eq!(hits[0].name, "notes");
        // Within prefix matches, apps come before documents, then other files.
        assert_eq!(hits[1].name, "notes-app.exe");
        assert_eq!(hits[2].name, "notes.txt");
        assert_eq!(hits[3].name, "mynotes.txt");
    }

    #[test]
    fn app_scoring() {
        assert!(app_score("ch", "Google Chrome") > app_score("ch", "Photoshop Chroma"));
        assert!(app_score("calc", "Calculator").unwrap_or(0) > 0);
        assert!(app_score("clc", "Calculator").is_some());
        assert!(app_score("zzz", "Calculator").is_none());
        let entries = vec![
            FileHit { name: "Calculator".into(), full_path: r"C:\calc.lnk".into(), is_dir: false },
            FileHit { name: "Chrome".into(), full_path: r"C:\chrome.lnk".into(), is_dir: false },
        ];
        let r = search_apps(&entries, "chr", 5);
        assert_eq!(r[0].name, "Chrome");
    }

    #[test]
    fn web_urls() {
        assert_eq!(web_search_url("rust lang"), "https://www.bing.com/search?q=rust+lang");
    }
}
