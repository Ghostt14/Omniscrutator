//! Omniscrutator main window: state, input handling, actions and window glue.
//!
//! One small Win32 top-level window, drawn with GDI+ into a 32 bpp DIB and
//! pushed with UpdateLayeredWindow (the same technique Edge-Drop uses).
//! The window stays hidden in the tray when not in use; the global hotkey
//! shows it in a few milliseconds because the process is already running.

use crate::clipboard;
use crate::format;
use crate::gfx::{self, Gfx};
use crate::history::{ClipBody, ClipStore};
use crate::ipc::{self, BackendStatus, SearchRequest, SearchResponse, WM_APP_SEARCH};
use crate::mathexpr;
use crate::search::{self, FileHit};
use crate::settings::Settings;
use crate::shell;
use crate::thumbs::{self, Thumb};
use crate::util::{bitmap_info, wide};
use std::ffi::c_void;
use std::sync::mpsc::Sender;
use windows_sys::Win32::Foundation::*;
use windows_sys::Win32::Graphics::Gdi::*;
use windows_sys::Win32::Graphics::GdiPlus::GdipCreateHICONFromBitmap;
use windows_sys::Win32::System::DataExchange::{AddClipboardFormatListener, RemoveClipboardFormatListener};
use windows_sys::Win32::System::LibraryLoader::GetModuleHandleW;
use windows_sys::Win32::UI::HiDpi::{
    GetDpiForSystem, GetDpiForWindow, SetProcessDpiAwarenessContext, DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2,
};
use windows_sys::Win32::UI::Input::KeyboardAndMouse::*;
use windows_sys::Win32::UI::Shell::{Shell_NotifyIconW, NOTIFYICONDATAW, NIF_ICON, NIF_MESSAGE, NIF_TIP, NIM_ADD, NIM_DELETE};
use windows_sys::Win32::UI::WindowsAndMessaging::*;

pub const APP_CLASS: &str = "OmniscrutatorMain";

const WM_APP_TRAY: u32 = WM_APP + 11;
const WM_APP_SHOW: u32 = WM_APP + 12;
const WM_MOUSELEAVE: u32 = 0x02A3;
const TIMER_CARET: usize = 1;
const TIMER_FLASH: usize = 2;
const TRAY_ID: u32 = 1;

// Logical layout in dp (scaled by the monitor DPI at draw time).
pub(crate) const BAR_H: f32 = 62.0;
pub(crate) const FOOTER_H: f32 = 36.0;
pub(crate) const ROW_H: f32 = 52.0;
pub(crate) const MAX_VISIBLE_ROWS: usize = 7;
pub(crate) const LIST_W: f32 = 640.0;
pub(crate) const PANE_W: f32 = 320.0;
pub(crate) const PANE_BODY_MIN: f32 = 372.0;
pub(crate) const EMPTY_BODY_H: f32 = 78.0;
pub(crate) const SETTINGS_W: f32 = 640.0;
pub(crate) const SETTINGS_BODY_H: f32 = 624.0;
pub(crate) const PANEL_RADIUS: f32 = 16.0;

pub(crate) const ACCENT: u32 = 0x7AA2F7;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum View {
    Search,
    Clipboard,
    Settings,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum Cmd {
    Settings,
    Clipboard,
    Quit,
}

#[derive(Clone, Debug)]
pub(crate) enum Row {
    Math { text: String },
    Command(Cmd),
    File(FileHit),
    Web { url: String },
    Clip(u64),
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum HotkeySlot {
    Open,
    Clipboard,
}

#[derive(Clone, PartialEq, Eq, Debug)]
pub(crate) enum Hit {
    Row(usize),
    Gear,
    PvAction(u8),
    Back,
    ToggleStartup,
    ToggleClipboard,
    ClrClip,
    ClipMinus,
    ClipPlus,
    MaxMinus,
    MaxPlus,
    HotOpen,
    HotClip,
    RetryEv,
    DownloadEv,
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum PreviewKind {
    Thumb,
    Text,
}

pub(crate) struct PreviewAction {
    pub id: u8,
    pub icon: &'static str,
    pub label: String,
    pub key: String,
}

pub(crate) struct PreviewData {
    pub key: String,
    pub kind: PreviewKind,
    pub title: String,
    pub meta: String,
    pub path: String,
    pub body_text: Option<String>,
    pub icon_asset: &'static str,
    pub badge: (&'static str, u32),
    pub actions: Vec<PreviewAction>,
    pub thumb: Option<Thumb>,
}

pub(crate) struct Flash {
    pub text: String,
    pub until_ms: u64,
    pub hide_after: bool,
}

struct Layer {
    dc: HDC,
    bmp: HBITMAP,
    old: HGDIOBJ,
    bits: *mut c_void,
    w: i32,
    h: i32,
}

impl Layer {
    fn new() -> Self {
        Self {
            dc: std::ptr::null_mut(),
            bmp: std::ptr::null_mut(),
            old: std::ptr::null_mut(),
            bits: std::ptr::null_mut(),
            w: 0,
            h: 0,
        }
    }

    fn ensure(&mut self, w: i32, h: i32) -> bool {
        if w <= 0 || h <= 0 {
            return false;
        }
        if !self.dc.is_null() && self.w == w && self.h == h {
            return true;
        }
        self.free();
        unsafe {
            let screen = GetDC(std::ptr::null_mut());
            if screen.is_null() {
                return false;
            }
            let dc = CreateCompatibleDC(screen);
            let bmi = bitmap_info(w, h);
            let mut bits: *mut c_void = std::ptr::null_mut();
            let bmp = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &mut bits, std::ptr::null_mut(), 0);
            ReleaseDC(std::ptr::null_mut(), screen);
            if dc.is_null() || bmp.is_null() || bits.is_null() {
                if !bmp.is_null() {
                    DeleteObject(bmp);
                }
                if !dc.is_null() {
                    DeleteDC(dc);
                }
                return false;
            }
            self.old = SelectObject(dc, bmp);
            self.dc = dc;
            self.bmp = bmp;
            self.bits = bits;
            self.w = w;
            self.h = h;
        }
        true
    }

    fn free(&mut self) {
        unsafe {
            if !self.dc.is_null() {
                if !self.old.is_null() {
                    SelectObject(self.dc, self.old);
                }
                DeleteDC(self.dc);
            }
            if !self.bmp.is_null() {
                DeleteObject(self.bmp);
            }
        }
        self.dc = std::ptr::null_mut();
        self.bmp = std::ptr::null_mut();
        self.old = std::ptr::null_mut();
        self.bits = std::ptr::null_mut();
        self.w = 0;
        self.h = 0;
    }

    fn present(&self, hwnd: HWND, x: i32, y: i32, w: i32, h: i32) {
        if self.dc.is_null() {
            return;
        }
        let dst = POINT { x, y };
        let size = SIZE { cx: w, cy: h };
        let src = POINT { x: 0, y: 0 };
        let blend = BLENDFUNCTION {
            BlendOp: AC_SRC_OVER as u8,
            BlendFlags: 0,
            SourceConstantAlpha: 255,
            AlphaFormat: AC_SRC_ALPHA as u8,
        };
        unsafe {
            UpdateLayeredWindow(hwnd, std::ptr::null_mut(), &dst, &size, self.dc, &src, 0, &blend, ULW_ALPHA);
        }
    }
}

pub struct App {
    hwnd: HWND,
    pub(crate) scale: f32,
    center_x: f32,
    top_y: f32,
    layer: Layer,
    visible: bool,
    shown: bool,
    pub(crate) view: View,
    pub(crate) prev_view: View,
    pub(crate) query: String,
    pub(crate) cursor: usize,
    pending_hi: Option<u16>,
    pub(crate) results: Vec<Row>,
    pub(crate) selected: usize,
    pub(crate) scroll: usize,
    pub(crate) preview_open: bool,
    /// Clickable regions in dp coordinates, rebuilt on every paint.
    pub(crate) hits: Vec<(f32, f32, f32, f32, Hit)>,
    pub(crate) hover: Option<Hit>,
    pub(crate) status: BackendStatus,
    pub(crate) flash: Option<Flash>,
    pub(crate) settings: Settings,
    pub(crate) capturing: Option<HotkeySlot>,
    pub(crate) hotkey_err: Option<String>,
    pub(crate) clip: ClipStore,
    pub(crate) preview: Option<PreviewData>,
    pub(crate) caret_on: bool,
    pub(crate) now_ms: u64,
    tx: Sender<SearchRequest>,
    gen: u64,
    hits_files: Vec<FileHit>,
    mouse_tracking: bool,
    /// Clipboard sequence number of our own last write, so that copying from
    /// the history does not record the entry again or pollute the history.
    own_seq: Option<u32>,
    tray_icon: HICON,
    taskbar_created_msg: u32,
}

impl Drop for App {
    fn drop(&mut self) {
        self.layer.free();
        if !self.tray_icon.is_null() {
            unsafe {
                DestroyIcon(self.tray_icon);
            }
        }
    }
}

pub fn run() {
    unsafe {
        let _ = SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        let hinst = GetModuleHandleW(std::ptr::null());
        let class = wide(APP_CLASS);
        let wc = WNDCLASSEXW {
            cbSize: std::mem::size_of::<WNDCLASSEXW>() as u32,
            style: 0,
            lpfnWndProc: Some(wnd_proc),
            cbClsExtra: 0,
            cbWndExtra: 0,
            hInstance: hinst,
            hIcon: std::ptr::null_mut(),
            hCursor: LoadCursorW(std::ptr::null_mut(), IDC_ARROW),
            hbrBackground: std::ptr::null_mut(),
            lpszMenuName: std::ptr::null(),
            lpszClassName: class.as_ptr(),
            hIconSm: std::ptr::null_mut(),
        };
        RegisterClassExW(&wc);
        let title = wide("Omniscrutator");
        let hwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
            class.as_ptr(),
            title.as_ptr(),
            WS_POPUP,
            0,
            0,
            10,
            10,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
            hinst,
            std::ptr::null(),
        );
        if hwnd.is_null() {
            return;
        }
        let app_ptr = Box::into_raw(Box::new(App::new(hwnd)));
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, app_ptr as isize);
        let app = &mut *app_ptr;
        app.init();
        let mut msg: MSG = std::mem::zeroed();
        while GetMessageW(&mut msg, std::ptr::null_mut(), 0, 0) > 0 {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        drop(Box::from_raw(app_ptr));
    }
}

unsafe extern "system" fn wnd_proc(hwnd: HWND, msg: u32, wp: WPARAM, lp: LPARAM) -> LRESULT {
    let ptr = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *mut App;
    if ptr.is_null() {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    let app = &mut *ptr;
    match msg {
        WM_ERASEBKGND => 1,
        WM_PAINT => {
            let mut ps: PAINTSTRUCT = std::mem::zeroed();
            BeginPaint(hwnd, &mut ps);
            EndPaint(hwnd, &ps);
            0
        }
        WM_CHAR => {
            app.on_char(wp as u16);
            0
        }
        WM_KEYDOWN => {
            app.on_key(wp as u32);
            0
        }
        WM_SYSKEYDOWN => {
            if app.capturing.is_some() {
                app.on_key(wp as u32);
                0
            } else {
                DefWindowProcW(hwnd, msg, wp, lp)
            }
        }
        WM_SYSCHAR => DefWindowProcW(hwnd, msg, wp, lp),
        WM_MOUSEMOVE => {
            let x = (lp as i16) as f32;
            let y = ((lp >> 16) as i16) as f32;
            app.on_mouse_move(x, y);
            0
        }
        WM_LBUTTONDOWN => {
            let x = (lp as i16) as f32;
            let y = ((lp >> 16) as i16) as f32;
            app.on_click(x, y);
            0
        }
        WM_MOUSEWHEEL => {
            let delta = ((wp >> 16) as i16) as i32;
            app.on_wheel(delta);
            0
        }
        WM_MOUSELEAVE => {
            app.on_mouse_leave();
            0
        }
        WM_KILLFOCUS => {
            if app.visible {
                app.hide_window();
            }
            0
        }
        WM_TIMER => {
            app.on_timer(wp);
            0
        }
        WM_HOTKEY => {
            app.on_hotkey(wp as i32);
            0
        }
        WM_APP_SEARCH => {
            if lp != 0 {
                let resp = *Box::from_raw(lp as *mut SearchResponse);
                app.on_search(resp);
            }
            0
        }
        WM_CLIPBOARDUPDATE => {
            app.on_clipboard_update();
            0
        }
        WM_APP_TRAY => {
            app.on_tray(lp as u32);
            0
        }
        WM_APP_SHOW => {
            app.show_window(View::Search);
            0
        }
        WM_SETCURSOR => {
            if app.hover.is_some() {
                SetCursor(LoadCursorW(std::ptr::null_mut(), IDC_HAND));
                1
            } else {
                DefWindowProcW(hwnd, msg, wp, lp)
            }
        }
        WM_DESTROY => {
            app.on_destroy();
            0
        }
        _ => {
            if app.taskbar_created_msg != 0 && msg == app.taskbar_created_msg {
                app.tray_add();
                0
            } else {
                DefWindowProcW(hwnd, msg, wp, lp)
            }
        }
    }
}

impl App {
    fn new(hwnd: HWND) -> Self {
        let tx = ipc::spawn_worker(hwnd);
        Self {
            hwnd,
            scale: 1.0,
            center_x: 960.0,
            top_y: 160.0,
            layer: Layer::new(),
            visible: false,
            shown: false,
            view: View::Search,
            prev_view: View::Search,
            query: String::new(),
            cursor: 0,
            pending_hi: None,
            results: Vec::new(),
            selected: 0,
            scroll: 0,
            preview_open: false,
            hits: Vec::new(),
            hover: None,
            status: BackendStatus::offline(),
            flash: None,
            settings: Settings::load(),
            capturing: None,
            hotkey_err: None,
            clip: ClipStore::load(&Settings::clip_history_path()),
            preview: None,
            caret_on: true,
            now_ms: clipboard::now_ms(),
            tx,
            gen: 0,
            hits_files: Vec::new(),
            mouse_tracking: false,
            own_seq: None,
            tray_icon: std::ptr::null_mut(),
            taskbar_created_msg: 0,
        }
    }

    fn init(&mut self) {
        let dpi = unsafe { GetDpiForSystem() };
        if dpi > 0 {
            self.scale = dpi as f32 / 96.0;
        }
        let msg = wide("TaskbarCreated");
        self.taskbar_created_msg = unsafe { RegisterWindowMessageW(msg.as_ptr()) };
        unsafe {
            AddClipboardFormatListener(self.hwnd);
        }
        // Remove leftover clipboard images that no entry references.
        let keep_owned: Vec<String> = self.clip.image_files().into_iter().map(str::to_string).collect();
        let keep: Vec<&str> = keep_owned.iter().map(String::as_str).collect();
        clipboard::cleanup_images(&Settings::clip_dir(), &keep);
        self.tray_add();
        self.register_hotkeys();
        // Ask the worker for the current Everything status.
        let _ = self.tx.send(SearchRequest { gen: self.gen, query: String::new(), max: self.settings.max_results });
    }

    // ------------------------------------------------------------------
    // Window show / hide
    // ------------------------------------------------------------------

    fn show_window(&mut self, view: View) {
        self.now_ms = clipboard::now_ms();
        unsafe {
            let mut pt = POINT { x: 0, y: 0 };
            GetCursorPos(&mut pt);
            let mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
            let mut mi: MONITORINFO = std::mem::zeroed();
            mi.cbSize = std::mem::size_of::<MONITORINFO>() as u32;
            let work = if GetMonitorInfoW(mon, &mut mi) != 0 {
                mi.rcWork
            } else {
                RECT { left: 0, top: 0, right: 1920, bottom: 1080 }
            };
            self.center_x = (work.left + work.right) as f32 / 2.0;
            let wh = (work.bottom - work.top) as f32;
            self.top_y = work.top as f32 + (wh * 0.15).floor().max(24.0);
            let dpi = GetDpiForWindow(self.hwnd);
            if dpi > 0 {
                self.scale = dpi as f32 / 96.0;
            }
        }
        self.view = view;
        self.prev_view = View::Search;
        self.query.clear();
        self.cursor = 0;
        self.pending_hi = None;
        self.selected = 0;
        self.scroll = 0;
        self.preview_open = false;
        self.preview = None;
        self.capturing = None;
        self.hotkey_err = None;
        self.flash = None;
        self.hover = None;
        self.visible = true;
        self.caret_on = true;
        self.hits.clear();
        self.rebuild_rows();
        self.update_preview();
        self.paint();
        unsafe {
            SetForegroundWindow(self.hwnd);
            SetFocus(self.hwnd);
            SetTimer(self.hwnd, TIMER_CARET, 530, None);
        }
        self.request_search(true);
    }

    fn switch_view(&mut self, view: View) {
        if view == View::Settings {
            self.open_settings();
            return;
        }
        self.view = view;
        self.prev_view = View::Search;
        self.query.clear();
        self.cursor = 0;
        self.pending_hi = None;
        self.selected = 0;
        self.scroll = 0;
        self.preview_open = false;
        self.preview = None;
        self.capturing = None;
        self.hotkey_err = None;
        self.flash = None;
        self.hover = None;
        self.rebuild_rows();
        self.update_preview();
        self.paint();
        if view == View::Search {
            self.request_search(true);
        }
    }

    fn hide_window(&mut self) {
        self.visible = false;
        self.shown = false;
        unsafe {
            ShowWindow(self.hwnd, SW_HIDE);
            KillTimer(self.hwnd, TIMER_CARET);
            KillTimer(self.hwnd, TIMER_FLASH);
        }
        self.flash = None;
        self.preview_open = false;
        self.preview = None;
        self.query.clear();
        self.cursor = 0;
        self.pending_hi = None;
        self.view = View::Search;
        self.prev_view = View::Search;
        self.capturing = None;
        self.hotkey_err = None;
        self.hover = None;
        self.hits.clear();
        self.hits_files.clear();
        self.results.clear();
        self.gen += 1;
    }

    fn logical_size(&self) -> (f32, f32) {
        if self.view == View::Settings {
            return (SETTINGS_W, BAR_H + SETTINGS_BODY_H + FOOTER_H);
        }
        let rows = self.results.len();
        let list_h = if rows == 0 {
            EMPTY_BODY_H
        } else {
            rows.min(MAX_VISIBLE_ROWS) as f32 * ROW_H
        };
        let body = if self.preview_open {
            list_h.max(PANE_BODY_MIN)
        } else {
            list_h
        };
        let width = LIST_W + if self.preview_open { PANE_W } else { 0.0 };
        (width, BAR_H + body + FOOTER_H)
    }

    pub(crate) fn paint(&mut self) {
        self.now_ms = clipboard::now_ms();
        let (lw, lh) = self.logical_size();
        let margin = (crate::ui::SHADOW * self.scale).round() as i32;
        let w = (lw * self.scale).round() as i32 + 2 * margin;
        let h = (lh * self.scale).round() as i32 + 2 * margin;
        if w < 8 || h < 8 {
            return;
        }
        if !self.layer.ensure(w, h) {
            return;
        }
        self.hits.clear();
        {
            let Some((g, bmp)) = Gfx::new_layer(self.layer.bits, w, h) else {
                return;
            };
            g.clear(0);
            crate::ui::draw(self, &g, lw, lh);
            drop(g);
            gfx::free_bitmap(bmp);
        }
        let px = (self.center_x - (lw * self.scale) / 2.0).round() as i32 - margin;
        let py = self.top_y.round() as i32 - margin;
        self.layer.present(self.hwnd, px, py, w, h);
        if self.visible && !self.shown {
            unsafe {
                ShowWindow(self.hwnd, SW_SHOW);
                SetForegroundWindow(self.hwnd);
                SetFocus(self.hwnd);
            }
            self.shown = true;
        }
    }

    // ------------------------------------------------------------------
    // Search and rows
    // ------------------------------------------------------------------

    fn request_search(&mut self, probe: bool) {
        if self.view != View::Search {
            return;
        }
        let q = self.query.trim().to_string();
        if q.is_empty() && !probe {
            return;
        }
        let _ = self.tx.send(SearchRequest { gen: self.gen, query: q, max: self.settings.max_results });
    }

    fn on_search(&mut self, resp: SearchResponse) {
        self.status = resp.status;
        if resp.gen == self.gen && self.view == View::Search {
            self.hits_files = resp.hits;
            let q = self.query.trim().to_string();
            search::rank_hits(&mut self.hits_files, &q);
            self.hits_files.truncate(self.settings.max_results);
            self.rebuild_rows();
            self.update_preview();
        }
        if self.visible {
            self.paint();
        }
    }

    fn query_changed(&mut self) {
        self.cursor = self.cursor.min(self.query.len());
        if !self.query.is_char_boundary(self.cursor) {
            self.cursor = floor_char_boundary(&self.query, self.cursor);
        }
        self.gen += 1;
        self.selected = 0;
        self.scroll = 0;
        if self.view == View::Search {
            self.hits_files.clear();
        }
        self.rebuild_rows();
        self.update_preview();
        self.restart_caret();
        self.paint();
        self.request_search(false);
    }

    fn rebuild_rows(&mut self) {
        self.now_ms = clipboard::now_ms();
        let mut rows: Vec<Row> = Vec::new();
        match self.view {
            View::Settings => {}
            View::Clipboard => {
                let limit = self.clip.entries.len().max(1);
                for e in self.clip.search(&self.query, limit) {
                    rows.push(Row::Clip(e.id));
                }
            }
            View::Search => {
                let q = self.query.trim().to_string();
                if q.is_empty() {
                    if self.settings.clipboard_enabled {
                        let limit = self.clip.entries.len().max(1);
                        for e in self.clip.search("", limit) {
                            rows.push(Row::Clip(e.id));
                        }
                    }
                } else {
                    if let Some(v) = mathexpr::try_eval(&q) {
                        rows.push(Row::Math { text: format_math(v) });
                    }
                    let ql = q.to_lowercase();
                    let commands: [(Cmd, &[&str]); 3] = [
                        (Cmd::Settings, &["settings", "preferences"]),
                        (Cmd::Clipboard, &["clipboard", "clips", "history"]),
                        (Cmd::Quit, &["quit", "exit"]),
                    ];
                    for (cmd, keys) in commands {
                        if keys.iter().any(|k| k.starts_with(&ql)) {
                            rows.push(Row::Command(cmd));
                        }
                    }
                    for h in &self.hits_files {
                        rows.push(Row::File(h.clone()));
                    }
                    rows.push(Row::Web { url: search::web_search_url(&q) });
                }
            }
        }
        self.results = rows;
        if self.results.is_empty() {
            self.selected = 0;
            self.scroll = 0;
        } else {
            if self.selected >= self.results.len() {
                self.selected = self.results.len() - 1;
            }
            self.ensure_visible();
        }
    }

    fn ensure_visible(&mut self) {
        if self.selected < self.scroll {
            self.scroll = self.selected;
        }
        if self.selected >= self.scroll + MAX_VISIBLE_ROWS {
            self.scroll = self.selected + 1 - MAX_VISIBLE_ROWS;
        }
        let max_scroll = self.results.len().saturating_sub(MAX_VISIBLE_ROWS);
        if self.scroll > max_scroll {
            self.scroll = max_scroll;
        }
    }

    fn selected_row(&self) -> Option<Row> {
        self.results.get(self.selected).cloned()
    }

    fn move_selection(&mut self, delta: isize) {
        if self.results.is_empty() {
            return;
        }
        let max = self.results.len() as isize - 1;
        let next = (self.selected as isize + delta).clamp(0, max) as usize;
        if next != self.selected {
            self.selected = next;
            self.ensure_visible();
            self.update_preview();
            self.restart_caret();
            self.paint();
        }
    }

    // ------------------------------------------------------------------
    // Preview pane
    // ------------------------------------------------------------------

    fn toggle_preview(&mut self) {
        if self.view == View::Settings {
            return;
        }
        self.preview_open = !self.preview_open;
        if self.preview_open {
            self.update_preview();
        } else {
            self.preview = None;
        }
        self.paint();
    }

    fn update_preview(&mut self) {
        if !self.preview_open || self.view == View::Settings {
            self.preview = None;
            return;
        }
        let Some(row) = self.selected_row() else {
            self.preview = None;
            return;
        };
        let key = match &row {
            Row::Math { text } => format!("math:{text}"),
            Row::Command(c) => format!("cmd:{c:?}"),
            Row::File(h) => format!("file:{}", h.full_path),
            Row::Web { url } => format!("web:{url}"),
            Row::Clip(id) => {
                let ts = self.clip.get(*id).map(|e| e.ts).unwrap_or(0);
                format!("clip:{id}:{ts}")
            }
        };
        if self.preview.as_ref().map(|p| p.key.as_str()) == Some(key.as_str()) {
            return;
        }
        self.preview = Some(self.build_preview(row, key));
    }

    fn build_preview(&self, row: Row, key: String) -> PreviewData {
        let now = self.now_ms;
        let clip_dir = Settings::clip_dir();
        match row {
            Row::Math { text } => PreviewData {
                key,
                kind: PreviewKind::Text,
                title: "Result".to_string(),
                meta: "Math result · Enter to copy".to_string(),
                path: String::new(),
                body_text: Some(text),
                icon_asset: "textT",
                badge: ("=", ACCENT),
                actions: vec![PreviewAction {
                    id: 0,
                    icon: "copy",
                    label: "Copy result".to_string(),
                    key: "Enter".to_string(),
                }],
                thumb: None,
            },
            Row::Command(cmd) => {
                let (title, desc) = match cmd {
                    Cmd::Settings => ("Open Settings", "Change shortcuts, startup and Everything options."),
                    Cmd::Clipboard => ("Clipboard History", "Browse everything you copied recently."),
                    Cmd::Quit => ("Quit Omniscrutator", "Stop the background app and remove the tray icon."),
                };
                PreviewData {
                    key,
                    kind: PreviewKind::Text,
                    title: title.to_string(),
                    meta: "Command".to_string(),
                    path: String::new(),
                    body_text: Some(desc.to_string()),
                    icon_asset: "gearSix",
                    badge: ("CMD", 0xBB9AF7),
                    actions: vec![PreviewAction {
                        id: 0,
                        icon: "arrowsOutSimple",
                        label: "Run".to_string(),
                        key: "Enter".to_string(),
                    }],
                    thumb: None,
                }
            }
            Row::Web { url } => PreviewData {
                key,
                kind: PreviewKind::Text,
                title: "Search the web".to_string(),
                meta: "Opens in your default browser".to_string(),
                path: String::new(),
                body_text: Some(url),
                icon_asset: "globe",
                badge: ("WEB", ACCENT),
                actions: vec![
                    PreviewAction {
                        id: 0,
                        icon: "globe",
                        label: "Open in browser".to_string(),
                        key: "Enter".to_string(),
                    },
                    PreviewAction {
                        id: 1,
                        icon: "copy",
                        label: "Copy link".to_string(),
                        key: "Ctrl+Enter".to_string(),
                    },
                ],
                thumb: None,
            },
            Row::File(hit) => {
                let kind = format::file_kind(&hit.name, hit.is_dir);
                let words = kind_words(kind.label);
                let mut meta_parts: Vec<String> = vec![words.to_string()];
                let mut mod_ms: Option<u64> = None;
                if let Ok(md) = std::fs::metadata(&hit.full_path) {
                    if !hit.is_dir {
                        meta_parts.push(format::human_size(md.len()));
                    }
                    if let Ok(t) = md.modified() {
                        if let Ok(d) = t.duration_since(std::time::UNIX_EPOCH) {
                            mod_ms = Some(d.as_millis() as u64);
                        }
                    }
                }
                if let Some(ms) = mod_ms {
                    meta_parts.push(format::age(now, ms));
                }
                let thumb = if !hit.is_dir && format::is_image_name(&hit.name) {
                    thumbs::load_thumbnail(std::path::Path::new(&hit.full_path), 720, 440)
                } else {
                    None
                };
                PreviewData {
                    key,
                    kind: PreviewKind::Thumb,
                    title: hit.name.clone(),
                    meta: meta_parts.join(" · "),
                    path: hit.full_path.clone(),
                    body_text: None,
                    icon_asset: kind.asset,
                    badge: (kind.label, kind.color),
                    actions: vec![
                        PreviewAction {
                            id: 0,
                            icon: "copy",
                            label: "Copy path".to_string(),
                            key: "Ctrl+Enter".to_string(),
                        },
                        PreviewAction {
                            id: 1,
                            icon: "file_folder",
                            label: "Show in Explorer".to_string(),
                            key: "Ctrl+E".to_string(),
                        },
                    ],
                    thumb,
                }
            }
            Row::Clip(id) => {
                let Some(entry) = self.clip.get(id) else {
                    return PreviewData {
                        key,
                        kind: PreviewKind::Text,
                        title: "Clipboard item".to_string(),
                        meta: String::new(),
                        path: String::new(),
                        body_text: None,
                        icon_asset: "file_file",
                        badge: ("TXT", 0xC0CAF5),
                        actions: Vec::new(),
                        thumb: None,
                    };
                };
                let age = format::age(now, entry.ts);
                let badge = entry.body.badge();
                match &entry.body {
                    ClipBody::Text(text) | ClipBody::Link(text) => {
                        let is_link = matches!(entry.body, ClipBody::Link(_));
                        let chars = text.chars().count();
                        let meta = format!(
                            "{} · {} characters · {}",
                            if is_link { "Link" } else { "Text" },
                            chars,
                            age
                        );
                        let mut actions = vec![PreviewAction {
                            id: 0,
                            icon: "copy",
                            label: if is_link { "Copy link".to_string() } else { "Copy text".to_string() },
                            key: "Enter".to_string(),
                        }];
                        if is_link {
                            actions.push(PreviewAction {
                                id: 1,
                                icon: "link",
                                label: "Open link".to_string(),
                                key: "Ctrl+E".to_string(),
                            });
                        }
                        PreviewData {
                            key,
                            kind: PreviewKind::Text,
                            title: format::first_line(text, 46),
                            meta,
                            path: String::new(),
                            body_text: Some(text.chars().take(6000).collect()),
                            icon_asset: if is_link { "link" } else { "textT" },
                            badge,
                            actions,
                            thumb: None,
                        }
                    }
                    ClipBody::Files(paths) => {
                        let first = paths.first().cloned().unwrap_or_default();
                        let first_name = format::base_name(&first).to_string();
                        let title = if paths.len() > 1 {
                            format!("{}  +{} more", first_name, paths.len() - 1)
                        } else {
                            first_name.clone()
                        };
                        let first_kind = if std::fs::metadata(&first).map(|m| m.is_dir()).unwrap_or(false) {
                            format::file_kind(&first_name, true)
                        } else {
                            format::file_kind(&first_name, false)
                        };
                        let meta = format!(
                            "{} · {} file{} · {}",
                            "Files",
                            paths.len(),
                            if paths.len() == 1 { "" } else { "s" },
                            age
                        );
                        PreviewData {
                            key,
                            kind: PreviewKind::Text,
                            title,
                            meta,
                            path: first.clone(),
                            body_text: Some(paths.join("\n")),
                            icon_asset: first_kind.asset,
                            badge,
                            actions: vec![
                                PreviewAction {
                                    id: 0,
                                    icon: "copy",
                                    label: "Copy files".to_string(),
                                    key: "Enter".to_string(),
                                },
                                PreviewAction {
                                    id: 1,
                                    icon: "file_folder",
                                    label: "Show in Explorer".to_string(),
                                    key: "Ctrl+E".to_string(),
                                },
                            ],
                            thumb: None,
                        }
                    }
                    ClipBody::Image { file, w, h, .. } => {
                        let path = clip_dir.join(file);
                        let thumb = thumbs::load_thumbnail(&path, 720, 440);
                        PreviewData {
                            key,
                            kind: PreviewKind::Thumb,
                            title: "Image".to_string(),
                            meta: format!("Image · {}×{} · {}", w, h, age),
                            path: path.to_string_lossy().to_string(),
                            body_text: None,
                            icon_asset: "file_image",
                            badge,
                            actions: vec![
                                PreviewAction {
                                    id: 0,
                                    icon: "copy",
                                    label: "Copy image".to_string(),
                                    key: "Enter".to_string(),
                                },
                                PreviewAction {
                                    id: 1,
                                    icon: "file_folder",
                                    label: "Show in Explorer".to_string(),
                                    key: "Ctrl+E".to_string(),
                                },
                            ],
                            thumb,
                        }
                    }
                }
            }
        }
    }

    // ------------------------------------------------------------------
    // Actions
    // ------------------------------------------------------------------

    fn flash(&mut self, text: &str, hide_after: bool) {
        self.now_ms = clipboard::now_ms();
        self.flash = Some(Flash {
            text: text.to_string(),
            until_ms: self.now_ms + 700,
            hide_after,
        });
        unsafe {
            SetTimer(self.hwnd, TIMER_FLASH, 60, None);
        }
        self.paint();
    }

    fn copy_clip(&self, id: u64) -> bool {
        let Some(entry) = self.clip.get(id) else {
            return false;
        };
        clipboard::write_body(&entry.body, &Settings::clip_dir())
    }

    fn activate_selected(&mut self) {
        let Some(row) = self.selected_row() else {
            return;
        };
        match row {
            Row::Math { text } => {
                if clipboard::write_body(&ClipBody::Text(text), &Settings::clip_dir()) {
                    self.own_seq = Some(clipboard::sequence());
                    self.flash("Copied result", false);
                }
            }
            Row::Command(cmd) => match cmd {
                Cmd::Settings => self.open_settings(),
                Cmd::Clipboard => self.switch_view(View::Clipboard),
                Cmd::Quit => self.quit(),
            },
            Row::File(hit) => {
                if shell::open_path(&hit.full_path) {
                    self.hide_window();
                } else {
                    self.flash("Could not open this item", false);
                }
            }
            Row::Web { url } => {
                if shell::open_url(&url) {
                    self.hide_window();
                } else {
                    self.flash("Could not open the browser", false);
                }
            }
            Row::Clip(id) => {
                if self.copy_clip(id) {
                    self.own_seq = Some(clipboard::sequence());
                    self.flash("Copied to clipboard", true);
                }
            }
        }
    }

    fn copy_selected(&mut self) {
        let Some(row) = self.selected_row() else {
            return;
        };
        let clip_dir = Settings::clip_dir();
        let done = match row {
            Row::Math { text } => {
                clipboard::write_body(&ClipBody::Text(text), &clip_dir).then_some("Copied result")
            }
            Row::File(hit) => clipboard::write_body(&ClipBody::Text(hit.full_path), &clip_dir)
                .then_some("Copied path"),
            Row::Web { url } => {
                clipboard::write_body(&ClipBody::Text(url), &clip_dir).then_some("Copied link")
            }
            Row::Clip(id) => self.copy_clip(id).then_some("Copied to clipboard"),
            Row::Command(_) => None,
        };
        if let Some(msg) = done {
            self.own_seq = Some(clipboard::sequence());
            self.flash(msg, true);
        }
    }

    fn reveal_selected(&mut self) {
        let Some(row) = self.selected_row() else {
            return;
        };
        let clip_dir = Settings::clip_dir();
        let clip_body = match &row {
            Row::Clip(id) => self.clip.get(*id).map(|e| e.body.clone()),
            _ => None,
        };
        if let Some(ClipBody::Link(text)) = &clip_body {
            if shell::open_url(text) {
                self.hide_window();
            } else {
                self.flash("Could not open the link", false);
            }
            return;
        }
        let target: Option<String> = match &row {
            Row::File(hit) => Some(hit.full_path.clone()),
            Row::Clip(_) => match clip_body {
                Some(ClipBody::Files(paths)) => paths.first().cloned(),
                Some(ClipBody::Image { file, .. }) => {
                    Some(clip_dir.join(file).to_string_lossy().to_string())
                }
                _ => None,
            },
            _ => None,
        };
        if let Some(path) = target {
            if shell::reveal_in_explorer(&path) {
                self.hide_window();
            } else {
                self.flash("Could not open File Explorer", false);
            }
        }
    }

    fn delete_clip_selected(&mut self) {
        let Some(Row::Clip(id)) = self.selected_row() else {
            return;
        };
        if self.clip.remove(id).is_some() {
            self.save_clipboard();
            self.gc_images();
            self.rebuild_rows();
            self.update_preview();
            self.flash("Removed from history", false);
        }
    }

    fn run_preview_action(&mut self, id: u8) {
        let Some(row) = self.selected_row() else {
            return;
        };
        match id {
            0 => match row {
                Row::File(_) | Row::Math { .. } | Row::Clip(_) => self.copy_selected(),
                Row::Web { .. } | Row::Command(_) => self.activate_selected(),
            },
            1 => match row {
                Row::File(_) | Row::Clip(_) => self.reveal_selected(),
                Row::Web { .. } => self.copy_selected(),
                _ => {}
            },
            _ => {}
        }
    }

    fn save_clipboard(&self) {
        self.clip.save(&Settings::clip_history_path());
    }

    fn gc_images(&self) {
        let keep_owned: Vec<String> = self.clip.image_files().into_iter().map(str::to_string).collect();
        let keep: Vec<&str> = keep_owned.iter().map(String::as_str).collect();
        clipboard::cleanup_images(&Settings::clip_dir(), &keep);
    }

    fn clear_clipboard(&mut self) {
        let old = self.clip.clear(self.settings.clipboard_limit);
        self.save_clipboard();
        clipboard::cleanup_images(&Settings::clip_dir(), &[]);
        self.rebuild_rows();
        self.update_preview();
        let msg = format!("Cleared {} clipboard items", old.len());
        self.flash(&msg, false);
    }

    fn bump_clip(&mut self, delta: i32) {
        let next = (self.settings.clipboard_limit as i32 + delta).clamp(10, 200) as usize;
        if next != self.settings.clipboard_limit {
            self.settings.clipboard_limit = next;
            self.settings.save();
            self.paint();
        }
    }

    fn bump_max(&mut self, delta: i32) {
        let next = (self.settings.max_results as i32 + delta).clamp(10, 200) as usize;
        if next != self.settings.max_results {
            self.settings.max_results = next;
            self.settings.save();
            if self.view == View::Search && !self.query.trim().is_empty() {
                self.gen += 1;
                self.request_search(false);
            }
            self.paint();
        }
    }

    fn open_settings(&mut self) {
        if self.view != View::Settings {
            self.prev_view = if self.view == View::Clipboard { View::Clipboard } else { View::Search };
        }
        self.view = View::Settings;
        self.query.clear();
        self.cursor = 0;
        self.pending_hi = None;
        self.capturing = None;
        self.hotkey_err = None;
        self.preview = None;
        self.preview_open = false;
        self.hover = None;
        self.rebuild_rows();
        self.paint();
    }

    fn close_settings(&mut self) {
        self.view = self.prev_view;
        self.prev_view = View::Search;
        self.capturing = None;
        self.hotkey_err = None;
        self.query.clear();
        self.cursor = 0;
        self.selected = 0;
        self.scroll = 0;
        self.hover = None;
        self.rebuild_rows();
        self.update_preview();
        self.paint();
        if self.view == View::Search {
            self.request_search(true);
        }
    }

    fn quit(&mut self) {
        self.tray_remove();
        unsafe {
            DestroyWindow(self.hwnd);
        }
    }

    // ------------------------------------------------------------------
    // Hotkeys
    // ------------------------------------------------------------------

    fn register_hotkeys(&mut self) {
        unsafe {
            UnregisterHotKey(self.hwnd, shell::HOTKEY_OPEN_ID);
            UnregisterHotKey(self.hwnd, shell::HOTKEY_CLIP_ID);
        }
        let mut msg: Option<String> = None;
        // Open hotkey: configured value first, then safe fallbacks so the
        // app can always be opened.
        let configured = self.settings.hotkey_open.clone();
        let mut candidates = vec![configured.clone()];
        for fb in ["Alt+Space", "Ctrl+Space", "Alt+Shift+Space", "Ctrl+Alt+Space"] {
            if !candidates.iter().any(|c| c == fb) {
                candidates.push(fb.to_string());
            }
        }
        let mut open_ok = false;
        for cand in &candidates {
            if let Some((m, v)) = shell::hotkey_parse(cand) {
                let ok = unsafe { RegisterHotKey(self.hwnd, shell::HOTKEY_OPEN_ID, m | MOD_NOREPEAT, v) } != 0;
                if ok {
                    if *cand != configured {
                        self.settings.hotkey_open = cand.clone();
                        self.settings.save();
                        msg = Some(format!("{configured} is in use by another app. Now using {cand}."));
                    }
                    open_ok = true;
                    break;
                }
            }
        }
        if !open_ok {
            msg = Some("No shortcut could be registered. Pick another in Settings.".to_string());
        }
        // Clipboard hotkey: configured value, then one fallback.
        let configured_clip = self.settings.hotkey_clipboard.clone();
        let mut clip_candidates = vec![configured_clip.clone()];
        for fb in ["Alt+Shift+Space", "Ctrl+Shift+Space"] {
            if !clip_candidates.iter().any(|c| c == fb) {
                clip_candidates.push(fb.to_string());
            }
        }
        for cand in &clip_candidates {
            if let Some((m, v)) = shell::hotkey_parse(cand) {
                let ok = unsafe { RegisterHotKey(self.hwnd, shell::HOTKEY_CLIP_ID, m | MOD_NOREPEAT, v) } != 0;
                if ok {
                    if *cand != configured_clip {
                        self.settings.hotkey_clipboard = cand.clone();
                        self.settings.save();
                        msg = Some(match msg {
                            Some(prev) => format!("{prev} Clipboard shortcut is now {cand}."),
                            None => format!("{configured_clip} is in use. Clipboard shortcut is now {cand}."),
                        });
                    }
                    break;
                }
            }
        }
        self.hotkey_err = msg;
    }

    fn apply_hotkey(&mut self, slot: HotkeySlot, combo: String) {
        let Some((mods, vk)) = shell::hotkey_parse(&combo) else {
            self.hotkey_err = Some("Could not understand that shortcut.".to_string());
            self.paint();
            return;
        };
        let other = match slot {
            HotkeySlot::Open => &self.settings.hotkey_clipboard,
            HotkeySlot::Clipboard => &self.settings.hotkey_open,
        };
        if let Some((om, ov)) = shell::hotkey_parse(other) {
            if om == mods && ov == vk {
                self.hotkey_err = Some("That shortcut is already used for the other action.".to_string());
                self.paint();
                return;
            }
        }
        let id = match slot {
            HotkeySlot::Open => shell::HOTKEY_OPEN_ID,
            HotkeySlot::Clipboard => shell::HOTKEY_CLIP_ID,
        };
        let old = match slot {
            HotkeySlot::Open => self.settings.hotkey_open.clone(),
            HotkeySlot::Clipboard => self.settings.hotkey_clipboard.clone(),
        };
        unsafe {
            UnregisterHotKey(self.hwnd, id);
        }
        let ok = unsafe { RegisterHotKey(self.hwnd, id, mods | MOD_NOREPEAT, vk) } != 0;
        if ok {
            match slot {
                HotkeySlot::Open => self.settings.hotkey_open = combo,
                HotkeySlot::Clipboard => self.settings.hotkey_clipboard = combo,
            }
            self.settings.save();
            self.capturing = None;
            self.hotkey_err = None;
        } else {
            if let Some((om, ov)) = shell::hotkey_parse(&old) {
                unsafe {
                    RegisterHotKey(self.hwnd, id, om | MOD_NOREPEAT, ov);
                }
            }
            self.hotkey_err = Some(format!("{combo} is already used by another app."));
        }
        self.paint();
    }

    fn on_hotkey(&mut self, id: i32) {
        // While the user records a new shortcut in Settings, do not let the
        // old shortcut toggle the window away.
        if self.capturing.is_some() {
            return;
        }
        match id {
            shell::HOTKEY_OPEN_ID => {
                if self.visible && self.view == View::Search {
                    self.hide_window();
                } else if self.visible {
                    self.switch_view(View::Search);
                } else {
                    self.show_window(View::Search);
                }
            }
            shell::HOTKEY_CLIP_ID => {
                if self.visible && self.view == View::Clipboard {
                    self.hide_window();
                } else if self.visible {
                    self.switch_view(View::Clipboard);
                } else {
                    self.show_window(View::Clipboard);
                }
            }
            _ => {}
        }
    }

    // ------------------------------------------------------------------
    // Keyboard
    // ------------------------------------------------------------------

    fn restart_caret(&mut self) {
        self.caret_on = true;
        if self.visible && self.view != View::Settings {
            unsafe {
                SetTimer(self.hwnd, TIMER_CARET, 530, None);
            }
        }
    }

    fn on_char(&mut self, ch: u16) {
        if self.view == View::Settings || self.capturing.is_some() {
            return;
        }
        if ch < 0x20 || ch == 0x7F {
            return;
        }
        let c = if (0xD800..=0xDBFF).contains(&ch) {
            self.pending_hi = Some(ch);
            return;
        } else if (0xDC00..=0xDFFF).contains(&ch) {
            match self.pending_hi.take() {
                Some(hi) => {
                    let cp = 0x10000 + (((hi as u32 - 0xD800) << 10) | (ch as u32 - 0xDC00));
                    char::from_u32(cp)
                }
                None => None,
            }
        } else {
            self.pending_hi = None;
            char::from_u32(ch as u32)
        };
        if let Some(c) = c {
            if !c.is_control() {
                let mut buf = [0u8; 4];
                self.insert_text(c.encode_utf8(&mut buf));
            }
        }
    }

    fn on_key(&mut self, vk: u32) {
        let ctrl = unsafe { GetKeyState(VK_CONTROL as i32) < 0 };
        let shift = unsafe { GetKeyState(VK_SHIFT as i32) < 0 };
        let alt = unsafe { GetKeyState(VK_MENU as i32) < 0 };
        if self.view == View::Settings {
            self.settings_key(vk, ctrl, shift, alt);
            return;
        }
        match vk {
            v if v == VK_ESCAPE as u32 => self.hide_window(),
            v if v == VK_UP as u32 => self.move_selection(-1),
            v if v == VK_DOWN as u32 => self.move_selection(1),
            v if v == VK_PRIOR as u32 => self.move_selection(-(MAX_VISIBLE_ROWS as isize)),
            v if v == VK_NEXT as u32 => self.move_selection(MAX_VISIBLE_ROWS as isize),
            v if v == VK_TAB as u32 => self.toggle_preview(),
            v if v == VK_RETURN as u32 => {
                if ctrl {
                    self.copy_selected();
                } else {
                    self.activate_selected();
                }
            }
            v if ctrl && v == 0x45 => self.reveal_selected(),
            v if ctrl && v == VK_DELETE as u32 => self.delete_clip_selected(),
            v if ctrl && v == 0x56 => {
                if let Some(t) = clipboard::read_text() {
                    let one_line = t.replace(['\r', '\n'], " ");
                    let trimmed = one_line.trim().to_string();
                    if !trimmed.is_empty() {
                        self.insert_text(&trimmed);
                    }
                }
            }
            v if v == VK_LEFT as u32 => {
                self.move_cursor_left(ctrl);
            }
            v if v == VK_RIGHT as u32 => {
                self.move_cursor_right(ctrl);
            }
            v if v == VK_HOME as u32 => {
                self.cursor = 0;
                self.after_cursor_move();
            }
            v if v == VK_END as u32 => {
                self.cursor = self.query.len();
                self.after_cursor_move();
            }
            v if v == VK_BACK as u32 => self.backspace(ctrl),
            v if v == VK_DELETE as u32 => self.delete_forward(ctrl),
            _ => {}
        }
    }

    fn settings_key(&mut self, vk: u32, ctrl: bool, shift: bool, alt: bool) {
        if let Some(slot) = self.capturing {
            // Pure modifier keys are ignored while waiting for a shortcut.
            if matches!(vk, 0x10 | 0x11 | 0x12 | 0x5B | 0x5C | 0xA0..=0xA5) {
                return;
            }
            if vk == VK_ESCAPE as u32 && !ctrl && !shift && !alt {
                self.capturing = None;
                self.hotkey_err = None;
                self.paint();
                return;
            }
            let mods = (if ctrl { 0x2 } else { 0 }) | (if alt { 0x1 } else { 0 }) | (if shift { 0x4 } else { 0 });
            let Some(combo) = shell::hotkey_format(mods, vk) else {
                self.hotkey_err = Some("Add Ctrl, Alt or Shift, or use an F-key.".to_string());
                self.paint();
                return;
            };
            self.apply_hotkey(slot, combo);
            return;
        }
        if vk == VK_ESCAPE as u32 {
            self.close_settings();
        }
    }

    fn insert_text(&mut self, s: &str) {
        if s.is_empty() {
            return;
        }
        self.query.insert_str(self.cursor, s);
        self.cursor += s.len();
        self.query_changed();
    }

    fn backspace(&mut self, word: bool) {
        if self.cursor == 0 {
            return;
        }
        let start = if word { self.word_left(self.cursor) } else { self.prev_boundary(self.cursor) };
        self.query.replace_range(start..self.cursor, "");
        self.cursor = start;
        self.query_changed();
    }

    fn delete_forward(&mut self, word: bool) {
        if self.cursor >= self.query.len() {
            return;
        }
        let end = if word { self.word_right(self.cursor) } else { self.next_boundary(self.cursor) };
        self.query.replace_range(self.cursor..end, "");
        self.query_changed();
    }

    fn move_cursor_left(&mut self, word: bool) {
        self.cursor = if word { self.word_left(self.cursor) } else { self.prev_boundary(self.cursor) };
        self.after_cursor_move();
    }

    fn move_cursor_right(&mut self, word: bool) {
        self.cursor = if word { self.word_right(self.cursor) } else { self.next_boundary(self.cursor) };
        self.after_cursor_move();
    }

    fn after_cursor_move(&mut self) {
        self.restart_caret();
        self.paint();
    }

    fn prev_boundary(&self, at: usize) -> usize {
        let mut i = at.min(self.query.len());
        if i == 0 {
            return 0;
        }
        i -= 1;
        while i > 0 && !self.query.is_char_boundary(i) {
            i -= 1;
        }
        i
    }

    fn next_boundary(&self, at: usize) -> usize {
        let len = self.query.len();
        let mut i = at.min(len);
        if i >= len {
            return len;
        }
        i += 1;
        while i < len && !self.query.is_char_boundary(i) {
            i += 1;
        }
        i
    }

    fn word_left(&self, at: usize) -> usize {
        let mut i = self.prev_boundary(at);
        let is_word = |c: char| c.is_alphanumeric() || c == '_' || c == '-' || c == '.';
        while i > 0 {
            let c = self.query[..i].chars().next_back().unwrap_or(' ');
            if is_word(c) {
                break;
            }
            i = self.prev_boundary(i);
        }
        while i > 0 {
            let prev = self.prev_boundary(i);
            let c = self.query[prev..i].chars().next().unwrap_or(' ');
            if !is_word(c) {
                break;
            }
            i = prev;
        }
        i
    }

    fn word_right(&self, at: usize) -> usize {
        let len = self.query.len();
        let is_word = |c: char| c.is_alphanumeric() || c == '_' || c == '-' || c == '.';
        let mut i = at.min(len);
        while i < len {
            let c = self.query[i..].chars().next().unwrap_or(' ');
            if is_word(c) {
                break;
            }
            i = self.next_boundary(i);
        }
        while i < len {
            let next = self.next_boundary(i);
            let c = self.query[i..next].chars().next().unwrap_or(' ');
            if !is_word(c) {
                break;
            }
            i = next;
        }
        i
    }

    // ------------------------------------------------------------------
    // Mouse
    // ------------------------------------------------------------------

    fn hit_at(&self, x: f32, y: f32) -> Option<Hit> {
        self.hits
            .iter()
            .rev()
            .find(|(rx, ry, rw, rh, _)| x >= *rx && x <= *rx + *rw && y >= *ry && y <= *ry + *rh)
            .map(|(_, _, _, _, h)| h.clone())
    }

    fn on_mouse_move(&mut self, px: f32, py: f32) {
        if !self.visible {
            return;
        }
        if !self.mouse_tracking {
            unsafe {
                let mut tme: TRACKMOUSEEVENT = std::mem::zeroed();
                tme.cbSize = std::mem::size_of::<TRACKMOUSEEVENT>() as u32;
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = self.hwnd;
                TrackMouseEvent(&mut tme);
            }
            self.mouse_tracking = true;
        }
        let x = px / self.scale - crate::ui::SHADOW;
        let y = py / self.scale - crate::ui::SHADOW;
        let hit = self.hit_at(x, y);
        let mut changed = false;
        if hit != self.hover {
            self.hover = hit.clone();
            changed = true;
        }
        if let Some(Hit::Row(i)) = hit {
            if i != self.selected && i < self.results.len() {
                self.selected = i;
                self.ensure_visible();
                self.update_preview();
                changed = true;
            }
        }
        if changed {
            self.paint();
        }
    }

    fn on_mouse_leave(&mut self) {
        self.mouse_tracking = false;
        if self.hover.is_some() {
            self.hover = None;
            self.paint();
        }
    }

    fn on_click(&mut self, px: f32, py: f32) {
        let x = px / self.scale - crate::ui::SHADOW;
        let y = py / self.scale - crate::ui::SHADOW;
        let Some(hit) = self.hit_at(x, y) else {
            return;
        };
        match hit {
            Hit::Row(i) => {
                if i < self.results.len() {
                    self.selected = i;
                    self.ensure_visible();
                    self.update_preview();
                    self.activate_selected();
                }
            }
            Hit::Gear => self.open_settings(),
            Hit::PvAction(id) => self.run_preview_action(id),
            Hit::Back => self.close_settings(),
            Hit::ToggleStartup => {
                let enable = !shell::startup_enabled();
                if shell::set_startup(enable) {
                    self.flash(if enable { "Starts with Windows" } else { "Removed from startup" }, false);
                } else {
                    self.flash("Could not change the startup setting", false);
                }
            }
            Hit::ToggleClipboard => {
                self.settings.clipboard_enabled = !self.settings.clipboard_enabled;
                self.settings.save();
                self.paint();
            }
            Hit::ClrClip => self.clear_clipboard(),
            Hit::ClipMinus => self.bump_clip(-10),
            Hit::ClipPlus => self.bump_clip(10),
            Hit::MaxMinus => self.bump_max(-10),
            Hit::MaxPlus => self.bump_max(10),
            Hit::HotOpen => {
                self.capturing = Some(HotkeySlot::Open);
                self.hotkey_err = None;
                self.paint();
            }
            Hit::HotClip => {
                self.capturing = Some(HotkeySlot::Clipboard);
                self.hotkey_err = None;
                self.paint();
            }
            Hit::RetryEv => {
                let _ = self.tx.send(SearchRequest {
                    gen: self.gen,
                    query: String::new(),
                    max: self.settings.max_results,
                });
                self.flash("Checking Everything...", false);
            }
            Hit::DownloadEv => {
                shell::open_url("https://www.voidtools.com/");
            }
        }
    }

    fn on_wheel(&mut self, delta: i32) {
        if self.view == View::Settings {
            return;
        }
        if delta > 0 {
            self.move_selection(-1);
        } else if delta < 0 {
            self.move_selection(1);
        }
    }

    // ------------------------------------------------------------------
    // Timers, clipboard listener, tray
    // ------------------------------------------------------------------

    fn on_timer(&mut self, id: usize) {
        match id {
            TIMER_CARET => {
                if self.visible {
                    self.caret_on = !self.caret_on;
                    if self.view != View::Settings {
                        self.paint();
                    }
                }
            }
            TIMER_FLASH => {
                self.now_ms = clipboard::now_ms();
                let expired = self.flash.as_ref().map(|f| self.now_ms >= f.until_ms).unwrap_or(true);
                if expired {
                    let hide = self.flash.as_ref().map(|f| f.hide_after).unwrap_or(false);
                    self.flash = None;
                    unsafe {
                        KillTimer(self.hwnd, TIMER_FLASH);
                    }
                    if hide {
                        self.hide_window();
                    } else if self.visible {
                        self.paint();
                    }
                }
            }
            _ => {}
        }
    }

    fn on_clipboard_update(&mut self) {
        let seq = clipboard::sequence();
        if let Some(own) = self.own_seq.take() {
            if own == seq {
                return;
            }
        }
        if !self.settings.clipboard_enabled {
            return;
        }
        let image_name = format!("clip_{}.png", self.clip.peek_id());
        let clip_dir = Settings::clip_dir();
        let Some(body) = clipboard::capture(&clip_dir, &image_name) else {
            return;
        };
        let ts = clipboard::now_ms();
        let _ = self.clip.record(body, ts, self.settings.clipboard_limit);
        self.save_clipboard();
        self.gc_images();
        let showing_clips = self.view == View::Clipboard
            || (self.view == View::Search && self.query.trim().is_empty());
        if showing_clips {
            self.selected = 0;
            self.scroll = 0;
            self.rebuild_rows();
            self.update_preview();
            if self.visible {
                self.paint();
            }
        }
    }

    fn on_destroy(&mut self) {
        unsafe {
            RemoveClipboardFormatListener(self.hwnd);
            KillTimer(self.hwnd, TIMER_CARET);
            KillTimer(self.hwnd, TIMER_FLASH);
            PostQuitMessage(0);
        }
        self.visible = false;
    }

    fn tray_add(&mut self) {
        if self.tray_icon.is_null() {
            self.tray_icon = make_tray_icon();
        }
        let mut nid: NOTIFYICONDATAW = unsafe { std::mem::zeroed() };
        nid.cbSize = std::mem::size_of::<NOTIFYICONDATAW>() as u32;
        nid.hWnd = self.hwnd;
        nid.uID = TRAY_ID;
        nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        nid.uCallbackMessage = WM_APP_TRAY;
        nid.hIcon = self.tray_icon;
        let tip: Vec<u16> = "Omniscrutator".encode_utf16().take(127).collect();
        for (i, u) in tip.iter().enumerate() {
            nid.szTip[i] = *u;
        }
        unsafe {
            Shell_NotifyIconW(NIM_ADD, &nid);
        }
    }

    fn tray_remove(&mut self) {
        let mut nid: NOTIFYICONDATAW = unsafe { std::mem::zeroed() };
        nid.cbSize = std::mem::size_of::<NOTIFYICONDATAW>() as u32;
        nid.hWnd = self.hwnd;
        nid.uID = TRAY_ID;
        unsafe {
            Shell_NotifyIconW(NIM_DELETE, &nid);
        }
    }

    fn on_tray(&mut self, event: u32) {
        const WM_LBUTTONUP: u32 = 0x0202;
        const WM_LBUTTONDBLCLK: u32 = 0x0203;
        const WM_RBUTTONUP: u32 = 0x0205;
        match event {
            WM_LBUTTONUP | WM_LBUTTONDBLCLK => {
                if self.visible {
                    self.hide_window();
                } else {
                    self.show_window(View::Search);
                }
            }
            WM_RBUTTONUP => {
                let menu = unsafe { CreatePopupMenu() };
                if menu.is_null() {
                    return;
                }
                let open = wide("Open Omniscrutator");
                let clip = wide("Clipboard History");
                let settings = wide("Settings");
                let quit = wide("Quit");
                unsafe {
                    AppendMenuW(menu, MF_STRING, 1, open.as_ptr());
                    AppendMenuW(menu, MF_STRING, 2, clip.as_ptr());
                    AppendMenuW(menu, MF_STRING, 3, settings.as_ptr());
                    AppendMenuW(menu, MF_SEPARATOR, 0, std::ptr::null());
                    AppendMenuW(menu, MF_STRING, 4, quit.as_ptr());
                    let mut pt = POINT { x: 0, y: 0 };
                    GetCursorPos(&mut pt);
                    SetForegroundWindow(self.hwnd);
                    let cmd = TrackPopupMenu(
                        menu,
                        TPM_RIGHTBUTTON | TPM_NONOTIFY | TPM_RETURNCMD,
                        pt.x,
                        pt.y,
                        0,
                        self.hwnd,
                        std::ptr::null(),
                    );
                    PostMessageW(self.hwnd, WM_NULL, 0, 0);
                    DestroyMenu(menu);
                    match cmd {
                        1 => self.show_window(View::Search),
                        2 => self.show_window(View::Clipboard),
                        3 => {
                            self.show_window(View::Search);
                            self.open_settings();
                        }
                        4 => self.quit(),
                        _ => {}
                    }
                }
            }
            _ => {}
        }
    }
}

fn format_math(v: f64) -> String {
    if v == 0.0 {
        return "0".to_string();
    }
    if v.fract() == 0.0 && v.abs() < 1e15 {
        return format!("{v:.0}");
    }
    let s = format!("{v:.10}");
    let s = s.trim_end_matches('0').trim_end_matches('.');
    if s.is_empty() || s == "-" {
        "0".to_string()
    } else {
        s.to_string()
    }
}

fn floor_char_boundary(s: &str, mut i: usize) -> usize {
    i = i.min(s.len());
    while i > 0 && !s.is_char_boundary(i) {
        i -= 1;
    }
    i
}

fn kind_words(label: &str) -> &'static str {
    match label {
        "APP" => "Application",
        "IMG" => "Image",
        "VID" => "Video",
        "AUD" => "Audio",
        "PDF" => "PDF document",
        "DOC" => "Document",
        "XLS" => "Spreadsheet",
        "PPT" => "Presentation",
        "ZIP" => "Archive",
        "TXT" => "Text file",
        "CODE" => "Source file",
        "DIR" => "Folder",
        _ => "File",
    }
}

/// Draws the tray icon (accent tile with a white magnifier) and converts it
/// to an HICON. Falls back to the stock application icon.
fn make_tray_icon() -> HICON {
    let size = 32i32;
    let mut buf = vec![0u8; (size as usize) * (size as usize) * 4];
    let made = (|| -> Option<HICON> {
        let (g, bmp) = Gfx::new_layer(buf.as_mut_ptr() as *mut c_void, size, size)?;
        g.fill_round(1.0, 1.0, 30.0, 30.0, 8.0, gfx::rgb(0x3B5BDB, 1.0));
        g.draw_icon("magnifyingGlass", 7.0, 7.0, 18.0, 0xFFFFFF, 0.98);
        drop(g);
        let mut out: HICON = std::ptr::null_mut();
        let st = unsafe {
            GdipCreateHICONFromBitmap(bmp as *mut windows_sys::Win32::Graphics::GdiPlus::GpBitmap, &mut out)
        };
        gfx::free_bitmap(bmp);
        if st == 0 && !out.is_null() {
            Some(out)
        } else {
            None
        }
    })();
    made.unwrap_or_else(|| unsafe { LoadIconW(std::ptr::null_mut(), IDI_APPLICATION) })
}
