// The Windows SDK defines UIA pattern and property IDs with external linkage in C.
// Compile the UI Automation clients in one translation unit to give each ID one owner.
#define COBJMACROS
#include <windows.h>
#include <ole2.h>
#include <UIAutomationClient.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include "switchblade_abi.h"
#include "accessibility_win_core.h"

extern uint64_t blood_ui_post_event(uint64_t, uint64_t, uint64_t, int64_t, int64_t);
extern void *ui_win_hwnd_for_host(uint64_t host);
extern bool switchblade_win_source(HWND, char *, size_t, DWORD *);
extern void switchblade_win_suppress_focus_restore(void);

// Enumerate browser chrome without walking into page contents or opening a debug port.

typedef struct {
    HWND window;
    DWORD pid;
    char exe[128];
    uint64_t token;
    IUIAutomationSelectionItemPattern *item;
    IUIAutomationInvokePattern *close;
    BOOL active;
    char *title;
} Tab;

typedef struct {
    char wire[196608];
    char url[4096];
    const char *browser;
    bool page_only;
    size_t bytes;
    Tab tabs[256];
    unsigned count;
    unsigned budget;
    ULONGLONG deadline;
    IUIAutomation *client;
    IUIAutomationTreeWalker *walker;
} TabList;

static const char *browser_name(const char *exe) {
    if (!_stricmp(exe, "msedge.exe")) return "Edge";
    if (!_stricmp(exe, "chrome.exe")) return "Chrome";
    if (!_stricmp(exe, "firefox.exe")) return "Firefox";
    if (!_stricmp(exe, "brave.exe")) return "Brave";
    if (!_stricmp(exe, "vivaldi.exe")) return "Vivaldi";
    if (!_stricmp(exe, "opera.exe")) return "Opera";
    return NULL;
}

// A browser may expose the URL on its top-level document. Read only the value of
// the document itself, never page descendants or the editable address bar.
static bool tab_url_valid(const char *s) {
    size_t off = !_strnicmp(s, "https://", 8) ? 8 : !_strnicmp(s, "http://", 7) ? 7 : 0;
    if (!off || !s[off] || strchr("/?#", s[off])) return false;
    size_t host = strcspn(s + off, "/?#");
    if (memchr(s + off, '@', host)) return false;
    for (; *s; s++) if ((unsigned char)*s <= 32 || *s == '\\' || *s == 127) return false;
    return true;
}

static void tab_document_url(IUIAutomationElement *element, char *out, int cap) {
    IUIAutomationValuePattern *value = NULL;
    BOOL offscreen = TRUE;
    if (FAILED(IUIAutomationElement_get_CurrentIsOffscreen(element, &offscreen)) || offscreen) return;
    if (FAILED(IUIAutomationElement_GetCurrentPatternAs(element, UIA_ValuePatternId,
        &IID_IUIAutomationValuePattern, (void **)&value)) || !value) return;
    BSTR address = NULL;
    if (SUCCEEDED(IUIAutomationValuePattern_get_CurrentValue(value, &address)) && address) {
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, address, -1, out, cap, NULL, NULL) ||
            !tab_url_valid(out)) out[0] = 0;
        SysFreeString(address);
    }
    IUIAutomationValuePattern_Release(value);
}

// Retain only a named close control belonging to this tab. Never synthesize Ctrl+W:
// a stale result must not close whatever the user switched to while we were working.
static IUIAutomationInvokePattern *tab_close_button(IUIAutomationTreeWalker *walker, IUIAutomationElement *tab) {
    IUIAutomationInvokePattern *invoke = NULL;
    IUIAutomationElement *child = NULL;
    IUIAutomationTreeWalker_GetFirstChildElement(walker, tab, &child);
    for (unsigned i = 0; i < 8 && child && !invoke; i++) {
        BSTR cls = NULL;
        BSTR aid = NULL;
        BSTR name = NULL;
        CONTROLTYPEID type = 0;
        if (SUCCEEDED(IUIAutomationElement_get_CurrentControlType(child, &type)) && type == UIA_ButtonControlTypeId) {
            (void)IUIAutomationElement_get_CurrentClassName(child, &cls);
            (void)IUIAutomationElement_get_CurrentAutomationId(child, &aid);
            (void)IUIAutomationElement_get_CurrentName(child, &name);
            if (sb_tab_is_close_button(cls, aid, name)) {
                (void)IUIAutomationElement_GetCurrentPatternAs(child, UIA_InvokePatternId,
                    &IID_IUIAutomationInvokePattern, (void **)&invoke);
            }
        }
        SysFreeString(cls);
        SysFreeString(aid);
        SysFreeString(name);
        IUIAutomationElement *next = NULL;
        if (!invoke) IUIAutomationTreeWalker_GetNextSiblingElement(walker, child, &next);
        IUIAutomationElement_Release(child);
        child = next;
    }
    if (child) IUIAutomationElement_Release(child);
    return invoke;
}

static void tab_drop(Tab *tab) {
    if (tab->close) IUIAutomationInvokePattern_Release(tab->close);
    if (tab->item) IUIAutomationSelectionItemPattern_Release(tab->item);
}

static uint64_t tab_serial;

static void tab_append(TabList *list, Tab tab, IUIAutomationElement *element) {
    BSTR name = NULL;
    if (FAILED(IUIAutomationElement_get_CurrentName(element, &name)) || !name) return;
    char title[2048];
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name, -1, title, sizeof(title), NULL, NULL);
    SysFreeString(name);
    if (n < 2) return;
    for (int i = 0; i < n-1; i++) if ((unsigned char)title[i] < ' ') title[i] = ' ';
    if (FAILED(IUIAutomationElement_GetCurrentPatternAs(element, UIA_SelectionItemPatternId,
        &IID_IUIAutomationSelectionItemPattern, (void **)&tab.item)) || !tab.item) return;
    IUIAutomationSelectionItemPattern_get_CurrentIsSelected(tab.item, &tab.active);
    tab.token = ++tab_serial;
    tab.close = tab_close_button(list->walker, element);
    tab.title = _strdup(title);
    if (!tab.title) { tab_drop(&tab); return; }
    list->tabs[list->count++] = tab;
}

static bool tab_more(TabList *list) {
    return !(list->page_only && list->url[0]) && list->budget && list->count < 256 && GetTickCount64() < list->deadline;
}

static void tab_walk(TabList *list, Tab tab, IUIAutomationElement *parent, unsigned depth) {
    if (!tab_more(list) || depth >= 16) return;
    IUIAutomationElement *child = NULL;
    IUIAutomationTreeWalker_GetFirstChildElement(list->walker, parent, &child);
    while (child && tab_more(list)) {
        list->budget--;
        CONTROLTYPEID type = 0;
        if (SUCCEEDED(IUIAutomationElement_get_CurrentControlType(child, &type))) {
            if (type == UIA_TabItemControlTypeId) {
                if (!list->page_only) tab_append(list, tab, child);
            } else if (type == UIA_DocumentControlTypeId && !list->url[0]) {
                tab_document_url(child, list->url, sizeof(list->url));
            }
            else if (type != UIA_DocumentControlTypeId && type != UIA_EditControlTypeId &&
                     type != UIA_ButtonControlTypeId && type != UIA_TextControlTypeId)
                tab_walk(list, tab, child, depth + 1);
        }
        IUIAutomationElement *next = NULL;
        if (tab_more(list)) IUIAutomationTreeWalker_GetNextSiblingElement(list->walker, child, &next);
        IUIAutomationElement_Release(child);
        child = next;
    }
    if (child) IUIAutomationElement_Release(child);
}

static BOOL CALLBACK tab_enum(HWND window, LPARAM arg) {
    TabList *list = (TabList *)arg;
    if (!tab_more(list)) return FALSE;
    wchar_t cls[64];
    if (!IsWindowVisible(window) || !GetClassNameW(window, cls, 64) ||
        (wcscmp(cls, L"Chrome_WidgetWin_1") && wcscmp(cls, L"MozillaWindowClass"))) return TRUE;
    Tab tab = { .window = window };
    if (!switchblade_win_source(window, tab.exe, sizeof(tab.exe), &tab.pid) || !browser_name(tab.exe)) return TRUE;
    IUIAutomationElement *root = NULL;
    if (SUCCEEDED(IUIAutomation_ElementFromHandle(list->client, window, &root)) && root) {
        list->url[0] = 0;
        list->browser = browser_name(tab.exe);
        unsigned first = list->count;
        tab_walk(list, tab, root, 0);
        IUIAutomationElement_Release(root);
        for (unsigned i = first; i < list->count; i++) {
            Tab *t = &list->tabs[i];
            size_t left = sizeof(list->wire) - list->bytes;
            int n = snprintf(list->wire + list->bytes, left, "TAB\t%s\t%s\t%llu\t%llu\t%d\t%s\t%s\t%s\n",
                t->exe, list->browser, (uint64_t)(uintptr_t)window, t->token, !!t->active, t->title,
                t->active ? list->url : "", t->close ? "close" : "focus");
            free(t->title);
            t->title = NULL;
            if (n > 0 && (size_t)n < left) list->bytes += n;
        }
    }
    return TRUE;
}

// One persistent MTA owns all UIA references. Refresh atomically publishes a new generation;
// an action from an old row can never select a different tab after a reorder or refresh.
static SRWLOCK tab_lock = SRWLOCK_INIT;
static HANDLE tab_event;
static uint64_t tab_refresh_host, tab_select;
static bool tab_closing;
static TabList tab_snapshot;

static DWORD WINAPI tab_worker(void *arg) {
    (void)arg;
    IUIAutomation *client = NULL;
    IUIAutomationTreeWalker *walker = NULL;
    if (SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED)) &&
        SUCCEEDED(CoCreateInstance(&CLSID_CUIAutomation8, NULL, CLSCTX_INPROC_SERVER,
            &IID_IUIAutomation, (void **)&client)))
        IUIAutomation_get_ControlViewWalker(client, &walker);
    for (;;) {
        WaitForSingleObject(tab_event, INFINITE);
        AcquireSRWLockExclusive(&tab_lock);
        uint64_t host = tab_refresh_host, token = tab_select;
        bool closing = tab_closing;
        tab_refresh_host = tab_select = 0;
        ReleaseSRWLockExclusive(&tab_lock);
        if (token) {
            for (unsigned i = 0; i < tab_snapshot.count; i++) {
                Tab *t = &tab_snapshot.tabs[i];
                DWORD pid = 0;
                if (token != t->token || !GetWindowThreadProcessId(t->window, &pid) || pid != t->pid) continue;
                if (closing) {
                    if (t->close) IUIAutomationInvokePattern_Invoke(t->close);
                } else if (SUCCEEDED(IUIAutomationSelectionItemPattern_Select(t->item))) {
                    if (!IsHungAppWindow(t->window)) {
                        (void)AllowSetForegroundWindow(t->pid);
                        if (IsIconic(t->window)) ShowWindowAsync(t->window, SW_RESTORE);
                        SetForegroundWindow(t->window);
                    }
                }
                break;
            }
        }
        if (!host) continue;
        TabList *fresh = calloc(1, sizeof(*fresh));
        Tab *old = calloc(256, sizeof(*old));
        if (!fresh || !old) {
            free(fresh);
            free(old);
            continue;
        }
        memcpy(fresh->wire, "TABS_V1\n", 8);
        fresh->bytes = 8;
        fresh->budget = 2500;
        fresh->deadline = GetTickCount64() + 5000;
        fresh->client = client;
        fresh->walker = walker;
        if (walker) EnumWindows(tab_enum, (LPARAM)fresh);
        AcquireSRWLockExclusive(&tab_lock);
        unsigned count = tab_snapshot.count;
        if (count > 0) memcpy(old, tab_snapshot.tabs, count * sizeof(*old));
        tab_snapshot = *fresh;
        ReleaseSRWLockExclusive(&tab_lock);
        free(fresh);
        for (unsigned i = 0; i < count; i++) tab_drop(&old[i]);
        free(old);
        blood_ui_post_event(host, SWITCHBLADE_EV_MENU, 0, SWITCHBLADE_MENU_TABS_READY, 0);
    }
}

uint64_t switchblade_mac_tabs_request(uint64_t host) {
    if (!host) return 0;
    AcquireSRWLockExclusive(&tab_lock);
    if (!tab_event) {
        tab_event = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (tab_event) {
            HANDLE thread = CreateThread(NULL, 0, tab_worker, NULL, 0, NULL);
            if (thread) CloseHandle(thread);
            else { CloseHandle(tab_event); tab_event = NULL; }
        }
    }
    bool ok = tab_event != NULL;
    if (ok) { tab_refresh_host = host; SetEvent(tab_event); }
    ReleaseSRWLockExclusive(&tab_lock);
    return ok;
}

uint64_t switchblade_mac_tabs_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (!host || !buf) return 0;
    AcquireSRWLockShared(&tab_lock);
    size_t n = tab_snapshot.bytes;
    if (n <= cap) memcpy(buf, tab_snapshot.wire, n);
    else n = 0;
    ReleaseSRWLockShared(&tab_lock);
    return n;
}

static uint64_t tab_action(uint64_t host, const uint8_t *bundle, uint64_t len, uint64_t win, uint64_t token, bool close) {
    if (!host || !bundle || !len || len >= 128 || !win || !token) return 0;
    AcquireSRWLockExclusive(&tab_lock);
    bool ok = false;
    HWND target_win = NULL;
    DWORD target_pid = 0;
    for (unsigned i = 0; i < tab_snapshot.count; i++) {
        const Tab *t = &tab_snapshot.tabs[i];
        if (token == t->token && win == (uintptr_t)t->window && len == strlen(t->exe) && !memcmp(bundle, t->exe, len)) {
            if (tab_select || (close && !t->close)) break;
            if (close) tab_refresh_host = host;
            tab_closing = close;
            tab_select = token;
            target_win = t->window;
            target_pid = t->pid;
            ok = SetEvent(tab_event) != FALSE;
            break;
        }
    }
    ReleaseSRWLockExclusive(&tab_lock);
    if (ok && !close) {
        // Suppress panel focus restore and hand foreground to the browser while Switchblade still
        // owns it, before app_hide runs on_set_visible(0).
        switchblade_win_suppress_focus_restore();
        if (target_pid) (void)AllowSetForegroundWindow(target_pid);
        if (target_win && IsWindow(target_win) && !IsHungAppWindow(target_win)) {
            if (IsIconic(target_win)) ShowWindowAsync(target_win, SW_RESTORE);
            (void)SetForegroundWindow(target_win);
        }
    }
    return ok;
}

// Read only the selected range from the control Switchblade was invoked over. UIA
// providers can take time, so COM stays on worker threads, never the panel thread.
uint64_t switchblade_mac_tab_focus(uint64_t host, const uint8_t *bundle, uint64_t len, uint64_t win, uint64_t token) {
    return tab_action(host, bundle, len, win, token, false);
}

uint64_t switchblade_mac_tab_close(uint64_t host, const uint8_t *bundle, uint64_t len, uint64_t win, uint64_t token) {
    return tab_action(host, bundle, len, win, token, true);
}

// The explicit Save Current Page command uses the browser Switchblade was summoned
// over. Run the walk in an MTA with a deadline; an unresponsive provider can't hang
// the launcher. No background browser profile or history files are opened.
extern HWND switchblade_win_previous_window(void);

typedef struct {
    HWND window;
    LONG refs;
    char wire[8192];
} ActivePage;

static void page_release(ActivePage *page) {
    if (InterlockedDecrement(&page->refs) == 0) free(page);
}

static DWORD WINAPI page_worker(void *arg) {
    ActivePage *page = arg;
    TabList *list = calloc(1, sizeof(*list));
    if (list && SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED))) {
        list->budget = 400;
        list->deadline = GetTickCount64() + 420;
        list->page_only = true;
        if (SUCCEEDED(CoCreateInstance(&CLSID_CUIAutomation8, NULL, CLSCTX_INPROC_SERVER,
            &IID_IUIAutomation, (void **)&list->client))) {
            IUIAutomation_get_ControlViewWalker(list->client, &list->walker);
            if (list->walker) {
                tab_enum(page->window, (LPARAM)list);
                IUIAutomationTreeWalker_Release(list->walker);
            }
            IUIAutomation_Release(list->client);
        }
        CoUninitialize();
        if (list->url[0] && list->browser) {
            char title[2048] = {0};
            wchar_t label[512];
            if (GetWindowTextW(page->window, label, ARRAYSIZE(label)) > 0) {
                WideCharToMultiByte(CP_UTF8, 0, label, -1, title, sizeof(title), NULL, NULL);
                for (char *p = title; *p; p++) if ((unsigned char)*p < 32) *p = ' ';
            }
            snprintf(page->wire, sizeof(page->wire), "%s\t%s\t%s", list->url, title, list->browser);
        }
    }
    free(list);
    page_release(page);
    return 0;
}

uint64_t switchblade_mac_read_active_browser_tab(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (!host || !buf || !cap) return 0;
    HWND window = switchblade_win_previous_window();
    if (!window) return 0;
    ActivePage *page = calloc(1, sizeof(*page));
    if (!page) return 0;
    page->window = window;
    page->refs = 2;
    HANDLE th = CreateThread(NULL, 0, page_worker, page, 0, NULL);
    if (!th) { free(page); return 0; }
    size_t n = 0;
    if (WaitForSingleObject(th, 480) == WAIT_OBJECT_0) {
        n = strlen(page->wire);
        if (n <= cap) memcpy(buf, page->wire, n);
        else n = 0;
    }
    CloseHandle(th);
    page_release(page);
    return n;
}

extern bool switchblade_win_app_identity(HWND, DWORD, char *, size_t, char *, size_t);
extern bool switchblade_win_paste_current(HWND window, HWND focus, DWORD pid, DWORD sequence);

typedef struct {
    uint64_t host, generation;
    HWND window, focus;
    DWORD pid;
    char exe[260], name[512], bundle[2048];
    int status;
    int identity[64];
    unsigned id_count;
    char selected[16385];
} Selection;

static SRWLOCK sel_lock = SRWLOCK_INIT;
static Selection latest;
static uint64_t pinned;

static HWND focused_control(HWND window) {
    GUITHREADINFO info = { .cbSize = sizeof(info) };
    DWORD thread = GetWindowThreadProcessId(window, NULL);
    if (!thread || !GetGUIThreadInfo(thread, &info) || !info.hwndFocus ||
        GetAncestor(info.hwndFocus, GA_ROOT) != window) return NULL;
    return info.hwndFocus;
}

static void selection_identity(Selection *s, IUIAutomationElement *element) {
    SAFEARRAY *id = NULL;
    if (FAILED(IUIAutomationElement_GetRuntimeId(element, &id)) || !id) return;
    if (SafeArrayGetDim(id) == 1 && SafeArrayGetElemsize(id) == sizeof(int) &&
        id->rgsabound[0].cElements <= ARRAYSIZE(s->identity)) {
        void *values = NULL;
        if (SUCCEEDED(SafeArrayAccessData(id, &values))) {
            s->id_count = id->rgsabound[0].cElements;
            memcpy(s->identity, values, s->id_count * sizeof(int));
            SafeArrayUnaccessData(id);
        }
    }
    SafeArrayDestroy(id);
}

static void selection_read(Selection *s) {
    s->status = 6;
    s->selected[0] = 0;
    s->id_count = 0;
    if (!s->focus || FAILED(CoInitializeEx(NULL, COINIT_MULTITHREADED))) return;
    IUIAutomation2 *client = NULL;
    IUIAutomationElement *element = NULL;
    IUIAutomationTextPattern *pattern = NULL;
    IUIAutomationTextRangeArray *ranges = NULL;
    IUIAutomationTextRange *range = NULL;
    BSTR text = NULL;
    int pid = 0, count = 0;
    BOOL secure = TRUE;
    if (FAILED(CoCreateInstance(&CLSID_CUIAutomation8, NULL, CLSCTX_INPROC_SERVER,
        &IID_IUIAutomation2, (void **)&client))) goto done;
    IUIAutomation2_put_ConnectionTimeout(client, 400);
    IUIAutomation2_put_TransactionTimeout(client, 500);
    if (GetForegroundWindow() == s->window) IUIAutomation2_GetFocusedElement(client, &element);
    if (!element) IUIAutomation2_ElementFromHandle(client, s->focus, &element);
    if (!element || FAILED(IUIAutomationElement_get_CurrentProcessId(element, &pid)) ||
        (DWORD)pid != s->pid) goto done;
    if (FAILED(IUIAutomationElement_get_CurrentIsPassword(element, &secure)) || secure) {
        s->status = 4;
        goto done;
    }
    if (FAILED(IUIAutomationElement_GetCurrentPatternAs(element, UIA_TextPatternId,
        &IID_IUIAutomationTextPattern, (void **)&pattern)) || !pattern) goto done;
    if (FAILED(IUIAutomationTextPattern_GetSelection(pattern, &ranges)) || !ranges ||
        FAILED(IUIAutomationTextRangeArray_get_Length(ranges, &count)) || count != 1 ||
        FAILED(IUIAutomationTextRangeArray_GetElement(ranges, 0, &range)) || !range ||
        FAILED(IUIAutomationTextRange_GetText(range, 16385, &text))) goto done;
    selection_identity(s, element);
    UINT len = SysStringLen(text);
    if (!len) { s->status = 3; goto done; }
    if (len > 16384 || wmemchr(text, 0, len)) goto done;
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, (int)len, s->selected,
                                sizeof(s->selected)-1, NULL, NULL);
    if (n > 0) { s->selected[n] = 0; s->status = 2; }
done:
    SysFreeString(text);
    if (range) IUIAutomationTextRange_Release(range);
    if (ranges) IUIAutomationTextRangeArray_Release(ranges);
    if (pattern) IUIAutomationTextPattern_Release(pattern);
    if (element) IUIAutomationElement_Release(element);
    if (client) IUIAutomation2_Release(client);
    CoUninitialize();
}

static DWORD WINAPI selection_worker(void *arg) {
    Selection *s = arg;
    if (s->status != 4) {
        selection_read(s);
        if (s->status != 4 && !switchblade_win_app_identity(s->window, s->pid, s->name, sizeof(s->name),
                                                            s->bundle, sizeof(s->bundle))) {
            s->name[0] = s->bundle[0] = 0;
        }
    }
    AcquireSRWLockExclusive(&sel_lock);
    bool current = latest.generation == s->generation;
    if (current) latest = *s;
    ReleaseSRWLockExclusive(&sel_lock);
    if (current) blood_ui_post_event(s->host, SWITCHBLADE_EV_MENU, 0, SWITCHBLADE_MENU_CONTEXT_READY, 0);
    SecureZeroMemory(s, sizeof(*s));
    free(s);
    return 0;
}

uint64_t switchblade_mac_ai_capture_selection(uint64_t host) {
    if (!host) return 0;
    Selection *s = calloc(1, sizeof(*s));
    AcquireSRWLockExclusive(&sel_lock);
    uint64_t gen = latest.generation + 1;
    SecureZeroMemory(&latest, sizeof(latest));
    latest.generation = gen;
    pinned = 0;
    ReleaseSRWLockExclusive(&sel_lock);
    if (!s) return 0;
    s->host = host;
    s->generation = gen;
    s->window = GetForegroundWindow();
    if (!s->window || !switchblade_win_source(s->window, s->exe, sizeof(s->exe), &s->pid)) {
        s->status = 4;
        s->exe[0] = 0;
    } else {
        s->focus = focused_control(s->window);
    }
    HANDLE thread = CreateThread(NULL, 0, selection_worker, s, 0, NULL);
    if (!thread) { free(s); return 0; }
    CloseHandle(thread);
    return 1;
}

uint64_t switchblade_mac_ax_read_context(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (!host || !buf || !cap) return 0;
    HWND panel = (HWND)ui_win_hwnd_for_host(host);
    bool has_panel = panel != NULL && IsWindow(panel) != FALSE;
    bool visible = has_panel && IsWindowVisible(panel) != FALSE;
    HWND fg = (!has_panel || visible) ? NULL : GetForegroundWindow();
    DWORD fg_pid = 0;
    if (fg && !GetWindowThreadProcessId(fg, &fg_pid)) fg_pid = 0;
    DWORD self_pid = fg ? GetCurrentProcessId() : 0;
    AcquireSRWLockShared(&sel_lock);
    SbAxReadMode mode = sb_ax_read_mode((SbAxReadState){
        .has_panel = has_panel,
        .panel_visible = visible,
        .has_cached = host == latest.host && latest.status != 0,
        .panel_hwnd = (uintptr_t)panel,
        .fg_hwnd = (uintptr_t)fg,
        .fg_pid = (uint32_t)fg_pid,
        .self_pid = (uint32_t)self_pid,
        .cached_hwnd = (uintptr_t)latest.window,
        .cached_pid = (uint32_t)latest.pid,
    });
    int n = 0;
    if (mode == SB_AX_READ_CACHED) {
        const char *text = latest.status == 2 ? latest.selected : "";
        n = snprintf((char *)buf, cap, "%d\t%lu\t%s\t%s\t\t\t%zu\n%s", latest.status,
                     latest.pid, latest.name, latest.bundle, strlen(text), text);
    }
    ReleaseSRWLockShared(&sel_lock);
    if (mode == SB_AX_READ_LIVE) {
        // A hidden system command needs live foreground app metadata without
        // starting a UIA capture or overwriting a cached selection.
        char name[512] = {0};
        char app_id[2048] = {0};
        if (!switchblade_win_app_identity(fg, fg_pid, name, sizeof(name), app_id, sizeof(app_id))) {
            return 0;
        }
        n = snprintf((char *)buf, (size_t)cap, "9\t%lu\t%s\t%s\t\t\t0\n",
                     (unsigned long)fg_pid, name, app_id);
    }
    return n > 0 && (uint64_t)n < cap ? (uint64_t)n : 0;
}

uint64_t switchblade_mac_ai_pin_target(uint64_t host) {
    AcquireSRWLockExclusive(&sel_lock);
    bool valid = host && host == latest.host && latest.id_count && (latest.status == 2 || latest.status == 3);
    pinned = valid ? latest.generation : 0;
    ReleaseSRWLockExclusive(&sel_lock);
    return valid;
}

typedef struct {
    Selection before;
    DWORD sequence;
} Paste;

static bool same_field(const Selection *a, const Selection *b) {
    return a->generation == b->generation && a->window == b->window && a->focus == b->focus &&
           a->pid == b->pid && a->status == b->status && (a->status == 2 || a->status == 3) &&
           a->id_count && a->id_count == b->id_count &&
           !memcmp(a->identity, b->identity, a->id_count * sizeof(int)) && !strcmp(a->selected, b->selected);
}

static DWORD WINAPI paste_worker(void *arg) {
    Paste *job = arg;
    Selection now = job->before;
    bool sent = false;
    if (GetForegroundWindow() == now.window && focused_control(now.window) == now.focus) {
        selection_read(&now);
        AcquireSRWLockShared(&sel_lock);
        bool current = latest.generation == now.generation;
        ReleaseSRWLockShared(&sel_lock);
        if (current && same_field(&job->before, &now))
            sent = switchblade_win_paste_current(now.window, now.focus, now.pid, job->sequence);
    }
    if (!sent) {
        const uint8_t msg[] = "Paste target changed. Answer copied instead.";
        switchblade_mac_ai_toast(now.host, msg, sizeof(msg)-1, 3500);
    }
    SecureZeroMemory(job, sizeof(*job));
    free(job);
    return 0;
}

uint64_t switchblade_mac_ai_paste_back(uint64_t host, const uint8_t *text, uint64_t len) {
    if (!host || !text || !len) return 0;
    Paste *job = calloc(1, sizeof(*job));
    if (!job) return 0;
    AcquireSRWLockExclusive(&sel_lock);
    if (pinned && pinned == latest.generation && host == latest.host) job->before = latest;
    pinned = 0;
    ReleaseSRWLockExclusive(&sel_lock);
    if (!job->before.window || GetForegroundWindow() != job->before.window ||
        !switchblade_mac_write_clipboard(host, text, len)) { free(job); return 0; }
    job->sequence = GetClipboardSequenceNumber();
    HANDLE th = CreateThread(NULL, 0, paste_worker, job, 0, NULL);
    if (!th) { free(job); return 0; }
    CloseHandle(th);
    return 1;
}
