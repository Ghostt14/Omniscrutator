//! Search worker: talks to a running Everything client directly over its
//! window-message IPC, so no `Everything64.dll` download is needed.
//!
//! Fallbacks, in order:
//! 1. Everything window-message IPC (version 2, then version 1).
//! 2. `es.exe` (Everything's command-line client) if it is installed.
//! 3. A built-in index of Start Menu shortcuts and apps, so the launcher
//!    still finds and opens programs when Everything is not running.
//!
//! All search work runs on a background thread. The UI thread only sends a
//! request and receives the result through `WM_APP_SEARCH`.

use crate::search::{self, FileHit};
use crate::settings::Settings;
use crate::util::wide;
use std::cell::RefCell;
use std::ffi::c_void;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicIsize, Ordering};
use std::sync::mpsc::{self, Sender};
use std::sync::Once;
use std::time::{Duration, Instant};
use windows_sys::Win32::Foundation::*;
use windows_sys::Win32::System::DataExchange::COPYDATASTRUCT;
use windows_sys::Win32::System::LibraryLoader::GetModuleHandleW;
use windows_sys::Win32::UI::WindowsAndMessaging::*;

/// Posted to the UI window when a search response is ready. `lParam` is a
/// `Box<SearchResponse>` pointer.
pub const WM_APP_SEARCH: u32 = WM_APP + 10;

const IPC_REPLY_ID: u32 = 0x4F4D;
const REPLY_CLASS: &str = "OmniscrutatorIpcReply";
const REPLY_TIMEOUT_MS: u64 = 450;

thread_local! {
    static REPLY: RefCell<Option<Vec<u8>>> = const { RefCell::new(None) };
}

static FOUND_WINDOW: AtomicIsize = AtomicIsize::new(0);

#[derive(Debug, Clone)]
pub struct BackendStatus {
    /// True when results come from Everything (directly or through es.exe).
    pub connected: bool,
    pub via_es: bool,
    pub version: Option<(u32, u32, u32, u32)>,
    /// Longer explanation for the settings page.
    pub detail: String,
}

impl BackendStatus {
    pub fn offline() -> Self {
        Self {
            connected: false,
            via_es: false,
            version: None,
            detail: "Everything is not running. Showing Start Menu apps only.".to_string(),
        }
    }
}

#[derive(Debug)]
pub struct SearchRequest {
    pub gen: u64,
    pub query: String,
    pub max: usize,
}

#[derive(Debug)]
pub struct SearchResponse {
    pub gen: u64,
    pub hits: Vec<FileHit>,
    pub status: BackendStatus,
}

/// Starts the background search worker. Responses are posted to `ui_hwnd`
/// as `WM_APP_SEARCH`.
pub fn spawn_worker(ui_hwnd: HWND) -> Sender<SearchRequest> {
    let (tx, rx) = mpsc::channel::<SearchRequest>();
    let hwnd = ui_hwnd as isize;
    std::thread::Builder::new()
        .name("search".into())
        .spawn(move || {
            let mut worker = Worker::new();
            while let Ok(mut req) = rx.recv() {
                // Only the newest request matters while the user types.
                while let Ok(next) = rx.try_recv() {
                    req = next;
                }
                let resp = worker.run(&req);
                let ptr = Box::into_raw(Box::new(resp));
                let ok = unsafe {
                    PostMessageW(hwnd as HWND, WM_APP_SEARCH, 0, ptr as isize)
                };
                if ok == 0 {
                    // Window is gone: reclaim the box.
                    unsafe {
                        drop(Box::from_raw(ptr));
                    }
                }
            }
        })
        .expect("spawn search worker");
    tx
}

struct Worker {
    ipc: Option<EverythingIpc>,
    es: Option<PathBuf>,
    apps: Vec<FileHit>,
    es_out: PathBuf,
}

impl Worker {
    fn new() -> Self {
        Self {
            ipc: None,
            es: find_es(),
            apps: scan_apps(),
            es_out: Settings::es_output_path(),
        }
    }

    fn probe_status(&mut self) -> BackendStatus {
        if find_everything_window().is_none() {
            self.ipc = None;
            return BackendStatus::offline();
        }
        if self.ipc.is_none() {
            self.ipc = EverythingIpc::connect();
        }
        match &self.ipc {
            Some(ipc) => connected_status(ipc.version),
            None => BackendStatus {
                connected: false,
                via_es: false,
                version: None,
                detail: "Everything is running but did not answer. Start Menu apps only."
                    .to_string(),
            },
        }
    }

    fn run(&mut self, req: &SearchRequest) -> SearchResponse {
        let q = req.query.trim().to_string();
        if q.is_empty() {
            return SearchResponse { gen: req.gen, hits: Vec::new(), status: self.probe_status() };
        }
        let running = find_everything_window().is_some();
        if running {
            if self.ipc.is_none() {
                self.ipc = EverythingIpc::connect();
            }
            if let Some(ipc) = &mut self.ipc {
                if let Ok(hits) = ipc.search(&q, req.max) {
                    let status = connected_status(ipc.version);
                    return SearchResponse { gen: req.gen, hits, status };
                }
                self.ipc = None;
            }
            // The direct IPC query failed even though Everything is running.
            // Try Everything's own command-line client as a second path.
            if let Some(es) = self.es.clone() {
                if let Some(hits) = run_es(&es, &q, req.max, &self.es_out) {
                    return SearchResponse {
                        gen: req.gen,
                        hits,
                        status: BackendStatus {
                            connected: true,
                            via_es: true,
                            version: None,
                            detail: "Connected to Everything through es.exe.".to_string(),
                        },
                    };
                }
            }
            let hits = search::search_apps(&self.apps, &q, req.max);
            return SearchResponse {
                gen: req.gen,
                hits,
                status: BackendStatus {
                    connected: false,
                    via_es: false,
                    version: None,
                    detail: "Everything is running but did not answer the query. Start Menu apps only."
                        .to_string(),
                },
            };
        }
        self.ipc = None;
        let hits = search::search_apps(&self.apps, &q, req.max);
        SearchResponse { gen: req.gen, hits, status: BackendStatus::offline() }
    }
}

fn connected_status(version: Option<(u32, u32, u32, u32)>) -> BackendStatus {
    let detail = match version {
        Some((a, b, c, d)) => format!("Connected to Everything {a}.{b}.{c}.{d} directly. No DLL needed."),
        None => "Connected to Everything directly. No DLL needed.".to_string(),
    };
    BackendStatus { connected: true, via_es: false, version, detail }
}

// ---------------------------------------------------------------------------
// Direct Everything IPC
// ---------------------------------------------------------------------------

unsafe extern "system" fn enum_proc(hwnd: HWND, _lp: LPARAM) -> BOOL {
    let mut buf = [0u16; 256];
    let len = GetClassNameW(hwnd, buf.as_mut_ptr(), buf.len() as i32);
    if len > 0 {
        let name = String::from_utf16_lossy(&buf[..len as usize]);
        if name.starts_with(search::IPC_WINDOW_CLASS) {
            FOUND_WINDOW.store(hwnd as isize, Ordering::SeqCst);
            return 0;
        }
    }
    1
}

/// Finds Everything's hidden notification window (the IPC endpoint).
fn find_everything_window() -> Option<HWND> {
    let class = wide(search::IPC_WINDOW_CLASS);
    let h = unsafe { FindWindowW(class.as_ptr(), std::ptr::null()) };
    if !h.is_null() {
        return Some(h);
    }
    // Named instances use `EVERYTHING_TASKBAR_NOTIFICATION_(name)`.
    FOUND_WINDOW.store(0, Ordering::SeqCst);
    unsafe {
        EnumWindows(Some(enum_proc), 0);
    }
    let found = FOUND_WINDOW.load(Ordering::SeqCst);
    if found != 0 {
        Some(found as HWND)
    } else {
        None
    }
}

unsafe extern "system" fn reply_wnd_proc(
    hwnd: HWND,
    msg: u32,
    wparam: WPARAM,
    lparam: LPARAM,
) -> LRESULT {
    if msg == WM_COPYDATA && lparam != 0 {
        let cds = &*(lparam as *const COPYDATASTRUCT);
        if cds.dwData == IPC_REPLY_ID as usize {
            let bytes = if cds.cbData > 0 && !cds.lpData.is_null() {
                std::slice::from_raw_parts(cds.lpData as *const u8, cds.cbData as usize).to_vec()
            } else {
                Vec::new()
            };
            REPLY.with(|r| *r.borrow_mut() = Some(bytes));
            return 1;
        }
    }
    DefWindowProcW(hwnd, msg, wparam, lparam)
}

fn create_reply_window() -> Option<HWND> {
    static REGISTER: Once = Once::new();
    REGISTER.call_once(|| unsafe {
        let hinst = GetModuleHandleW(std::ptr::null());
        let class = wide(REPLY_CLASS);
        let wc = WNDCLASSEXW {
            cbSize: std::mem::size_of::<WNDCLASSEXW>() as u32,
            style: 0,
            lpfnWndProc: Some(reply_wnd_proc),
            cbClsExtra: 0,
            cbWndExtra: 0,
            hInstance: hinst,
            hIcon: std::ptr::null_mut(),
            hCursor: std::ptr::null_mut(),
            hbrBackground: std::ptr::null_mut(),
            lpszMenuName: std::ptr::null(),
            lpszClassName: class.as_ptr(),
            hIconSm: std::ptr::null_mut(),
        };
        RegisterClassExW(&wc);
    });
    let class = wide(REPLY_CLASS);
    let hinst = unsafe { GetModuleHandleW(std::ptr::null()) };
    let hwnd = unsafe {
        CreateWindowExW(
            0,
            class.as_ptr(),
            class.as_ptr(),
            0,
            0,
            0,
            0,
            0,
            HWND_MESSAGE,
            std::ptr::null_mut(),
            hinst,
            std::ptr::null(),
        )
    };
    if hwnd.is_null() {
        return None;
    }
    // If Omniscrutator runs elevated, allow WM_COPYDATA from a normal
    // (non-elevated) Everything process through UIPI.
    unsafe {
        ChangeWindowMessageFilterEx(hwnd, WM_COPYDATA, MSGFLT_ALLOW, std::ptr::null_mut());
    }
    Some(hwnd)
}

enum QueryOutcome {
    Ok(Vec<FileHit>),
    NotSupported,
    Failed,
}

struct EverythingIpc {
    /// Our hidden window that receives Everything's WM_COPYDATA reply.
    hwnd: HWND,
    /// Everything's notification window.
    tee: HWND,
    version: Option<(u32, u32, u32, u32)>,
}

impl Drop for EverythingIpc {
    fn drop(&mut self) {
        if !self.hwnd.is_null() {
            unsafe {
                DestroyWindow(self.hwnd);
            }
        }
    }
}

impl EverythingIpc {
    fn connect() -> Option<Self> {
        let tee = find_everything_window()?;
        let hwnd = create_reply_window()?;
        let version = unsafe {
            let major = SendMessageW(tee, search::EVERYTHING_WM_IPC, 0, 0) as u32;
            let minor = SendMessageW(tee, search::EVERYTHING_WM_IPC, 1, 0) as u32;
            let revision = SendMessageW(tee, search::EVERYTHING_WM_IPC, 2, 0) as u32;
            let build = SendMessageW(tee, search::EVERYTHING_WM_IPC, 3, 0) as u32;
            if major > 0 && major < 100 {
                Some((major, minor, revision, build))
            } else {
                None
            }
        };
        Some(Self { hwnd, tee, version })
    }

    fn search(&mut self, query: &str, max: usize) -> Result<Vec<FileHit>, ()> {
        if unsafe { IsWindow(self.tee) } == 0 {
            return Err(());
        }
        match self.try_query(query, max, true) {
            QueryOutcome::Ok(hits) => Ok(hits),
            QueryOutcome::NotSupported => match self.try_query(query, max, false) {
                QueryOutcome::Ok(hits) => Ok(hits),
                _ => Err(()),
            },
            QueryOutcome::Failed => Err(()),
        }
    }

    fn try_query(&self, query: &str, max: usize, v2: bool) -> QueryOutcome {
        let (req, dw_data) = if v2 {
            (
                search::encode_query2(query, self.hwnd as u32, IPC_REPLY_ID, max.min(1000) as u32),
                search::IPC_QUERY2W,
            )
        } else {
            (
                search::encode_query1(query, self.hwnd as u32, IPC_REPLY_ID, max.min(1000) as u32),
                search::IPC_QUERYW,
            )
        };
        let mut cds = COPYDATASTRUCT {
            dwData: dw_data as usize,
            cbData: req.len() as u32,
            lpData: req.as_ptr() as *mut c_void,
        };
        REPLY.with(|r| *r.borrow_mut() = None);
        let ok = unsafe {
            SendMessageW(
                self.tee,
                WM_COPYDATA,
                self.hwnd as usize,
                &mut cds as *mut COPYDATASTRUCT as isize,
            )
        };
        if ok == 0 {
            return QueryOutcome::NotSupported;
        }
        let Some(data) = self.wait_reply() else {
            return QueryOutcome::Failed;
        };
        if data.is_empty() {
            return QueryOutcome::Ok(Vec::new());
        }
        let parsed = if v2 { search::parse_list2(&data) } else { search::parse_listw(&data) };
        match parsed {
            Some(hits) => QueryOutcome::Ok(hits),
            None => QueryOutcome::Failed,
        }
    }

    fn wait_reply(&self) -> Option<Vec<u8>> {
        let deadline = Instant::now() + Duration::from_millis(REPLY_TIMEOUT_MS);
        loop {
            if let Some(data) = REPLY.with(|r| r.borrow_mut().take()) {
                return Some(data);
            }
            // Pump this thread's message queue: sent and posted WM_COPYDATA
            // replies from Everything are dispatched here.
            let mut msg: MSG = unsafe { std::mem::zeroed() };
            unsafe {
                while PeekMessageW(&mut msg, self.hwnd, 0, 0, PM_REMOVE) != 0 {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }
            if let Some(data) = REPLY.with(|r| r.borrow_mut().take()) {
                return Some(data);
            }
            if Instant::now() >= deadline {
                return None;
            }
            std::thread::sleep(Duration::from_millis(1));
        }
    }
}

// ---------------------------------------------------------------------------
// es.exe fallback
// ---------------------------------------------------------------------------

fn find_es() -> Option<PathBuf> {
    let mut candidates: Vec<PathBuf> = Vec::new();
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            candidates.push(dir.join("es.exe"));
        }
    }
    if let Some(path) = std::env::var_os("PATH") {
        for dir in std::env::split_paths(&path) {
            candidates.push(dir.join("es.exe"));
        }
    }
    if let Some(local) = std::env::var_os("LOCALAPPDATA") {
        candidates.push(PathBuf::from(local).join(r"Microsoft\WindowsApps\es.exe"));
    }
    for var in ["ProgramFiles", "ProgramFiles(x86)"] {
        if let Some(pf) = std::env::var_os(var) {
            candidates.push(PathBuf::from(&pf).join(r"Everything\es.exe"));
            candidates.push(PathBuf::from(&pf).join(r"Everything 1.5a\es.exe"));
        }
    }
    candidates.into_iter().find(|p| p.is_file())
}

fn run_es(es: &Path, query: &str, max: usize, out: &Path) -> Option<Vec<FileHit>> {
    if let Some(dir) = out.parent() {
        let _ = std::fs::create_dir_all(dir);
    }
    let _ = std::fs::remove_file(out);
    let mut cmd = std::process::Command::new(es);
    cmd.arg("-export-json")
        .arg(out)
        .arg("-n")
        .arg(max.to_string())
        .arg(query);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        cmd.creation_flags(CREATE_NO_WINDOW);
    }
    let output = cmd.output().ok()?;
    let code = output.status.code().unwrap_or(-1);
    // 0 = success (possibly empty), 9 = no results with -no-result-error,
    // 8 = Everything IPC not found, 7 = query failed.
    if code != 0 && code != 9 {
        return None;
    }
    let text = std::fs::read_to_string(out).unwrap_or_default();
    let _ = std::fs::remove_file(out);
    Some(search::parse_es_json(&text))
}

// ---------------------------------------------------------------------------
// Built-in app index (fallback when Everything is not running)
// ---------------------------------------------------------------------------

fn scan_apps() -> Vec<FileHit> {
    let mut roots: Vec<PathBuf> = Vec::new();
    if let Some(p) = std::env::var_os("ProgramData") {
        roots.push(PathBuf::from(p).join(r"Microsoft\Windows\Start Menu\Programs"));
    }
    if let Some(p) = std::env::var_os("APPDATA") {
        roots.push(PathBuf::from(p).join(r"Microsoft\Windows\Start Menu\Programs"));
    }
    let mut out: Vec<FileHit> = Vec::new();
    for root in roots {
        walk_apps(&root, 0, &mut out);
    }
    out.sort_by(|a, b| a.name.to_lowercase().cmp(&b.name.to_lowercase()));
    out.dedup_by(|a, b| a.name.to_lowercase() == b.name.to_lowercase());
    out
}

fn walk_apps(dir: &Path, depth: u32, out: &mut Vec<FileHit>) {
    if depth > 8 || out.len() >= 5000 {
        return;
    }
    let Ok(entries) = std::fs::read_dir(dir) else {
        return;
    };
    for entry in entries.flatten() {
        if out.len() >= 5000 {
            return;
        }
        let path = entry.path();
        let Ok(ft) = entry.file_type() else { continue };
        if ft.is_dir() {
            walk_apps(&path, depth + 1, out);
        } else {
            let ext = path.extension().and_then(|e| e.to_str()).unwrap_or("").to_ascii_lowercase();
            if !matches!(ext.as_str(), "lnk" | "exe" | "url" | "appref-ms" | "bat" | "cmd") {
                continue;
            }
            let Some(stem) = path.file_stem().and_then(|s| s.to_str()) else { continue };
            if stem.len() < 2 || stem.starts_with("Uninstall") || stem.starts_with("unins") {
                continue;
            }
            out.push(FileHit {
                name: stem.to_string(),
                full_path: path.to_string_lossy().to_string(),
                is_dir: false,
            });
        }
    }
}
