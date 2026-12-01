// Persisted user settings. Serialized to a plain JSON file sitting next to
// the exe (so the whole thing stays portable -- no installer, no registry,
// move the folder anywhere and it still works).

use serde::{Deserialize, Serialize};

/// One row in the "what comes first" priority list. The built-ins (Math,
/// ExactMatch, Folders) have no configurable extension list; `Extensions`
/// covers everything that *is* extension-based -- the built-in "Apps"
/// (.exe/.bat/.cmd/.lnk) row as well as any user-added Images/Videos/
/// Documents/custom group. Keeping it to one variant for all of those means
/// the add/remove/edit-extensions UI only has to be written once.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub enum PriorityKind {
    /// A typed arithmetic expression ("4(5)-3"). Always wins when present,
    /// regardless of where it sits in the list, but it still has a row so
    /// its position can be seen/reasoned about.
    Math,
    /// The query exactly matches a file/folder name (case-insensitive).
    ExactMatch,
    /// An extension-based group: "Apps" (built-in), or Images/Videos/
    /// Documents/anything custom that got added via "+".
    Extensions { name: String, extensions: Vec<String> },
    /// Any file that isn't a folder and didn't match an earlier row.
    AnyFile,
    /// Directories.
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

    /// Does this result belong to this row's category? Used to stable-sort
    /// results: first row's matches float to the top, then the next row's,
    /// etc. `Math`/`ExactMatch` are handled specially before this is even
    /// consulted (see `app.rs::run_search`), so they always report `false`
    /// here -- they never need to "claim" a file result.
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

/// The built-in catalog offered behind the settings page's "+" button.
/// `Custom` isn't in this list -- it's typed in by the user directly.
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
    pub hotkey: String,            // e.g. "Alt+Space" -- parsed once we wire RegisterHotKey
    pub max_results: usize,
    pub web_search_prefix: String, // typing this prefix routes the query to the OS default browser
    pub copy_path_hotkey: String,  // e.g. "Ctrl+Enter"
    /// Top-to-bottom = highest-to-lowest priority. Drag to reorder, "+" to
    /// add a category, "x" to remove one -- see the settings page in app.rs.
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
        // Next to the exe, for portability. Falls back to cwd if that lookup fails.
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
