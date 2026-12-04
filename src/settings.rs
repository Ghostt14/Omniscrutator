// Persisted user settings. Serialized to a plain JSON file sitting next to
// the exe (so the whole thing stays portable -- no installer, no registry,
// move the folder anywhere and it still works).

use serde::{Deserialize, Serialize};

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub enum PriorityKind {
    Math,
    ExactMatch,
    Extensions { name: String, extensions: Vec<String> },
    AnyFile,
    Folders,
}

impl PriorityKind {
    pub fn label(&self) -> String {
        match self {
            PriorityKind::Math => "Math (if math equation)".to_string(),
            PriorityKind::ExactMatch => "Exact text match".to_string(),
            PriorityKind::Extensions { name, .. } => name.clone(),
            PriorityKind::AnyFile => "Files".to_string(),
            PriorityKind::Folders => "Folders".to_string(),
        }
    }

    pub fn matches(&self, name_lower: &str, is_dir: bool) -> bool {
        match self {
            PriorityKind::Math | PriorityKind::ExactMatch => false,
            PriorityKind::Extensions { extensions, .. } => {
                !is_dir && extensions.iter().any(|e| name_lower.ends_with(&format!(".{e}")))
            }
            PriorityKind::AnyFile => !is_dir,
            PriorityKind::Folders => is_dir,
        }
    }
}

pub fn addable_presets() -> Vec<PriorityKind> {
    vec![
        PriorityKind::Extensions {
            name: "Images".to_string(),
            extensions: vec!["png", "jpg", "jpeg", "gif", "webp", "svg", "bmp"]
                .into_iter().map(String::from).collect(),
        },
        PriorityKind::Extensions {
            name: "Videos".to_string(),
            extensions: vec!["mp4", "mkv", "avi", "mov", "webm", "wmv"]
                .into_iter().map(String::from).collect(),
        },
        PriorityKind::Extensions {
            name: "Documents".to_string(),
            extensions: vec!["pdf", "docx", "doc", "xlsx", "pptx", "txt", "md"]
                .into_iter().map(String::from).collect(),
        },
    ]
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct Settings {
    pub hotkey: String,
    pub max_results: usize,
    pub web_search_prefix: String,
    pub copy_path_hotkey: String,
    pub priority_order: Vec<PriorityKind>,
}

impl Default for Settings {
    fn default() -> Self {
        Self {
            hotkey: "Alt+Space".to_string(),
            max_results: 50,
            web_search_prefix: "?".to_string(),
            copy_path_hotkey: "Ctrl+Enter".to_string(),
            priority_order: vec![
                PriorityKind::Math,
                PriorityKind::ExactMatch,
                PriorityKind::Extensions {
                    name: "Apps".to_string(),
                    extensions: vec!["exe", "bat", "cmd", "lnk"].into_iter().map(String::from).collect(),
                },
                PriorityKind::AnyFile,
                PriorityKind::Folders,
            ],
        }
    }
}

impl Settings {
    fn path() -> std::path::PathBuf {
        std::env::current_exe()
            .ok()
            .and_then(|p| p.parent().map(|d| d.join("omniscrutator_settings.json")))
            .unwrap_or_else(|| std::path::PathBuf::from("omniscrutator_settings.json"))
    }

    pub fn load() -> Self {
        match std::fs::read_to_string(Self::path()) {
            Ok(text) => serde_json::from_str(&text).unwrap_or_default(),
            Err(_) => Self::default(),
        }
    }

    pub fn save(&self) {
        if let Ok(text) = serde_json::to_string_pretty(self) {
            let _ = std::fs::write(Self::path(), text);
        }
    }
}
