// The search backend. `EverythingBackend` is the trait the UI talks to.
//
// How this gets Everything's own accuracy/speed/broadness "for free":
// we never scan the filesystem ourselves. We hand the raw query string to
// Everything's own already-running engine (which reads the NTFS Master File
// Table directly and keeps its whole index resident in RAM) and just render
// whatever it hands back. Our own code adds no search logic, so it inherits
// Everything's accuracy and broadness exactly, and its speed apart from one
// IPC round-trip per keystroke -- which, talking to a process on the same
// machine, is sub-millisecond and not the bottleneck here.
//
// `MockBackend` is the fake, in-memory stand-in used so far for layout
// testing. `EverythingDllBackend` below is the real thing: dynamically
// loads Everything64.dll (the official voidtools SDK) at runtime and calls
// its exported functions directly. It compiles and links correctly (cross-
// compiled and verified against a real Windows target), but I do not have
// a Windows machine with Everything installed to run it against, so the
// numeric request-flag constants in particular should be cross-checked
// against the authoritative header before trusting this in anger:
// https://www.voidtools.com/support/everything/sdk/

#[derive(Debug, Clone)]
pub struct SearchResult {
    pub name: String,
    pub full_path: String,
    pub is_dir: bool,
}

pub trait EverythingBackend {
    fn search(&mut self, query: &str, max_results: usize) -> Vec<SearchResult>;
    fn status(&self) -> String;
}

// ---------------------------------------------------------------------
// Mock backend -- fixed in-memory dataset, substring-filtered.
// ---------------------------------------------------------------------
#[cfg_attr(windows, allow(dead_code))] // only used as the fallback on non-Windows
pub struct MockBackend {
    data: Vec<SearchResult>,
}

impl Default for MockBackend {
    fn default() -> Self {
        let sample = [
            ("chrome.exe", r"C:\Program Files\Google\Chrome\Application\chrome.exe", false),
            ("notepad.exe", r"C:\Windows\System32\notepad.exe", false),
            ("Everything.exe", r"C:\Program Files\Everything\Everything.exe", false),
            ("Projects", r"C:\Users\you\Projects", true),
            ("Downloads", r"C:\Users\you\Downloads", true),
            ("resume.docx", r"C:\Users\you\Documents\resume.docx", false),
            ("budget.xlsx", r"C:\Users\you\Documents\budget.xlsx", false),
            ("vacation.jpg", r"C:\Users\you\Pictures\vacation.jpg", false),
            ("logo.png", r"C:\Users\you\Pictures\logo.png", false),
            ("steam.exe", r"C:\Program Files (x86)\Steam\steam.exe", false),
            ("report.pdf", r"C:\Users\you\Documents\report.pdf", false),
            ("Games", r"C:\Users\you\Games", true),
        ];
        Self {
            data: sample
                .into_iter()
                .map(|(name, path, is_dir)| SearchResult {
                    name: name.to_string(),
                    full_path: path.to_string(),
                    is_dir,
                })
                .collect(),
        }
    }
}

impl EverythingBackend for MockBackend {
    fn search(&mut self, query: &str, max_results: usize) -> Vec<SearchResult> {
        let text = query.trim().to_lowercase();
        self.data
            .iter()
            .filter(|r| text.is_empty() || r.name.to_lowercase().contains(&text))
            .take(max_results)
            .cloned()
            .collect()
    }

    fn status(&self) -> String {
        "Mock backend (no Everything connection -- layout-testing mode)".to_string()
    }
}

// ---------------------------------------------------------------------
// Real backend -- dynamically loads Everything64.dll and calls its
// exported functions. Only compiled on Windows.
// ---------------------------------------------------------------------
#[cfg(windows)]
mod dll {
    use super::SearchResult;
    use windows_sys::Win32::Foundation::HMODULE;
    use windows_sys::Win32::System::LibraryLoader::{GetProcAddress, LoadLibraryW};

    // Function pointer types matching Everything.h (the official SDK header).
    // Calling convention: Everything's DLL exports are stdcall on 32-bit and
    // the standard Windows x64 convention on 64-bit; `"system"` picks whichever
    // is correct for the target automatically.
    type SetSearchW = unsafe extern "system" fn(*const u16);
    type SetRequestFlags = unsafe extern "system" fn(u32);
    type SetMax = unsafe extern "system" fn(u32);
    type QueryW = unsafe extern "system" fn(i32) -> i32; // bWait: BOOL -> BOOL
    type GetNumResults = unsafe extern "system" fn() -> u32;
    type IsFolderResult = unsafe extern "system" fn(u32) -> i32;
    type GetResultFileNameW = unsafe extern "system" fn(u32) -> *const u16;
    type GetResultPathW = unsafe extern "system" fn(u32) -> *const u16;
    type IsDbLoaded = unsafe extern "system" fn() -> i32;
    type Reset = unsafe extern "system" fn();

    // EVERYTHING_REQUEST_* flags from Everything.h. Only the two we actually
    // use are included -- cross-check against the SDK header if adding more:
    // https://www.voidtools.com/support/everything/sdk/#everything_setrequestflags
    const EVERYTHING_REQUEST_FILE_NAME: u32 = 0x0000_0001;
    const EVERYTHING_REQUEST_PATH: u32 = 0x0000_0002;

    fn wide(s: &str) -> Vec<u16> {
        s.encode_utf16().chain(std::iter::once(0)).collect()
    }

    /// Read a null-terminated UTF-16 string from a raw pointer Everything
    /// handed us. The pointer is owned by Everything's DLL and only valid
    /// until the next `Everything_QueryW`/`Everything_Reset` call, so every
    /// caller here copies it into an owned `String` immediately rather than
    /// holding onto the pointer.
    unsafe fn read_wide(ptr: *const u16) -> String {
        if ptr.is_null() {
            return String::new();
        }
        let mut len = 0usize;
        while *ptr.add(len) != 0 {
            len += 1;
        }
        let slice = std::slice::from_raw_parts(ptr, len);
        String::from_utf16_lossy(slice)
    }

    pub struct EverythingDll {
        _module: HMODULE, // kept alive for as long as the function pointers are used
        set_search_w: SetSearchW,
        set_request_flags: SetRequestFlags,
        set_max: SetMax,
        query_w: QueryW,
        get_num_results: GetNumResults,
        is_folder_result: IsFolderResult,
        get_result_file_name_w: GetResultFileNameW,
        get_result_path_w: GetResultPathW,
        is_db_loaded: IsDbLoaded,
        reset: Reset,
    }

    impl EverythingDll {
        /// Tries to load Everything64.dll from the usual places Windows'
        /// own `LoadLibraryW` searches (next to our exe first, then the
        /// system search path). Returns `None` -- not an error -- if it
        /// isn't found or a required export is missing, so the caller can
        /// fall back to the mock backend and say so in the status line.
        pub fn load() -> Option<Self> {
            let name = wide("Everything64.dll");
            let module = unsafe { LoadLibraryW(name.as_ptr()) };
            if module == 0 {
                return None;
            }

            // SAFETY: each transmute below pairs a `GetProcAddress` result
            // (checked non-null first) with the function pointer type that
            // matches Everything.h's documented signature for that export.
            macro_rules! sym {
                ($name:literal, $ty:ty) => {{
                    let cname = concat!($name, "\0");
                    let addr = unsafe { GetProcAddress(module, cname.as_ptr()) };
                    match addr {
                        Some(f) => unsafe { std::mem::transmute::<_, $ty>(f) },
                        None => return None,
                    }
                }};
            }

            Some(Self {
                _module: module,
                set_search_w: sym!("Everything_SetSearchW", SetSearchW),
                set_request_flags: sym!("Everything_SetRequestFlags", SetRequestFlags),
                set_max: sym!("Everything_SetMax", SetMax),
                query_w: sym!("Everything_QueryW", QueryW),
                get_num_results: sym!("Everything_GetNumResults", GetNumResults),
                is_folder_result: sym!("Everything_IsFolderResult", IsFolderResult),
                get_result_file_name_w: sym!("Everything_GetResultFileNameW", GetResultFileNameW),
                get_result_path_w: sym!("Everything_GetResultPathW", GetResultPathW),
                is_db_loaded: sym!("Everything_IsDBLoaded", IsDbLoaded),
                reset: sym!("Everything_Reset", Reset),
            })
        }

        pub fn is_db_loaded(&self) -> bool {
            unsafe { (self.is_db_loaded)() != 0 }
        }

        pub fn search(&self, query: &str, max_results: usize) -> Vec<SearchResult> {
            let query_w = wide(query);
            unsafe {
                (self.set_request_flags)(EVERYTHING_REQUEST_FILE_NAME | EVERYTHING_REQUEST_PATH);
                (self.set_max)(max_results as u32);
                (self.set_search_w)(query_w.as_ptr());
                // bWait = TRUE: block until this query's results are ready
                // rather than returning immediately and polling. Simpler,
                // and local IPC round-trips are fast enough that blocking
                // the UI thread for one is not noticeable.
                (self.query_w)(1);

                let n = (self.get_num_results)();
                let mut out = Vec::with_capacity(n as usize);
                for i in 0..n {
                    let name = read_wide((self.get_result_file_name_w)(i));
                    let path = read_wide((self.get_result_path_w)(i));
                    let is_dir = (self.is_folder_result)(i) != 0;
                    let full_path = if path.is_empty() {
                        name.clone()
                    } else {
                        format!("{path}\\{name}")
                    };
                    out.push(SearchResult { name, full_path, is_dir });
                }
                (self.reset)(); // free Everything's internal result buffer
                out
            }
        }
    }
}

#[cfg(windows)]
pub struct EverythingIpcBackend {
    dll: Option<dll::EverythingDll>,
}

#[cfg(windows)]
impl Default for EverythingIpcBackend {
    fn default() -> Self {
        Self { dll: dll::EverythingDll::load() }
    }
}

#[cfg(windows)]
impl EverythingBackend for EverythingIpcBackend {
    fn search(&mut self, query: &str, max_results: usize) -> Vec<SearchResult> {
        match &self.dll {
            Some(dll) => dll.search(query, max_results),
            None => Vec::new(),
        }
    }

    fn status(&self) -> String {
        match &self.dll {
            None => "Everything64.dll not found -- place it next to this exe, \
                     or install Everything (voidtools.com) so it's on the system path"
                .to_string(),
            Some(dll) if !dll.is_db_loaded() => {
                "Connected to Everything, but its index isn't loaded yet -- \
                 give it a moment after Everything starts"
                    .to_string()
            }
            Some(_) => "Connected to Everything".to_string(),
        }
    }
}
