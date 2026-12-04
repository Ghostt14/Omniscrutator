#[cfg(not(windows))]
use crate::everything::MockBackend;
use crate::everything::{EverythingBackend, SearchResult};
use crate::mathexpr;
use crate::settings::{addable_presets, PriorityKind, Settings};
use crate::winplat;
use eframe::egui;
use egui::{Color32, Id, Stroke};

const ACCENT: Color32 = Color32::from_rgb(122, 162, 247);
const ACCENT_DIM: Color32 = Color32::from_rgba_premultiplied(40, 55, 80, 160);
const CARD_ROUNDING: f32 = 10.0;
const ROW_GAP: f32 = 6.0;
const PAGE_PAD: i8 = 14;

fn badge(name: &str, is_dir: bool) -> (&'static str, Color32) {
    if is_dir {
        return ("DIR", Color32::from_rgb(224, 175, 104));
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
    egui::Frame::new()
        .fill(Color32::from_rgba_unmultiplied(color.r(), color.g(), color.b(), 40))
        .stroke(Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(color.r(), color.g(), color.b(), 120)))
        .corner_radius(5.0)
        .inner_margin(egui::Margin::symmetric(5, 2))
        .show(ui, |ui| {
            ui.label(egui::RichText::new(text).color(color).small().strong());
        });
}

enum Row {
    Math(f64),
    Command(&'static str),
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
    default_browser: Option<String>,
    show_add_menu: bool,
    custom_name: String,
    custom_exts: String,
    expanded_rows: std::collections::HashSet<usize>,
}

impl OmniscrutatorApp {
    pub fn new(cc: &eframe::CreationContext<'_>) -> Self {
        // On Windows, use the real Everything64.dll-backed search; its own
        // `status()` says plainly when the DLL wasn't found or Everything
        // isn't running, rather than silently falling back to fake data.
        // Everywhere else (this was first built and tested on Linux), stay
        // on the mock dataset since there's no Everything to talk to.
        #[cfg(windows)]
        let backend: Box<dyn EverythingBackend> =
            Box::new(crate::everything::EverythingIpcBackend::default());
        #[cfg(not(windows))]
        let backend: Box<dyn EverythingBackend> = Box::new(MockBackend::default());

        cc.egui_ctx.set_visuals(glass_visuals());

        // Explicitly ask for OS input focus on startup rather than relying
        // on whatever the window manager/compositor does by default for a
        // plain top-level window. This matters doubly once this becomes a
        // hotkey-summoned popup (the whole point of a launcher is that you
        // can type into it the instant it appears) -- so this is a real
        // fix, not just a workaround for any one environment.
        cc.egui_ctx.send_viewport_cmd(egui::ViewportCommand::Focus);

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

        if let Some(value) = mathexpr::try_eval(trimmed) {
            self.results = vec![Row::Math(value)];
            return;
        }

        let mut rows = Vec::new();
        if trimmed.eq_ignore_ascii_case("settings") {
            rows.push(Row::Command("Open Settings"));
        }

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

    fn ui(&mut self, ui: &mut egui::Ui, _frame: &mut eframe::Frame) {
        // eframe 0.3x's `App` trait hands us a `&mut Ui` directly (it used
        // to be `update(&mut self, ctx: &egui::Context, ...)`). `ctx()` is
        // a cheap clone (it's Arc-backed), so the rest of this method keeps
        // using `ctx` exactly as before rather than threading `ui` through
        // every call.
        let ctx = ui.ctx().clone();
        let ctx = &ctx;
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

        egui::Panel::top("drag_strip")
            .exact_size(24.0)
            .frame(egui::Frame::new().fill(Color32::TRANSPARENT))
            .show(ui, |ui| {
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
            self.settings_view(ui);
            return;
        }

        egui::Panel::top("search_bar")
            .frame(egui::Frame::new().inner_margin(egui::Margin::symmetric(PAGE_PAD, 8)))
            .show(ui, |ui| {
                egui::Frame::new()
                    .fill(Color32::from_rgba_unmultiplied(14, 14, 18, 235))
                    .corner_radius(CARD_ROUNDING)
                    .stroke(Stroke::new(1.0_f32, ACCENT_DIM))
                    .inner_margin(egui::Margin::symmetric(10, 4))
                    .show(ui, |ui| {
                        let resp = ui.add_sized(
                            [ui.available_width(), 36.0],
                            egui::TextEdit::singleline(&mut self.query)
                                .hint_text("Search files, folders, apps... try \"4(5)-3\" or \"settings\"")
                                .font(egui::TextStyle::Heading)
                                .frame(egui::Frame::new()),
                        );
                        if resp.changed() {
                            self.run_search();
                        }
                        resp.request_focus();
                    });
            });

        egui::Panel::bottom("status_bar")
            .frame(egui::Frame::new().inner_margin(egui::Margin::symmetric(PAGE_PAD, 4)))
            .show(ui, |ui| {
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
            .frame(egui::Frame::new().inner_margin(egui::Margin::symmetric(PAGE_PAD, 4)))
            .show(ui, |ui| {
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

                        let card = egui::Frame::new()
                            .fill(if selected {
                                Color32::from_rgba_unmultiplied(ACCENT.r(), ACCENT.g(), ACCENT.b(), 45)
                            } else {
                                Color32::from_rgba_unmultiplied(255, 255, 255, 10)
                            })
                            .stroke(if selected { Stroke::new(1.0_f32, ACCENT) } else { Stroke::NONE })
                            .corner_radius(CARD_ROUNDING)
                            .inner_margin(egui::Margin::symmetric(10, 8));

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

    fn settings_view(&mut self, ui: &mut egui::Ui) {
        egui::CentralPanel::default()
            .frame(egui::Frame::new().inner_margin(egui::Margin::symmetric(PAGE_PAD, 4)))
            .show(ui, |ui| {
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

            let row_response = egui::Frame::new()
                .fill(Color32::from_rgba_unmultiplied(255, 255, 255, 12))
                .corner_radius(CARD_ROUNDING)
                .stroke(Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(255, 255, 255, 18)))
                .inner_margin(egui::Margin::symmetric(10, 8))
                .show(ui, |ui| {
                    ui.set_width(ui.available_width());
                    ui.horizontal(|ui| {
                        let grip_id = Id::unique(("priority_grip", idx));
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
        if ui.add(egui::Button::new("+ Add category").corner_radius(egui::CornerRadius::same(6))).clicked() {
            self.show_add_menu = !self.show_add_menu;
        }
        if self.show_add_menu {
            ui.add_space(4.0);
            egui::Frame::new()
                .fill(Color32::from_rgba_unmultiplied(255, 255, 255, 12))
                .corner_radius(CARD_ROUNDING)
                .inner_margin(egui::Margin::same(10))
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

fn glass_visuals() -> egui::Visuals {
    let mut visuals = egui::Visuals::dark();
    visuals.panel_fill = Color32::from_rgba_unmultiplied(22, 22, 27, 210);
    visuals.window_fill = Color32::from_rgba_unmultiplied(22, 22, 27, 210);
    visuals.widgets.noninteractive.bg_fill = Color32::from_rgba_unmultiplied(40, 40, 46, 180);
    visuals.widgets.inactive.bg_fill = Color32::from_rgba_unmultiplied(50, 50, 58, 190);
    visuals.widgets.inactive.corner_radius = egui::CornerRadius::same(6);
    visuals.widgets.hovered.bg_fill = Color32::from_rgba_unmultiplied(70, 85, 110, 210);
    visuals.widgets.hovered.corner_radius = egui::CornerRadius::same(6);
    visuals.widgets.active.bg_fill = Color32::from_rgba_unmultiplied(ACCENT.r(), ACCENT.g(), ACCENT.b(), 160);
    visuals.widgets.active.corner_radius = egui::CornerRadius::same(6);
    visuals.selection.bg_fill = Color32::from_rgba_unmultiplied(ACCENT.r(), ACCENT.g(), ACCENT.b(), 120);
    visuals.selection.stroke = Stroke::new(1.0_f32, ACCENT);
    visuals.faint_bg_color = Color32::from_rgba_unmultiplied(255, 255, 255, 12);
    visuals.hyperlink_color = ACCENT;
    visuals.window_corner_radius = egui::CornerRadius::same(CARD_ROUNDING as u8);
    visuals
}
