// Windows global snippet auto-expansion over UI Automation (libs/switchblade_host/win/snippets_win.c).
// - Opt-in through Settings > General > Auto-Expand Snippets; an empty TSV tears every listener down.
// - Runs UIA (CUIAutomation8 / IUIAutomation2 with bounded timeouts, falling back to CUIAutomation)
//   on a dedicated MTA worker thread so the UI thread never blocks on UIA calls or sleeps.
// - Tracks focus with AddFocusChangedEventHandler and attaches text/value listeners with
//   TreeScope_Element only to the currently focused editor (never desktop-root TreeScope_Subtree).
// - Reads only a bounded caret-local tail (<= 96 UTF-16 units) and never installs a keyboard hook
//   or keeps general typed text.
// - Skips Switchblade itself, password managers, password/read-only/unknown fields, non-editors and
//   headless runs; re-checks foreground focus and the caret selection immediately before replacing.
// - Hands the matched template to Blood (snippets_take -> snippet_pending_expand -> snippets_apply),
//   so placeholder, date/time and {cursor} formatting stay in src/snippet_format.blood.
// - Types the expansion with SendInput Unicode, so the real clipboard is never written or snapped.
#ifndef WINVER
#define WINVER 0x0A00
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef CINTERFACE
#define CINTERFACE
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif

#include <windows.h>
#include <basetyps.h>
// UIAutomationClient.h declares its ID tables as file-scope `const long` objects. In C those have
// external linkage, so a second translation unit including the SDK header would duplicate them.
// Skip every SDK ID module and keep a private copy of the handful this file uses.
#define __UIA_OtherConstants_MODULE_DEFINED__
#define __UIA_PatternIds_MODULE_DEFINED__
#define __UIA_EventIds_MODULE_DEFINED__
#define __UIA_PropertyIds_MODULE_DEFINED__
#define __UIA_TextAttributeIds_MODULE_DEFINED__
#define __UIA_ControlTypeIds_MODULE_DEFINED__
#define __UIA_AnnotationTypes_MODULE_DEFINED__
#define __UIA_StyleIds_MODULE_DEFINED__
#define __UIA_LandmarkTypeIds_MODULE_DEFINED__
#define __UIA_HeadingLevelIds_MODULE_DEFINED__
#define __UIA_ChangeIds_MODULE_DEFINED__
#define __UIA_MetadataIds_MODULE_DEFINED__
#include <UIAutomationCore.h>
#include <UIAutomationClient.h>
#include <oleauto.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "snippets_win_core.h"

// Private copies of the UIA IDs this file needs (see the module guard above).
enum {
    SNIP_UIA_TEXTPATTERN_ID = 10014,
    SNIP_UIA_TEXT_CHANGED_EVENT_ID = 20015,
    SNIP_UIA_VALUE_PROPERTY_ID = 30045,
    SNIP_UIA_VALUE_IS_READONLY_PROPERTY_ID = 30046,
    SNIP_UIA_EDIT_CONTROL_TYPE_ID = 50004,
    SNIP_UIA_DOCUMENT_CONTROL_TYPE_ID = 50030,
};

#define SNIP_AUTOEXPAND_MAX 16384u
#define SNIP_CURSOR_MAX 512u
#define SNIP_SUPPRESS_MS 800u
#define SNIP_PENDING_MS 2000u
#define SNIP_INPUT_CAP 128u
#define SNIP_UIA_TIMEOUT_MS 250u
#define SNIP_PRE_GETTEXT_MAX 1024

typedef struct {
    wchar_t *kw;
    uint32_t kw_len;
    char *tpl;
    uint32_t tpl_len;
} SnipRule;

typedef struct {
    SnipRule *items;
    uint32_t count;
} SnipRuleSet;

typedef struct {
    IUIAutomationFocusChangedEventHandlerVtbl *lpVtbl;
    LONG refs;
} SnipFocusHandler;

typedef struct {
    IUIAutomationEventHandlerVtbl *lpVtbl;
    LONG refs;
} SnipTextHandler;

typedef struct {
    IUIAutomationPropertyChangedEventHandlerVtbl *lpVtbl;
    LONG refs;
} SnipPropHandler;

// UI-visible snapshot of a matched candidate (no COM pointers; guarded by g_lock).
typedef struct {
    bool active;
    bool taken;
    uint64_t seq;
    uint64_t at_ms;
    DWORD pid;
    HWND target;
    bool multiline;
    uint32_t kw_len;
    char *tpl;
    uint32_t tpl_len;
} SnipPendingUi;

// Apply request handed from the UI thread to the MTA worker (guarded by g_lock).
typedef struct {
    bool active;
    uint64_t seq;
    uint8_t *text;
    uint64_t text_len;
    uint64_t cursor_back;
} SnipApplyReq;

// Worker-owned COM side of the matched candidate (touched only on the MTA worker).
typedef struct {
    bool active;
    uint64_t seq;
    uint64_t at_ms;
    DWORD pid;
    HWND target;
    bool multiline;
    uint32_t kw_len;
    wchar_t kw[SNIP_MAX_KEYWORD_UTF16 + 1u];
    IUIAutomationElement *focus;
    IUIAutomationTextPattern *tp;
} SnipPendingCom;

// A bounded tail hash of the text we just typed. UIA may deliver our own SendInput events after the
// short time-based suppression; while the tail is still exactly this, ignore them so an expansion
// that ends in a keyword cannot expand again.
typedef struct {
    bool active;
    DWORD pid;
    uint64_t at_ms;
    uint64_t hash;
    uint32_t len;
    IUIAutomationElement *focus;
} SnipSelf;

typedef struct {
    IUIAutomation *uia;
    SnipRuleSet *rules;
    IUIAutomationElement *watched;
    bool watched_text;
    bool watched_prop;
    SnipPendingCom pending;
    SnipSelf self;
    uint64_t suppress_until_ms;
} SnipWorker;

typedef struct {
    DWORD frame_pid;
    DWORD app_pid;
} SnipHostedPid;

// g_lock is strictly a leaf lock: never hold it across UIA calls, COM init/teardown,
// SendInput, blood_ui_post_event, or WaitForSingleObject.
static INIT_ONCE g_init_once = INIT_ONCE_STATIC_INIT;
static SRWLOCK g_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_cv = CONDITION_VARIABLE_INIT;
static HANDLE g_worker = NULL;
static uint64_t g_host = 0u;
static bool g_stopping = false;
static bool g_worker_exited = false;
static SnipRuleSet *g_rules_next = NULL;
static bool g_rules_dirty = false;
static IUIAutomationElement *g_focus_next = NULL;
static bool g_focus_dirty = false;
static bool g_change_dirty = false;
static uint64_t g_next_seq = 0u;
static SnipPendingUi g_pending;
static SnipApplyReq g_apply;
static DWORD g_owner_thread = 0u;

static SnipFocusHandler g_focus_handler;
static SnipTextHandler g_text_handler;
static SnipPropHandler g_prop_handler;

extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
extern uint64_t switchblade_mac_ax_is_trusted(void);

static void snip_stop(void);

static bool snip_headless(void) {
    wchar_t v[16];
    DWORD n = GetEnvironmentVariableW(L"SWITCHBLADE_HEADLESS", v, (DWORD)(sizeof(v) / sizeof(v[0])));
    if (n == 0u || n >= (DWORD)(sizeof(v) / sizeof(v[0]))) return false;
    return v[0] != L'\0' && wcscmp(v, L"0") != 0;
}

static bool snip_owner_thread(void) {
    DWORD tid = GetCurrentThreadId();
    if (g_owner_thread == 0u) {
        g_owner_thread = tid;
        return true;
    }
    return g_owner_thread == tid;
}

static BOOL CALLBACK snip_core_window_cb(HWND hwnd, LPARAM lp) {
    SnipHostedPid *s = (SnipHostedPid *)lp;
    wchar_t cls[64];
    if (GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0]))) == 0) return TRUE;
    if (_wcsicmp(cls, L"Windows.UI.Core.CoreWindow") != 0) return TRUE;
    DWORD pid = 0u;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != 0u && pid != s->frame_pid) {
        s->app_pid = pid;
        return FALSE;
    }
    return TRUE;
}

// A UWP app's top-level window belongs to ApplicationFrameHost.exe; its CoreWindow child is the app.
static DWORD snip_window_app_pid(HWND hwnd) {
    if (!hwnd) return 0u;
    DWORD owner_pid = 0u;
    GetWindowThreadProcessId(hwnd, &owner_pid);
    if (owner_pid == 0u) return 0u;
    wchar_t cls[64];
    if (GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0]))) == 0) return owner_pid;
    if (_wcsicmp(cls, L"ApplicationFrameWindow") != 0) return owner_pid;
    SnipHostedPid s = { owner_pid, 0u };
    EnumChildWindows(hwnd, snip_core_window_cb, (LPARAM)&s);
    return s.app_pid != 0u ? s.app_pid : owner_pid;
}

static bool snip_still_target(DWORD pid, HWND target) {
    if (!target || !IsWindow(target)) return false;
    if (GetForegroundWindow() != target) return false;
    return snip_window_app_pid(target) == pid;
}

static bool snip_candidate_stale(uint64_t at_ms, DWORD pid, HWND target) {
    if (GetTickCount64() - at_ms > SNIP_PENDING_MS) return true;
    if (!switchblade_mac_ax_is_trusted()) return true;
    return !snip_still_target(pid, target);
}

static bool snip_exe_for_pid(DWORD pid, char *out, size_t cap) {
    if (!out || cap < 2u) return false;
    out[0] = '\0';
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t path[1024];
    DWORD n = (DWORD)(sizeof(path) / sizeof(path[0]));
    BOOL ok = QueryFullProcessImageNameW(h, 0u, path, &n);
    CloseHandle(h);
    if (!ok) return false;
    return WideCharToMultiByte(CP_UTF8, 0, path, -1, out, (int)cap, NULL, NULL) > 1;
}

static void snip_free_rules(SnipRuleSet *set) {
    if (!set) return;
    for (uint32_t i = 0u; i < set->count; i++) {
        free(set->items[i].kw);
        free(set->items[i].tpl);
    }
    free(set->items);
    free(set);
}

static int snip_rule_cmp(const void *a, const void *b) {
    const SnipRule *ra = (const SnipRule *)a;
    const SnipRule *rb = (const SnipRule *)b;
    if (ra->kw_len < rb->kw_len) return 1;
    if (ra->kw_len > rb->kw_len) return -1;
    return 0;
}

static SnipRuleSet *snip_parse_rules(const uint8_t *tsv, uint64_t tsv_len) {
    if (!tsv || tsv_len == 0u || tsv_len > (4u * 1024u * 1024u)) return NULL;
    char *raw = (char *)malloc((size_t)tsv_len + 1u);
    if (!raw) return NULL;
    memcpy(raw, tsv, (size_t)tsv_len);
    raw[tsv_len] = '\0';

    SnipRuleSet *set = (SnipRuleSet *)calloc(1u, sizeof(*set));
    if (!set) {
        free(raw);
        return NULL;
    }
    set->items = (SnipRule *)calloc(SNIP_MAX_RULES, sizeof(SnipRule));
    if (!set->items) {
        free(raw);
        free(set);
        return NULL;
    }

    char *line = raw;
    while (line && set->count < SNIP_MAX_RULES) {
        char *next = strchr(line, '\n');
        if (next) *next++ = '\0';
        size_t len = strlen(line);
        if (len > 0u && line[len - 1u] == '\r') line[--len] = '\0';
        char *trim = line;
        while (*trim == ' ' || *trim == '\t') trim++;
        if (*trim == '\0' || *trim == '#' ||
            strcmp(trim, "SWITCHBLADE_SNIPPETS_V1") == 0 ||
            strcmp(trim, "KNIFE_SNIPPETS_V1") == 0) {
            line = next;
            continue;
        }
        char *tab = strchr(line, '\t');
        if (!tab) {
            line = next;
            continue;
        }
        *tab = '\0';
        const char *kw_raw = line;
        size_t kw_raw_len = strlen(kw_raw);
        const char *tpl_raw = tab + 1;
        size_t tpl_raw_len = strlen(tpl_raw);

        char kwbuf[512];
        size_t kw_len8 = 0u;
        if (!snip_unescape(kw_raw, kw_raw_len, kwbuf, sizeof(kwbuf) - 1u, &kw_len8)) {
            line = next;
            continue;
        }
        kwbuf[kw_len8] = '\0';
        char *kw_trim = kwbuf;
        while (*kw_trim == ' ' || *kw_trim == '\t') kw_trim++;
        size_t kw_trim_len = strlen(kw_trim);
        while (kw_trim_len > 0u && (kw_trim[kw_trim_len - 1u] == ' ' || kw_trim[kw_trim_len - 1u] == '\t')) {
            kw_trim[--kw_trim_len] = '\0';
        }
        if (kw_trim_len < 2u || kw_trim_len > 240u) {
            line = next;
            continue;
        }
        wchar_t wkw[SNIP_MAX_KEYWORD_UTF16 + 1u];
        int wkw_len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, kw_trim, (int)kw_trim_len, wkw, SNIP_MAX_KEYWORD_UTF16);
        if (wkw_len < 2 || !snip_keyword_ascii(wkw, (uint32_t)wkw_len)) {
            line = next;
            continue;
        }

        char *tpl = (char *)malloc(SNIP_MAX_TEMPLATE_UTF8 + 1u);
        if (!tpl) {
            line = next;
            continue;
        }
        size_t tpl_len8 = 0u;
        if (!snip_unescape(tpl_raw, tpl_raw_len, tpl, SNIP_MAX_TEMPLATE_UTF8, &tpl_len8) || tpl_len8 == 0u) {
            free(tpl);
            line = next;
            continue;
        }
        tpl[tpl_len8] = '\0';

        wchar_t *kw = (wchar_t *)malloc(((size_t)wkw_len + 1u) * sizeof(wchar_t));
        if (!kw) {
            free(tpl);
            line = next;
            continue;
        }
        memcpy(kw, wkw, (size_t)wkw_len * sizeof(wchar_t));
        kw[wkw_len] = 0;

        SnipRule *r = &set->items[set->count];
        r->kw = kw;
        r->kw_len = (uint32_t)wkw_len;
        r->tpl = tpl;
        r->tpl_len = (uint32_t)tpl_len8;
        set->count++;
        line = next;
    }
    free(raw);
    if (set->count == 0u) {
        snip_free_rules(set);
        return NULL;
    }
    qsort(set->items, set->count, sizeof(SnipRule), snip_rule_cmp);
    return set;
}

static char *snip_pending_ui_take_clear_locked(void) {
    char *tpl = g_pending.tpl;
    memset(&g_pending, 0, sizeof(g_pending));
    return tpl;
}

static uint8_t *snip_apply_take_clear_locked(void) {
    uint8_t *text = g_apply.text;
    memset(&g_apply, 0, sizeof(g_apply));
    return text;
}

static bool snip_worker_sleep(DWORD ms) {
    uint64_t deadline = GetTickCount64() + (uint64_t)ms;
    AcquireSRWLockExclusive(&g_lock);
    while (!g_stopping) {
        uint64_t now = GetTickCount64();
        if (now >= deadline) {
            ReleaseSRWLockExclusive(&g_lock);
            return true;
        }
        DWORD rem = (DWORD)(deadline - now);
        (void)SleepConditionVariableSRW(&g_cv, &g_lock, rem, 0u);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return false;
}

static IUIAutomationTextPattern *snip_text_pattern(IUIAutomationElement *el) {
    if (!el) return NULL;
    IUIAutomationTextPattern *tp = NULL;
    if (FAILED(IUIAutomationElement_GetCurrentPatternAs(
            el, SNIP_UIA_TEXTPATTERN_ID, &IID_IUIAutomationTextPattern, (void **)&tp))) {
        return NULL;
    }
    return tp;
}

// Read at most SNIP_SCAN_MAX_UTF16 + 1 code units before a collapsed caret. The extra unit is the
// lookbehind for an alphanumeric keyword boundary; a short read means the document start was reached.
static bool snip_selection_tail(IUIAutomationTextPattern *tp, wchar_t *tail, uint32_t cap,
                                uint32_t *tail_len, bool *boundary_known) {
    if (!tp || !tail || cap < 2u || !tail_len || !boundary_known) return false;
    *tail_len = 0u;
    *boundary_known = false;
    IUIAutomationTextRangeArray *sel = NULL;
    if (FAILED(IUIAutomationTextPattern_GetSelection(tp, &sel)) || !sel) return false;
    int count = 0;
    if (FAILED(IUIAutomationTextRangeArray_get_Length(sel, &count)) || count != 1) {
        IUIAutomationTextRangeArray_Release(sel);
        return false;
    }
    IUIAutomationTextRange *range = NULL;
    if (FAILED(IUIAutomationTextRangeArray_GetElement(sel, 0, &range)) || !range) {
        IUIAutomationTextRangeArray_Release(sel);
        return false;
    }
    IUIAutomationTextRangeArray_Release(sel);

    // Check for a collapsed caret without marshaling the selected text.
    int cmp = 0;
    if (FAILED(IUIAutomationTextRange_CompareEndpoints(
            range, TextPatternRangeEndpoint_Start,
            range, TextPatternRangeEndpoint_End, &cmp)) || cmp != 0) {
        IUIAutomationTextRange_Release(range);
        return false;
    }

    IUIAutomationTextRange *pre = NULL;
    if (FAILED(IUIAutomationTextRange_Clone(range, &pre)) || !pre) {
        IUIAutomationTextRange_Release(range);
        return false;
    }
    IUIAutomationTextRange_Release(range);
    int requested = (int)(SNIP_SCAN_MAX_UTF16 + 1u);
    int moved = 0;
    if (FAILED(IUIAutomationTextRange_MoveEndpointByUnit(pre, TextPatternRangeEndpoint_Start, TextUnit_Character, -requested, &moved))) {
        IUIAutomationTextRange_Release(pre);
        return false;
    }
    BSTR text = NULL;
    if (FAILED(IUIAutomationTextRange_GetText(pre, SNIP_PRE_GETTEXT_MAX, &text))) {
        IUIAutomationTextRange_Release(pre);
        return false;
    }
    if (!text) {
        *tail_len = 0u;
        *boundary_known = true;
        IUIAutomationTextRange_Release(pre);
        return true;
    }
    UINT len = SysStringLen(text);
    if (len >= (UINT)SNIP_PRE_GETTEXT_MAX) {
        // Provider hit the read cap; avoid matching against a potentially truncated tail.
        SysFreeString(text);
        IUIAutomationTextRange_Release(pre);
        return false;
    }
    int moved_abs = moved < 0 ? -moved : moved;
    if (len > cap) {
        wmemcpy(tail, text + (len - cap), cap);
        *tail_len = cap;
        *boundary_known = false;
    } else {
        if (len > 0u) wmemcpy(tail, text, len);
        *tail_len = len;
        *boundary_known = moved_abs < requested;
    }
    SysFreeString(text);
    IUIAutomationTextRange_Release(pre);
    return true;
}

static const SnipRule *snip_find_rule(const SnipRuleSet *rules, const wchar_t *tail,
                                     uint32_t tail_len, bool boundary_known) {
    if (!rules) return NULL;
    for (uint32_t i = 0u; i < rules->count; i++) {
        const SnipRule *r = &rules->items[i];
        if (snip_tail_matches(tail, tail_len, r->kw, r->kw_len, boundary_known)) return r;
    }
    return NULL;
}

static uint64_t snip_hash_wchars(const wchar_t *text, uint32_t len) {
    uint64_t h = 1469598103934665603uLL;
    for (uint32_t i = 0u; i < len; i++) {
        h ^= (uint64_t)(uint16_t)text[i];
        h *= 1099511628211uLL;
    }
    return h ? h : 1uLL;
}

static void snip_self_clear(SnipWorker *w) {
    if (w->self.focus) IUIAutomationElement_Release(w->self.focus);
    memset(&w->self, 0, sizeof(w->self));
}

// True only while the focused field still holds exactly the bounded tail we typed. A differing tail
// is a real change (or the user moved on), so the guard clears and lets normal tracking continue.
static bool snip_self_matches(SnipWorker *w, IUIAutomationElement *focus, DWORD pid,
                              const wchar_t *tail, uint32_t len) {
    if (!w->self.active) return false;
    if (GetTickCount64() - w->self.at_ms > 10000uLL) {
        snip_self_clear(w);
        return false;
    }
    if (w->self.pid != pid || w->self.len != len || w->self.hash != snip_hash_wchars(tail, len)) {
        snip_self_clear(w);
        return false;
    }
    BOOL same = FALSE;
    if (FAILED(IUIAutomation_CompareElements(w->uia, w->self.focus, focus, &same)) || !same) {
        snip_self_clear(w);
        return false;
    }
    return true;
}

static void snip_self_arm(SnipWorker *w, IUIAutomationElement *focus, DWORD pid,
                          const wchar_t *tail, uint32_t len) {
    if (!focus || !tail) return;
    snip_self_clear(w);
    IUIAutomationElement_AddRef(focus);
    w->self.focus = focus;
    w->self.pid = pid;
    w->self.at_ms = GetTickCount64();
    w->self.hash = snip_hash_wchars(tail, len);
    w->self.len = len;
    w->self.active = true;
}

// Wait on the worker thread until the target has actually applied our input, then hash two identical
// bounded tails. Arming only after the tail differs from the pre-edit tail keeps queued UIA events
// from our own insertion from ever reaching the matcher, even when the target processes SendInput slowly.
static void snip_self_arm_from_current(SnipWorker *w, DWORD pid, HWND target,
                                       uint64_t pre_hash, uint32_t pre_len) {
    bool have = false;
    uint32_t prev_len = 0u;
    uint64_t prev_hash = 0u;
    for (int attempt = 0; attempt < 5; attempt++) {
        if (!snip_worker_sleep(25u)) return;
        if (!snip_still_target(pid, target)) return;
        IUIAutomationElement *focus = NULL;
        if (FAILED(IUIAutomation_GetFocusedElement(w->uia, &focus)) || !focus) return;
        int fpid = 0;
        if (FAILED(IUIAutomationElement_get_CurrentProcessId(focus, &fpid)) || fpid != (int)pid) {
            IUIAutomationElement_Release(focus);
            return;
        }
        IUIAutomationTextPattern *tp = snip_text_pattern(focus);
        if (tp) {
            wchar_t tail[SNIP_SCAN_MAX_UTF16 + 1u];
            uint32_t tail_len = 0u;
            bool boundary_known = false;
            if (snip_selection_tail(tp, tail, (uint32_t)(sizeof(tail) / sizeof(tail[0])), &tail_len, &boundary_known)) {
                uint64_t hash = snip_hash_wchars(tail, tail_len);
                bool changed = hash != pre_hash || tail_len != pre_len;
                if (changed && have && tail_len == prev_len && hash == prev_hash) {
                    snip_self_arm(w, focus, pid, tail, tail_len);
                    IUIAutomationTextPattern_Release(tp);
                    IUIAutomationElement_Release(focus);
                    return;
                }
                prev_len = tail_len;
                prev_hash = hash;
                have = true;
            }
            IUIAutomationTextPattern_Release(tp);
        }
        IUIAutomationElement_Release(focus);
    }
}

static bool snip_send_input(INPUT *in, UINT count) {
    if (count == 0u) return true;
    return SendInput(count, in, (int)sizeof(INPUT)) == count;
}

static void snip_input_key(INPUT *in, WORD vk, bool up, bool extended) {
    memset(in, 0, sizeof(*in));
    in->type = INPUT_KEYBOARD;
    in->ki.wVk = vk;
    in->ki.dwFlags = (extended ? KEYEVENTF_EXTENDEDKEY : 0u) | (up ? KEYEVENTF_KEYUP : 0u);
}

static void snip_input_unicode(INPUT *in, wchar_t ch, bool up) {
    memset(in, 0, sizeof(*in));
    in->type = INPUT_KEYBOARD;
    in->ki.wScan = ch;
    in->ki.dwFlags = KEYEVENTF_UNICODE | (up ? KEYEVENTF_KEYUP : 0u);
}

// Release any held modifier keys before injecting replacement input so a still-held Shift/Ctrl/Alt/Win
// cannot turn VK_DELETE into Cut, VK_RETURN into a shortcut, or VK_LEFT into a selection.
static bool snip_release_modifiers(DWORD pid, HWND target) {
    static const struct {
        WORD vk;
        bool extended;
    } mods[] = {
        { VK_LSHIFT,   false },
        { VK_RSHIFT,   false },
        { VK_LCONTROL, false },
        { VK_RCONTROL, true  },
        { VK_LMENU,    false },
        { VK_RMENU,    true  },
        { VK_LWIN,     true  },
        { VK_RWIN,     true  },
    };
    INPUT in[8];
    UINT n = 0u;
    for (size_t i = 0u; i < sizeof(mods) / sizeof(mods[0]); i++) {
        if ((GetAsyncKeyState(mods[i].vk) & 0x8000) != 0) {
            snip_input_key(&in[n++], mods[i].vk, true, mods[i].extended);
        }
    }
    if (n == 0u) return true;
    return snip_still_target(pid, target) && snip_send_input(in, n);
}

static bool snip_type_utf16(const wchar_t *text, uint32_t len, DWORD pid, HWND target) {
    if (!text || len == 0u) return true;
    SnipKeyEvent ev[SNIP_INPUT_CAP / 2u];
    INPUT in[SNIP_INPUT_CAP];
    uint32_t pos = 0u;
    while (pos < len) {
        uint32_t ev_count = 0u;
        if (!snip_next_utf16_batch(text, len, &pos, ev, (uint32_t)(sizeof(ev) / sizeof(ev[0])), &ev_count)) {
            return false;
        }
        UINT n = 0u;
        for (uint32_t i = 0u; i < ev_count; i++) {
            if (ev[i].kind == SNIP_KEY_RETURN) {
                snip_input_key(&in[n++], VK_RETURN, false, false);
                snip_input_key(&in[n++], VK_RETURN, true, false);
            } else {
                snip_input_unicode(&in[n++], (wchar_t)ev[i].u16, false);
                snip_input_unicode(&in[n++], (wchar_t)ev[i].u16, true);
            }
        }
        if (n > 0u && (!snip_still_target(pid, target) || !snip_send_input(in, n))) return false;
    }
    return true;
}

static bool snip_type_utf8(const uint8_t *text, uint64_t len, DWORD pid, HWND target) {
    if (!text || len == 0u || len > SNIP_AUTOEXPAND_MAX) return false;
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)text, (int)len, NULL, 0);
    if (wlen <= 0) return false;
    wchar_t *wide = (wchar_t *)malloc(((size_t)wlen + 1u) * sizeof(wchar_t));
    if (!wide) return false;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)text, (int)len, wide, wlen) != wlen) {
        free(wide);
        return false;
    }
    bool ok = snip_type_utf16(wide, (uint32_t)wlen, pid, target);
    free(wide);
    return ok;
}

static bool snip_left_arrows(DWORD pid, HWND target, uint64_t count) {
    if (count == 0u) return true;
    if (count > SNIP_CURSOR_MAX) return false;
    INPUT in[SNIP_INPUT_CAP];
    while (count > 0u) {
        UINT chunk = count > 32u ? 32u : (UINT)count;
        UINT n = 0u;
        for (UINT i = 0u; i < chunk; i++) {
            snip_input_key(&in[n++], VK_LEFT, false, true);
            snip_input_key(&in[n++], VK_LEFT, true, true);
        }
        if (!snip_still_target(pid, target) || !snip_send_input(in, n)) return false;
        count -= chunk;
        if (count > 0u && !snip_worker_sleep(5u)) return false;
    }
    return true;
}

static bool snip_delete_selection(DWORD pid, HWND target) {
    INPUT in[2];
    snip_input_key(&in[0], VK_DELETE, false, true);
    snip_input_key(&in[1], VK_DELETE, true, true);
    return snip_still_target(pid, target) && snip_send_input(in, 2u);
}

static bool snip_select_keyword(IUIAutomationTextPattern *tp, uint32_t kw_len) {
    if (!tp || kw_len == 0u) return false;
    IUIAutomationTextRangeArray *sel = NULL;
    if (FAILED(IUIAutomationTextPattern_GetSelection(tp, &sel)) || !sel) return false;
    int count = 0;
    if (FAILED(IUIAutomationTextRangeArray_get_Length(sel, &count)) || count != 1) {
        IUIAutomationTextRangeArray_Release(sel);
        return false;
    }
    IUIAutomationTextRange *range = NULL;
    if (FAILED(IUIAutomationTextRangeArray_GetElement(sel, 0, &range)) || !range) {
        IUIAutomationTextRangeArray_Release(sel);
        return false;
    }
    IUIAutomationTextRangeArray_Release(sel);
    int moved = 0;
    bool selected = false;
    if (SUCCEEDED(IUIAutomationTextRange_MoveEndpointByUnit(range, TextPatternRangeEndpoint_Start, TextUnit_Character, -(int)kw_len, &moved))) {
        int moved_abs = moved < 0 ? -moved : moved;
        if (moved_abs == (int)kw_len) selected = SUCCEEDED(IUIAutomationTextRange_Select(range));
    }
    IUIAutomationTextRange_Release(range);
    return selected;
}

static void snip_worker_pending_clear(SnipWorker *w) {
    if (w->pending.focus) IUIAutomationElement_Release(w->pending.focus);
    if (w->pending.tp) IUIAutomationTextPattern_Release(w->pending.tp);
    memset(&w->pending, 0, sizeof(w->pending));
}

static void snip_worker_publish_clear(SnipWorker *w) {
    snip_worker_pending_clear(w);
    AcquireSRWLockExclusive(&g_lock);
    char *old_tpl = snip_pending_ui_take_clear_locked();
    ReleaseSRWLockExclusive(&g_lock);
    free(old_tpl);
}

static bool snip_worker_pending_store(SnipWorker *w, const SnipRule *rule,
                                      IUIAutomationElement *focus, IUIAutomationTextPattern *tp,
                                      DWORD pid, HWND target, bool multiline) {
    if (!rule || !focus || !tp || rule->kw_len > SNIP_MAX_KEYWORD_UTF16) return false;
    char *tpl = (char *)malloc((size_t)rule->tpl_len + 1u);
    if (!tpl) return false;
    memcpy(tpl, rule->tpl, rule->tpl_len);
    tpl[rule->tpl_len] = '\0';

    uint64_t now = GetTickCount64();
    uint64_t seq = 0u;
    uint64_t host = 0u;
    char *old_tpl = NULL;
    AcquireSRWLockExclusive(&g_lock);
    if (!g_stopping && g_host != 0u) {
        old_tpl = snip_pending_ui_take_clear_locked();
        seq = ++g_next_seq;
        host = g_host;
        g_pending.active = true;
        g_pending.taken = false;
        g_pending.seq = seq;
        g_pending.at_ms = now;
        g_pending.pid = pid;
        g_pending.target = target;
        g_pending.multiline = multiline;
        g_pending.kw_len = rule->kw_len;
        g_pending.tpl = tpl;
        g_pending.tpl_len = rule->tpl_len;
        tpl = NULL;
    }
    ReleaseSRWLockExclusive(&g_lock);
    free(old_tpl);
    if (seq == 0u) {
        free(tpl);
        return false;
    }

    snip_worker_pending_clear(w);
    w->pending.active = true;
    w->pending.seq = seq;
    w->pending.at_ms = now;
    w->pending.pid = pid;
    w->pending.target = target;
    w->pending.multiline = multiline;
    w->pending.kw_len = rule->kw_len;
    memcpy(w->pending.kw, rule->kw, (size_t)rule->kw_len * sizeof(wchar_t));
    w->pending.kw[rule->kw_len] = 0;
    w->pending.focus = focus;
    w->pending.tp = tp;

    (void)blood_ui_post_event(host, 9u, 0u, 0, 0);
    return true;
}

static void snip_worker_unwatch(SnipWorker *w) {
    if (!w->watched) return;
    if (w->uia) {
        if (w->watched_text) {
            (void)IUIAutomation_RemoveAutomationEventHandler(
                w->uia, SNIP_UIA_TEXT_CHANGED_EVENT_ID, w->watched,
                (IUIAutomationEventHandler *)&g_text_handler);
        }
        if (w->watched_prop) {
            (void)IUIAutomation_RemovePropertyChangedEventHandler(
                w->uia, w->watched,
                (IUIAutomationPropertyChangedEventHandler *)&g_prop_handler);
        }
    }
    IUIAutomationElement_Release(w->watched);
    w->watched = NULL;
    w->watched_text = false;
    w->watched_prop = false;
}

static void snip_worker_watch_focus(SnipWorker *w, IUIAutomationElement *candidate) {
    if (!w->uia || !switchblade_mac_ax_is_trusted()) {
        snip_worker_unwatch(w);
        return;
    }
    // Check the foreground window before calling into UIA so we never poke our own UI thread
    // (WM_GETOBJECT) or force unsupported apps / password managers to build accessibility trees.
    HWND fg = GetForegroundWindow();
    DWORD fg_pid = snip_window_app_pid(fg);
    if (!fg || fg_pid == 0u || fg_pid == GetCurrentProcessId()) {
        snip_worker_unwatch(w);
        return;
    }
    char exe[512];
    if (!snip_exe_for_pid(fg_pid, exe, sizeof(exe)) || snip_exe_class(exe) != SNIP_EXE_SUPPORTED) {
        snip_worker_unwatch(w);
        return;
    }

    IUIAutomationElement *el = NULL;
    if (candidate) {
        el = candidate;
        IUIAutomationElement_AddRef(el);
    } else if (FAILED(IUIAutomation_GetFocusedElement(w->uia, &el)) || !el) {
        snip_worker_unwatch(w);
        return;
    }

    int pid = 0;
    if (FAILED(IUIAutomationElement_get_CurrentProcessId(el, &pid)) || pid <= 0 ||
        (DWORD)pid == GetCurrentProcessId() || (DWORD)pid != fg_pid) {
        IUIAutomationElement_Release(el);
        snip_worker_unwatch(w);
        return;
    }
    BOOL is_password = TRUE;
    if (FAILED(IUIAutomationElement_get_CurrentIsPassword(el, &is_password)) || is_password) {
        IUIAutomationElement_Release(el);
        snip_worker_unwatch(w);
        return;
    }
    CONTROLTYPEID control_type = 0;
    if (FAILED(IUIAutomationElement_get_CurrentControlType(el, &control_type)) ||
        (control_type != SNIP_UIA_EDIT_CONTROL_TYPE_ID && control_type != SNIP_UIA_DOCUMENT_CONTROL_TYPE_ID)) {
        IUIAutomationElement_Release(el);
        snip_worker_unwatch(w);
        return;
    }

    if (w->watched) {
        BOOL same = FALSE;
        if (SUCCEEDED(IUIAutomation_CompareElements(w->uia, w->watched, el, &same)) && same) {
            IUIAutomationElement_Release(el);
            return;
        }
    }

    snip_worker_unwatch(w);
    HRESULT hr_text = IUIAutomation_AddAutomationEventHandler(
        w->uia, SNIP_UIA_TEXT_CHANGED_EVENT_ID, el, TreeScope_Element, NULL,
        (IUIAutomationEventHandler *)&g_text_handler);
    PROPERTYID props[1] = { SNIP_UIA_VALUE_PROPERTY_ID };
    HRESULT hr_prop = IUIAutomation_AddPropertyChangedEventHandlerNativeArray(
        w->uia, el, TreeScope_Element, NULL,
        (IUIAutomationPropertyChangedEventHandler *)&g_prop_handler, props, 1);
    if (SUCCEEDED(hr_text) || SUCCEEDED(hr_prop)) {
        w->watched = el;
        w->watched_text = SUCCEEDED(hr_text);
        w->watched_prop = SUCCEEDED(hr_prop);
    } else {
        IUIAutomationElement_Release(el);
    }
}

static void snip_worker_match(SnipWorker *w) {
    snip_worker_publish_clear(w);
    if (!w->uia || !w->rules || !w->rules->count) return;
    if (!switchblade_mac_ax_is_trusted() || GetTickCount64() < w->suppress_until_ms) return;

    HWND fg = GetForegroundWindow();
    DWORD fg_pid = snip_window_app_pid(fg);
    if (!fg || fg_pid == 0u || fg_pid == GetCurrentProcessId()) return;

    char exe[512];
    if (!snip_exe_for_pid(fg_pid, exe, sizeof(exe))) return;
    if (snip_exe_class(exe) != SNIP_EXE_SUPPORTED) return;

    IUIAutomationElement *focus = NULL;
    if (FAILED(IUIAutomation_GetFocusedElement(w->uia, &focus)) || !focus) return;
    int fpid = 0;
    if (FAILED(IUIAutomationElement_get_CurrentProcessId(focus, &fpid)) || fpid <= 0 || (DWORD)fpid != fg_pid) {
        IUIAutomationElement_Release(focus);
        return;
    }

    BOOL is_password = TRUE;
    if (FAILED(IUIAutomationElement_get_CurrentIsPassword(focus, &is_password)) || is_password) {
        IUIAutomationElement_Release(focus);
        return;
    }
    BOOL offscreen = FALSE;
    if (FAILED(IUIAutomationElement_get_CurrentIsOffscreen(focus, &offscreen)) || offscreen) {
        IUIAutomationElement_Release(focus);
        return;
    }
    BOOL enabled = FALSE;
    if (FAILED(IUIAutomationElement_get_CurrentIsEnabled(focus, &enabled)) || !enabled) {
        IUIAutomationElement_Release(focus);
        return;
    }
    CONTROLTYPEID control_type = 0;
    if (FAILED(IUIAutomationElement_get_CurrentControlType(focus, &control_type)) ||
        (control_type != SNIP_UIA_EDIT_CONTROL_TYPE_ID && control_type != SNIP_UIA_DOCUMENT_CONTROL_TYPE_ID)) {
        IUIAutomationElement_Release(focus);
        return;
    }
    // A browser or chat app can present a single-line composer as a Document.
    bool multiline = control_type == SNIP_UIA_DOCUMENT_CONTROL_TYPE_ID &&
                     snip_multiline_editor(exe);
    VARIANT readonly;
    VariantInit(&readonly);
    if (SUCCEEDED(IUIAutomationElement_GetCurrentPropertyValue(focus, SNIP_UIA_VALUE_IS_READONLY_PROPERTY_ID, &readonly))) {
        if (readonly.vt == VT_BOOL && readonly.boolVal != VARIANT_FALSE) {
            VariantClear(&readonly);
            IUIAutomationElement_Release(focus);
            return;
        }
    }
    VariantClear(&readonly);

    IUIAutomationTextPattern *tp = snip_text_pattern(focus);
    if (!tp) {
        IUIAutomationElement_Release(focus);
        return;
    }
    wchar_t tail[SNIP_SCAN_MAX_UTF16 + 1u];
    uint32_t tail_len = 0u;
    bool boundary_known = false;
    bool read_ok = snip_selection_tail(tp, tail, (uint32_t)(sizeof(tail) / sizeof(tail[0])), &tail_len, &boundary_known);
    if (read_ok && snip_self_matches(w, focus, fg_pid, tail, tail_len)) {
        IUIAutomationTextPattern_Release(tp);
        IUIAutomationElement_Release(focus);
        return;
    }
    if (read_ok) {
        const SnipRule *rule = snip_find_rule(w->rules, tail, tail_len, boundary_known);
        if (rule && snip_worker_pending_store(w, rule, focus, tp, fg_pid, fg, multiline)) {
            focus = NULL;
            tp = NULL;
        }
    }
    if (tp) IUIAutomationTextPattern_Release(tp);
    if (focus) IUIAutomationElement_Release(focus);
}

static void snip_worker_apply(SnipWorker *w, const SnipApplyReq *req) {
    if (!w->pending.active || w->pending.seq != req->seq) return;
    if (snip_candidate_stale(w->pending.at_ms, w->pending.pid, w->pending.target)) {
        snip_worker_pending_clear(w);
        return;
    }
    if (req->text_len > SNIP_AUTOEXPAND_MAX ||
        !snip_text_supported((const char *)req->text, (size_t)req->text_len, w->pending.multiline)) {
        snip_worker_pending_clear(w);
        return;
    }

    DWORD pid = w->pending.pid;
    HWND target = w->pending.target;
    IUIAutomationElement *current = NULL;
    if (FAILED(IUIAutomation_GetFocusedElement(w->uia, &current)) || !current) {
        snip_worker_pending_clear(w);
        return;
    }
    BOOL same = FALSE;
    HRESULT hr = IUIAutomation_CompareElements(w->uia, w->pending.focus, current, &same);
    IUIAutomationElement_Release(current);
    if (FAILED(hr) || !same) {
        snip_worker_pending_clear(w);
        return;
    }
    wchar_t tail[SNIP_SCAN_MAX_UTF16 + 1u];
    uint32_t tail_len = 0u;
    bool boundary_known = false;
    if (!snip_selection_tail(w->pending.tp, tail, (uint32_t)(sizeof(tail) / sizeof(tail[0])), &tail_len, &boundary_known) ||
        !snip_tail_matches(tail, tail_len, w->pending.kw, w->pending.kw_len, boundary_known)) {
        snip_worker_pending_clear(w);
        return;
    }
    uint64_t pre_hash = snip_hash_wchars(tail, tail_len);
    uint32_t pre_len = tail_len;

    w->suppress_until_ms = GetTickCount64() + SNIP_SUPPRESS_MS;
    bool edited = snip_select_keyword(w->pending.tp, w->pending.kw_len);
    if (edited) edited = snip_release_modifiers(pid, target);
    if (edited) {
        edited = req->text_len > 0u
            ? snip_type_utf8(req->text, req->text_len, pid, target)
            : snip_delete_selection(pid, target);
    }
    if (edited && req->cursor_back > 0u && req->cursor_back <= SNIP_CURSOR_MAX && snip_worker_sleep(20u)) {
        (void)snip_left_arrows(pid, target, req->cursor_back);
    }
    if (edited) snip_self_arm_from_current(w, pid, target, pre_hash, pre_len);
    snip_worker_pending_clear(w);
}

// UIA delivers callbacks on its own MTA threads. Never query UIA, add/remove handlers, or block on
// worker operations here; just enqueue and wake the dedicated worker thread.
static void snip_on_focus(IUIAutomationElement *sender) {
    if (sender) IUIAutomationElement_AddRef(sender);
    IUIAutomationElement *old = NULL;
    bool wake = false;
    AcquireSRWLockExclusive(&g_lock);
    if (!g_stopping && g_host != 0u) {
        old = g_focus_next;
        g_focus_next = sender;
        g_focus_dirty = true;
        sender = NULL;
        wake = true;
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (old) IUIAutomationElement_Release(old);
    if (sender) IUIAutomationElement_Release(sender);
    if (wake) WakeConditionVariable(&g_cv);
}

static void snip_on_change(void) {
    bool wake = false;
    AcquireSRWLockExclusive(&g_lock);
    if (!g_stopping && g_host != 0u) {
        g_change_dirty = true;
        wake = true;
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (wake) WakeConditionVariable(&g_cv);
}

static HRESULT STDMETHODCALLTYPE snip_focus_QueryInterface(IUIAutomationFocusChangedEventHandler *This, REFIID riid, void **ppv) {
    (void)This;
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IUIAutomationFocusChangedEventHandler)) {
        InterlockedIncrement(&g_focus_handler.refs);
        *ppv = &g_focus_handler;
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE snip_focus_AddRef(IUIAutomationFocusChangedEventHandler *This) {
    (void)This;
    return (ULONG)InterlockedIncrement(&g_focus_handler.refs);
}

static ULONG STDMETHODCALLTYPE snip_focus_Release(IUIAutomationFocusChangedEventHandler *This) {
    (void)This;
    return (ULONG)InterlockedDecrement(&g_focus_handler.refs);
}

static HRESULT STDMETHODCALLTYPE snip_focus_HandleFocusChangedEvent(IUIAutomationFocusChangedEventHandler *This, IUIAutomationElement *sender) {
    (void)This;
    snip_on_focus(sender);
    return S_OK;
}

static IUIAutomationFocusChangedEventHandlerVtbl SNIP_FOCUS_VTBL = {
    snip_focus_QueryInterface,
    snip_focus_AddRef,
    snip_focus_Release,
    snip_focus_HandleFocusChangedEvent,
};

static HRESULT STDMETHODCALLTYPE snip_text_QueryInterface(IUIAutomationEventHandler *This, REFIID riid, void **ppv) {
    (void)This;
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IUIAutomationEventHandler)) {
        InterlockedIncrement(&g_text_handler.refs);
        *ppv = &g_text_handler;
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE snip_text_AddRef(IUIAutomationEventHandler *This) {
    (void)This;
    return (ULONG)InterlockedIncrement(&g_text_handler.refs);
}

static ULONG STDMETHODCALLTYPE snip_text_Release(IUIAutomationEventHandler *This) {
    (void)This;
    return (ULONG)InterlockedDecrement(&g_text_handler.refs);
}

static HRESULT STDMETHODCALLTYPE snip_text_HandleAutomationEvent(IUIAutomationEventHandler *This, IUIAutomationElement *sender, EVENTID eventId) {
    (void)This;
    (void)sender;
    (void)eventId;
    snip_on_change();
    return S_OK;
}

static IUIAutomationEventHandlerVtbl SNIP_TEXT_VTBL = {
    snip_text_QueryInterface,
    snip_text_AddRef,
    snip_text_Release,
    snip_text_HandleAutomationEvent,
};

static HRESULT STDMETHODCALLTYPE snip_prop_QueryInterface(IUIAutomationPropertyChangedEventHandler *This, REFIID riid, void **ppv) {
    (void)This;
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IUIAutomationPropertyChangedEventHandler)) {
        InterlockedIncrement(&g_prop_handler.refs);
        *ppv = &g_prop_handler;
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE snip_prop_AddRef(IUIAutomationPropertyChangedEventHandler *This) {
    (void)This;
    return (ULONG)InterlockedIncrement(&g_prop_handler.refs);
}

static ULONG STDMETHODCALLTYPE snip_prop_Release(IUIAutomationPropertyChangedEventHandler *This) {
    (void)This;
    return (ULONG)InterlockedDecrement(&g_prop_handler.refs);
}

static HRESULT STDMETHODCALLTYPE snip_prop_HandlePropertyChangedEvent(IUIAutomationPropertyChangedEventHandler *This, IUIAutomationElement *sender, PROPERTYID propertyId, VARIANT newValue) {
    (void)This;
    (void)sender;
    (void)propertyId;
    (void)newValue;
    snip_on_change();
    return S_OK;
}

static IUIAutomationPropertyChangedEventHandlerVtbl SNIP_PROP_VTBL = {
    snip_prop_QueryInterface,
    snip_prop_AddRef,
    snip_prop_Release,
    snip_prop_HandlePropertyChangedEvent,
};

static IUIAutomation *snip_create_uia(void) {
    IUIAutomation *uia = NULL;
    IUIAutomation2 *uia2 = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_CUIAutomation8, NULL, CLSCTX_INPROC_SERVER,
                                  &IID_IUIAutomation2, (void **)&uia2);
    if (SUCCEEDED(hr) && uia2) {
        (void)IUIAutomation2_put_ConnectionTimeout(uia2, SNIP_UIA_TIMEOUT_MS);
        (void)IUIAutomation2_put_TransactionTimeout(uia2, SNIP_UIA_TIMEOUT_MS);
        hr = IUIAutomation2_QueryInterface(uia2, &IID_IUIAutomation, (void **)&uia);
        IUIAutomation2_Release(uia2);
        if (FAILED(hr)) uia = NULL;
    }
    if (!uia) {
        hr = CoCreateInstance(&CLSID_CUIAutomation, NULL, CLSCTX_INPROC_SERVER,
                              &IID_IUIAutomation, (void **)&uia);
        if (FAILED(hr)) uia = NULL;
    }
    return uia;
}

static DWORD WINAPI snip_worker_main(LPVOID arg) {
    (void)arg;
    SnipWorker w;
    memset(&w, 0, sizeof(w));

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool com_init = (hr == S_OK || hr == S_FALSE);
    if (!com_init) goto done;

    w.uia = snip_create_uia();
    if (!w.uia) goto done;

    hr = IUIAutomation_AddFocusChangedEventHandler(
        w.uia, NULL, (IUIAutomationFocusChangedEventHandler *)&g_focus_handler);
    if (FAILED(hr)) goto done;

    for (;;) {
        SnipRuleSet *new_rules = NULL;
        bool has_rules = false;
        SnipApplyReq apply_req;
        memset(&apply_req, 0, sizeof(apply_req));
        IUIAutomationElement *focus_el = NULL;
        bool has_focus = false;
        bool has_change = false;

        AcquireSRWLockExclusive(&g_lock);
        while (!g_stopping && !g_rules_dirty && !g_apply.active && !g_focus_dirty && !g_change_dirty) {
            (void)SleepConditionVariableSRW(&g_cv, &g_lock, INFINITE, 0u);
        }
        if (g_stopping) {
            ReleaseSRWLockExclusive(&g_lock);
            break;
        }
        if (g_rules_dirty) {
            new_rules = g_rules_next;
            g_rules_next = NULL;
            g_rules_dirty = false;
            has_rules = true;
        }
        if (g_apply.active) {
            apply_req = g_apply;
            memset(&g_apply, 0, sizeof(g_apply));
        }
        if (g_focus_dirty) {
            focus_el = g_focus_next;
            g_focus_next = NULL;
            g_focus_dirty = false;
            has_focus = true;
        }
        if (g_change_dirty) {
            g_change_dirty = false;
            has_change = true;
        }
        ReleaseSRWLockExclusive(&g_lock);

        if (has_rules) {
            snip_free_rules(w.rules);
            w.rules = new_rules;
            snip_worker_pending_clear(&w);
            snip_self_clear(&w);
        }
        if (apply_req.active) {
            snip_worker_apply(&w, &apply_req);
            free(apply_req.text);
        }
        if (has_focus) {
            snip_worker_watch_focus(&w, focus_el);
            if (focus_el) IUIAutomationElement_Release(focus_el);
        }
        if (has_change) {
            snip_worker_match(&w);
        }
    }

done:
    snip_worker_unwatch(&w);
    if (w.uia) (void)IUIAutomation_RemoveAllEventHandlers(w.uia);
    snip_worker_pending_clear(&w);
    snip_self_clear(&w);

    AcquireSRWLockExclusive(&g_lock);
    IUIAutomationElement *leftover_focus = g_focus_next;
    g_focus_next = NULL;
    g_focus_dirty = false;
    SnipRuleSet *leftover_rules = g_rules_next;
    g_rules_next = NULL;
    g_rules_dirty = false;
    char *leftover_tpl = snip_pending_ui_take_clear_locked();
    uint8_t *leftover_apply = snip_apply_take_clear_locked();
    g_change_dirty = false;
    g_worker_exited = true;
    ReleaseSRWLockExclusive(&g_lock);

    if (leftover_focus) IUIAutomationElement_Release(leftover_focus);
    snip_free_rules(leftover_rules);
    free(leftover_tpl);
    free(leftover_apply);
    snip_free_rules(w.rules);

    if (w.uia) IUIAutomation_Release(w.uia);
    if (com_init) CoUninitialize();
    return 0u;
}

static void snip_stop_wait(DWORD timeout_ms) {
    AcquireSRWLockExclusive(&g_lock);
    g_host = 0u;
    g_stopping = true;
    SnipRuleSet *old_rules = g_rules_next;
    g_rules_next = NULL;
    g_rules_dirty = false;
    char *old_tpl = snip_pending_ui_take_clear_locked();
    uint8_t *old_apply = snip_apply_take_clear_locked();
    g_change_dirty = false;
    HANDLE th = g_worker;
    g_worker = NULL;
    ReleaseSRWLockExclusive(&g_lock);

    WakeAllConditionVariable(&g_cv);
    snip_free_rules(old_rules);
    free(old_tpl);
    free(old_apply);

    bool exited = true;
    if (th) {
        if (GetThreadId(th) == GetCurrentThreadId()) {
            exited = false;
        } else {
            exited = (WaitForSingleObject(th, timeout_ms) == WAIT_OBJECT_0);
        }
        CloseHandle(th);
    }

    // Leave g_stopping set if the worker is still alive (self-call or bounded wait timeout).
    if (exited) {
        AcquireSRWLockExclusive(&g_lock);
        if (!g_worker) {
            g_stopping = false;
            g_worker_exited = false;
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
}

static void snip_stop(void) {
    snip_stop_wait(INFINITE);
}

static void snip_atexit(void) {
    snip_stop_wait(750u);
}

static BOOL CALLBACK snip_init_once_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    g_focus_handler.lpVtbl = &SNIP_FOCUS_VTBL;
    g_focus_handler.refs = 1;
    g_text_handler.lpVtbl = &SNIP_TEXT_VTBL;
    g_text_handler.refs = 1;
    g_prop_handler.lpVtbl = &SNIP_PROP_VTBL;
    g_prop_handler.refs = 1;
    (void)atexit(snip_atexit);
    return TRUE;
}

static void snip_ensure_init(void) {
    (void)InitOnceExecuteOnce(&g_init_once, snip_init_once_cb, NULL, NULL);
}

// The Blood side asks for the matched template after a wake event; the keyword length header
// tells it how many units the native apply step will replace.
uint64_t switchblade_mac_snippets_pending(uint64_t host) {
    if (!host || !snip_owner_thread()) return 0u;
    uint64_t seq = 0u;
    uint64_t at_ms = 0u;
    DWORD pid = 0u;
    HWND target = NULL;
    AcquireSRWLockExclusive(&g_lock);
    bool ready = (g_host == host && g_pending.active && !g_pending.taken);
    if (ready) {
        seq = g_pending.seq;
        at_ms = g_pending.at_ms;
        pid = g_pending.pid;
        target = g_pending.target;
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (!ready) return 0u;

    if (snip_candidate_stale(at_ms, pid, target)) {
        char *old_tpl = NULL;
        AcquireSRWLockExclusive(&g_lock);
        if (g_pending.active && g_pending.seq == seq) old_tpl = snip_pending_ui_take_clear_locked();
        ReleaseSRWLockExclusive(&g_lock);
        free(old_tpl);
        return 0u;
    }
    return 1u;
}

uint64_t switchblade_mac_snippets_take(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0u) {
        AcquireSRWLockExclusive(&g_lock);
        char *old_tpl = snip_pending_ui_take_clear_locked();
        ReleaseSRWLockExclusive(&g_lock);
        free(old_tpl);
        return 0u;
    }

    uint64_t seq = 0u;
    uint64_t at_ms = 0u;
    DWORD pid = 0u;
    HWND target = NULL;
    uint64_t need = 0u;
    char *old_tpl = NULL;

    AcquireSRWLockExclusive(&g_lock);
    if (g_pending.active && !g_pending.taken) {
        char hdr[4];
        int hlen = 0;
        if (g_pending.kw_len >= 10u) hdr[hlen++] = (char)('0' + (g_pending.kw_len / 10u) % 10u);
        hdr[hlen++] = (char)('0' + g_pending.kw_len % 10u);
        uint64_t total = (uint64_t)hlen + 1u + (uint64_t)g_pending.tpl_len;
        if (total > cap) {
            old_tpl = snip_pending_ui_take_clear_locked();
        } else {
            memcpy(buf, hdr, (size_t)hlen);
            buf[hlen] = '\n';
            if (g_pending.tpl_len > 0u) memcpy(buf + hlen + 1, g_pending.tpl, g_pending.tpl_len);
            g_pending.taken = true;
            seq = g_pending.seq;
            at_ms = g_pending.at_ms;
            pid = g_pending.pid;
            target = g_pending.target;
            need = total;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    free(old_tpl);

    if (need == 0u) return 0u;
    if (snip_candidate_stale(at_ms, pid, target)) {
        AcquireSRWLockExclusive(&g_lock);
        old_tpl = (g_pending.active && g_pending.seq == seq) ? snip_pending_ui_take_clear_locked() : NULL;
        ReleaseSRWLockExclusive(&g_lock);
        free(old_tpl);
        return 0u;
    }
    return need;
}

uint64_t switchblade_mac_snippets_apply(uint64_t host, const uint8_t *text, uint64_t text_len, uint64_t cursor_back) {
    (void)host;
    uint64_t seq = 0u;
    uint64_t at_ms = 0u;
    DWORD pid = 0u;
    HWND target = NULL;
    bool multiline = false;
    char *old_tpl = NULL;

    AcquireSRWLockExclusive(&g_lock);
    bool have = (g_pending.active && g_pending.taken && !g_stopping && g_worker != NULL && !g_worker_exited);
    if (have) {
        seq = g_pending.seq;
        at_ms = g_pending.at_ms;
        pid = g_pending.pid;
        target = g_pending.target;
        multiline = g_pending.multiline;
    }
    if (g_pending.taken) old_tpl = snip_pending_ui_take_clear_locked();
    ReleaseSRWLockExclusive(&g_lock);
    free(old_tpl);

    if (!have || snip_candidate_stale(at_ms, pid, target)) return 0u;
    // Refuse before touching the selection: Tabs/C0 controls would act as focus/submit shortcuts,
    // and a line break in a single-line field could submit a message or form.
    if (text_len > SNIP_AUTOEXPAND_MAX ||
        !snip_text_supported((const char *)text, (size_t)text_len, multiline)) {
        return 0u;
    }

    uint8_t *copy = NULL;
    if (text_len > 0u) {
        copy = (uint8_t *)malloc((size_t)text_len);
        if (!copy) return 0u;
        memcpy(copy, text, (size_t)text_len);
    }

    uint8_t *old_apply = NULL;
    bool queued = false;
    AcquireSRWLockExclusive(&g_lock);
    if (!g_stopping && g_worker != NULL && !g_worker_exited) {
        old_apply = snip_apply_take_clear_locked();
        g_apply.active = true;
        g_apply.seq = seq;
        g_apply.text = copy;
        g_apply.text_len = text_len;
        g_apply.cursor_back = (cursor_back <= SNIP_CURSOR_MAX) ? cursor_back : 0u;
        copy = NULL;
        queued = true;
    }
    ReleaseSRWLockExclusive(&g_lock);
    free(old_apply);
    free(copy);
    if (!queued) return 0u;
    WakeConditionVariable(&g_cv);
    return 1u;
}

uint64_t switchblade_mac_snippets_sync(uint64_t host, const uint8_t *tsv, uint64_t tsv_len) {
    if (host == 0u || !snip_owner_thread()) return 0u;
    if (!tsv || tsv_len == 0u || snip_headless() || !switchblade_mac_ax_is_trusted()) {
        snip_stop();
        return 0u;
    }
    SnipRuleSet *set = snip_parse_rules(tsv, tsv_len);
    if (!set || set->count == 0u) {
        snip_free_rules(set);
        snip_stop();
        return 0u;
    }
    uint64_t count = (uint64_t)set->count;
    snip_ensure_init();

    // Reap a worker that exited early (for example if UIA initialization failed).
    HANDLE dead = NULL;
    AcquireSRWLockExclusive(&g_lock);
    if (g_worker && g_worker_exited) {
        dead = g_worker;
        g_worker = NULL;
        g_worker_exited = false;
        g_stopping = false;
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (dead) {
        (void)WaitForSingleObject(dead, INFINITE);
        CloseHandle(dead);
    }

    SnipRuleSet *old_rules = NULL;
    char *old_tpl = NULL;
    uint8_t *old_apply = NULL;
    bool need_start = false;
    AcquireSRWLockExclusive(&g_lock);
    g_host = host;
    g_stopping = false;
    old_rules = g_rules_next;
    g_rules_next = set;
    g_rules_dirty = true;
    old_tpl = snip_pending_ui_take_clear_locked();
    old_apply = snip_apply_take_clear_locked();
    if (!g_worker) {
        g_focus_dirty = true;
        need_start = true;
    }
    ReleaseSRWLockExclusive(&g_lock);
    snip_free_rules(old_rules);
    free(old_tpl);
    free(old_apply);

    if (need_start) {
        HANDLE th = CreateThread(NULL, 0u, snip_worker_main, NULL, 0u, NULL);
        if (!th) {
            snip_stop();
            return 0u;
        }
        AcquireSRWLockExclusive(&g_lock);
        g_worker = th;
        ReleaseSRWLockExclusive(&g_lock);
    } else {
        WakeConditionVariable(&g_cv);
    }
    return count;
}
