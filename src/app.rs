// The UI itself. Two views: the search popup (default) and a settings panel.

use crate::everything::{EverythingBackend, MockBackend, SearchResult};
use crate::mathexpr;
use crate::settings::{addable_presets, PriorityKind, Settings};
use crate::winplat;
use eframe::egui;
use egui::{Color32, Id, Rounding, Stroke};

// --- A small design system, so colors/spacing are consistent everywhere
// instead of each widget inventing its own numbers. ---
const ACCENT: Color32 = Color32::from_rgb(122, 162, 247); // soft indigo-blue
const ACCENT_DIM: Color32 = Color32::from_rgba_premultiplied(40, 55, 80, 160);
const CARD_ROUNDING: f32 = 10.0;
const ROW_GAP: f32 = 6.0;
const PAGE_PAD: f32 = 14.0;

fn badge(name: &str, is_dir: bool) -> (&'static str, Color32) {
    if is_dir {
        return ("DIR", Color32::from_rgb(224, 175, 104)); // warm amber for folders
    }
    let lower = name.to_lowercase();
    let ends = |exts: &[&str]| exts.iter().any(|e| lower.ends_with(&format!(".{e}")));
    if ends(&["exe", "bat", "cmd", "lnk"]) {
        ("EXE", Color32::from_rgb(122, 162, 247))
    } else if ends(&["png", "jpg", "jpeg", "gif", "webp", "svg", "bmp"]) {
        ("IMG", Color32::from_rgb(158, 206, 106))
    } else if ends(&["mp4", "mkv", "avi", "mov", "webm", "wmv"]) {
        ("VID", Color32::from_rgb(192, 122, 220))
    } else if ends(&["pdf", "docx", "doc", "xlsx", "pptx", "txt", "md"]) {
        ("DOC", Color32::from_rgb(224, 124, 124))
    } else {
        ("FILE", Color32::from_rgb(140, 140, 150))
    }
}

fn badge_ui(ui: &mut egui::Ui, text: &str, color: Color32) {
    egui::Frame::none()
        .fill(Color32::from_rgba_unmultiplied(color.r(), color.g(), color.b(), 40))
        .stroke(Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(color.r(), color.g(), color.b(), 120)))
        .rounding(5.0)
        .inner_margin(egui::Margin::symmetric(5.0, 2.0))
        .show(ui, |ui| {
            ui.label(egui::RichText::new(text).color(color).small().strong());
        });
}

/// One row in the results list.
enum Row {
    Math(f64),
    Command(&'static str), // label shown; only "Open Settings" exists today
    File(SearchResult),
}

pub struct OmniscrutatorApp {
    query: String,
    results: Vec<Row>,
    selected: usize,
    backend: Box<dyn EverythingBackend>,
    settings: Settings,
    show_settings: bool,
    status_message: Option<String>,
    default_browser: Option<String>, // detected once at startup, not re-read every frame

    // Settings-page-only UI state:
    show_add_menu: bool,
    custom_name: String,
    custom_exts: String,
    expanded_rows: std::collections::HashSet<usize>,
}

impl OmniscrutatorApp {
    pub fn new(cc: &eframe::CreationContext<'_>) -> Self {
        // TODO: once EverythingIpcBackend::search is wired up, pick it here
        // on Windows and fall back to MockBackend elsewhere. Staying on Mock
        // everywhere for now so the skeleton behaves identically on any OS.
        let backend: Box<dyn EverythingBackend> = Box::new(MockBackend::default());

        cc.egui_ctx.set_visuals(glass_visuals());

        // Best-effort native Acrylic/Mica backdrop (Windows 11+; silently
        // does nothing elsewhere or on Windows 10). Done once, here, rather
        // than every frame.
        #[cfg(windows)]
        {
            use raw_window_handle::{HasWindowHandle, RawWindowHandle};
            if let Ok(handle) = cc.window_handle() {
                if let RawWindowHandle::Win32(h) = handle.as_raw() {
                    winplat::enable_acrylic_backdrop(h.hwnd.get());
                }
            }
        }

        let mut app = Self {
            query: String::new(),
            results: Vec::new(),
            selected: 0,
            backend,
            settings: Settings::load(),
            show_settings: false,
            status_message: None,
            default_browser: winplat::default_browser_name(),
            show_add_menu: false,
            custom_name: String::new(),
            custom_exts: String::new(),
            expanded_rows: std::collections::HashSet::new(),
        };
        app.run_search();
        app
    }

    fn run_search(&mut self) {
        self.selected = 0;
        let trimmed = self.query.trim();

        // 1. Math takes priority over everything else -- "4(5)-3" always
        // shows 17 first, full stop, regardless of where "Math" sits in the
        // user's priority list (its position there is informational).
        if let Some(value) = mathexpr::try_eval(trimmed) {
            self.results = vec![Row::Math(value)];
            return;
        }

        let mut rows = Vec::new();

        // 2. The "settings" command. Exact match (case-insensitive) rather
        // than a substring, so a real search for a file literally named
        // "settings.ini" still works normally alongside it.
        if trimmed.eq_ignore_ascii_case("settings") {
            rows.push(Row::Command("Open Settings"));
        }

        // 3. Normal file search, always unfiltered ("All"), then re-ordered
        // by the user's priority list.
        let mut files = self.backend.search(trimmed, self.settings.max_results);
        let text_lower = trimmed.to_lowercase();
        let order = &self.settings.priority_order;
        files.sort_by_key(|r| {
            let name_lower = r.name.to_lowercase();
            if !text_lower.is_empty() && name_lower == text_lower {
                return 0usize;
            }
            order
                .iter()
                .position(|kind| kind.matches(&name_lower, r.is_dir))
                .map(|p| p + 1)
                .unwrap_or(order.len() + 1)
        });
        rows.extend(files.into_iter().map(Row::File));

        self.results = rows;
    }

    fn move_selection(&mut self, delta: isize) {
        if self.results.is_empty() {
            return;
        }
        let len = self.results.len() as isize;
        let new = (self.selected as isize + delta).rem_euclid(len);
        self.selected = new as usize;
    }

    fn activate_selected(&mut self, ctx: &egui::Context) {
        match self.results.get(self.selected) {
            Some(Row::Math(value)) => {
                ctx.copy_text(format!("{value}"));
                self.status_message = Some(format!("Copied result: {value}"));
            }
            Some(Row::Command("Open Settings")) => {
                self.show_settings = true;
            }
            Some(Row::Command(_)) => {}
            Some(Row::File(r)) => {
                // TODO: ShellExecuteW(path) on Windows. Just reporting for now.
                self.status_message = Some(format!("Would open: {}", r.full_path));
            }
            None => {}
        }
    }

    fn copy_selected_path(&mut self, ctx: &egui::Context) {
        if let Some(Row::File(r)) = self.results.get(self.selected) {
            ctx.copy_text(r.full_path.clone());
            self.status_message = Some(format!("Copied path: {}", r.full_path));
        }
    }

    fn is_web_search(&self) -> bool {
        !self.settings.web_search_prefix.is_empty()
            && self.query.starts_with(self.settings.web_search_prefix.as_str())
            && mathexpr::try_eval(self.query.trim()).is_none()
    }

    fn browser_label(&self) -> String {
        match &self.default_browser {
            Some(name) => name.clone(),
            None => "your default browser".to_string(),
        }
    }
}

impl eframe::App for OmniscrutatorApp {
    fn clear_color(&self, _visuals: &egui::Visuals) -> [f32; 4] {
        [0.0, 0.0, 0.0, 0.0]
    }

    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        let (esc, down, up, right_click) = ctx.input(|i| {
            (
                i.key_pressed(egui::Key::Escape),
                i.key_pressed(egui::Key::ArrowDown),
                i.key_pressed(egui::Key::ArrowUp),
                i.pointer.secondary_clicked(),
            )
        });
        if esc {
            std::process::exit(0);
        }
        if down {
            self.move_selection(1);
        }
        if up {
            self.move_selection(-1);
        }
        if right_click {
            self.show_settings = true;
        }

        // Thin draggable strip along the top with a subtle accent-tinted
        // underline, since there's no OS title bar.
        egui::TopBottomPanel::top("drag_strip")
            .exact_height(24.0)
            .frame(egui::Frame::none().fill(Color32::TRANSPARENT))
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    ui.add_space(10.0);
                    ui.label(egui::RichText::new("Omniscrutator").small().color(ACCENT));
                    let drag_area = ui.allocate_response(
                        egui::vec2(ui.available_width() - 28.0, 24.0),
                        egui::Sense::drag(),
                    );
                    if drag_area.drag_started() {
                        ctx.send_viewport_cmd(egui::ViewportCommand::StartDrag);
                    }
                    if ui.add(egui::Button::new(egui::RichText::new("x").color(Color32::from_rgb(200, 90, 90))).frame(false)).clicked() {
                        std::process::exit(0);
                    }
                });
                ui.add_space(2.0);
                let rect = ui.max_rect();
                ui.painter().hline(rect.x_range(), rect.bottom(), Stroke::new(1.0_f32, ACCENT_DIM));
            });

        if self.show_settings {
            self.settings_view(ctx);
            return;
        }

        egui::TopBottomPanel::top("search_bar")
            .frame(egui::Frame::none().inner_margin(egui::Margin::symmetric(PAGE_PAD, 8.0)))
            .show(ctx, |ui| {
                egui::Frame::none()
                    .fill(Color32::from_rgba_unmultiplied(14, 14, 18, 235))
                    .rounding(CARD_ROUNDING)
                    .stroke(Stroke::new(1.0_f32, ACCENT_DIM))
                    .inner_margin(egui::Margin::symmetric(10.0, 4.0))
                    .show(ui, |ui| {
                        let resp = ui.add_sized(
                            [ui.available_width(), 36.0],
                            egui::TextEdit::singleline(&mut self.query)
                                .hint_text("Search files, folders, apps... try \"4(5)-3\" or \"settings\"")
                                .font(egui::TextStyle::Heading)
                                .frame(false),
                        );
                        if resp.changed() {
                            self.run_search();
                        }
                        resp.request_focus();
                    });
            });

        egui::TopBottomPanel::bottom("status_bar")
            .frame(egui::Frame::none().inner_margin(egui::Margin::symmetric(PAGE_PAD, 4.0)))
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    ui.weak(self.backend.status());
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        if let Some(msg) = &self.status_message {
                            ui.colored_label(ACCENT, msg);
                        } else {
                            ui.weak("Up/Down move  Enter activate  Ctrl+Enter copy path  right-click settings");
                        }
                    });
                });
                ui.add_space(4.0);
            });

        egui::CentralPanel::default()
            .frame(egui::Frame::none().inner_margin(egui::Margin::symmetric(PAGE_PAD, 4.0)))
            .show(ctx, |ui| {
                if self.is_web_search() {
                    ui.add_space(24.0);
                    ui.vertical_centered(|ui| {
                        let term = self.query.trim_start_matches(self.settings.web_search_prefix.as_str());
                        ui.label(egui::RichText::new(format!("Press Enter to search the web for \"{}\"", term.trim())).size(16.0));
                        ui.add_space(4.0);
                        ui.colored_label(ACCENT, format!("Opens in {} \u{2014} its own default search engine", self.browser_label()));
                    });
                    return;
                }

                egui::ScrollArea::vertical().show(ui, |ui| {
                    for i in 0..self.results.len() {
                        let selected = i == self.selected;
                        ui.add_space(if i == 0 { 2.0 } else { ROW_GAP });

                        let card = egui::Frame::none()
                            .fill(if selected {
                                Color32::from_rgba_unmultiplied(ACCENT.r(), ACCENT.g(), ACCENT.b(), 45)
                            } else {
                                Color32::from_rgba_unmultiplied(255, 255, 255, 10)
                            })
                            .stroke(if selected { Stroke::new(1.0_f32, ACCENT) } else { Stroke::NONE })
                            .rounding(CARD_ROUNDING)
                            .inner_margin(egui::Margin::symmetric(10.0, 8.0));

                        card.show(ui, |ui| {
                            ui.set_width(ui.available_width());
                            match &self.results[i] {
                                Row::Math(value) => {
                                    ui.horizontal(|ui| {
                                        badge_ui(ui, "=", ACCENT);
                                        ui.label(egui::RichText::new(format!("{value}")).strong().size(24.0).color(ACCENT));
                                        ui.weak("Enter to copy");
                                    });
                                }
                                Row::Command(label) => {
                                    ui.horizontal(|ui| {
                                        badge_ui(ui, "CMD", Color32::from_rgb(192, 122, 220));
                                        ui.label(egui::RichText::new(*label).strong());
                                    });
                                }
                                Row::File(r) => {
                                    let (text, color) = badge(&r.name, r.is_dir);
                                    ui.horizontal(|ui| {
                                        badge_ui(ui, text, color);
                                        ui.vertical(|ui| {
                                            ui.label(egui::RichText::new(&r.name).strong());
                                            ui.label(egui::RichText::new(&r.full_path).weak().small());
                                        });
                                    });
                                }
                            }
                        });
                    }
                    if self.results.is_empty() {
                        ui.add_space(30.0);
                        ui.vertical_centered(|ui| ui.weak("No results"));
                    }
                });
            });

        let (enter, ctrl_enter) = ctx.input(|i| {
            let enter = i.key_pressed(egui::Key::Enter);
            (enter, enter && i.modifiers.ctrl)
        });
        if ctrl_enter {
            self.copy_selected_path(ctx);
        } else if enter {
            if self.is_web_search() {
                let term = self.query.trim_start_matches(self.settings.web_search_prefix.as_str()).trim().to_string();
                let opened = winplat::open_default_browser_search(&term);
                self.status_message = Some(if opened {
                    format!("Opened {} to search for \"{term}\"", self.browser_label())
                } else {
                    format!("Couldn't hand off to {} for \"{term}\"", self.browser_label())
                });
            } else {
                self.activate_selected(ctx);
            }
        }
    }
}

impl OmniscrutatorApp {
    fn section_heading(&self, ui: &mut egui::Ui, text: &str) {
        ui.add_space(14.0);
        ui.label(egui::RichText::new(text).strong().color(ACCENT).size(15.0));
        let rect = ui.max_rect();
        ui.painter().hline(
            egui::Rangef::new(rect.left(), rect.left() + 160.0),
            ui.cursor().top() + 2.0,
            Stroke::new(1.0_f32, ACCENT_DIM),
        );
        ui.add_space(8.0);
    }

    fn settings_view(&mut self, ctx: &egui::Context) {
        egui::CentralPanel::default()
            .frame(egui::Frame::none().inner_margin(egui::Margin::symmetric(PAGE_PAD, 4.0)))
            .show(ctx, |ui| {
                egui::ScrollArea::vertical().show(ui, |ui| {
                    ui.heading(egui::RichText::new("Settings").color(ACCENT));

                    self.section_heading(ui, "Result priority");
                    ui.weak("Drag to reorder, + to add, x to remove.");
                    ui.add_space(6.0);
                    self.priority_list_ui(ui);

                    self.section_heading(ui, "Shortcuts");
                    egui::Grid::new("shortcut_grid").num_columns(2).spacing([12.0, 8.0]).show(ui, |ui| {
                        ui.label("Summon hotkey");
                        ui.text_edit_singleline(&mut self.settings.hotkey);
                        ui.end_row();
                        ui.label("Copy-path hotkey");
                        ui.text_edit_singleline(&mut self.settings.copy_path_hotkey);
                        ui.end_row();
                    });

                    self.section_heading(ui, "Search");
                    ui.label("Max results shown");
                    ui.add(egui::Slider::new(&mut self.settings.max_results, 10..=200));
                    ui.add_space(8.0);
                    ui.label("Web search prefix (type this to search the web instead)");
                    ui.text_edit_singleline(&mut self.settings.web_search_prefix);
                    ui.add_space(4.0);
                    ui.colored_label(ACCENT, format!(
                        "Opens in {} using its own default search engine \u{2014} not configurable here, Omniscrutator just hands the query to the OS.",
                        self.browser_label()
                    ));

                    ui.add_space(20.0);
                    ui.horizontal(|ui| {
                        if ui.add(egui::Button::new("Save").fill(ACCENT)).clicked() {
                            self.settings.save();
                            self.status_message = Some("Settings saved".to_string());
                        }
                        if ui.button("Back").clicked() {
                            self.show_settings = false;
                        }
                    });
                    ui.add_space(20.0);
                });
            });
    }

    fn priority_list_ui(&mut self, ui: &mut egui::Ui) {
        let mut remove_idx: Option<usize> = None;
        let mut drag_from: Option<usize> = None;
        let mut drag_to: Option<usize> = None;

        for idx in 0..self.settings.priority_order.len() {
            let kind = self.settings.priority_order[idx].clone();
            ui.add_space(if idx == 0 { 0.0 } else { ROW_GAP });

            // IMPORTANT: only the small "::" grip below is wrapped in
            // `dnd_drag_source`. Wrapping the *whole row* silently eats
            // clicks meant for the "x"/">" buttons -- `dnd_drag_source`
            // layers its own full-rect drag-sense interaction on top of
            // whatever's inside it (verified by testing, not assumed).
            let (_, badge_color) = match &kind {
                PriorityKind::Math => ("=", ACCENT),
                PriorityKind::ExactMatch => ("Aa", Color32::from_rgb(158, 206, 106)),
                PriorityKind::Extensions { .. } => ("EXT", Color32::from_rgb(122, 162, 247)),
                PriorityKind::AnyFile => ("FILE", Color32::from_rgb(140, 140, 150)),
                PriorityKind::Folders => ("DIR", Color32::from_rgb(224, 175, 104)),
            };

            let row_response = egui::Frame::none()
                .fill(Color32::from_rgba_unmultiplied(255, 255, 255, 12))
                .rounding(CARD_ROUNDING)
                .stroke(Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(255, 255, 255, 18)))
                .inner_margin(egui::Margin::symmetric(10.0, 8.0))
                .show(ui, |ui| {
                    ui.set_width(ui.available_width());
                    ui.horizontal(|ui| {
                        let grip_id = Id::new("priority_grip").with(idx);
                        ui.dnd_drag_source(grip_id, idx, |ui| {
                            ui.label(egui::RichText::new("::").color(ACCENT));
                        });
                        ui.add_space(4.0);
                        ui.label(egui::RichText::new(kind.label()).strong());
                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            if ui.small_button("x").clicked() {
                                remove_idx = Some(idx);
                            }
                            if matches!(kind, PriorityKind::Extensions { .. }) {
                                let expanded = self.expanded_rows.contains(&idx);
                                if ui.small_button(if expanded { "v" } else { ">" }).clicked() {
                                    if expanded {
                                        self.expanded_rows.remove(&idx);
                                    } else {
                                        self.expanded_rows.insert(idx);
                                    }
                                }
                            }
                        });
                    });
                })
                .response;

            let _ = badge_color; // reserved for a future colored dot per row; label text is enough for now

            if let (Some(pointer), Some(hovered_payload)) = (
                ui.input(|i| i.pointer.hover_pos()),
                row_response.dnd_hover_payload::<usize>(),
            ) {
                let rect = row_response.rect;
                let insert_at = if pointer.y < rect.center().y { idx } else { idx + 1 };
                ui.painter().hline(
                    rect.x_range(),
                    if insert_at == idx { rect.top() } else { rect.bottom() },
                    Stroke::new(2.0_f32, ACCENT),
                );
                if let Some(dragged_idx) = row_response.dnd_release_payload::<usize>() {
                    drag_from = Some(*dragged_idx);
                    drag_to = Some(insert_at);
                }
                let _ = hovered_payload;
            }

            if let PriorityKind::Extensions { extensions, .. } = &kind {
                if self.expanded_rows.contains(&idx) {
                    let mut buf = extensions.join(", ");
                    ui.horizontal(|ui| {
                        ui.add_space(20.0);
                        ui.weak("Extensions:");
                        if ui.text_edit_singleline(&mut buf).changed() {
                            if let PriorityKind::Extensions { extensions, .. } =
                                &mut self.settings.priority_order[idx]
                            {
                                *extensions = buf
                                    .split(',')
                                    .map(|s| s.trim().trim_start_matches('.').to_lowercase())
                                    .filter(|s| !s.is_empty())
                                    .collect();
                            }
                        }
                    });
                }
            }
        }

        if let (Some(from), Some(to)) = (drag_from, drag_to) {
            if from != to {
                let item = self.settings.priority_order.remove(from);
                let insert_at = if to > from { to - 1 } else { to };
                self.settings.priority_order.insert(insert_at.min(self.settings.priority_order.len()), item);
            }
        }
        if let Some(idx) = remove_idx {
            self.settings.priority_order.remove(idx);
            self.expanded_rows.remove(&idx);
        }

        ui.add_space(8.0);
        if ui.add(egui::Button::new("+ Add category").rounding(Rounding::same(6.0))).clicked() {
            self.show_add_menu = !self.show_add_menu;
        }
        if self.show_add_menu {
            ui.add_space(4.0);
            egui::Frame::none()
                .fill(Color32::from_rgba_unmultiplied(255, 255, 255, 12))
                .rounding(CARD_ROUNDING)
                .inner_margin(egui::Margin::same(10.0))
                .show(ui, |ui| {
                    ui.weak("Presets");
                    ui.horizontal(|ui| {
                        for preset in addable_presets() {
                            if ui.button(preset.label()).clicked() {
                                self.settings.priority_order.push(preset);
                                self.show_add_menu = false;
                            }
                        }
                    });
                    ui.add_space(8.0);
                    ui.weak("Custom");
                    ui.horizontal(|ui| {
                        ui.label("Name");
                        ui.text_edit_singleline(&mut self.custom_name);
                        ui.label("Extensions");
                        ui.text_edit_singleline(&mut self.custom_exts);
                    });
                    if ui.add(egui::Button::new("Add custom category").fill(ACCENT_DIM)).clicked()
                        && !self.custom_name.trim().is_empty()
                    {
                        let extensions = self
                            .custom_exts
                            .split(',')
                            .map(|s| s.trim().trim_start_matches('.').to_lowercase())
                            .filter(|s| !s.is_empty())
                            .collect();
                        self.settings.priority_order.push(PriorityKind::Extensions {
                            name: self.custom_name.trim().to_string(),
                            extensions,
                        });
                        self.custom_name.clear();
                        self.custom_exts.clear();
                        self.show_add_menu = false;
                    }
                });
        }
    }
}

/// Translucent dark "glass" visuals with a soft indigo accent running
/// through selection/focus states, so the whole app reads as one coherent
/// palette rather than default-egui gray.
fn glass_visuals() -> egui::Visuals {
    let mut visuals = egui::Visuals::dark();
    visuals.panel_fill = Color32::from_rgba_unmultiplied(22, 22, 27, 210);
    visuals.window_fill = Color32::from_rgba_unmultiplied(22, 22, 27, 210);
    visuals.widgets.noninteractive.bg_fill = Color32::from_rgba_unmultiplied(40, 40, 46, 180);
    visuals.widgets.inactive.bg_fill = Color32::from_rgba_unmultiplied(50, 50, 58, 190);
    visuals.widgets.inactive.rounding = Rounding::same(6.0);
    visuals.widgets.hovered.bg_fill = Color32::from_rgba_unmultiplied(70, 85, 110, 210);
    visuals.widgets.hovered.rounding = Rounding::same(6.0);
    visuals.widgets.active.bg_fill = Color32::from_rgba_unmultiplied(ACCENT.r(), ACCENT.g(), ACCENT.b(), 160);
    visuals.widgets.active.rounding = Rounding::same(6.0);
    visuals.selection.bg_fill = Color32::from_rgba_unmultiplied(ACCENT.r(), ACCENT.g(), ACCENT.b(), 120);
    visuals.selection.stroke = Stroke::new(1.0_f32, ACCENT);
    visuals.faint_bg_color = Color32::from_rgba_unmultiplied(255, 255, 255, 12);
    visuals.hyperlink_color = ACCENT;
    visuals.window_rounding = Rounding::same(CARD_ROUNDING);
    visuals
}
