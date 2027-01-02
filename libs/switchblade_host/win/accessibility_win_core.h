// Pure, OS-independent helpers for accessibility_win.c: locale-independent browser
// tab close-button matching (#1340). No Win32 headers.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

static inline wchar_t sb_ax_ascii_lower(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? (wchar_t)(c + (L'a' - L'A')) : c;
}

static inline bool sb_ax_eq_ascii_ci(const wchar_t *a, const wchar_t *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (sb_ax_ascii_lower(*a) != sb_ax_ascii_lower(*b)) return false;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static inline bool sb_ax_has_token_ascii_ci(const wchar_t *list, const wchar_t *tok) {
    if (!list || !tok || !tok[0]) return false;
    size_t tlen = wcslen(tok);
    const wchar_t *p = list;
    while (*p) {
        while (*p == L' ' || *p == L'\t' || *p == L'\r' || *p == L'\n') p++;
        const wchar_t *start = p;
        while (*p && *p != L' ' && *p != L'\t' && *p != L'\r' && *p != L'\n') p++;
        size_t len = (size_t)(p - start);
        if (len == tlen) {
            bool eq = true;
            for (size_t i = 0u; i < len; i++) {
                if (sb_ax_ascii_lower(start[i]) != sb_ax_ascii_lower(tok[i])) {
                    eq = false;
                    break;
                }
            }
            if (eq) return true;
        }
    }
    return false;
}

// True when a UIA Button child of a browser TabItem is that tab's close button.
// Checks language-independent UIA ClassName and AutomationId first (Chromium exposes
// "TabCloseButton"; Firefox exposes "tab-close-button"), then falls back to exact
// localized "Close" / "Close tab" names for browsers that omit class metadata.
// Never accepts an arbitrary button child, since a pinned tab playing audio exposes
// only its mute/alert button (e.g. "AlertIndicatorButton").
static inline bool sb_tab_is_close_button(
    const wchar_t *class_name, const wchar_t *automation_id, const wchar_t *name
) {
    if (class_name && class_name[0]) {
        if (sb_ax_eq_ascii_ci(class_name, L"AlertIndicatorButton") ||
            sb_ax_has_token_ascii_ci(class_name, L"tab-icon-sound")) {
            return false;
        }
        if (sb_ax_eq_ascii_ci(class_name, L"TabCloseButton") ||
            sb_ax_has_token_ascii_ci(class_name, L"tab-close-button")) {
            return true;
        }
    }
    if (automation_id && automation_id[0]) {
        if (sb_ax_eq_ascii_ci(automation_id, L"TabCloseButton") ||
            sb_ax_eq_ascii_ci(automation_id, L"CloseTabButton") ||
            sb_ax_eq_ascii_ci(automation_id, L"CloseButton") ||
            sb_ax_eq_ascii_ci(automation_id, L"tab-close-button")) {
            return true;
        }
    }
    if (!name || !name[0]) return false;

    static const wchar_t *const k_close_names[] = {
        L"Close", L"Close tab",
        L"Schlie\u00dfen", L"Tab schlie\u00dfen",
        L"Fermer", L"Fermer l'onglet", L"Fermer l\u2019onglet",
        L"Cerrar", L"Cerrar pesta\u00f1a",
        L"Fechar", L"Fechar guia", L"Fechar separador",
        L"Chiudi", L"Chiudi scheda",
        L"Sluiten", L"Tabblad sluiten",
        L"Zamknij", L"Zamknij kart\u0119",
        L"\u0417\u0430\u043a\u0440\u044b\u0442\u044c",
        L"\u0417\u0430\u043a\u0440\u044b\u0442\u044c \u0432\u043a\u043b\u0430\u0434\u043a\u0443",
        L"\u0417\u0430\u043a\u0440\u0438\u0442\u0438",
        L"\u0417\u0430\u043a\u0440\u0438\u0442\u0438 \u0432\u043a\u043b\u0430\u0434\u043a\u0443",
        L"\u9589\u3058\u308b", L"\u30bf\u30d6\u3092\u9589\u3058\u308b",
        L"\ub2eb\uae30", L"\ud0ed \ub2eb\uae30",
        L"\u5173\u95ed", L"\u5173\u95ed\u6807\u7b7e\u9875",
        L"\u95dc\u9589", L"\u95dc\u9589\u5206\u9801",
        L"Kapat", L"Sekmeyi kapat",
        L"St\u00e4ng", L"St\u00e4ng flik",
        L"Lukk", L"Lukk fane",
        L"Luk", L"Luk fane",
        L"Sulje", L"Sulje v\u00e4lilehti",
        L"Zav\u0159\u00edt", L"Zav\u0159\u00edt kartu",
        L"Bez\u00e1r\u00e1s", L"Lap bez\u00e1r\u00e1sa",
        L"\u00cenchide", L"\u00cenchide fila",
        L"\u039a\u03bb\u03b5\u03af\u03c3\u03b9\u03bc\u03bf",
        L"\u039a\u03bb\u03b5\u03af\u03c3\u03b9\u03bc\u03bf \u03ba\u03b1\u03c1\u03c4\u03ad\u03bb\u03b1\u03c2",
        L"\u0625\u063a\u0644\u0627\u0642",
        L"\u0625\u063a\u0644\u0627\u0642 \u0639\u0644\u0627\u0645\u0629 \u0627\u0644\u062a\u0628\u0648\u064a\u0628",
        L"\u05e1\u05d2\u05d9\u05e8\u05d4", L"\u05e1\u05d2\u05d5\u05e8",
        L"\u05e1\u05d2\u05d5\u05e8 \u05db\u05e8\u05d8\u05d9\u05e1\u05d9\u05d9\u05d4",
        L"\u05e1\u05d2\u05d9\u05e8\u05ea \u05d4\u05db\u05e8\u05d8\u05d9\u05e1\u05d9\u05d9\u05d4",
        L"\u092c\u0902\u0926 \u0915\u0930\u0947\u0902",
        L"\u091f\u0948\u092c \u092c\u0902\u0926 \u0915\u0930\u0947\u0902",
        L"\u0e1b\u0e34\u0e14", L"\u0e1b\u0e34\u0e14\u0e41\u0e17\u0e47\u0e1a",
        L"\u0110\u00f3ng", L"\u0110\u00f3ng th\u1ebb",
        L"Tutup", L"Tutup tab",
    };
    for (size_t i = 0u; i < sizeof(k_close_names) / sizeof(k_close_names[0]); i++) {
        if (sb_ax_eq_ascii_ci(name, k_close_names[i])) return true;
    }
    return false;
}

typedef enum {
    SB_AX_READ_NONE = 0,
    SB_AX_READ_CACHED = 1,
    SB_AX_READ_LIVE = 2,
} SbAxReadMode;

typedef struct {
    bool has_panel;
    bool panel_visible;
    bool has_cached;
    uintptr_t panel_hwnd;
    uintptr_t fg_hwnd;
    uint32_t fg_pid;
    uint32_t self_pid;
    uintptr_t cached_hwnd;
    uint32_t cached_pid;
} SbAxReadState;

// Decide whether switchblade_mac_ax_read_context returns the cached selection
// snapshot, reads live foreground app metadata, or fails closed. While the
// panel is hidden, never return a stale snapshot from another window or process
// (or when no foreign window is in the foreground).
static inline SbAxReadMode sb_ax_read_mode(SbAxReadState s) {
    if (!s.has_panel) return SB_AX_READ_NONE;
    if (s.panel_visible) return s.has_cached ? SB_AX_READ_CACHED : SB_AX_READ_NONE;
    if (s.fg_hwnd == 0u || s.fg_hwnd == s.panel_hwnd ||
        s.fg_pid == 0u || s.fg_pid == s.self_pid) {
        return SB_AX_READ_NONE;
    }
    if (s.has_cached && s.fg_hwnd == s.cached_hwnd && s.fg_pid == s.cached_pid) {
        return SB_AX_READ_CACHED;
    }
    return SB_AX_READ_LIVE;
}
