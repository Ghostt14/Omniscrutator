// Search Menu Items (libs/switchblade_host/win/menu_items_win.c):
// Walks the active window's menu bar through Windows UI Automation (MenuBar -> MenuItem -> nested
// MenuItem) into a MENU_ITEMS_V1 TSV slot, resolves a pre-summon target synchronously, and invokes
// only the explicit user-chosen leaf after re-validating the window, process, index chain and titles.
//
// Traversal is bounded by a deadline, depth, per-level child cap, visited-node cap and item cap.
// Nothing here sends keyboard or mouse input: the request/read path only navigates UIA, and the
// press path calls InvokePattern (or LegacyIAccessible DoDefaultAction) once on the verified leaf.
#define WIN32_LEAN_AND_MEAN 1
#define _WIN32_WINNT 0x0A00
#ifndef COBJMACROS
#define COBJMACROS
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
// The Windows SDK emits externally linked UIA constants in C. accessibility_win.c
// owns those definitions; this client needs only the interfaces.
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
#define __UIA_OtherConstants_MODULE_DEFINED__
#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <uiautomationclient.h>
#include <oleacc.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "switchblade_abi.h"
#include "menu_items_win_core.h"

// libs/ui/win/shell_win.c queues a HostEvent for the Blood event loop.
extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
// libs/switchblade_host/win/windows_win.c remembers the window the panel was summoned over.
extern int switchblade_win_menu_target(uint64_t *out_pid, uint64_t *out_hwnd);
extern DWORD switchblade_win_effective_pid(HWND hwnd);

#define MI_MAX_BYTES         (256u * 1024u)
#define MI_MAX_ITEMS         1024u
#define MI_MAX_CHILDREN      512u
#define MI_MAX_WALK_NODES    4096u
#define MI_MAX_PRESS_NODES   4096u
#define MI_MAX_EXPANDED      8u
#define MI_MAX_MENU_BARS     4u
#define MI_WALK_DEADLINE_MS  400u
#define MI_PRESS_DEADLINE_MS 800u
#define MI_PRESS_DELAY_MS    70u
#define MI_FOCUS_GRACE_MS    60u
#define MI_TITLE_CAP         512u
#define MI_SHORTCUT_CAP      160u
#define MI_SPEC_CAP          4096u
#define MI_EXE_CAP           1024u
#define MI_CLASS_CAP         64u

#define MI_EV_MENU           9u
#define MI_MENU_ITEMS_READY  326

#define MI_CT_MENU           50009
#define MI_CT_MENU_BAR       50010
#define MI_CT_MENU_ITEM      50011
#define MI_CT_CUSTOM         50025
#define MI_CT_GROUP          50026
#define MI_CT_PANE           50033

#define MI_PAT_INVOKE        10000
#define MI_PAT_EXPAND        10005
#define MI_PAT_SELECTION     10010
#define MI_PAT_TOGGLE        10015
#define MI_PAT_LEGACY        10018

#define MI_STATE_COLLAPSED   0
#define MI_STATE_EXPANDED    1
#define MI_TOGGLE_ON         1

static const GUID MI_CLSID_CUIAUTOMATION =
    { 0xff48dba4u, 0x60efu, 0x4201u, { 0xaau, 0x87u, 0x54u, 0x10u, 0x3eu, 0xefu, 0x59u, 0x4eu } };
static const GUID MI_IID_IUIAUTOMATION =
    { 0x30cbe57du, 0xd9d0u, 0x452au, { 0xabu, 0x13u, 0x7au, 0xc5u, 0xacu, 0x48u, 0x25u, 0xeeu } };
static const GUID MI_IID_EXPAND =
    { 0x619be086u, 0x1f4eu, 0x4ee4u, { 0xbau, 0xfau, 0x21u, 0x01u, 0x28u, 0x73u, 0x87u, 0x30u } };
static const GUID MI_IID_INVOKE =
    { 0xfb377fbeu, 0x8ea6u, 0x46d5u, { 0x9cu, 0x73u, 0x64u, 0x99u, 0x64u, 0x2du, 0x30u, 0x59u } };
static const GUID MI_IID_TOGGLE =
    { 0x94cf8058u, 0x9b8du, 0x4ab9u, { 0x8bu, 0xfdu, 0x4cu, 0xd0u, 0xa3u, 0x3cu, 0x8cu, 0x70u } };
static const GUID MI_IID_SELECTION =
    { 0xa8efa66au, 0x0fdau, 0x421au, { 0x91u, 0x94u, 0x38u, 0x02u, 0x1fu, 0x35u, 0x78u, 0xeau } };
static const GUID MI_IID_LEGACY =
    { 0x828055adu, 0x355bu, 0x4435u, { 0x86u, 0xd5u, 0x3bu, 0x51u, 0xc1u, 0x4au, 0x9bu, 0x1bu } };

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    int truncated;
} MiSb;

static void mi_sb_init(MiSb *s, char *buf, size_t cap) {
    s->buf = buf;
    s->cap = cap;
    s->len = 0u;
    s->truncated = 0;
    if (buf && cap > 0u) buf[0] = 0;
}

static void mi_sb_addn(MiSb *s, const char *text, size_t n) {
    if (!s || !text || n == 0u || !s->buf || s->cap == 0u) return;
    if (s->len >= s->cap - 1u) {
        s->truncated = 1;
        return;
    }
    size_t room = s->cap - 1u - s->len;
    if (n > room) {
        n = room;
        s->truncated = 1;
    }
    memcpy(s->buf + s->len, text, n);
    s->len += n;
    s->buf[s->len] = 0;
}

static void mi_sb_addf(MiSb *s, const char *fmt, ...) {
    char line[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t len = (size_t)n;
    if (len >= sizeof(line)) len = sizeof(line) - 1u;
    mi_sb_addn(s, line, len);
}

static uint64_t mi_now_ms(void) {
    return GetTickCount64();
}

static void mi_clean_field(char *s, size_t cap) {
    if (!s || cap == 0u) return;
    size_t n = strlen(s);
    size_t start = 0u;
    while (start < n && isspace((unsigned char)s[start])) start++;
    size_t end = n;
    while (end > start && isspace((unsigned char)s[end - 1u])) end--;
    if (start > 0u && end > start) memmove(s, s + start, end - start);
    n = end - start;
    s[n] = 0;
    for (size_t i = 0u; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\t' || c == '\r' || c == '\n' || (c < 0x20u && c != 0u)) s[i] = ' ';
    }
}

static void mi_utf8_from_wide(const wchar_t *w, char *out, size_t cap) {
    if (!out || cap == 0u) return;
    out[0] = 0;
    if (!w || w[0] == 0) return;
    char tmp[2048];
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, tmp, (int)sizeof(tmp), NULL, NULL);
    if (n <= 1) return;
    tmp[sizeof(tmp) - 1u] = 0;
    mi_clean_field(tmp, sizeof(tmp));
    size_t len = strlen(tmp);
    if (len >= cap) {
        len = cap - 1u;
        while (len > 0u && ((unsigned char)tmp[len] & 0xC0u) == 0x80u) len--;
    }
    memcpy(out, tmp, len);
    out[len] = 0;
}

static void mi_release_iunknown(IUnknown *p) {
    if (p) IUnknown_Release(p);
}

static int mi_control_type(IUIAutomationElement *e, int *out) {
    if (!e || !out) return 0;
    CONTROLTYPEID ct = 0;
    if (FAILED(IUIAutomationElement_get_CurrentControlType(e, &ct))) return 0;
    *out = (int)ct;
    return 1;
}

static void mi_element_name(IUIAutomationElement *e, char *out, size_t cap) {
    if (!out || cap == 0u) return;
    out[0] = 0;
    if (!e) return;
    BSTR b = NULL;
    if (SUCCEEDED(IUIAutomationElement_get_CurrentName(e, &b)) && b) {
        mi_utf8_from_wide(b, out, cap);
        SysFreeString(b);
    }
}

static void mi_element_automation_id(IUIAutomationElement *e, char *out, size_t cap) {
    if (!out || cap == 0u) return;
    out[0] = 0;
    if (!e) return;
    BSTR b = NULL;
    if (SUCCEEDED(IUIAutomationElement_get_CurrentAutomationId(e, &b)) && b) {
        mi_utf8_from_wide(b, out, cap);
        SysFreeString(b);
    }
}

static void mi_element_accel(IUIAutomationElement *e, char *out, size_t cap) {
    if (!out || cap == 0u) return;
    out[0] = 0;
    if (!e) return;
    BSTR b = NULL;
    if (SUCCEEDED(IUIAutomationElement_get_CurrentAcceleratorKey(e, &b)) && b) {
        mi_utf8_from_wide(b, out, cap);
        SysFreeString(b);
    }
}

static int mi_element_enabled(IUIAutomationElement *e) {
    if (!e) return 0;
    BOOL enabled = FALSE;
    if (FAILED(IUIAutomationElement_get_CurrentIsEnabled(e, &enabled))) return 0;
    return enabled ? 1 : 0;
}

static int mi_is_separator_name(const char *name) {
    if (!name || name[0] == 0) return 1;
    int dashes = 1;
    for (const char *p = name; *p; p++) {
        if (*p != '-') {
            dashes = 0;
            break;
        }
    }
    if (dashes) return 1;
    return strcmp(name, "\xE2\x80\x94") == 0;
}

static int mi_same_title(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static IUnknown *mi_get_pattern(IUIAutomationElement *e, int pattern_id) {
    if (!e) return NULL;
    IUnknown *unk = NULL;
    if (FAILED(IUIAutomationElement_GetCurrentPattern(e, (PATTERNID)pattern_id, &unk))) return NULL;
    return unk;
}

static IUIAutomationExpandCollapsePattern *mi_expand_pattern(IUIAutomationElement *e) {
    IUnknown *unk = mi_get_pattern(e, MI_PAT_EXPAND);
    if (!unk) return NULL;
    IUIAutomationExpandCollapsePattern *pat = NULL;
    if (FAILED(IUnknown_QueryInterface(unk, &MI_IID_EXPAND, (void **)&pat))) {
        IUnknown_Release(unk);
        return NULL;
    }
    IUnknown_Release(unk);
    return pat;
}

static int mi_checked(IUIAutomationElement *e) {
    IUnknown *unk = mi_get_pattern(e, MI_PAT_TOGGLE);
    if (unk) {
        IUIAutomationTogglePattern *pat = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface(unk, &MI_IID_TOGGLE, (void **)&pat))) {
            enum ToggleState st = ToggleState_Off;
            int on = SUCCEEDED(IUIAutomationTogglePattern_get_CurrentToggleState(pat, &st))
                     && (int)st == MI_TOGGLE_ON;
            IUIAutomationTogglePattern_Release(pat);
            IUnknown_Release(unk);
            if (on) return 1;
        } else {
            IUnknown_Release(unk);
        }
    }
    unk = mi_get_pattern(e, MI_PAT_SELECTION);
    if (unk) {
        IUIAutomationSelectionItemPattern *pat = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface(unk, &MI_IID_SELECTION, (void **)&pat))) {
            BOOL selected = FALSE;
            int on = SUCCEEDED(IUIAutomationSelectionItemPattern_get_CurrentIsSelected(pat, &selected)) && selected;
            IUIAutomationSelectionItemPattern_Release(pat);
            IUnknown_Release(unk);
            if (on) return 1;
        } else {
            IUnknown_Release(unk);
        }
    }
    return 0;
}

typedef struct {
    IUIAutomationElement **v;
    size_t n;
    size_t cap;
} MiElems;

static void mi_elems_free(MiElems *v) {
    if (!v) return;
    for (size_t i = 0u; i < v->n; i++) mi_release_iunknown((IUnknown *)v->v[i]);
    free(v->v);
    v->v = NULL;
    v->n = 0u;
    v->cap = 0u;
}

static int mi_elems_push(MiElems *v, IUIAutomationElement *e) {
    if (!v || !e) return 0;
    if (v->n >= MI_MAX_CHILDREN) return 0;
    if (v->n == v->cap) {
        size_t cap = v->cap == 0u ? 16u : v->cap * 2u;
        if (cap > MI_MAX_CHILDREN) cap = MI_MAX_CHILDREN;
        IUIAutomationElement **next = (IUIAutomationElement **)realloc(v->v, cap * sizeof(*next));
        if (!next) return 0;
        v->v = next;
        v->cap = cap;
    }
    v->v[v->n++] = e;
    return 1;
}

typedef struct {
    IUIAutomation *uia;
    IUIAutomationTreeWalker *walker;
    MiSb *out;
    uint64_t deadline;
    unsigned nodes;
    unsigned items;
    int truncated;
    int popup_init_failed;
} MiWalk;

typedef struct {
    IUIAutomationElement **v;
    size_t n;
    size_t cap;
} MiExpandList;

static int mi_expand_list_push(MiExpandList *l, IUIAutomationElement *e) {
    if (!l || !e) return 0;
    if (l->n >= MI_MAX_EXPANDED) return 0;
    if (l->n == l->cap) {
        size_t cap = l->cap == 0u ? 8u : l->cap * 2u;
        IUIAutomationElement **next = (IUIAutomationElement **)realloc(l->v, cap * sizeof(*next));
        if (!next) return 0;
        l->v = next;
        l->cap = cap;
    }
    IUIAutomationElement_AddRef(e);
    l->v[l->n++] = e;
    return 1;
}

static void mi_expand_list_collapse(MiExpandList *l) {
    if (!l) return;
    for (size_t i = l->n; i > 0u; i--) {
        IUIAutomationElement *e = l->v[i - 1u];
        IUIAutomationExpandCollapsePattern *pat = mi_expand_pattern(e);
        if (pat) {
            enum ExpandCollapseState st = ExpandCollapseState_Collapsed;
            if (SUCCEEDED(IUIAutomationExpandCollapsePattern_get_CurrentExpandCollapseState(pat, &st))
                && (int)st == MI_STATE_EXPANDED) {
                (void)IUIAutomationExpandCollapsePattern_Collapse(pat);
            }
            IUIAutomationExpandCollapsePattern_Release(pat);
        }
        IUIAutomationElement_Release(e);
    }
    free(l->v);
    l->v = NULL;
    l->n = 0u;
    l->cap = 0u;
}

static int mi_walk_budget_ok(const MiWalk *w, unsigned max_nodes) {
    return w && !w->truncated && w->nodes < max_nodes && mi_now_ms() <= w->deadline;
}

static int mi_control_is_wrapper(int ct) {
    return ct == MI_CT_MENU || ct == MI_CT_PANE || ct == MI_CT_GROUP || ct == MI_CT_CUSTOM;
}

// Collect direct menu items under parent, descending only through non-item menu wrappers. Items
// keep their DFS order so the press path uses the exact same index chain.
static void mi_collect_level(MiWalk *w, IUIAutomationElement *parent, MiElems *out, int wrapper_depth,
                             unsigned max_nodes) {
    if (!w || !parent || !out || wrapper_depth > 3) return;
    if (!mi_walk_budget_ok(w, max_nodes) || out->n >= MI_MAX_CHILDREN) {
        w->truncated = 1;
        return;
    }
    IUIAutomationElement *child = NULL;
    if (FAILED(IUIAutomationTreeWalker_GetFirstChildElement(w->walker, parent, &child)) || !child) return;
    while (child) {
        IUIAutomationElement *next = NULL;
        (void)IUIAutomationTreeWalker_GetNextSiblingElement(w->walker, child, &next);
        if (!mi_walk_budget_ok(w, max_nodes) || out->n >= MI_MAX_CHILDREN) {
            w->truncated = 1;
            IUIAutomationElement_Release(child);
            if (next) IUIAutomationElement_Release(next);
            return;
        }
        w->nodes++;
        int ct = 0;
        int have_ct = mi_control_type(child, &ct);
        int taken = 0;
        if (have_ct && ct == MI_CT_MENU_ITEM) {
            char title[MI_TITLE_CAP];
            mi_element_name(child, title, sizeof(title));
            if (title[0] && !mi_is_separator_name(title)) taken = mi_elems_push(out, child);
        } else if (have_ct && mi_control_is_wrapper(ct)) {
            mi_collect_level(w, child, out, wrapper_depth + 1, max_nodes);
        }
        if (!taken) IUIAutomationElement_Release(child);
        child = next;
    }
}

// Emit one menu item and, when it owns a submenu, its descendants. `child_idx` is this item's
// position among its siblings at the current level, matching the press spec chain.
static void mi_walk_item(MiWalk *w, IUIAutomationElement *item, unsigned depth, unsigned child_idx) {
    if (!w || !item || !mi_walk_budget_ok(w, MI_MAX_WALK_NODES)) return;
    if (w->items >= MI_MAX_ITEMS) {
        w->truncated = 1;
        return;
    }
    char title[MI_TITLE_CAP];
    mi_element_name(item, title, sizeof(title));
    if (!title[0] || mi_is_separator_name(title)) return;

    MiElems kids;
    memset(&kids, 0, sizeof(kids));
    mi_collect_level(w, item, &kids, 0, MI_MAX_WALK_NODES);

    IUIAutomationElement *expanded_item = NULL;
    if (kids.n == 0u && mi_can_descend(depth)) {
        IUIAutomationExpandCollapsePattern *pat = mi_expand_pattern(item);
        if (pat) {
            enum ExpandCollapseState st = ExpandCollapseState_Collapsed;
            if (SUCCEEDED(IUIAutomationExpandCollapsePattern_get_CurrentExpandCollapseState(pat, &st))
                && (int)st == MI_STATE_COLLAPSED) {
                if (SUCCEEDED(IUIAutomationExpandCollapsePattern_Expand(pat))) {
                    expanded_item = item;
                    IUIAutomationElement_AddRef(expanded_item);
                    Sleep(4);
                    mi_collect_level(w, item, &kids, 0, MI_MAX_WALK_NODES);
                }
            }
            IUIAutomationExpandCollapsePattern_Release(pat);
        }
    }

    if (kids.n > 0u && mi_can_descend(depth)) {
        mi_sb_addf(w->out, "P\t%u\t%u\t%s\n", depth, child_idx, title);
        for (size_t i = 0u; i < kids.n; i++) {
            if (!mi_walk_budget_ok(w, MI_MAX_WALK_NODES)) break;
            if (w->items >= MI_MAX_ITEMS) {
                w->truncated = 1;
                break;
            }
            mi_walk_item(w, kids.v[i], mi_child_depth(depth), (unsigned)i);
        }
    } else if (kids.n == 0u) {
        unsigned flags = (mi_element_enabled(item) ? 1u : 0u) | (mi_checked(item) ? 2u : 0u);
        char accel[MI_SHORTCUT_CAP];
        mi_element_accel(item, accel, sizeof(accel));
        unsigned mods = accel[0] ? 8u : 0u;
        mi_sb_addf(w->out, "I\t%u\t%u\t%u\t%u\t%s\t%s\n", depth, child_idx, flags, mods, accel, title);
        w->items++;
    }

    if (expanded_item) {
        IUIAutomationExpandCollapsePattern *pat = mi_expand_pattern(expanded_item);
        if (pat) {
            enum ExpandCollapseState st = ExpandCollapseState_Collapsed;
            if (SUCCEEDED(IUIAutomationExpandCollapsePattern_get_CurrentExpandCollapseState(pat, &st))
                && (int)st == MI_STATE_EXPANDED) {
                (void)IUIAutomationExpandCollapsePattern_Collapse(pat);
            }
            IUIAutomationExpandCollapsePattern_Release(pat);
        }
        IUIAutomationElement_Release(expanded_item);
    }
    mi_elems_free(&kids);
}

// Collect every MenuBar under the window (bounded): classic Win32 non-client exposes a one-item
// "System" menu bar beside the app's real menu bar, so stopping at the first one is wrong.
static void mi_find_menu_bars(MiWalk *w, IUIAutomationElement *node, int depth, MiElems *bars) {
    if (!w || !node || !bars || depth > 12 || bars->n >= MI_MAX_MENU_BARS) return;
    if (!mi_walk_budget_ok(w, MI_MAX_WALK_NODES)) return;
    w->nodes++;
    int ct = 0;
    if (mi_control_type(node, &ct) && ct == MI_CT_MENU_BAR) {
        IUIAutomationElement_AddRef(node);
        if (!mi_elems_push(bars, node)) IUIAutomationElement_Release(node);
        return;
    }
    IUIAutomationElement *child = NULL;
    if (FAILED(IUIAutomationTreeWalker_GetFirstChildElement(w->walker, node, &child)) || !child) return;
    while (child) {
        if (bars->n >= MI_MAX_MENU_BARS) {
            IUIAutomationElement_Release(child);
            break;
        }
        IUIAutomationElement *next = NULL;
        (void)IUIAutomationTreeWalker_GetNextSiblingElement(w->walker, child, &next);
        mi_find_menu_bars(w, child, depth + 1, bars);
        IUIAutomationElement_Release(child);
        child = next;
    }
}

// Flatten the top-level items of every usable menu bar. The non-client system menu bar
// (AutomationId "SystemMenuBar", regardless of display language) is skipped; the remaining bars
// keep their UIA order so the same index chain is stable between the walk and the press.
static void mi_top_items(MiWalk *w, MiElems *bars, MiElems *out) {
    if (!w || !bars || !out) return;
    for (size_t b = 0u; b < bars->n && out->n < MI_MAX_CHILDREN; b++) {
        char auto_id[MI_TITLE_CAP];
        mi_element_automation_id(bars->v[b], auto_id, sizeof(auto_id));
        if (mi_is_system_menu_bar(auto_id, NULL, NULL, 0u, 0)) continue;
        MiElems items;
        memset(&items, 0, sizeof(items));
        mi_collect_level(w, bars->v[b], &items, 0, MI_MAX_WALK_NODES);
        int parent_ct = 0;
        if (auto_id[0] == 0 && items.n == 1u && w->walker) {
            IUIAutomationElement *parent = NULL;
            if (SUCCEEDED(IUIAutomationTreeWalker_GetParentElement(w->walker, bars->v[b], &parent)) && parent) {
                (void)mi_control_type(parent, &parent_ct);
                IUIAutomationElement_Release(parent);
            }
        }
        char name[MI_TITLE_CAP];
        char bar_name[MI_TITLE_CAP];
        name[0] = 0;
        bar_name[0] = 0;
        if (auto_id[0] == 0 && items.n == 1u) {
            mi_element_name(items.v[0], name, sizeof(name));
            mi_element_name(bars->v[b], bar_name, sizeof(bar_name));
        }
        if (!mi_is_system_menu_bar(auto_id, bar_name, name, items.n, parent_ct)) {
            for (size_t i = 0u; i < items.n; i++) {
                if (!mi_elems_push(out, items.v[i])) break;
                items.v[i] = NULL;
            }
        }
        mi_elems_free(&items);
    }
}

typedef struct {
    HWND hwnd;
    DWORD pid;
    wchar_t cls[MI_CLASS_CAP];
    wchar_t exe[MI_EXE_CAP];
    char chain[128];
    unsigned chain_idx[MI_MAX_DEPTH + 2u];
    unsigned chain_len;
    char titles[MI_MAX_DEPTH + 2u][MI_TITLE_CAP];
    unsigned title_count;
} MiPressSpec;

// ----- Native Win32 menu tree (classic apps) -----
// GetMenuBarInfo + GetMenuItemInfo read a classic menu tree across processes without opening it.
// Leaf command ids let the press path post exactly the chosen WM_COMMAND after title/state checks.

static int mi_target_still_matches(const MiPressSpec *spec);

typedef struct {
    HMENU menu;
    UINT pos;
    UINT id;
    UINT state;
    UINT type;
    HMENU submenu;
    char title[MI_TITLE_CAP];
    char shortcut[MI_SHORTCUT_CAP];
} MiNativeItem;

static int mi_native_item(HMENU menu, UINT pos, MiNativeItem *out) {
    if (!menu || !out) return 0;
    memset(out, 0, sizeof(*out));
    MENUITEMINFOW mii;
    memset(&mii, 0, sizeof(mii));
    mii.cbSize = sizeof(mii);
    mii.fMask = MIIM_ID | MIIM_SUBMENU | MIIM_STATE | MIIM_FTYPE;
    if (!GetMenuItemInfoW(menu, pos, TRUE, &mii)) return 0;
    out->menu = menu;
    out->pos = pos;
    out->id = mii.wID;
    out->state = mii.fState;
    out->type = mii.fType;
    out->submenu = mii.hSubMenu;
    wchar_t text[MI_TITLE_CAP];
    text[0] = 0;
    if (GetMenuStringW(menu, pos, text, (int)(sizeof(text) / sizeof(text[0])), MF_BYPOSITION) < 0) return 0;
    wchar_t *tab = wcschr(text, L'\t');
    if (tab) {
        *tab = 0;
        mi_utf8_from_wide(tab + 1, out->shortcut, sizeof(out->shortcut));
        mi_clean_field(out->shortcut, sizeof(out->shortcut));
    }
    wchar_t decoded[MI_TITLE_CAP];
    size_t di = 0u;
    for (size_t i = 0u; text[i] && di + 1u < (sizeof(decoded) / sizeof(decoded[0])); i++) {
        if (text[i] == L'&') {
            if (text[i + 1u] == L'&') {
                decoded[di++] = L'&';
                i++;
            }
        } else {
            decoded[di++] = text[i];
        }
    }
    decoded[di] = 0;
    mi_utf8_from_wide(decoded, out->title, sizeof(out->title));
    return 1;
}

// Ask a classic Win32 window to refresh a popup's enabled/checked states (MFC, WinForms MainMenu,
// and similar apps defer updates until WM_INITMENUPOPUP) without hanging on busy or elevated targets.
static void mi_native_init_popup(MiWalk *w, HWND hwnd, HMENU popup, UINT pos) {
    if (!w || !hwnd || !popup || w->popup_init_failed || pos > 0xFFFFu) return;
    unsigned timeout_ms = mi_init_popup_timeout_ms(mi_now_ms(), w->deadline);
    if (timeout_ms == 0u) return;
    DWORD_PTR result = 0;
    if (!SendMessageTimeoutW(hwnd, WM_INITMENUPOPUP, (WPARAM)popup, MAKELPARAM((WORD)pos, 0),
                             SMTO_ABORTIFHUNG | SMTO_BLOCK, (UINT)timeout_ms, &result)) {
        w->popup_init_failed = 1;
    }
}

static int mi_native_walk_level(MiWalk *w, HWND hwnd, HMENU menu, unsigned depth) {
    if (!w || !menu) return 0;
    int count = GetMenuItemCount(menu);
    if (count <= 0) return 0;
    if (count > (int)MI_MAX_CHILDREN) {
        count = (int)MI_MAX_CHILDREN;
        w->truncated = 1;
    }
    int emitted = 0;
    for (int i = 0; i < count; i++) {
        if (!mi_walk_budget_ok(w, MI_MAX_WALK_NODES)) break;
        MiNativeItem it;
        if (!mi_native_item(menu, (UINT)i, &it)) continue;
        if ((it.type & MFT_SEPARATOR) != 0 || it.title[0] == 0) continue;
        emitted++;
        if (it.submenu) {
            if (depth >= MI_MAX_DEPTH) continue;
            mi_native_init_popup(w, hwnd, it.submenu, (UINT)i);
            mi_sb_addf(w->out, "P\t%u\t%d\t%s\n", depth, i, it.title);
            mi_native_walk_level(w, hwnd, it.submenu, depth + 1u);
        } else {
            if (w->items >= MI_MAX_ITEMS) {
                w->truncated = 1;
                break;
            }
            unsigned flags = (!(it.state & MFS_GRAYED) ? 1u : 0u) | ((it.state & MFS_CHECKED) ? 2u : 0u);
            unsigned mods = it.shortcut[0] ? 8u : 0u;
            mi_sb_addf(w->out, "I\t%u\t%d\t%u\t%u\t%s\t%s\n", depth, i, flags, mods, it.shortcut, it.title);
            w->items++;
        }
    }
    return emitted;
}

static int mi_native_enumerate(HWND hwnd, MiWalk *w) {
    if (!hwnd || !w) return 0;
    MENUBARINFO mbi;
    memset(&mbi, 0, sizeof(mbi));
    mbi.cbSize = sizeof(mbi);
    if (!GetMenuBarInfo(hwnd, OBJID_MENU, 0, &mbi) || !mbi.hMenu) return 0;
    if (GetMenuItemCount(mbi.hMenu) <= 0) return 0;
    return mi_native_walk_level(w, hwnd, mbi.hMenu, mi_top_level_depth()) > 0 ? 1 : 0;
}

static int mi_native_find_unique(MiWalk *w, HMENU menu, const char *title, int *pos_out) {
    if (!w || !menu || !title || !pos_out) return 0;
    int count = GetMenuItemCount(menu);
    if (count <= 0) return 0;
    if (count > (int)MI_MAX_CHILDREN) count = (int)MI_MAX_CHILDREN;
    int found = -1;
    int matches = 0;
    for (int i = 0; i < count; i++) {
        if (!mi_walk_budget_ok(w, MI_MAX_PRESS_NODES)) break;
        w->nodes++;
        MiNativeItem it;
        if (!mi_native_item(menu, (UINT)i, &it)) continue;
        if ((it.type & MFT_SEPARATOR) != 0 || it.title[0] == 0) continue;
        if (mi_same_title(it.title, title)) {
            found = i;
            matches++;
        }
    }
    if (matches != 1) return 0;
    *pos_out = found;
    return 1;
}

static int mi_native_resolve(MiWalk *w, HMENU bar, const MiPressSpec *spec, int by_titles, MiNativeItem *out) {
    if (!w || !bar || !spec || !out) return 0;
    HMENU level = bar;
    for (unsigned step = 0u; step < spec->title_count; step++) {
        int pos = -1;
        if (by_titles) {
            if (!mi_native_find_unique(w, level, spec->titles[step], &pos)) return 0;
        } else {
            pos = (int)spec->chain_idx[step];
        }
        MiNativeItem it;
        if (!mi_native_item(level, (UINT)pos, &it)) return 0;
        if ((it.type & MFT_SEPARATOR) != 0 || it.title[0] == 0) return 0;
        if (!mi_same_title(it.title, spec->titles[step])) return 0;
        if (step + 1u == spec->title_count) {
            if (it.submenu || (it.state & MFS_GRAYED) != 0 || it.id == 0u || it.id > 0xFFFFu) return 0;
            *out = it;
            return 1;
        }
        if (!it.submenu) return 0;
        mi_native_init_popup(w, spec->hwnd, it.submenu, (UINT)pos);
        level = it.submenu;
    }
    return 0;
}

static int mi_native_invoke(const MiPressSpec *spec, MiNativeItem *leaf) {
    if (!spec || !leaf) return 0;
    if (leaf->submenu || (leaf->state & MFS_GRAYED) != 0 || (leaf->type & MFT_SEPARATOR) != 0) return 0;
    if (leaf->id == 0u || leaf->id > 0xFFFFu) return 0;
    if (!mi_target_still_matches(spec)) return 0;
    // Read the exact item once more: a dynamic menu may have rebuilt between resolve and press.
    MiNativeItem fresh;
    if (!mi_native_item(leaf->menu, leaf->pos, &fresh)) return 0;
    if (fresh.id != leaf->id || fresh.submenu || (fresh.state & MFS_GRAYED) != 0
        || (fresh.type & MFT_SEPARATOR) != 0 || !mi_same_title(fresh.title, leaf->title)) return 0;
    return PostMessageW(spec->hwnd, WM_COMMAND, MAKEWPARAM((WORD)leaf->id, 0), 0) ? 1 : 0;
}

// ----- MSAA menu tree (classic Win32 apps) -----
// UI Automation exposes a classic Win32 menu bar as top-level items only; the MSAA menu object
// (OBJID_MENU) still carries every popup and leaf, collapsed, with names, roles, states and
// keyboard shortcuts. Use it first and keep UIA for apps that expose only the modern tree.

typedef struct {
    IAccessible *parent;
    VARIANT child;
    char name[MI_TITLE_CAP];
    unsigned flags;
    char accel[MI_SHORTCUT_CAP];
    IAccessible *popup;
} MiAccItem;

typedef struct {
    MiAccItem *v;
    size_t n;
    size_t cap;
} MiAccItems;

static void mi_acc_item_free(MiAccItem *it) {
    if (!it) return;
    if (it->parent) it->parent->lpVtbl->Release(it->parent);
    if (it->popup) it->popup->lpVtbl->Release(it->popup);
    VariantClear(&it->child);
    memset(it, 0, sizeof(*it));
}

static void mi_acc_items_free(MiAccItems *v) {
    if (!v) return;
    for (size_t i = 0u; i < v->n; i++) mi_acc_item_free(&v->v[i]);
    free(v->v);
    v->v = NULL;
    v->n = 0u;
    v->cap = 0u;
}

static int mi_acc_items_push(MiAccItems *v, const MiAccItem *it) {
    if (!v || !it) return 0;
    if (v->n >= MI_MAX_CHILDREN) return 0;
    if (v->n == v->cap) {
        size_t cap = v->cap == 0u ? 16u : v->cap * 2u;
        if (cap > MI_MAX_CHILDREN) cap = MI_MAX_CHILDREN;
        MiAccItem *next = (MiAccItem *)realloc(v->v, cap * sizeof(*next));
        if (!next) return 0;
        v->v = next;
        v->cap = cap;
    }
    v->v[v->n++] = *it;
    return 1;
}

static IAccessible *mi_acc_child_object(IAccessible *acc, const VARIANT *child) {
    if (!acc || !child) return NULL;
    IDispatch *disp = NULL;
    if (FAILED(acc->lpVtbl->get_accChild(acc, *child, &disp)) || !disp) return NULL;
    IAccessible *out = NULL;
    if (FAILED(disp->lpVtbl->QueryInterface(disp, &IID_IAccessible, (void **)&out))) out = NULL;
    disp->lpVtbl->Release(disp);
    return out;
}

static DWORD mi_acc_object_role(IAccessible *acc) {
    if (!acc) return 0u;
    VARIANT self;
    VariantInit(&self);
    self.vt = VT_I4;
    self.lVal = CHILDID_SELF;
    VARIANT role;
    VariantInit(&role);
    DWORD out = 0u;
    if (SUCCEEDED(acc->lpVtbl->get_accRole(acc, self, &role)) && role.vt == VT_I4) out = (DWORD)role.lVal;
    VariantClear(&role);
    return out;
}

// The popup a menu item owns, if any. MSAA returns the item object first and the popup as its one
// MENUPOPUP child; tolerate providers that return the popup directly.
static IAccessible *mi_acc_popup(IAccessible *acc, const VARIANT *child) {
    IAccessible *obj = mi_acc_child_object(acc, child);
    if (!obj) return NULL;
    if (mi_acc_object_role(obj) == ROLE_SYSTEM_MENUPOPUP) return obj;
    long count = 0;
    if (FAILED(obj->lpVtbl->get_accChildCount(obj, &count)) || count <= 0) {
        obj->lpVtbl->Release(obj);
        return NULL;
    }
    if (count > 64) count = 64;
    IAccessible *popup = NULL;
    for (long i = 1; i <= count && !popup; i++) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_I4;
        v.lVal = i;
        VARIANT role;
        VariantInit(&role);
        if (SUCCEEDED(obj->lpVtbl->get_accRole(obj, v, &role)) && role.vt == VT_I4
            && (DWORD)role.lVal == ROLE_SYSTEM_MENUPOPUP) {
            popup = mi_acc_child_object(obj, &v);
        }
        VariantClear(&role);
    }
    obj->lpVtbl->Release(obj);
    return popup;
}

// MSAA reports an access-key mnemonic ("S") when a menu item has no real accelerator; only a chord
// or a named key is a shortcut worth showing.
static int mi_acc_shortcut_is_chord(const char *s) {
    if (!s || s[0] == 0) return 0;
    if (strchr(s, '+') != NULL) return 1;
    return strlen(s) > 1u;
}

// Collect direct MENUITEM children of an MSAA menu container, flattening MENUPOPUP wrappers at the
// same level. Separators (documented role or a dash-only name) are omitted.
static void mi_acc_collect(MiWalk *w, IAccessible *acc, MiAccItems *out, int wrapper_depth) {
    if (!w || !acc || !out || wrapper_depth > 3) return;
    if (!mi_walk_budget_ok(w, MI_MAX_WALK_NODES) || out->n >= MI_MAX_CHILDREN) {
        w->truncated = 1;
        return;
    }
    long count = 0;
    if (FAILED(acc->lpVtbl->get_accChildCount(acc, &count)) || count <= 0) return;
    if (count > 4096) count = 4096;
    for (long i = 1; i <= count; i++) {
        if (!mi_walk_budget_ok(w, MI_MAX_WALK_NODES) || out->n >= MI_MAX_CHILDREN) {
            w->truncated = 1;
            break;
        }
        w->nodes++;
        VARIANT child;
        VariantInit(&child);
        child.vt = VT_I4;
        child.lVal = i;
        VARIANT role;
        VariantInit(&role);
        DWORD role_v = 0u;
        if (SUCCEEDED(acc->lpVtbl->get_accRole(acc, child, &role)) && role.vt == VT_I4) role_v = (DWORD)role.lVal;
        VariantClear(&role);
        if (role_v == ROLE_SYSTEM_MENUPOPUP) {
            IAccessible *sub = mi_acc_child_object(acc, &child);
            if (sub) {
                mi_acc_collect(w, sub, out, wrapper_depth + 1);
                sub->lpVtbl->Release(sub);
            }
            continue;
        }
        if (role_v != ROLE_SYSTEM_MENUITEM) continue;
        char name[MI_TITLE_CAP];
        name[0] = 0;
        BSTR bname = NULL;
        if (SUCCEEDED(acc->lpVtbl->get_accName(acc, child, &bname)) && bname) {
            mi_utf8_from_wide(bname, name, sizeof(name));
            SysFreeString(bname);
        }
        if (!name[0] || mi_is_separator_name(name)) continue;
        VARIANT state;
        VariantInit(&state);
        DWORD state_v = 0u;
        if (SUCCEEDED(acc->lpVtbl->get_accState(acc, child, &state)) && state.vt == VT_I4) {
            state_v = (DWORD)state.lVal;
        }
        VariantClear(&state);
        MiAccItem it;
        memset(&it, 0, sizeof(it));
        memcpy(it.name, name, strlen(name) + 1u);
        it.parent = acc;
        acc->lpVtbl->AddRef(acc);
        it.child = child;
        it.flags = (!(state_v & STATE_SYSTEM_UNAVAILABLE) ? 1u : 0u)
                 | ((state_v & STATE_SYSTEM_CHECKED) ? 2u : 0u);
        BSTR shortcut = NULL;
        if (SUCCEEDED(acc->lpVtbl->get_accKeyboardShortcut(acc, child, &shortcut)) && shortcut) {
            mi_utf8_from_wide(shortcut, it.accel, sizeof(it.accel));
            SysFreeString(shortcut);
            if (!mi_acc_shortcut_is_chord(it.accel)) it.accel[0] = 0;
        }
        it.popup = mi_acc_popup(acc, &child);
        if (!mi_acc_items_push(out, &it)) mi_acc_item_free(&it);
    }
}

static void mi_msaa_walk_level(MiWalk *w, MiAccItems *items, unsigned depth) {
    if (!w || !items) return;
    for (size_t i = 0u; i < items->n; i++) {
        if (!mi_walk_budget_ok(w, MI_MAX_WALK_NODES)) break;
        if (w->items >= MI_MAX_ITEMS) {
            w->truncated = 1;
            break;
        }
        MiAccItem *it = &items->v[i];
        if (it->popup && depth < MI_MAX_DEPTH) {
            MiAccItems kids;
            memset(&kids, 0, sizeof(kids));
            mi_acc_collect(w, it->popup, &kids, 0);
            if (kids.n > 0u) {
                mi_sb_addf(w->out, "P\t%u\t%zu\t%s\n", depth, i, it->name);
                mi_msaa_walk_level(w, &kids, depth + 1u);
                mi_acc_items_free(&kids);
                continue;
            }
            mi_acc_items_free(&kids);
        } else if (it->popup && depth >= MI_MAX_DEPTH) {
            continue;
        }
        unsigned mods = it->accel[0] ? 8u : 0u;
        mi_sb_addf(w->out, "I\t%u\t%zu\t%u\t%u\t%s\t%s\n", depth, i, it->flags, mods, it->accel, it->name);
        w->items++;
    }
}

static int mi_msaa_walk_bar(MiWalk *w, IAccessible *bar) {
    if (!w || !bar) return 0;
    MiAccItems top;
    memset(&top, 0, sizeof(top));
    mi_acc_collect(w, bar, &top, 0);
    for (size_t i = 0u; i < top.n; i++) {
        if (!mi_walk_budget_ok(w, MI_MAX_WALK_NODES)) break;
        MiAccItem *it = &top.v[i];
        if (!it->popup) continue;
        MiAccItems kids;
        memset(&kids, 0, sizeof(kids));
        mi_acc_collect(w, it->popup, &kids, 0);
        if (kids.n > 0u) {
            mi_sb_addf(w->out, "P\t%u\t%zu\t%s\n", mi_top_level_depth(), i, it->name);
            mi_msaa_walk_level(w, &kids, mi_child_depth(mi_top_level_depth()));
        }
        mi_acc_items_free(&kids);
    }
    int used = w->items > 0u ? 1 : 0;
    mi_acc_items_free(&top);
    return used;
}

static int mi_acc_unique_title(MiAccItems *items, const char *title) {
    if (!items || !title) return -1;
    int found = -1;
    int matches = 0;
    for (size_t i = 0u; i < items->n; i++) {
        if (mi_same_title(items->v[i].name, title)) {
            found = (int)i;
            matches++;
        }
    }
    return matches == 1 ? found : -1;
}

static int mi_msaa_resolve(MiWalk *w, IAccessible *bar, const MiPressSpec *spec, int by_titles, MiAccItem *out) {
    if (!w || !bar || !spec || !out) return 0;
    MiAccItems level;
    memset(&level, 0, sizeof(level));
    mi_acc_collect(w, bar, &level, 0);
    for (unsigned step = 0u; step < spec->title_count; step++) {
        if (level.n == 0u) {
            mi_acc_items_free(&level);
            return 0;
        }
        int idx = -1;
        if (by_titles) {
            idx = mi_acc_unique_title(&level, spec->titles[step]);
        } else if (spec->chain_idx[step] < level.n) {
            idx = (int)spec->chain_idx[step];
        }
        if (idx < 0) {
            mi_acc_items_free(&level);
            return 0;
        }
        MiAccItem it = level.v[idx];
        memset(&level.v[idx], 0, sizeof(level.v[idx]));
        mi_acc_items_free(&level);
        if (!mi_same_title(it.name, spec->titles[step])) {
            mi_acc_item_free(&it);
            return 0;
        }
        if (step + 1u == spec->title_count) {
            MiAccItems kids;
            memset(&kids, 0, sizeof(kids));
            if (it.popup) mi_acc_collect(w, it.popup, &kids, 0);
            int leaf = kids.n == 0u;
            mi_acc_items_free(&kids);
            if (!leaf || (it.flags & 1u) == 0u) {
                mi_acc_item_free(&it);
                return 0;
            }
            *out = it;
            return 1;
        }
        if (!it.popup) {
            mi_acc_item_free(&it);
            return 0;
        }
        MiAccItems next;
        memset(&next, 0, sizeof(next));
        mi_acc_collect(w, it.popup, &next, 0);
        mi_acc_item_free(&it);
        level = next;
    }
    mi_acc_items_free(&level);
    return 0;
}

static int mi_msaa_invoke(MiAccItem *leaf) {
    if (!leaf || !leaf->parent) return 0;
    VARIANT self_role;
    VariantInit(&self_role);
    self_role.vt = VT_I4;
    self_role.lVal = CHILDID_SELF;
    VARIANT role;
    VariantInit(&role);
    DWORD role_v = 0u;
    if (SUCCEEDED(leaf->parent->lpVtbl->get_accRole(leaf->parent, leaf->child, &role)) && role.vt == VT_I4) {
        role_v = (DWORD)role.lVal;
    }
    VariantClear(&role);
    if (role_v != ROLE_SYSTEM_MENUITEM) return 0;
    VARIANT state;
    VariantInit(&state);
    DWORD state_v = 0u;
    if (SUCCEEDED(leaf->parent->lpVtbl->get_accState(leaf->parent, leaf->child, &state)) && state.vt == VT_I4) {
        state_v = (DWORD)state.lVal;
    }
    VariantClear(&state);
    if ((state_v & STATE_SYSTEM_UNAVAILABLE) != 0u) return 0;
    BSTR name = NULL;
    if (FAILED(leaf->parent->lpVtbl->get_accName(leaf->parent, leaf->child, &name)) || !name) return 0;
    char current[MI_TITLE_CAP];
    mi_utf8_from_wide(name, current, sizeof(current));
    SysFreeString(name);
    if (!mi_same_title(current, leaf->name)) return 0;
    if (leaf->popup) {
        MiAccItems kids;
        memset(&kids, 0, sizeof(kids));
        MiWalk w;
        memset(&w, 0, sizeof(w));
        w.deadline = mi_now_ms() + MI_PRESS_DEADLINE_MS;
        mi_acc_collect(&w, leaf->popup, &kids, 0);
        int leaf_ok = kids.n == 0u;
        mi_acc_items_free(&kids);
        if (!leaf_ok) return 0;
    }
    return SUCCEEDED(leaf->parent->lpVtbl->accDoDefaultAction(leaf->parent, leaf->child)) ? 1 : 0;
}

static IUIAutomation *mi_uia_create(IUIAutomationTreeWalker **out_walker) {
    if (out_walker) *out_walker = NULL;
    IUIAutomation *uia = NULL;
    IUIAutomation2 *uia2 = NULL;
    if (SUCCEEDED(CoCreateInstance(&CLSID_CUIAutomation8, NULL, CLSCTX_INPROC_SERVER,
                                   &IID_IUIAutomation2, (void **)&uia2)) && uia2) {
        (void)IUIAutomation2_put_ConnectionTimeout(uia2, 500u);
        (void)IUIAutomation2_put_TransactionTimeout(uia2, 500u);
        (void)IUIAutomation2_QueryInterface(uia2, &MI_IID_IUIAUTOMATION, (void **)&uia);
        IUIAutomation2_Release(uia2);
    }
    if (!uia && (FAILED(CoCreateInstance(&MI_CLSID_CUIAUTOMATION, NULL, CLSCTX_INPROC_SERVER,
                                         &MI_IID_IUIAUTOMATION, (void **)&uia)) || !uia)) {
        return NULL;
    }
    if (out_walker) {
        if (FAILED(IUIAutomation_get_ControlViewWalker(uia, out_walker)) || !*out_walker) {
            IUIAutomation_Release(uia);
            return NULL;
        }
    }
    return uia;
}

static int mi_allow_uia_walk(uint64_t seq);

static size_t mi_enumerate(uint64_t seq, HWND target, DWORD pid, const char *bundle, const char *app_name, const char *app_path,
                           char *out, size_t cap) {
    if (!out || cap == 0u) return 0u;
    out[0] = 0;

    char *rows = (char *)malloc(MI_MAX_BYTES);
    if (!rows) return 0u;
    MiSb rs;
    mi_sb_init(&rs, rows, MI_MAX_BYTES);

    MiWalk w;
    memset(&w, 0, sizeof(w));
    w.out = &rs;
    w.deadline = mi_now_ms() + MI_WALK_DEADLINE_MS;

    if (target) {
        HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
        int com = SUCCEEDED(co);
        int used_native = mi_native_enumerate(target, &w);
        int used_msaa = 0;
        IAccessible *msaa_bar = NULL;
        if (!used_native && SUCCEEDED(AccessibleObjectFromWindow(target, OBJID_MENU, &IID_IAccessible,
                                                               (void **)&msaa_bar))
            && msaa_bar) {
            used_msaa = mi_msaa_walk_bar(&w, msaa_bar);
            msaa_bar->lpVtbl->Release(msaa_bar);
        }
        if (!used_native && !used_msaa) {
            if (!mi_allow_uia_walk(seq)) {
                if (com) CoUninitialize();
                free(rows);
                return 0u;
            }
            w.nodes = 0u;
            IUIAutomationTreeWalker *walker = NULL;
            IUIAutomation *uia = mi_uia_create(&walker);
            if (uia && walker) {
                w.uia = uia;
                w.walker = walker;
                IUIAutomationElement *root = NULL;
                if (SUCCEEDED(IUIAutomation_ElementFromHandle(uia, target, &root)) && root) {
                    MiElems bars;
                    memset(&bars, 0, sizeof(bars));
                    mi_find_menu_bars(&w, root, 0, &bars);
                    IUIAutomationElement_Release(root);
                    MiElems top;
                    memset(&top, 0, sizeof(top));
                    mi_top_items(&w, &bars, &top);
                    for (size_t i = 0u; i < top.n; i++) {
                        if (!mi_walk_budget_ok(&w, MI_MAX_WALK_NODES)) break;
                        if (w.items >= MI_MAX_ITEMS) {
                            w.truncated = 1;
                            break;
                        }
                        mi_walk_item(&w, top.v[i], mi_top_level_depth(), (unsigned)i);
                    }
                    mi_elems_free(&top);
                    mi_elems_free(&bars);
                }
                IUIAutomationTreeWalker_Release(walker);
                IUIAutomation_Release(uia);
            }
        }
        if (com) CoUninitialize();
    }

    int truncated = w.truncated || rs.truncated;
    char header[4096];
    int hn = snprintf(header, sizeof(header), "MENU_ITEMS_V1\t%lu\t%s\t%s\t%s\t%d\t%llu\n", (unsigned long)pid, bundle,
                      app_name, app_path, truncated ? 1 : 0, (unsigned long long)seq);
    if (hn <= 0) {
        free(rows);
        return 0u;
    }
    size_t used = (size_t)hn;
    if (used >= cap) used = cap - 1u;
    memcpy(out, header, used);
    size_t room = cap - 1u - used;
    size_t take = rs.len;
    if (take > room) take = room;
    memcpy(out + used, rows, take);
    used += take;
    out[used] = 0;
    free(rows);
    return used;
}

typedef struct {
    HWND hwnd;
    DWORD pid;
    wchar_t cls[MI_CLASS_CAP];
    wchar_t exe[MI_EXE_CAP];
    char bundle[MI_EXE_CAP * 2u];
    char app_name[MI_TITLE_CAP];
    char app_path[MI_EXE_CAP * 2u];
    uint64_t seq;
    uint64_t host;
} MiTargetState;

static SRWLOCK g_mi_lock = SRWLOCK_INIT;
static char g_mi_payload[MI_MAX_BYTES];
static size_t g_mi_payload_len = 0u;
static uint64_t g_mi_seq = 0u;
static MiTargetState g_mi_target;
static int g_mi_target_valid = 0;

// Native and MSAA walks only read menu data. UIA may visibly expand a collapsed submenu,
// so defer that fallback until explicit entry. Entry can promote a still-running walk.
static enum { MI_ACTIVE, MI_PREFETCH, MI_DEFERRED } g_mi_phase;
static int mi_allow_uia_walk(uint64_t seq) {
    AcquireSRWLockExclusive(&g_mi_lock);
    if (seq == g_mi_seq && g_mi_phase == MI_PREFETCH) g_mi_phase = MI_DEFERRED;
    int allow = seq == g_mi_seq && g_mi_phase == MI_ACTIVE;
    ReleaseSRWLockExclusive(&g_mi_lock);
    return allow;
}

typedef struct {
    uint64_t host;
    uint64_t seq;
    HWND hwnd;
    DWORD pid;
    char bundle[MI_EXE_CAP * 2u];
    char app_name[MI_TITLE_CAP];
    char app_path[MI_EXE_CAP * 2u];
} MiWalkJob;

static uint64_t mi_copy_line(const char *line, uint8_t *buf, uint64_t cap) {
    if (!line) return 0u;
    size_t n = strlen(line);
    if (!buf || cap == 0u) return 0u;
    if (n >= (size_t)cap) n = (size_t)cap - 1u;
    memcpy(buf, line, n);
    buf[n] = 0;
    return (uint64_t)n;
}

static void mi_store_payload(uint64_t seq, const char *text, size_t len) {
    if (!text || len == 0u) return;
    if (len >= MI_MAX_BYTES) len = MI_MAX_BYTES - 1u;
    AcquireSRWLockExclusive(&g_mi_lock);
    if (seq == g_mi_seq) {
        memcpy(g_mi_payload, text, len);
        g_mi_payload[len] = 0;
        g_mi_payload_len = len;
    }
    ReleaseSRWLockExclusive(&g_mi_lock);
}

static void mi_clear_target(void) {
    AcquireSRWLockExclusive(&g_mi_lock);
    g_mi_target_valid = 0;
    memset(&g_mi_target, 0, sizeof(g_mi_target));
    g_mi_payload_len = 0u;
    g_mi_seq++;
    ReleaseSRWLockExclusive(&g_mi_lock);
}

static DWORD WINAPI mi_walk_thread(LPVOID param) {
    MiWalkJob *job = (MiWalkJob *)param;
    if (!job) return 0u;
    char *tsv = (char *)malloc(MI_MAX_BYTES);
    if (tsv) {
        size_t n = mi_enumerate(job->seq, job->hwnd, job->pid, job->bundle, job->app_name, job->app_path, tsv, MI_MAX_BYTES);
        if (n > 0u) mi_store_payload(job->seq, tsv, n);
        free(tsv);
        if (!n) { free(job); return 0u; }
    }
    if (job->host != 0u) {
        (void)blood_ui_post_event(job->host, MI_EV_MENU, 0u, MI_MENU_ITEMS_READY, 0);
    }
    free(job);
    return 0u;
}

static uint32_t mi_hash32(const char *s) {
    uint32_t h = 2166136261u;
    if (!s) return h;
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 16777619u;
    }
    return h;
}

static int mi_capture_target(MiTargetState *out) {
    if (!out) return 0;
    uint64_t pid64 = 0u;
    uint64_t hwnd64 = 0u;
    if (!switchblade_win_menu_target(&pid64, &hwnd64)) return 0;
    if (pid64 == 0u || pid64 > 0xFFFFFFFFuLL || hwnd64 == 0u) return 0;
    DWORD pid = (DWORD)pid64;
    if (pid == GetCurrentProcessId()) return 0;
    HWND hwnd = (HWND)(uintptr_t)hwnd64;
    if (!IsWindow(hwnd) || GetAncestor(hwnd, GA_ROOT) != hwnd) return 0;
    // switchblade_win_menu_target unwraps UWP ApplicationFrameWindow to its CoreWindow PID.
    DWORD win_pid = switchblade_win_effective_pid(hwnd);
    if (win_pid != pid || !IsWindowVisible(hwnd)) return 0;

    memset(out, 0, sizeof(*out));
    out->hwnd = hwnd;
    out->pid = pid;
    GetClassNameW(hwnd, out->cls, (int)(sizeof(out->cls) / sizeof(out->cls[0])));

    wchar_t exe[MI_EXE_CAP];
    exe[0] = 0;
    DWORD exe_len = (DWORD)(sizeof(exe) / sizeof(exe[0]));
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc) {
        if (!QueryFullProcessImageNameW(proc, 0, exe, &exe_len)) exe[0] = 0;
        CloseHandle(proc);
    }
    if (exe[0]) {
        wcsncpy(out->exe, exe, MI_EXE_CAP - 1u);
        out->exe[MI_EXE_CAP - 1u] = 0;
    }

    char exe_utf8[MI_EXE_CAP * 2u];
    mi_utf8_from_wide(out->exe, exe_utf8, sizeof(exe_utf8));
    // Bundle key includes the exact top-level window: Windows apps can give different windows
    // different menus even in one process, and a recycled HWND is never a cache hit.
    for (char *p = exe_utf8; *p; p++) *p = (char)tolower((unsigned char)*p);
    // Keep the bundle key short enough for the target reply, and include the exact top-level
    // window because one process can expose different menus on different windows.
    snprintf(out->bundle, sizeof(out->bundle), "win:%lx:%llx:%08x", (unsigned long)pid,
             (unsigned long long)(uintptr_t)hwnd, mi_hash32(exe_utf8));

    if (exe[0]) {
        const wchar_t *base = wcsrchr(exe, L'\\');
        base = base ? base + 1 : exe;
        const wchar_t *dot = wcsrchr(base, L'.');
        size_t n = dot && dot > base ? (size_t)(dot - base) : wcslen(base);
        if (n > 0u && n < 256u) {
            wchar_t stem[256];
            wmemcpy(stem, base, n);
            stem[n] = 0;
            mi_utf8_from_wide(stem, out->app_name, 256u);
        }
        mi_utf8_from_wide(exe, out->app_path, 512u);
    }
    if (out->app_name[0] == 0) {
        wchar_t title[256];
        title[0] = 0;
        GetWindowTextW(hwnd, title, (int)(sizeof(title) / sizeof(title[0])));
        mi_utf8_from_wide(title, out->app_name, 256u);
    }
    if (out->app_name[0] == 0) snprintf(out->app_name, sizeof(out->app_name), "Application");
    return 1;
}

uint64_t switchblade_mac_menu_items_request(uint64_t host, uint64_t reuse, uint64_t prefetch, uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0u) return 0u;
    MiTargetState target;
    if (!mi_capture_target(&target)) {
        mi_clear_target();
        return mi_copy_line("NONE\t0\t\t\t", buf, cap);
    }

    AcquireSRWLockExclusive(&g_mi_lock);
    int adopt = reuse != 0u && reuse == g_mi_seq && g_mi_target_valid &&
                g_mi_target.host == host && strcmp(target.bundle, g_mi_target.bundle) == 0;
    if (!prefetch && g_mi_phase == MI_DEFERRED) adopt = 0;
    if (!adopt) {
        g_mi_seq++;
        g_mi_phase = prefetch ? MI_PREFETCH : MI_ACTIVE;
    } else if (!prefetch) {
        g_mi_phase = MI_ACTIVE;
    }
    target.seq = g_mi_seq;
    target.host = host;
    g_mi_target = target;
    g_mi_target_valid = 1;
    ReleaseSRWLockExclusive(&g_mi_lock);

    char line[MI_EXE_CAP * 3u];
    snprintf(line, sizeof(line), "OK\t%lu\t%s\t%s\t%s\t%llu", (unsigned long)target.pid, target.bundle, target.app_name,
             target.app_path, (unsigned long long)target.seq);
    uint64_t written = mi_copy_line(line, buf, cap);

    if (adopt) return written;
    MiWalkJob *job = (MiWalkJob *)calloc(1u, sizeof(*job));
    if (job) {
        job->host = host;
        job->seq = target.seq;
        job->hwnd = target.hwnd;
        job->pid = target.pid;
        memcpy(job->bundle, target.bundle, sizeof(job->bundle));
        memcpy(job->app_name, target.app_name, sizeof(job->app_name));
        memcpy(job->app_path, target.app_path, sizeof(job->app_path));
        HANDLE th = CreateThread(NULL, 0u, mi_walk_thread, job, 0u, NULL);
        if (th) {
            CloseHandle(th);
        } else {
            char empty[4096];
            int n = snprintf(empty, sizeof(empty), "MENU_ITEMS_V1\t%lu\t%s\t%s\t%s\t0\t%llu\n", (unsigned long)target.pid,
                             target.bundle, target.app_name, target.app_path, (unsigned long long)target.seq);
            if (n > 0) mi_store_payload(target.seq, empty, (size_t)n);
            if (host != 0u) (void)blood_ui_post_event(host, MI_EV_MENU, 0u, MI_MENU_ITEMS_READY, 0);
            free(job);
        }
    } else {
        char empty[4096];
        int n = snprintf(empty, sizeof(empty), "MENU_ITEMS_V1\t%lu\t%s\t%s\t%s\t0\t%llu\n", (unsigned long)target.pid,
                         target.bundle, target.app_name, target.app_path, (unsigned long long)target.seq);
        if (n > 0) mi_store_payload(target.seq, empty, (size_t)n);
        if (host != 0u) (void)blood_ui_post_event(host, MI_EV_MENU, 0u, MI_MENU_ITEMS_READY, 0);
    }
    return written;
}

uint64_t switchblade_mac_menu_items_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0u) return 0u;
    uint64_t n = 0u;
    AcquireSRWLockShared(&g_mi_lock);
    if (g_mi_payload_len > 0u) {
        size_t take = g_mi_payload_len;
        if (take >= (size_t)cap) take = (size_t)cap - 1u;
        memcpy(buf, g_mi_payload, take);
        buf[take] = 0;
        n = (uint64_t)take;
    }
    ReleaseSRWLockShared(&g_mi_lock);
    return n;
}

// ----- Press path -----

static int mi_parse_chain(const char *chain, MiPressSpec *spec) {
    if (!chain || !spec || chain[0] == 0) return 0;
    const char *p = chain;
    unsigned n = 0u;
    while (*p) {
        if (n >= MI_MAX_DEPTH + 2u) return 0;
        const char *start = p;
        unsigned v = 0u;
        while (*p >= '0' && *p <= '9') {
            v = v * 10u + (unsigned)(*p - '0');
            if (v > 100000u) return 0;
            p++;
        }
        if (p == start) return 0;
        spec->chain_idx[n++] = v;
        if (*p == '.') {
            p++;
            if (*p == 0) return 0;
        } else if (*p != 0) {
            return 0;
        }
    }
    spec->chain_len = n;
    return n > 0u;
}

static int mi_parse_spec(const uint8_t *spec_bytes, uint64_t spec_len, MiPressSpec *spec) {
    if (!spec_bytes || spec_len == 0u || !spec || spec_len >= MI_SPEC_CAP) return 0;
    char raw[MI_SPEC_CAP];
    memcpy(raw, spec_bytes, (size_t)spec_len);
    raw[spec_len] = 0;
    memset(spec, 0, sizeof(*spec));
    char *fields[MI_MAX_DEPTH + 3u];
    unsigned count = 0u;
    char *p = raw;
    while (p && count < MI_MAX_DEPTH + 3u) {
        fields[count++] = p;
        char *tab = strchr(p, '\t');
        if (!tab) break;
        *tab = 0;
        p = tab + 1;
    }
    if (count < 3u) return 0;
    unsigned title_count = count - 1u;
    if (title_count < 2u || title_count > MI_MAX_DEPTH + 1u) return 0;
    if (strlen(fields[0]) >= sizeof(spec->chain)) return 0;
    strcpy(spec->chain, fields[0]);
    if (!mi_parse_chain(spec->chain, spec)) return 0;
    if (spec->chain_len != title_count) return 0;
    for (unsigned i = 0u; i < title_count; i++) {
        const char *t = fields[i + 1u];
        if (!t || t[0] == 0 || strlen(t) >= MI_TITLE_CAP) return 0;
        memcpy(spec->titles[i], t, strlen(t) + 1u);
        mi_clean_field(spec->titles[i], MI_TITLE_CAP);
        if (spec->titles[i][0] == 0) return 0;
    }
    spec->title_count = title_count;
    return 1;
}

static int mi_target_still_matches(const MiPressSpec *spec) {
    if (!spec) return 0;
    if (spec->pid == GetCurrentProcessId()) return 0;
    if (!IsWindow(spec->hwnd) || GetAncestor(spec->hwnd, GA_ROOT) != spec->hwnd) return 0;
    DWORD pid = switchblade_win_effective_pid(spec->hwnd);
    if (pid != spec->pid) return 0;
    wchar_t cls[MI_CLASS_CAP];
    cls[0] = 0;
    GetClassNameW(spec->hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0])));
    if (spec->cls[0] && _wcsicmp(cls, spec->cls) != 0) return 0;
    wchar_t exe[MI_EXE_CAP];
    exe[0] = 0;
    DWORD exe_len = (DWORD)(sizeof(exe) / sizeof(exe[0]));
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, spec->pid);
    if (proc) {
        if (!QueryFullProcessImageNameW(proc, 0, exe, &exe_len)) exe[0] = 0;
        CloseHandle(proc);
        if (spec->exe[0] && exe[0] && _wcsicmp(exe, spec->exe) != 0) return 0;
    }
    return 1;
}

static void mi_focus_window(HWND target) {
    if (!target || !IsWindow(target)) return;
    if (GetForegroundWindow() == target) return;
    if (IsIconic(target)) ShowWindowAsync(target, SW_RESTORE);
    SetForegroundWindow(target);
    if (GetForegroundWindow() == target) return;
    HWND fg = GetForegroundWindow();
    DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, NULL) : 0u;
    DWORD my_tid = GetCurrentThreadId();
    if (fg_tid != 0u && fg_tid != my_tid) {
        if (AttachThreadInput(my_tid, fg_tid, TRUE)) {
            SetForegroundWindow(target);
            (void)AttachThreadInput(my_tid, fg_tid, FALSE);
        }
    }
}

static int mi_nav_expand(IUIAutomationElement *e, MiExpandList *expanded) {
    if (!e) return 0;
    IUIAutomationExpandCollapsePattern *pat = mi_expand_pattern(e);
    if (!pat) return 1;
    enum ExpandCollapseState st = ExpandCollapseState_Collapsed;
    int state = SUCCEEDED(IUIAutomationExpandCollapsePattern_get_CurrentExpandCollapseState(pat, &st))
                    ? (int)st
                    : -1;
    int ok = 1;
    if (state == MI_STATE_COLLAPSED) {
        if (SUCCEEDED(IUIAutomationExpandCollapsePattern_Expand(pat))) {
            (void)mi_expand_list_push(expanded, e);
            Sleep(8);
        } else {
            ok = 0;
        }
    }
    IUIAutomationExpandCollapsePattern_Release(pat);
    return ok;
}

// Resolve by the enumerated index chain. The first index selects from the flattened top-level
// items of every usable menu bar; every level's title must match before descending and the leaf
// must still be a leaf. Any shift falls through to the title-path resolver.
static IUIAutomationElement *mi_resolve_indexed(MiWalk *w, const MiElems *top, const MiPressSpec *spec,
                                                MiExpandList *expanded) {
    if (!w || !top || !spec || spec->chain_len < 2u || top->n == 0u) return NULL;
    if (spec->chain_idx[0] >= top->n) return NULL;
    IUIAutomationElement *parent = top->v[spec->chain_idx[0]];
    IUIAutomationElement_AddRef(parent);
    char name[MI_TITLE_CAP];
    mi_element_name(parent, name, sizeof(name));
    if (!mi_same_title(name, spec->titles[0]) || !mi_nav_expand(parent, expanded)) {
        IUIAutomationElement_Release(parent);
        return NULL;
    }
    for (unsigned step = 1u; step < spec->chain_len; step++) {
        MiElems kids;
        memset(&kids, 0, sizeof(kids));
        mi_collect_level(w, parent, &kids, 0, MI_MAX_PRESS_NODES);
        if (spec->chain_idx[step] >= kids.n) {
            mi_elems_free(&kids);
            IUIAutomationElement_Release(parent);
            return NULL;
        }
        IUIAutomationElement *next = kids.v[spec->chain_idx[step]];
        IUIAutomationElement_AddRef(next);
        mi_element_name(next, name, sizeof(name));
        if (!mi_same_title(name, spec->titles[step])) {
            IUIAutomationElement_Release(next);
            mi_elems_free(&kids);
            IUIAutomationElement_Release(parent);
            return NULL;
        }
        mi_elems_free(&kids);
        IUIAutomationElement_Release(parent);
        parent = next;
        if (step + 1u == spec->chain_len) {
            MiElems leaf_kids;
            memset(&leaf_kids, 0, sizeof(leaf_kids));
            mi_collect_level(w, parent, &leaf_kids, 0, MI_MAX_PRESS_NODES);
            int leaf = leaf_kids.n == 0u;
            mi_elems_free(&leaf_kids);
            if (!leaf) {
                IUIAutomationElement_Release(parent);
                return NULL;
            }
            return parent;
        }
        if (!mi_nav_expand(parent, expanded)) {
            IUIAutomationElement_Release(parent);
            return NULL;
        }
    }
    IUIAutomationElement_Release(parent);
    return NULL;
}

// Resolve by exact title path, requiring a unique match at every level. A duplicate title is
// ambiguous and never guessed at, so a stale index cannot invoke the wrong command.
static IUIAutomationElement *mi_resolve_titles(MiWalk *w, const MiElems *top, const MiPressSpec *spec,
                                               MiExpandList *expanded) {
    if (!w || !top || !spec || spec->title_count < 2u || top->n == 0u) return NULL;
    int found = -1;
    int matches = 0;
    for (size_t i = 0u; i < top->n; i++) {
        char name[MI_TITLE_CAP];
        mi_element_name(top->v[i], name, sizeof(name));
        if (mi_same_title(name, spec->titles[0])) {
            found = (int)i;
            matches++;
        }
    }
    if (matches != 1 || found < 0) return NULL;
    IUIAutomationElement *parent = top->v[found];
    IUIAutomationElement_AddRef(parent);
    if (!mi_nav_expand(parent, expanded)) {
        IUIAutomationElement_Release(parent);
        return NULL;
    }
    for (unsigned step = 1u; step < spec->title_count; step++) {
        MiElems kids;
        memset(&kids, 0, sizeof(kids));
        mi_collect_level(w, parent, &kids, 0, MI_MAX_PRESS_NODES);
        found = -1;
        matches = 0;
        for (size_t i = 0u; i < kids.n; i++) {
            char name[MI_TITLE_CAP];
            mi_element_name(kids.v[i], name, sizeof(name));
            if (mi_same_title(name, spec->titles[step])) {
                found = (int)i;
                matches++;
            }
        }
        if (matches != 1 || found < 0) {
            mi_elems_free(&kids);
            IUIAutomationElement_Release(parent);
            return NULL;
        }
        IUIAutomationElement *next = kids.v[found];
        IUIAutomationElement_AddRef(next);
        mi_elems_free(&kids);
        IUIAutomationElement_Release(parent);
        parent = next;
        if (step + 1u == spec->title_count) {
            MiElems leaf_kids;
            memset(&leaf_kids, 0, sizeof(leaf_kids));
            mi_collect_level(w, parent, &leaf_kids, 0, MI_MAX_PRESS_NODES);
            int leaf = leaf_kids.n == 0u;
            mi_elems_free(&leaf_kids);
            if (!leaf) {
                IUIAutomationElement_Release(parent);
                return NULL;
            }
            return parent;
        }
        if (!mi_nav_expand(parent, expanded)) {
            IUIAutomationElement_Release(parent);
            return NULL;
        }
    }
    IUIAutomationElement_Release(parent);
    return NULL;
}

static int mi_invoke_leaf(IUIAutomationElement *leaf, const char *wanted_title) {
    if (!leaf) return 0;
    int ct = 0;
    if (!mi_control_type(leaf, &ct) || ct != MI_CT_MENU_ITEM) return 0;
    char name[MI_TITLE_CAP];
    mi_element_name(leaf, name, sizeof(name));
    if (!mi_same_title(name, wanted_title)) return 0;
    if (!mi_element_enabled(leaf)) return 0;

    IUnknown *unk = mi_get_pattern(leaf, MI_PAT_INVOKE);
    if (unk) {
        IUIAutomationInvokePattern *inv = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface(unk, &MI_IID_INVOKE, (void **)&inv))) {
            HRESULT hr = IUIAutomationInvokePattern_Invoke(inv);
            IUIAutomationInvokePattern_Release(inv);
            IUnknown_Release(unk);
            if (SUCCEEDED(hr)) return 1;
        } else {
            IUnknown_Release(unk);
        }
    }

    unk = mi_get_pattern(leaf, MI_PAT_LEGACY);
    if (unk) {
        IUIAutomationLegacyIAccessiblePattern *legacy = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface(unk, &MI_IID_LEGACY, (void **)&legacy))) {
            HRESULT hr = IUIAutomationLegacyIAccessiblePattern_DoDefaultAction(legacy);
            IUIAutomationLegacyIAccessiblePattern_Release(legacy);
            IUnknown_Release(unk);
            if (SUCCEEDED(hr)) return 1;
        } else {
            IUnknown_Release(unk);
        }
    }
    return 0;
}

static uint64_t mi_press_resolve(const MiPressSpec *spec) {
    if (!spec) return 0u;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int com = SUCCEEDED(co);

    // Classic Win32 apps: the native menu tree exposes the exact leaf command id without opening
    // the menu. Resolve by index with title checks first, then a unique title path, and post only
    // that verified WM_COMMAND. If a leaf resolved, never retry through another API.
    MENUBARINFO native_bar;
    memset(&native_bar, 0, sizeof(native_bar));
    native_bar.cbSize = sizeof(native_bar);
    if (GetMenuBarInfo(spec->hwnd, OBJID_MENU, 0, &native_bar) && native_bar.hMenu
        && GetMenuItemCount(native_bar.hMenu) > 0) {
        MiWalk nw;
        memset(&nw, 0, sizeof(nw));
        nw.deadline = mi_now_ms() + MI_PRESS_DEADLINE_MS;
        MiNativeItem leaf;
        memset(&leaf, 0, sizeof(leaf));
        int resolved = mi_native_resolve(&nw, native_bar.hMenu, spec, 0, &leaf);
        if (!resolved) {
            nw.truncated = 0;
            nw.nodes = 0u;
            nw.deadline = mi_now_ms() + MI_PRESS_DEADLINE_MS;
            resolved = mi_native_resolve(&nw, native_bar.hMenu, spec, 1, &leaf);
        }
        if (resolved) {
            uint64_t native_result = mi_native_invoke(spec, &leaf) ? 1u : 0u;
            if (com) CoUninitialize();
            return native_result;
        }
    }

    // Apps without a native menu bar: MSAA still knows the collapsed popup tree for many of them.
    IAccessible *msaa_bar = NULL;
    if (SUCCEEDED(AccessibleObjectFromWindow(spec->hwnd, OBJID_MENU, &IID_IAccessible, (void **)&msaa_bar))
        && msaa_bar) {
        MiWalk mw;
        memset(&mw, 0, sizeof(mw));
        mw.deadline = mi_now_ms() + MI_PRESS_DEADLINE_MS;
        MiAccItem leaf;
        memset(&leaf, 0, sizeof(leaf));
        int resolved = mi_msaa_resolve(&mw, msaa_bar, spec, 0, &leaf);
        if (!resolved) {
            mw.truncated = 0;
            mw.nodes = 0u;
            mw.deadline = mi_now_ms() + MI_PRESS_DEADLINE_MS;
            resolved = mi_msaa_resolve(&mw, msaa_bar, spec, 1, &leaf);
        }
        if (resolved) {
            uint64_t msaa_result = mi_msaa_invoke(&leaf) ? 1u : 0u;
            mi_acc_item_free(&leaf);
            msaa_bar->lpVtbl->Release(msaa_bar);
            if (com) CoUninitialize();
            return msaa_result;
        }
        msaa_bar->lpVtbl->Release(msaa_bar);
    }

    IUIAutomationTreeWalker *walker = NULL;
    IUIAutomation *uia = mi_uia_create(&walker);
    uint64_t result = 0u;
    if (uia && walker) {
        IUIAutomationElement *root = NULL;
        if (SUCCEEDED(IUIAutomation_ElementFromHandle(uia, spec->hwnd, &root)) && root) {
            MiWalk w;
            memset(&w, 0, sizeof(w));
            w.uia = uia;
            w.walker = walker;
            w.deadline = mi_now_ms() + MI_PRESS_DEADLINE_MS;
            MiElems bars;
            memset(&bars, 0, sizeof(bars));
            mi_find_menu_bars(&w, root, 0, &bars);
            IUIAutomationElement_Release(root);
            MiElems top;
            memset(&top, 0, sizeof(top));
            mi_top_items(&w, &bars, &top);
            if (top.n > 0u) {
                MiExpandList expanded;
                memset(&expanded, 0, sizeof(expanded));
                IUIAutomationElement *leaf = mi_resolve_indexed(&w, &top, spec, &expanded);
                if (!leaf) {
                    mi_expand_list_collapse(&expanded);
                    memset(&expanded, 0, sizeof(expanded));
                    leaf = mi_resolve_titles(&w, &top, spec, &expanded);
                }
                if (leaf) {
                    result = mi_invoke_leaf(leaf, spec->titles[spec->title_count - 1u]) ? 1u : 0u;
                    IUIAutomationElement_Release(leaf);
                }
                mi_expand_list_collapse(&expanded);
            }
            mi_elems_free(&top);
            mi_elems_free(&bars);
        }
        IUIAutomationTreeWalker_Release(walker);
        IUIAutomation_Release(uia);
    }
    if (com) CoUninitialize();
    return result;
}

static DWORD WINAPI mi_press_thread(LPVOID param) {
    MiPressSpec *spec = (MiPressSpec *)param;
    if (!spec) return 0u;
    Sleep(MI_PRESS_DELAY_MS);
    if (!mi_target_still_matches(spec)) {
        free(spec);
        return 0u;
    }
    HWND fg = GetForegroundWindow();
    if (fg && fg != spec->hwnd) {
        DWORD fg_pid = 0u;
        (void)GetWindowThreadProcessId(fg, &fg_pid);
        // If the user switched to another application while the panel was hiding, never steal
        // focus or press a menu item they did not choose.
        if (fg_pid != 0u && fg_pid != GetCurrentProcessId()) {
            free(spec);
            return 0u;
        }
    }
    if (fg != spec->hwnd) {
        mi_focus_window(spec->hwnd);
        Sleep(MI_FOCUS_GRACE_MS);
    }
    if (GetForegroundWindow() != spec->hwnd || !mi_target_still_matches(spec)) {
        free(spec);
        return 0u;
    }
    (void)mi_press_resolve(spec);
    free(spec);
    return 0u;
}

static int mi_snapshot_target(MiTargetState *out) {
    if (!out) return 0;
    AcquireSRWLockShared(&g_mi_lock);
    int valid = g_mi_target_valid;
    if (valid) *out = g_mi_target;
    ReleaseSRWLockShared(&g_mi_lock);
    return valid;
}

uint64_t switchblade_mac_menu_items_press(uint64_t host, uint64_t pid, const uint8_t *spec_bytes, uint64_t spec_len) {
    (void)host;
    if (pid == 0u || pid > 0xFFFFFFFFuLL || !spec_bytes || spec_len == 0u) return 0u;
    MiPressSpec parsed;
    if (!mi_parse_spec(spec_bytes, spec_len, &parsed)) return 0u;
    MiTargetState target;
    if (!mi_snapshot_target(&target)) return 0u;
    if (target.pid != (DWORD)pid || target.hwnd == 0u) return 0u;
    MiPressSpec spec;
    memset(&spec, 0, sizeof(spec));
    spec.hwnd = target.hwnd;
    spec.pid = target.pid;
    memcpy(spec.cls, target.cls, sizeof(spec.cls));
    memcpy(spec.exe, target.exe, sizeof(spec.exe));
    memcpy(spec.chain, parsed.chain, sizeof(spec.chain));
    memcpy(spec.chain_idx, parsed.chain_idx, sizeof(spec.chain_idx));
    spec.chain_len = parsed.chain_len;
    memcpy(spec.titles, parsed.titles, sizeof(spec.titles));
    spec.title_count = parsed.title_count;
    if (!mi_target_still_matches(&spec)) return 0u;

    MiPressSpec *job = (MiPressSpec *)malloc(sizeof(*job));
    if (!job) return 0u;
    *job = spec;
    HANDLE th = CreateThread(NULL, 0u, mi_press_thread, job, 0u, NULL);
    if (!th) {
        free(job);
        return 0u;
    }
    CloseHandle(th);
    return 1u;
}