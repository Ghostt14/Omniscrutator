// The UI itself. Two views: the search popup (default) and a settings panel.
//
// This pass:
// - Borderless + transparent window with translucent ("glass") panel fills;
//   a thin top strip is the drag handle since there's no OS title bar.
// - Web search hands off to the OS default browser via `winplat`, which
//   uses its own default search engine -- no hardcoded search-engine URL.
// - The old fixed 5-tab priority list is now a free-form, drag-reorderable,
//   add/removable list in Settings (`settings::PriorityKind`).

use crate::everything::{EverythingBackend, MockBackend, SearchResult};
use crate::mathexpr;
use crate::settings::{addable_presets, PriorityKind, Settings};
use crate::winplat;
use eframe::egui;
use egui::{Color32, Id};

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
        // by the user's priority list: everything matching row 0's category
        // first, then row 1's (excluding anything row 0 already claimed),
        // and so on, with "Exact text match" and "Math" skipped here since
        // they're resolved earlier/specially.
        let mut files = self.backend.search(trimmed, self.settings.max_results);
        let text_lower = trimmed.to_lowercase();
        let order = &self.settings.priority_order;
        files.sort_by_key(|r| {
            let name_lower = r.name.to_lowercase();
            if !text_lower.is_empty() && name_lower == text_lower {
                // "Exact text match" always wins among file rows, wherever
                // it sits in the list (same reasoning as Math above).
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
        // Fully transparent clear so the OS compositor shows through around
        // (and, on Windows 11, blurred-through by Acrylic) whatever egui
        // itself doesn't paint over with its own translucent panel fills.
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
            // Interim stand-in for "right-click the tray icon" -- there's no
            // tray icon yet (Win32-specific, future work), so right-clicking
            // anywhere in the window opens Settings for now.
            self.show_settings = true;
        }

        // Thin draggable strip along the top, since there's no OS title bar
        // (decorations are off for the borderless glass look). Also doubles
        // as the only way to close the window now besides Esc, via an "x".
        egui::TopBottomPanel::top("drag_strip")
            .exact_height(22.0)
            .frame(egui::Frame::none().fill(Color32::TRANSPARENT))
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    let drag_area = ui.allocate_response(
                        egui::vec2(ui.available_width() - 24.0, 22.0),
                        egui::Sense::drag(),
                    );
                    if drag_area.drag_started() {
                        ctx.send_viewport_cmd(egui::ViewportCommand::StartDrag);
                    }
                    if ui.add(egui::Button::new("x").frame(false)).clicked() {
                        std::process::exit(0);
                    }
                });
            });

        if self.show_settings {
            self.settings_view(ctx);
            return;
        }

        egui::TopBottomPanel::top("search_bar").show(ctx, |ui| {
            ui.add_space(2.0);
            ui.horizontal(|ui| {
                ui.add_space(4.0);
                let resp = ui.add_sized(
                    [ui.available_width() - 8.0, 34.0],
                    egui::TextEdit::singleline(&mut self.query)
                        .hint_text("Search files, folders, apps... try \"4(5)-3\" or \"settings\"")
                        .font(egui::TextStyle::Heading),
                );
                if resp.changed() {
                    self.run_search();
                }
                resp.request_focus();
            });
            ui.add_space(6.0);
        });

        egui::TopBottomPanel::bottom("status_bar").show(ctx, |ui| {
            ui.horizontal(|ui| {
                ui.add_space(4.0);
                ui.weak(self.backend.status());
                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    if let Some(msg) = &self.status_message {
                        ui.label(msg);
                    } else {
                        ui.weak("Up/Down move  Enter activate  Ctrl+Enter copy path  right-click settings");
                    }
                });
            });
            ui.add_space(2.0);
        });

        egui::CentralPanel::default().show(ctx, |ui| {
            if self.is_web_search() {
                ui.add_space(20.0);
                ui.vertical_centered(|ui| {
                    let term = self.query.trim_start_matches(self.settings.web_search_prefix.as_str());
                    ui.label(format!("Press Enter to search the web for \"{}\"", term.trim()));
                    ui.weak(format!("Opens in {} (your OS default browser), using its own default search engine", self.browser_label()));
                });
                return;
            }

            egui::ScrollArea::vertical().show(ui, |ui| {
                for i in 0..self.results.len() {
                    let selected = i == self.selected;
                    let frame = egui::Frame::none()
                        .fill(if selected {
                            ui.visuals().selection.bg_fill
                        } else {
                            egui::Color32::TRANSPARENT
                        })
                        .inner_margin(egui::Margin::symmetric(8.0, 6.0));
                    frame.show(ui, |ui| {
                        ui.set_width(ui.available_width());
                        match &self.results[i] {
                            Row::Math(value) => {
                                ui.horizontal(|ui| {
                                    ui.label("[=]");
                                    ui.label(
                                        egui::RichText::new(format!("{value}"))
                                            .strong()
                                            .size(22.0),
                                    );
                                    ui.weak("Enter to copy");
                                });
                            }
                            Row::Command(label) => {
                                ui.horizontal(|ui| {
                                    ui.label("[>]");
                                    ui.label(egui::RichText::new(*label).strong());
                                });
                            }
                            Row::File(r) => {
                                // TODO: real icons once past the layout-skeleton phase;
                                // egui's default font has no emoji glyphs.
                                let icon = if r.is_dir { "[DIR]" } else { "[FILE]" };
                                ui.horizontal(|ui| {
                                    ui.label(icon);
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
    fn settings_view(&mut self, ctx: &egui::Context) {
        egui::CentralPanel::default().show(ctx, |ui| {
            ui.heading("Settings");
            ui.add_space(10.0);

            ui.label("What comes first? Drag to reorder, + to add, x to remove.");
            ui.add_space(4.0);
            self.priority_list_ui(ui);
            ui.add_space(16.0);

            ui.label("Summon hotkey");
            ui.text_edit_singleline(&mut self.settings.hotkey);
            ui.add_space(8.0);

            ui.label("Copy-path hotkey");
            ui.text_edit_singleline(&mut self.settings.copy_path_hotkey);
            ui.add_space(8.0);

            ui.label("Max results shown");
            ui.add(egui::Slider::new(&mut self.settings.max_results, 10..=200));
            ui.add_space(8.0);

            ui.label("Web search prefix (type this to search the web instead)");
            ui.text_edit_singleline(&mut self.settings.web_search_prefix);
            ui.weak(format!(
                "Will open in {} using its own default search engine -- not configurable here, \
                 Omniscrutator just hands the query to the OS.",
                self.browser_label()
            ));
            ui.add_space(16.0);

            ui.horizontal(|ui| {
                if ui.button("Save").clicked() {
                    self.settings.save();
                    self.status_message = Some("Settings saved".to_string());
                }
                if ui.button("Back").clicked() {
                    self.show_settings = false;
                }
            });
        });
    }

    fn priority_list_ui(&mut self, ui: &mut egui::Ui) {
        let mut remove_idx: Option<usize> = None;
        let mut drag_from: Option<usize> = None;
        let mut drag_to: Option<usize> = None;

        for idx in 0..self.settings.priority_order.len() {
            let kind = self.settings.priority_order[idx].clone();

            // IMPORTANT: only the small "::" grip below is wrapped in
            // `dnd_drag_source`. An earlier version wrapped the *whole row*
            // in it, which (verified by actually clicking it) silently eats
            // clicks meant for the "x"/">" buttons -- `dnd_drag_source`
            // layers its own full-rect drag-sense interaction on top of
            // whatever you put inside it. Keeping the drag source to just
            // the grip means the rest of the row's buttons stay clickable,
            // and the row is still reordered as a whole (the grip carries
            // `idx` as its payload).
            let row_response = egui::Frame::none()
                .fill(ui.visuals().faint_bg_color)
                .rounding(6.0)
                .inner_margin(egui::Margin::symmetric(8.0, 6.0))
                .show(ui, |ui| {
                    ui.set_width(ui.available_width());
                    ui.horizontal(|ui| {
                        let grip_id = Id::new("priority_grip").with(idx);
                        ui.dnd_drag_source(grip_id, idx, |ui| {
                            ui.label("::");
                        });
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

            // Drop-target detection: is something being dragged over this
            // row? `contains_pointer`/`dnd_*_payload` only need geometry,
            // not a drag Sense, so the row's own passive frame response
            // works fine for this.
            if let (Some(pointer), Some(hovered_payload)) = (
                ui.input(|i| i.pointer.hover_pos()),
                row_response.dnd_hover_payload::<usize>(),
            ) {
                let rect = row_response.rect;
                let insert_at = if pointer.y < rect.center().y { idx } else { idx + 1 };
                ui.painter().hline(
                    rect.x_range(),
                    if insert_at == idx { rect.top() } else { rect.bottom() },
                    egui::Stroke::new(2.0_f32, ui.visuals().selection.bg_fill),
                );
                if let Some(dragged_idx) = row_response.dnd_release_payload::<usize>() {
                    drag_from = Some(*dragged_idx);
                    drag_to = Some(insert_at);
                }
                let _ = hovered_payload; // only used to confirm "something" is hovering
            }

            // Per-row expandable extension editor.
            if let PriorityKind::Extensions { extensions, .. } = &kind {
                if self.expanded_rows.contains(&idx) {
                    let mut buf = extensions.join(", ");
                    ui.horizontal(|ui| {
                        ui.add_space(20.0);
                        ui.label("Extensions:");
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

        ui.add_space(6.0);
        if ui.button("+ Add category").clicked() {
            self.show_add_menu = !self.show_add_menu;
        }
        if self.show_add_menu {
            egui::Frame::none()
                .fill(ui.visuals().faint_bg_color)
                .rounding(6.0)
                .inner_margin(egui::Margin::same(8.0))
                .show(ui, |ui| {
                    ui.label("Presets:");
                    ui.horizontal(|ui| {
                        for preset in addable_presets() {
                            if ui.button(preset.label()).clicked() {
                                self.settings.priority_order.push(preset);
                                self.show_add_menu = false;
                            }
                        }
                    });
                    ui.add_space(6.0);
                    ui.label("Custom:");
                    ui.horizontal(|ui| {
                        ui.label("Name");
                        ui.text_edit_singleline(&mut self.custom_name);
                        ui.label("Extensions (comma-separated)");
                        ui.text_edit_singleline(&mut self.custom_exts);
                    });
                    if ui.button("Add custom category").clicked() && !self.custom_name.trim().is_empty() {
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

/// Translucent dark "glass" visuals: semi-transparent panel/window fills so
/// the OS compositor (and, on Windows 11, the Acrylic/Mica backdrop set up
/// in `OmniscrutatorApp::new`) can show through. Not a true live blur by
/// itself -- that part is Windows-only and best-effort -- but it gives the
/// right look even where the OS-level blur isn't available.
fn glass_visuals() -> egui::Visuals {
    let mut visuals = egui::Visuals::dark();
    visuals.panel_fill = Color32::from_rgba_unmultiplied(24, 24, 28, 215);
    visuals.window_fill = Color32::from_rgba_unmultiplied(24, 24, 28, 215);
    visuals.widgets.noninteractive.bg_fill = Color32::from_rgba_unmultiplied(40, 40, 46, 180);
    visuals.widgets.inactive.bg_fill = Color32::from_rgba_unmultiplied(50, 50, 58, 190);
    visuals.widgets.hovered.bg_fill = Color32::from_rgba_unmultiplied(70, 70, 80, 210);
    visuals.selection.bg_fill = Color32::from_rgba_unmultiplied(50, 120, 180, 210);
    visuals.faint_bg_color = Color32::from_rgba_unmultiplied(255, 255, 255, 12);
    visuals
}
