//! Clipboard history model and storage. Pure logic, unit tested; the Windows
//! glue (reading and writing the real clipboard, saving images) lives in
//! `clipboard.rs`.

use serde::{Deserialize, Serialize};
use std::path::Path;

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum ClipBody {
    /// Plain text.
    Text(String),
    /// A single web link (also plain text when copied back).
    Link(String),
    /// One or more copied files or folders.
    Files(Vec<String>),
    /// A copied image saved as a PNG file next to the history.
    Image { file: String, w: u32, h: u32, hash: u64 },
}

impl ClipBody {
    #[allow(dead_code)]
    pub fn text(&self) -> Option<&str> {
        match self {
            ClipBody::Text(s) | ClipBody::Link(s) => Some(s),
            _ => None,
        }
    }

    pub fn badge(&self) -> (&'static str, u32) {
        match self {
            ClipBody::Text(_) => ("TXT", 0xC0CAF5),
            ClipBody::Link(_) => ("LINK", 0x7AA2F7),
            ClipBody::Files(_) => ("FILES", 0xE0AF68),
            ClipBody::Image { .. } => ("IMG", 0x9ECE6A),
        }
    }

    fn same(&self, other: &ClipBody) -> bool {
        match (self, other) {
            (ClipBody::Text(a), ClipBody::Text(b)) => a == b,
            (ClipBody::Link(a), ClipBody::Link(b)) => a == b,
            (ClipBody::Text(a), ClipBody::Link(b)) | (ClipBody::Link(a), ClipBody::Text(b)) => a == b,
            (ClipBody::Files(a), ClipBody::Files(b)) => a == b,
            (ClipBody::Image { hash: a, .. }, ClipBody::Image { hash: b, .. }) => a == b && *a != 0,
            _ => false,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ClipEntry {
    pub id: u64,
    /// Unix milliseconds when the item was copied.
    pub ts: u64,
    pub body: ClipBody,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct ClipStore {
    pub entries: Vec<ClipEntry>,
    pub next_id: u64,
}

#[allow(dead_code)]
pub struct RecordResult {
    pub id: u64,
    /// True when an identical entry was already stored (it was moved to the top).
    pub duplicate: bool,
    /// Entries that left the history and can be cleaned up (image files).
    pub dropped: Vec<ClipEntry>,
}

impl ClipStore {
    pub fn load(path: &Path) -> Self {
        let mut store: ClipStore = std::fs::read_to_string(path)
            .ok()
            .and_then(|text| serde_json::from_str(&text).ok())
            .unwrap_or_default();
        let max_id = store.entries.iter().map(|e| e.id).max().unwrap_or(0);
        store.next_id = store.next_id.max(max_id + 1).max(1);
        store
    }

    pub fn save(&self, path: &Path) -> bool {
        if let Some(parent) = path.parent() {
            let _ = std::fs::create_dir_all(parent);
        }
        match serde_json::to_string(self) {
            Ok(text) => std::fs::write(path, text).is_ok(),
            Err(_) => false,
        }
    }

    pub fn get(&self, id: u64) -> Option<&ClipEntry> {
        self.entries.iter().find(|e| e.id == id)
    }

    /// Id that the next recorded entry will get (used to name its image file).
    pub fn peek_id(&self) -> u64 {
        self.next_id.max(1)
    }

    /// Adds an entry to the top. An identical entry is moved to the top
    /// instead of being stored twice. Keeps at most `limit` entries.
    pub fn record(&mut self, body: ClipBody, ts: u64, limit: usize) -> RecordResult {
        let limit = limit.max(1);
        if let Some(pos) = self.entries.iter().position(|e| e.body.same(&body)) {
            let mut entry = self.entries.remove(pos);
            entry.ts = ts;
            let id = entry.id;
            self.entries.insert(0, entry);
            return RecordResult { id, duplicate: true, dropped: Vec::new() };
        }
        let id = self.next_id.max(1);
        self.next_id = id + 1;
        self.entries.insert(0, ClipEntry { id, ts, body });
        let mut dropped = Vec::new();
        while self.entries.len() > limit {
            if let Some(e) = self.entries.pop() {
                dropped.push(e);
            }
        }
        RecordResult { id, duplicate: false, dropped }
    }

    pub fn remove(&mut self, id: u64) -> Option<ClipEntry> {
        let pos = self.entries.iter().position(|e| e.id == id)?;
        Some(self.entries.remove(pos))
    }

    pub fn clear(&mut self, limit: usize) -> Vec<ClipEntry> {
        let _ = limit;
        let old = std::mem::take(&mut self.entries);
        old
    }

    /// Entries matching `query` (newest first). An empty query lists all.
    pub fn search(&self, query: &str, limit: usize) -> Vec<&ClipEntry> {
        let q = query.trim().to_lowercase();
        self.entries
            .iter()
            .filter(|e| {
                if q.is_empty() {
                    return true;
                }
                match &e.body {
                    ClipBody::Text(t) | ClipBody::Link(t) => t.to_lowercase().contains(&q),
                    ClipBody::Files(paths) => paths.iter().any(|p| p.to_lowercase().contains(&q)),
                    ClipBody::Image { .. } => "image".contains(&q) || "png".contains(&q) || "img".contains(&q),
                }
            })
            .take(limit)
            .collect()
    }

    /// PNG file names currently referenced by image entries.
    pub fn image_files(&self) -> Vec<&str> {
        self.entries
            .iter()
            .filter_map(|e| match &e.body {
                ClipBody::Image { file, .. } => Some(file.as_str()),
                _ => None,
            })
            .collect()
    }

    #[allow(dead_code)]
    pub fn image_count(&self) -> usize {
        self.entries.iter().filter(|e| matches!(e.body, ClipBody::Image { .. })).count()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn text(s: &str) -> ClipBody {
        ClipBody::Text(s.to_string())
    }

    #[test]
    fn record_dedupes_and_moves_to_top() {
        let mut store = ClipStore::default();
        let a = store.record(text("one"), 100, 10);
        assert!(!a.duplicate);
        let b = store.record(text("two"), 200, 10);
        assert!(!b.duplicate);
        assert_eq!(store.entries[0].body, text("two"));
        let again = store.record(text("one"), 300, 10);
        assert!(again.duplicate);
        assert_eq!(again.id, a.id);
        assert_eq!(store.entries.len(), 2);
        assert_eq!(store.entries[0].body, text("one"));
        assert_eq!(store.entries[0].ts, 300);
        assert_eq!(store.entries[1].body, text("two"));
        let _ = b;
    }

    #[test]
    fn record_caps_length() {
        let mut store = ClipStore::default();
        for i in 0..5 {
            store.record(text(&format!("item {i}")), i, 3);
        }
        assert_eq!(store.entries.len(), 3);
        assert_eq!(store.entries[0].body, text("item 4"));
        assert_eq!(store.entries[2].body, text("item 2"));
    }

    #[test]
    fn images_dedupe_by_hash() {
        let mut store = ClipStore::default();
        let img = |file: &str, hash: u64| ClipBody::Image { file: file.into(), w: 10, h: 10, hash };
        store.record(img("a.png", 42), 1, 10);
        let dup = store.record(img("b.png", 42), 2, 10);
        assert!(dup.duplicate);
        assert_eq!(store.entries.len(), 1);
        assert_eq!(store.entries[0].body, img("a.png", 42));
        // Zero hashes never dedupe.
        let img0 = ClipBody::Image { file: "z.png".into(), w: 1, h: 1, hash: 0 };
        store.record(img0.clone(), 3, 10);
        let zero = store.record(ClipBody::Image { file: "y.png".into(), w: 1, h: 1, hash: 0 }, 4, 10);
        assert!(!zero.duplicate);
    }

    #[test]
    fn search_filters() {
        let mut store = ClipStore::default();
        store.record(text("hello world"), 1, 10);
        store.record(ClipBody::Link("https://example.com/page".into()), 2, 10);
        store.record(ClipBody::Files(vec![r"C:\docs\report.pdf".into()]), 3, 10);
        store.record(ClipBody::Image { file: "i.png".into(), w: 1, h: 1, hash: 9 }, 4, 10);
        assert_eq!(store.search("", 10).len(), 4);
        assert_eq!(store.search("WORLD", 10).len(), 1);
        assert_eq!(store.search("report", 10).len(), 1);
        assert_eq!(store.search("example", 10).len(), 1);
        assert_eq!(store.search("image", 10).len(), 1);
        assert_eq!(store.search("nope", 10).len(), 0);
    }

    #[test]
    fn remove_and_ids() {
        let mut store = ClipStore::default();
        let a = store.record(text("a"), 1, 10);
        let b = store.record(text("b"), 2, 10);
        assert_ne!(a.id, b.id);
        let gone = store.remove(a.id).expect("removed");
        assert_eq!(gone.id, a.id);
        assert!(store.get(a.id).is_none());
        assert!(store.get(b.id).is_some());
        let c = store.record(text("c"), 3, 10);
        assert_ne!(c.id, a.id);
        assert_ne!(c.id, b.id);
    }
}
