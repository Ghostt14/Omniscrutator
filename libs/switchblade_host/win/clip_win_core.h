// Pure Windows clipboard read-policy helpers (strict history/background reads vs explicit Ctrl+V paste).
// No Win32 headers so unit tests run on any host.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline char sb_win_clip_ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static inline bool sb_win_clip_ascii_ieq(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (sb_win_clip_ascii_lower(*a) != sb_win_clip_ascii_lower(*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static inline bool sb_win_clip_ascii_istarts_with(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (*s == '\0') return false;
        if (sb_win_clip_ascii_lower(*s) != sb_win_clip_ascii_lower(*prefix)) return false;
        s++;
        prefix++;
    }
    return true;
}

// Registered clipboard format names blocked even on explicit user Ctrl+V into Switchblade's own
// fields. Mirrors g2_pasteboard_type_blocks_paste in libs/switchblade_host/mac/switchblade_mac_util.h
// for concealed, restored, and password-manager markers (case-insensitive ASCII).
static inline bool sb_win_clip_format_blocks_paste(const char *name) {
    if (!name || !name[0]) return false;
    return sb_win_clip_ascii_ieq(name, "org.nspasteboard.ConcealedType")
        || sb_win_clip_ascii_ieq(name, "org.nspasteboard.RestoredType")
        || sb_win_clip_ascii_ieq(name, "org.keepassxc.ClipboardEntry")
        || sb_win_clip_ascii_ieq(name, "com.agilebits.onepassword")
        || sb_win_clip_ascii_istarts_with(name, "com.agilebits.onepassword.")
        || sb_win_clip_ascii_istarts_with(name, "com.lastpass.");
}

// Registered clipboard format names that opt out of clipboard history and background reads, while
// remaining allowed on explicit user Ctrl+V when no paste-blocking marker or password-manager owner
// is present (for example, transient pastes from dictation and text-expander apps).
static inline bool sb_win_clip_format_excludes_monitor(const char *name) {
    if (!name || !name[0]) return false;
    return sb_win_clip_ascii_ieq(name, "ExcludeClipboardContentFromMonitorProcessing")
        || sb_win_clip_ascii_ieq(name, "Clipboard Viewer Ignore")
        || sb_win_clip_ascii_ieq(name, "org.nspasteboard.TransientType");
}

typedef struct {
    bool has_paste_block_format;
    bool has_monitor_exclude_format;
    bool history_allows;
    bool owner_is_self;
    bool owner_is_password_manager;
} SbWinClipSignals;

// Returns true when a clipboard read must be refused.
// - Strict reads (for_paste == false) refuse paste-blocking formats, monitor-exclusion formats,
//   CanIncludeInClipboardHistory == 0 (or malformed/unreadable), and foreign password-manager owners.
// - Explicit user paste (for_paste == true) allows monitor-exclusion / transient formats and
//   CanIncludeInClipboardHistory == 0, while still refusing paste-blocking formats (even when owned
//   by the current process, so Switchblade's own secret writes stay blocked) and foreign
//   password-manager owners.
static inline bool sb_win_clip_should_block(SbWinClipSignals s, bool for_paste) {
    if (s.has_paste_block_format) return true;
    if (!for_paste) {
        if (s.has_monitor_exclude_format) return true;
        if (!s.history_allows) return true;
    }
    if (!s.owner_is_self && s.owner_is_password_manager) return true;
    return false;
}

// ----------------------------------------------------------------------------
// CF_HTML ("HTML Format") header detection and UTF-8 fragment wrapping
// ----------------------------------------------------------------------------

#define SB_WIN_CF_HTML_HEADER_LEN 105u
#define SB_WIN_CF_HTML_PREFIX     "<html><body><!--StartFragment-->"
#define SB_WIN_CF_HTML_PREFIX_LEN 32u
#define SB_WIN_CF_HTML_SUFFIX     "<!--EndFragment--></body></html>"
#define SB_WIN_CF_HTML_SUFFIX_LEN 32u
#define SB_WIN_CF_HTML_OVERHEAD   \
    (SB_WIN_CF_HTML_HEADER_LEN + SB_WIN_CF_HTML_PREFIX_LEN + SB_WIN_CF_HTML_SUFFIX_LEN)
#define SB_WIN_CF_HTML_MAX_OFFSET 9999999999uLL

// True when `data[0..len)` already starts with a Windows CF_HTML description header
// ("Version:" on line 1 plus a StartHTML:/StartFragment: field before any '<').
static inline bool sb_win_clip_has_cf_html_header(const uint8_t *data, size_t len) {
    if (!data || len < 8u || memcmp(data, "Version:", 8u) != 0) return false;
    size_t scan = len < 1024u ? len : 1024u;
    for (size_t i = 8u; i < scan; i++) {
        uint8_t c = data[i];
        if (c == '<') break;
        if (c == '\n' || c == '\r') {
            size_t rem = scan - (i + 1u);
            if (rem >= 10u && memcmp(data + i + 1u, "StartHTML:", 10u) == 0) return true;
            if (rem >= 14u && memcmp(data + i + 1u, "StartFragment:", 14u) == 0) return true;
        }
    }
    return false;
}

// Exact payload byte length (excluding trailing NUL) of a wrapped CF_HTML fragment,
// or 0 when `frag_len` is 0 or would exceed 10-digit decimal byte offsets / SIZE_MAX.
static inline size_t sb_win_clip_cf_html_size(size_t frag_len) {
    if (frag_len == 0u) return 0u;
    if (frag_len > SIZE_MAX - SB_WIN_CF_HTML_OVERHEAD - 1u) return 0u;
    size_t total = frag_len + SB_WIN_CF_HTML_OVERHEAD;
    if ((uint64_t)total > SB_WIN_CF_HTML_MAX_OFFSET) return 0u;
    return total;
}

static inline void sb_win_clip_write_u10(uint8_t *dst, size_t value) {
    for (size_t i = 10u; i > 0u; i--) {
        dst[i - 1u] = (uint8_t)('0' + (value % 10u));
        value /= 10u;
    }
}

// Wrap a bare UTF-8 HTML fragment `frag[0..frag_len)` in a standard CF_HTML header with
// 10-digit zero-padded byte offsets and StartFragment/EndFragment markers, followed by a
// trailing NUL byte. `out_cap` must be at least `sb_win_clip_cf_html_size(frag_len) + 1`.
// Returns the payload byte length (excluding the trailing NUL), or 0 on invalid input.
static inline size_t sb_win_clip_format_cf_html(
    const uint8_t *frag, size_t frag_len, uint8_t *out, size_t out_cap
) {
    if (!frag || !out) return 0u;
    size_t total = sb_win_clip_cf_html_size(frag_len);
    if (total == 0u || out_cap < total + 1u) return 0u;

    const size_t start_html = SB_WIN_CF_HTML_HEADER_LEN;
    const size_t start_frag = start_html + SB_WIN_CF_HTML_PREFIX_LEN;
    const size_t end_frag = start_frag + frag_len;
    const size_t end_html = end_frag + SB_WIN_CF_HTML_SUFFIX_LEN;

    size_t pos = 0u;
    memcpy(out + pos, "Version:0.9\r\n", 13u); pos += 13u;
    memcpy(out + pos, "StartHTML:", 10u); pos += 10u;
    sb_win_clip_write_u10(out + pos, start_html); pos += 10u;
    memcpy(out + pos, "\r\nEndHTML:", 10u); pos += 10u;
    sb_win_clip_write_u10(out + pos, end_html); pos += 10u;
    memcpy(out + pos, "\r\nStartFragment:", 16u); pos += 16u;
    sb_win_clip_write_u10(out + pos, start_frag); pos += 10u;
    memcpy(out + pos, "\r\nEndFragment:", 14u); pos += 14u;
    sb_win_clip_write_u10(out + pos, end_frag); pos += 10u;
    memcpy(out + pos, "\r\n", 2u); pos += 2u;

    memcpy(out + pos, SB_WIN_CF_HTML_PREFIX, SB_WIN_CF_HTML_PREFIX_LEN);
    pos += SB_WIN_CF_HTML_PREFIX_LEN;
    memcpy(out + pos, frag, frag_len);
    pos += frag_len;
    memcpy(out + pos, SB_WIN_CF_HTML_SUFFIX, SB_WIN_CF_HTML_SUFFIX_LEN);
    pos += SB_WIN_CF_HTML_SUFFIX_LEN;
    out[pos] = 0u;
    return pos;
}
