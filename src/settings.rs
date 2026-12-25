//! Persisted settings, stored as JSON under
//! `%LOCALAPPDATA%\Omniscrutator\settings.json`.

use serde::{Deserialize, Serialize};
use std::path::PathBuf;

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct Settings {
    /// Global hotkey that opens the launcher.
    pub hotkey_open: String,
    /// Global hotkey that opens the clipboard history.
    pub hotkey_clipboard: String,
    /// Maximum number of file results shown.
    pub max_results: usize,
    /// Record copied text, links, images and files.
    pub clipboard_enabled: bool,
    /// Maximum number of clipboard entries kept.
    pub clipboard_limit: usize,
}

impl Default for Settings {
    fn default() -> Self {
        Self {
            hotkey_open: "Alt+Space".to_string(),
            hotkey_clipboard: "Alt+Shift+Space".to_string(),
            max_results: 50,
            clipboard_enabled: true,
            clipboard_limit: 60,
        }
    }
}

impl Settings {
    /// Folder for settings, clipboard history and saved clipboard images.
    pub fn data_dir() -> PathBuf {
        let base = std::env::var_os("LOCALAPPDATA")
            .or_else(|| std::env::var_os("APPDATA"))
            .map(PathBuf::from)
            .unwrap_or_else(std::env::temp_dir);
        base.join("Omniscrutator")
    }

    pub fn path() -> PathBuf {
        Self::data_dir().join("settings.json")
    }

    pub fn clip_dir() -> PathBuf {
        Self::data_dir().join("clip")
    }

    pub fn clip_history_path() -> PathBuf {
        Self::data_dir().join("clipboard.json")
    }

    pub fn es_output_path() -> PathBuf {
        Self::data_dir().join("es_output.json")
    }

    fn clamp(&mut self) {
        self.max_results = self.max_results.clamp(10, 200);
        self.clipboard_limit = self.clipboard_limit.clamp(10, 200);
        if self.hotkey_open.trim().is_empty() {
            self.hotkey_open = "Alt+Space".to_string();
        }
    }

    pub fn load() -> Self {
        let mut s: Settings = std::fs::read_to_string(Self::path())
            .ok()
            .and_then(|text| serde_json::from_str(&text).ok())
            .unwrap_or_default();
        s.clamp();
        s
    }

    pub fn save(&self) -> bool {
        let dir = Self::data_dir();
        if std::fs::create_dir_all(&dir).is_err() {
            return false;
        }
        match serde_json::to_string_pretty(self) {
            Ok(text) => std::fs::write(Self::path(), text).is_ok(),
            Err(_) => false,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn defaults_are_sane() {
        let s = Settings::default();
        assert_eq!(s.hotkey_open, "Alt+Space");
        assert!(s.clipboard_enabled);
        assert!(s.max_results >= 10);
    }

    #[test]
    fn serde_round_trip_and_back_compat() {
        let s = Settings::default();
        let text = serde_json::to_string(&s).unwrap();
        let back: Settings = serde_json::from_str(&text).unwrap();
        assert_eq!(back.hotkey_clipboard, s.hotkey_clipboard);
        // Missing fields fall back to defaults.
        let old: Settings = serde_json::from_str(r#"{"max_results": 80}"#).unwrap();
        assert_eq!(old.max_results, 80);
        assert_eq!(old.hotkey_open, "Alt+Space");
    }
}
