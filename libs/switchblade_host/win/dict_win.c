// Windows Dictionary + Thesaurus + Etymology engine:
// 30-day offline disk cache (%LOCALAPPDATA%\Switchblade\dict\<slug>.tsv) + WinHTTP
// (dictionaryapi.dev definitions, Datamuse ml synonyms, en.wiktionary.org etymology) ->
// DICT_V1 TSV. Mirrors libs/gui2/linux/dict_linux.c without curl: slow work runs on a
// worker thread and wakes the UI through MENU_DICT_READY.
//
// Privacy: a word leaves the machine only after the user asks to look it up in Dictionary
// mode (or the explicit define/syn/etym Root trigger); this file never observes keystrokes.
// Cache files are written through switchblade_mac_write_private_file, so the directory and
// file carry the same owner-only DACL as Switchblade's other private state (the Linux 0600
// equivalent).
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <winhttp.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "dict_win_core.h"

#define DICT_EV_MENU 9u
#define DICT_MENU_READY 309
#define DICT_WORD_CAP 96
#define DICT_SLUG_CAP 256
#define DICT_TSV_CAP 65536
#define DICT_CACHE_TTL_SEC 2592000ull // 30 days, like dict_linux.c
#define DICT_MEM_RING 32
#define DICT_MAX_DEFS 8
#define DICT_MAX_SYNS 18
#define DICT_MAX_SUGGESTS 5
#define DICT_HTTP_MAX_DEF (96u * 1024u)
#define DICT_HTTP_MAX_SYN (32u * 1024u)
#define DICT_HTTP_MAX_WIK (96u * 1024u)
#define DICT_HTTP_MAX_SUG (16u * 1024u)
#define DICT_SOURCE "Wiktionary · Datamuse"

extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
extern uint64_t switchblade_mac_write_private_file(const uint8_t *path, uint64_t path_len,
                                                   const uint8_t *data, uint64_t data_len);

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    bool   overflow;
} DictBuf;

static SRWLOCK g_dict_mu = SRWLOCK_INIT;
static uint64_t g_dict_seq = 0;
static char     g_dict_tsv[DICT_TSV_CAP];
static size_t   g_dict_len = 0;

typedef struct {
    char   key[DICT_WORD_CAP];
    char  *tsv;
    size_t len;
} DictMemSlot;

static DictMemSlot g_dict_mem[DICT_MEM_RING];
static int         g_dict_mem_next = 0;

static size_t dict_utf8_floor(const char *s, size_t len, size_t max_len) {
    if (!s || len == 0 || max_len == 0) return 0;
    if (max_len >= len) return len;
    size_t n = max_len;
    while (n > 0 && ((unsigned char)s[n] & 0xC0u) == 0x80u) n--;
    return n;
}

static void dict_clean_field(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    dst[0] = 0;
    if (!src) return;
    size_t o = 0;
    bool prev_sp = true;
    for (const unsigned char *p = (const unsigned char *)src; *p && o + 1 < cap; p++) {
        unsigned char c = *p;
        if (c == '\t' || c == '\r' || c == '\n' || c < 0x20u || c == 0x7Fu) c = ' ';
        if (c == ' ') {
            if (!prev_sp) dst[o++] = ' ';
            prev_sp = true;
        } else {
            dst[o++] = (char)c;
            prev_sp = false;
        }
    }
    while (o > 0 && dst[o - 1] == ' ') o--;
    dst[o] = 0;
}

static bool dict_cache_dir(char *out, size_t cap) {
    if (!out || cap < 32u) return false;
    wchar_t wdir[1024];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", wdir, (DWORD)(sizeof(wdir) / sizeof(wdir[0])));
    if (n == 0 || n >= (DWORD)(sizeof(wdir) / sizeof(wdir[0]))) {
        n = GetTempPathW((DWORD)(sizeof(wdir) / sizeof(wdir[0])), wdir);
        if (n == 0 || n >= (DWORD)(sizeof(wdir) / sizeof(wdir[0]))) return false;
    }
    size_t wl = wcslen(wdir);
    while (wl > 1u && (wdir[wl - 1u] == L'\\' || wdir[wl - 1u] == L'/')) wdir[--wl] = 0;
    wchar_t full[1200];
    int w = swprintf(full, (size_t)(sizeof(full) / sizeof(full[0])), L"%ls\\Switchblade\\dict", wdir);
    if (w < 0 || (size_t)w >= sizeof(full) / sizeof(full[0])) return false;
    int u = WideCharToMultiByte(CP_UTF8, 0, full, -1, out, (int)cap, NULL, NULL);
    return u > 0 && (size_t)u <= cap;
}

static bool dict_cache_path(const char *slug, char *out, size_t cap) {
    if (!slug || !slug[0] || !out || cap == 0) return false;
    char dir[1600];
    if (!dict_cache_dir(dir, sizeof(dir))) return false;
    int w = snprintf(out, cap, "%s\\%s.tsv", dir, slug);
    return w > 0 && (size_t)w < cap;
}

static bool dict_cache_fresh(const wchar_t *path) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return false;
    if (fad.nFileSizeHigh != 0 || fad.nFileSizeLow == 0 || fad.nFileSizeLow >= DICT_TSV_CAP) return false;
    FILETIME now_ft;
    GetSystemTimeAsFileTime(&now_ft);
    ULARGE_INTEGER now;
    now.LowPart = now_ft.dwLowDateTime;
    now.HighPart = now_ft.dwHighDateTime;
    ULARGE_INTEGER then;
    then.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    then.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    if (now.QuadPart <= then.QuadPart) return true;
    return (now.QuadPart - then.QuadPart) / 10000000ull <= DICT_CACHE_TTL_SEC;
}

static size_t dict_read_cache(const char *slug, char *out, size_t cap) {
    if (!out || cap < 2u) return 0;
    char path[2048];
    if (!dict_cache_path(slug, path, sizeof(path))) return 0;
    wchar_t *wpath = NULL;
    int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (wn <= 0) return 0;
    wpath = (wchar_t *)malloc((size_t)wn * sizeof(wchar_t));
    if (!wpath) return 0;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wpath, wn) <= 0 ||
        !dict_cache_fresh(wpath)) {
        free(wpath);
        return 0;
    }
    HANDLE h = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD got = 0;
    size_t n = 0;
    if (ReadFile(h, out, (DWORD)(cap - 1u), &got, NULL) && got > 0) n = got;
    CloseHandle(h);
    if (n >= cap) n = cap - 1u;
    n = dict_utf8_floor(out, n, cap - 1u);
    out[n] = 0;
    // Ignore stale empty/partial entries written without a real definition (mirrors dict_linux.c).
    if (n < 11u || strncmp(out, "DICT_V1\tOK\t", 11u) != 0 || strstr(out, "\nDEF\t") == NULL) {
        out[0] = 0;
        return 0;
    }
    return n;
}

static bool dict_write_cache(const char *slug, const char *data, size_t len) {
    if (!slug || !slug[0] || !data || len == 0 || len >= DICT_TSV_CAP) return false;
    char path[2048];
    if (!dict_cache_path(slug, path, sizeof(path))) return false;
    return switchblade_mac_write_private_file((const uint8_t *)path, (uint64_t)strlen(path),
                                              (const uint8_t *)data, (uint64_t)len) != 0;
}

static size_t dict_mem_get(const char *key, char *out, size_t cap) {
    if (!key || !key[0] || !out || cap < 2u) return 0;
    size_t n = 0;
    AcquireSRWLockShared(&g_dict_mu);
    for (int i = 0; i < DICT_MEM_RING; i++) {
        if (g_dict_mem[i].tsv && strcmp(g_dict_mem[i].key, key) == 0) {
            n = g_dict_mem[i].len;
            if (n >= cap) n = dict_utf8_floor(g_dict_mem[i].tsv, n, cap - 1u);
            if (n) memcpy(out, g_dict_mem[i].tsv, n);
            out[n] = 0;
            break;
        }
    }
    ReleaseSRWLockShared(&g_dict_mu);
    return n;
}

static void dict_mem_put(const char *key, const char *tsv, size_t len) {
    if (!key || !key[0] || !tsv || len == 0 || len >= DICT_TSV_CAP) return;
    char *copy = (char *)malloc(len + 1u);
    if (!copy) return;
    memcpy(copy, tsv, len);
    copy[len] = 0;
    AcquireSRWLockExclusive(&g_dict_mu);
    int idx = -1;
    for (int i = 0; i < DICT_MEM_RING; i++) {
        if (g_dict_mem[i].tsv && strcmp(g_dict_mem[i].key, key) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        idx = g_dict_mem_next;
        g_dict_mem_next = (idx + 1) % DICT_MEM_RING;
    }
    free(g_dict_mem[idx].tsv);
    g_dict_mem[idx].tsv = copy;
    g_dict_mem[idx].len = len;
    snprintf(g_dict_mem[idx].key, sizeof(g_dict_mem[idx].key), "%s", key);
    ReleaseSRWLockExclusive(&g_dict_mu);
}

static size_t dict_lookup_sync(const char *word, const char *slug, char *out, size_t cap) {
    size_t n = dict_mem_get(word, out, cap);
    if (n) return n;
    n = dict_read_cache(slug, out, cap);
    if (n) dict_mem_put(word, out, n);
    return n;
}

// ---------------------------------------------------------------------------
// Bounded writer and DICT_V1 field helpers
// ---------------------------------------------------------------------------

static void dict_buf_appendf(DictBuf *b, const char *fmt, ...) {
    if (!b || b->overflow || b->cap == 0 || b->len + 1u >= b->cap) {
        if (b) b->overflow = true;
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(b->buf + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    if (w < 0) {
        b->overflow = true;
        b->buf[b->len] = 0;
        return;
    }
    if ((size_t)w >= b->cap - b->len) {
        b->len = b->cap - 1u;
        b->buf[b->len] = 0;
        b->overflow = true;
        return;
    }
    b->len += (size_t)w;
}

static void dict_clean_phonetic(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    dst[0] = 0;
    if (!src) return;
    char tmp[128];
    dict_clean_field(src, tmp, sizeof(tmp));
    size_t n = strlen(tmp);
    size_t start = 0;
    if (n >= 2u && ((tmp[0] == '/' && tmp[n - 1u] == '/') ||
                    (tmp[0] == '[' && tmp[n - 1u] == ']'))) {
        start = 1;
        n -= 2u;
    }
    if (n >= cap) n = cap - 1u;
    if (n) memcpy(dst, tmp + start, n);
    dst[n] = 0;
}

// ---------------------------------------------------------------------------
// Minimal JSON string extraction (same shape as link_preview_common's helpers)
// ---------------------------------------------------------------------------

static const char *dict_json_value(const char *json, const char *key) {
    if (!json || !key) return NULL;
    size_t kl = strlen(key);
    const char *p = json;
    while ((p = strchr(p, '"')) != NULL) {
        if (strncmp(p + 1, key, kl) == 0 && p[1 + kl] == '"') {
            const char *c = p + 2 + kl;
            while (*c == ' ' || *c == '\t' || *c == '\n' || *c == '\r') c++;
            if (*c == ':') {
                c++;
                while (*c == ' ' || *c == '\t' || *c == '\n' || *c == '\r') c++;
                return c;
            }
        }
        p++;
    }
    return NULL;
}

static int dict_hex4(const char *p) {
    int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return -1;
        v = v * 16 + d;
    }
    return v;
}

static bool dict_json_str_ex(const char *json, const char *key, char *out, size_t cap,
                             bool allow_trunc) {
    if (!out || cap == 0) return false;
    out[0] = 0;
    const char *p = dict_json_value(json, key);
    if (!p || *p != '"') return false;
    p++;
    size_t o = 0;
    while (*p && *p != '"') {
        unsigned char b = (unsigned char)*p++;
        if (b != '\\') {
            if (o + 1u >= cap) {
                if ((b & 0xC0u) == 0x80u) {
                    while (o > 0 && ((unsigned char)out[o - 1u] & 0xC0u) == 0x80u) o--;
                    if (o > 0 && (unsigned char)out[o - 1u] >= 0xC0u) o--;
                }
                out[o] = 0;
                return allow_trunc && o > 0;
            }
            out[o++] = (char)b;
            continue;
        }
        if (!*p) return false;
        char e = *p++;
        uint32_t cp;
        switch (e) {
            case '"': cp = '"'; break;
            case '\\': cp = '\\'; break;
            case '/': cp = '/'; break;
            case 'b': cp = '\b'; break;
            case 'f': cp = '\f'; break;
            case 'n': cp = '\n'; break;
            case 'r': cp = '\r'; break;
            case 't': cp = '\t'; break;
            case 'u': {
                int hi = dict_hex4(p);
                if (hi < 0) return false;
                p += 4;
                cp = (uint32_t)hi;
                if (cp >= 0xD800u && cp <= 0xDBFFu && p[0] == '\\' && p[1] == 'u') {
                    int lo = dict_hex4(p + 2);
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | ((uint32_t)lo - 0xDC00u));
                        p += 6;
                    }
                }
                break;
            }
            default: cp = (uint32_t)(unsigned char)e; break;
        }
        char enc[4];
        size_t en = dict_utf8_encode(cp, enc);
        if (o + en >= cap) {
            out[o] = 0;
            return allow_trunc && o > 0;
        }
        memcpy(out + o, enc, en);
        o += en;
    }
    out[o] = 0;
    return true;
}

static bool dict_json_str(const char *json, const char *key, char *out, size_t cap) {
    return dict_json_str_ex(json, key, out, cap, false);
}

// ---------------------------------------------------------------------------
// JSON -> DICT_V1 rows
// ---------------------------------------------------------------------------

static void dict_add_defs(const char *json, DictBuf *b, bool *any) {
    const char *p = json;
    char cur_pos[64] = "";
    int defs = 0;
    int sn = 1;
    while ((p = strstr(p, "\"partOfSpeech\"")) != NULL && defs < DICT_MAX_DEFS) {
        char pos_raw[96] = "";
        char pos[96] = "";
        (void)dict_json_str(p, "partOfSpeech", pos_raw, sizeof(pos_raw));
        dict_clean_field(pos_raw, pos, sizeof(pos));
        bool new_pos = pos[0] && strcmp(pos, cur_pos) != 0;
        bool emitted_pos = false;
        const char *next_pos = strstr(p + 14, "\"partOfSpeech\"");
        const char *dp = p;
        while ((dp = strstr(dp, "\"definition\"")) != NULL &&
               (!next_pos || dp < next_pos) && defs < DICT_MAX_DEFS) {
            char def_raw[512] = "";
            char def[512] = "";
            char ex_raw[384] = "";
            char ex[384] = "";
            (void)dict_json_str(dp, "definition", def_raw, sizeof(def_raw));
            dict_clean_field(def_raw, def, sizeof(def));
            const char *nx = strstr(dp + 12, "\"definition\"");
            const char *ep = strstr(dp, "\"example\"");
            if (ep && (!nx || ep < nx) && (!next_pos || ep < next_pos)) {
                (void)dict_json_str(ep, "example", ex_raw, sizeof(ex_raw));
                dict_clean_field(ex_raw, ex, sizeof(ex));
            }
            if (def[0]) {
                if (new_pos && !emitted_pos) {
                    dict_buf_appendf(b, "POS\t%s\t\n", pos);
                    snprintf(cur_pos, sizeof(cur_pos), "%s", pos);
                    emitted_pos = true;
                    sn = 1;
                }
                dict_buf_appendf(b, "DEF\t%d\t0\t\t%s\t%s\t\n", sn, def, ex);
                defs++;
                sn++;
                *any = true;
            }
            dp += 12;
        }
        p += 14;
    }
}

static void dict_add_thes(const char *json, const char *word, DictBuf *b) {
    if (!json || !word) return;
    const char *p = json;
    int count = 0;
    bool started = false;
    char seen[DICT_MAX_SYNS][64];
    int seen_n = 0;
    while ((p = strstr(p, "\"word\"")) != NULL && count < DICT_MAX_SYNS) {
        char raw[96] = "";
        char w[96] = "";
        (void)dict_json_str(p, "word", raw, sizeof(raw));
        dict_clean_field(raw, w, sizeof(w));
        const char *nx = strstr(p + 6, "\"word\"");
        bool core = count < 5;
        const char *pr = strstr(p, "primary_rel");
        if (pr && (!nx || pr < nx)) core = true;
        bool dup = false;
        for (int i = 0; i < seen_n; i++) {
            if (_stricmp(seen[i], w) == 0) dup = true;
        }
        if (w[0] && _stricmp(w, word) != 0 && !dup && seen_n < DICT_MAX_SYNS) {
            if (!started) {
                dict_buf_appendf(b, "THES_POS\tsynonyms\nTHES_SENSE\t1\t\n");
                started = true;
            }
            dict_buf_appendf(b, "SYN\t0\t%d\t\t%s\n", core ? 1 : 0, w);
            snprintf(seen[seen_n++], sizeof(seen[0]), "%s", w);
            count++;
        }
        p += 6;
    }
}

// Parse a MediaWiki heading line in [line, eol). Returns level (2..6) and trimmed title span.
static int dict_parse_heading(const char *line, const char *eol,
                              const char **title_out, size_t *tlen_out) {
    while (line < eol && (*line == ' ' || *line == '\t' || *line == '\r')) line++;
    while (eol > line && (eol[-1] == ' ' || eol[-1] == '\t' || eol[-1] == '\r')) eol--;
    int lvl = 0;
    while (line + lvl < eol && line[lvl] == '=') lvl++;
    if (lvl < 2 || lvl > 6 || (size_t)(eol - line) <= (size_t)(lvl * 2)) return 0;
    for (int i = 0; i < lvl; i++) {
        if (eol[-1 - i] != '=') return 0;
    }
    const char *ts = line + lvl;
    const char *te = eol - lvl;
    while (ts < te && (*ts == ' ' || *ts == '\t')) ts++;
    while (te > ts && (te[-1] == ' ' || te[-1] == '\t')) te--;
    if (ts >= te) return 0;
    *title_out = ts;
    *tlen_out = (size_t)(te - ts);
    return lvl;
}

static bool dict_is_etym_title(const char *t, size_t n) {
    if (n == 9u && memcmp(t, "Etymology", 9u) == 0) return true;
    if (n > 10u && memcmp(t, "Etymology ", 10u) == 0) {
        for (size_t i = 10u; i < n; i++) {
            if (t[i] < '0' || t[i] > '9') return false;
        }
        return true;
    }
    return false;
}

// Extract the first English-section Etymology body from a Wiktionary extract (mirrors dict_linux.c).
static bool dict_find_etymology(const char *ext, char *out, size_t cap) {
    if (!ext || !out || cap < 2u) return false;
    out[0] = 0;
    const char *end = ext + strlen(ext);
    const char *sec_start = NULL;
    const char *sec_end = end;
    bool saw_l2 = false;

    for (const char *p = ext; p < end; ) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        const char *eol = nl ? nl : end;
        const char *next = nl ? nl + 1 : end;
        const char *t = NULL;
        size_t tn = 0;
        if (dict_parse_heading(p, eol, &t, &tn) == 2) {
            saw_l2 = true;
            if (sec_start) {
                sec_end = p;
                break;
            }
            if (tn == 7u && memcmp(t, "English", 7u) == 0) {
                sec_start = next;
            }
        }
        p = next;
    }
    if (!sec_start) {
        if (saw_l2) return false;
        sec_start = ext;
    }

    for (const char *p = sec_start; p < sec_end; ) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(sec_end - p));
        const char *eol = nl ? nl : sec_end;
        const char *next = nl ? nl + 1 : sec_end;
        const char *t = NULL;
        size_t tn = 0;
        int lvl = dict_parse_heading(p, eol, &t, &tn);
        if (lvl >= 3 && dict_is_etym_title(t, tn)) {
            const char *body = next;
            const char *stop = sec_end;
            for (const char *q = body; q < sec_end; ) {
                const char *qnl = (const char *)memchr(q, '\n', (size_t)(sec_end - q));
                const char *qeol = qnl ? qnl : sec_end;
                const char *qt = NULL;
                size_t qtn = 0;
                if (dict_parse_heading(q, qeol, &qt, &qtn) >= 2) {
                    stop = q;
                    break;
                }
                q = qnl ? qnl + 1 : sec_end;
            }
            while (body < stop && (*body == '\n' || *body == '\r' || *body == ' ')) body++;
            char tmp[1024];
            size_t limit = cap - 1u < sizeof(tmp) - 1u ? cap - 1u : sizeof(tmp) - 1u;
            size_t bn = dict_utf8_floor(body, (size_t)(stop - body), limit);
            if (bn > 0) memcpy(tmp, body, bn);
            tmp[bn] = 0;
            dict_clean_field(tmp, out, cap);
            return out[0] != 0;
        }
        p = next;
    }
    return false;
}

static void dict_add_etym(const char *wik_json, DictBuf *b, bool *any) {
    if (!wik_json) return;
    size_t ext_cap = DICT_HTTP_MAX_WIK;
    char *ext = (char *)malloc(ext_cap);
    if (!ext) return;
    char body[512];
    if (dict_json_str_ex(wik_json, "extract", ext, ext_cap, true) &&
        dict_find_etymology(ext, body, sizeof(body))) {
        dict_buf_appendf(b, "ETYM\t\t%s\n", body);
        *any = true;
    }
    free(ext);
}

static bool dict_build_ok(const char *word, const char *def_json, const char *syn_json,
                          const char *wik_json, char *out, size_t cap, size_t *out_len) {
    if (!word || !out || cap == 0) return false;
    char w[DICT_WORD_CAP];
    dict_clean_field(word, w, sizeof(w));
    char phon_raw[128] = "";
    if (def_json) (void)dict_json_str(def_json, "phonetic", phon_raw, sizeof(phon_raw));
    if (!phon_raw[0] && def_json) (void)dict_json_str(def_json, "text", phon_raw, sizeof(phon_raw));
    char phon[128];
    dict_clean_phonetic(phon_raw, phon, sizeof(phon));

    DictBuf b = { .buf = out, .cap = cap, .len = 0, .overflow = false };
    out[0] = 0;
    dict_buf_appendf(&b, "DICT_V1\tOK\t%s\n", DICT_SOURCE);
    dict_buf_appendf(&b, "HEAD\t%s\t\t%s\t\n", w, phon);
    // Synonyms alone are not an entry: Datamuse answers for any misspelling, so require a
    // definition or etymology before reporting OK and let the miss path show suggestions.
    bool entry = false;
    if (def_json) dict_add_defs(def_json, &b, &entry);
    if (syn_json) dict_add_thes(syn_json, w, &b);
    if (wik_json) dict_add_etym(wik_json, &b, &entry);
    if (!entry && def_json) {
        char origin_raw[512] = "";
        if (dict_json_str(def_json, "origin", origin_raw, sizeof(origin_raw))) {
            char origin[512];
            dict_clean_field(origin_raw, origin, sizeof(origin));
            if (origin[0]) {
                dict_buf_appendf(&b, "ETYM\t\t%s\n", origin);
                entry = true;
            }
        }
    }
    if (out_len) *out_len = b.len;
    return entry && !b.overflow;
}

static size_t dict_build_miss(const char *word, const char *sug_json, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    DictBuf b = { .buf = out, .cap = cap, .len = 0, .overflow = false };
    out[0] = 0;
    dict_buf_appendf(&b, "DICT_V1\tMISS\t%s\n", DICT_SOURCE);
    char words[DICT_MAX_SUGGESTS][64];
    int n = 0;
    if (sug_json) {
        const char *p = sug_json;
        while ((p = strstr(p, "\"word\"")) != NULL && n < DICT_MAX_SUGGESTS) {
            char raw[96] = "";
            char w[96] = "";
            (void)dict_json_str(p, "word", raw, sizeof(raw));
            dict_clean_field(raw, w, sizeof(w));
            bool dup = word && _stricmp(w, word) == 0;
            for (int i = 0; i < n; i++) {
                if (_stricmp(words[i], w) == 0) dup = true;
            }
            if (w[0] && !dup) snprintf(words[n++], sizeof(words[0]), "%s", w);
            p += 6;
        }
    }
    if (n > 0) {
        dict_buf_appendf(&b, "SUGGEST");
        for (int i = 0; i < n; i++) dict_buf_appendf(&b, "\t%s", words[i]);
        dict_buf_appendf(&b, "\n");
    }
    if (b.overflow) {
        out[0] = 0;
        return 0;
    }
    return b.len;
}

static size_t dict_build_err(char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    DictBuf b = { .buf = out, .cap = cap, .len = 0, .overflow = false };
    out[0] = 0;
    dict_buf_appendf(&b, "DICT_V1\tERR\t%s\n", DICT_SOURCE);
    if (b.overflow) {
        out[0] = 0;
        return 0;
    }
    return b.len;
}

// ---------------------------------------------------------------------------
// WinHTTP (bounded, HTTPS-only, system proxy, no cookies)
// ---------------------------------------------------------------------------

static char *dict_http_get(const char *url, size_t max_bytes, size_t *out_len, bool *out_reached) {
    if (out_len) *out_len = 0;
    if (out_reached) *out_reached = false;
    if (!url || !url[0] || max_bytes == 0 || max_bytes > 1024u * 1024u) return NULL;
    wchar_t wurl[2048];
    int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, url, -1, wurl,
                                 (int)(sizeof(wurl) / sizeof(wurl[0])));
    if (wn <= 0) return NULL;

    URL_COMPONENTS uc;
    memset(&uc, 0, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = (DWORD)-1;
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) return NULL;

    wchar_t host[256];
    if (uc.dwHostNameLength == 0 || uc.dwHostNameLength >= sizeof(host) / sizeof(host[0])) return NULL;
    memcpy(host, uc.lpszHostName, (size_t)uc.dwHostNameLength * sizeof(wchar_t));
    host[uc.dwHostNameLength] = 0;
    wchar_t path[1536];
    size_t pl = (size_t)uc.dwUrlPathLength + (size_t)uc.dwExtraInfoLength;
    if (pl == 0 || pl >= sizeof(path) / sizeof(path[0])) return NULL;
    if (uc.dwUrlPathLength) memcpy(path, uc.lpszUrlPath, (size_t)uc.dwUrlPathLength * sizeof(wchar_t));
    if (uc.dwExtraInfoLength) memcpy(path + uc.dwUrlPathLength, uc.lpszExtraInfo,
                                     (size_t)uc.dwExtraInfoLength * sizeof(wchar_t));
    path[pl] = 0;

    char *body = NULL;
    HINTERNET session = NULL, conn = NULL, req = NULL;
    session = WinHttpOpen(L"Switchblade/0.2 (+https://github.com/anomalyco/switchblade)",
                          WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                          WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        session = WinHttpOpen(L"Switchblade/0.2 (+https://github.com/anomalyco/switchblade)",
                              WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!session) goto done;
    (void)WinHttpSetTimeouts(session, 2500, 2500, 3000, 4000);
    conn = WinHttpConnect(session, host, uc.nPort, 0);
    if (!conn) goto done;
    req = WinHttpOpenRequest(conn, L"GET", path, NULL, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) goto done;
    DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    (void)WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect));
    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, NULL)) {
        goto done;
    }
    DWORD status = 0;
    DWORD slen = sizeof(status);
    if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &slen, WINHTTP_NO_HEADER_INDEX)) {
        goto done;
    }
    if (status != 200) {
        if (out_reached && status == 404) *out_reached = true;
        goto done;
    }
    body = (char *)malloc(max_bytes + 1u);
    if (!body) goto done;
    size_t len = 0;
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req, &avail)) {
            free(body);
            body = NULL;
            goto done;
        }
        if (avail == 0) break;
        if (len + (size_t)avail > max_bytes) {
            free(body);
            body = NULL;
            goto done;
        }
        DWORD got = 0;
        if (!WinHttpReadData(req, body + len, avail, &got) || got == 0) {
            free(body);
            body = NULL;
            goto done;
        }
        len += got;
    }
    body[len] = 0;
    if (out_len) *out_len = len;
    if (out_reached) *out_reached = true;

done:
    if (req) WinHttpCloseHandle(req);
    if (conn) WinHttpCloseHandle(conn);
    if (session) WinHttpCloseHandle(session);
    return body;
}

// ---------------------------------------------------------------------------
// Async request -> worker thread -> MENU_DICT_READY
// ---------------------------------------------------------------------------

typedef struct {
    uint64_t host;
    uint64_t seq;
    char     word[DICT_WORD_CAP];
    char     slug[DICT_SLUG_CAP];
} DictJob;

// Only cache complete lookups that received all three replies and a real definition,
// so a transient outage on any service cannot pin a partial entry for 30 days.
static bool dict_should_cache(bool ok, const char *tsv, size_t tsv_len,
                              const char *def_json, const char *syn_json,
                              const char *wik_json) {
    return ok && tsv && tsv_len > 0 &&
           def_json && def_json[0] &&
           syn_json && syn_json[0] &&
           wik_json && wik_json[0] &&
           strstr(tsv, "\nDEF\t") != NULL;
}

static DWORD WINAPI dict_worker(LPVOID param) {
    DictJob *j = (DictJob *)param;
    if (!j) return 0;

    char enc[256];
    dict_urlencode(j->word, enc, sizeof(enc));
    char u_def[384], u_syn[384], u_wik[640], u_sug[384];
    snprintf(u_def, sizeof(u_def), "https://api.dictionaryapi.dev/api/v2/entries/en/%s", enc);
    snprintf(u_syn, sizeof(u_syn), "https://api.datamuse.com/words?ml=%s&max=20", enc);
    snprintf(u_wik, sizeof(u_wik),
             "https://en.wiktionary.org/w/api.php?action=query&titles=%s&prop=extracts&explaintext=1&format=json",
             enc);
    snprintf(u_sug, sizeof(u_sug), "https://api.datamuse.com/sug?s=%s&max=5", enc);

    size_t def_len = 0, syn_len = 0, wik_len = 0;
    bool def_reached = false;
    char *def_json = dict_http_get(u_def, DICT_HTTP_MAX_DEF, &def_len, &def_reached);
    char *syn_json = dict_http_get(u_syn, DICT_HTTP_MAX_SYN, &syn_len, NULL);
    char *wik_json = dict_http_get(u_wik, DICT_HTTP_MAX_WIK, &wik_len, NULL);
    (void)def_len;
    (void)syn_len;
    (void)wik_len;

    char out[DICT_TSV_CAP];
    size_t out_len = 0;
    bool ok = dict_build_ok(j->word, def_json, syn_json, wik_json, out, sizeof(out), &out_len);
    bool cache = dict_should_cache(ok, out, out_len, def_json, syn_json, wik_json);
    if (!ok) {
        if (!def_reached) {
            out_len = dict_build_err(out, sizeof(out));
        } else {
            size_t sug_len = 0;
            char *sug_json = dict_http_get(u_sug, DICT_HTTP_MAX_SUG, &sug_len, NULL);
            (void)sug_len;
            out_len = dict_build_miss(j->word, sug_json, out, sizeof(out));
            free(sug_json);
        }
    }

    free(def_json);
    free(syn_json);
    free(wik_json);

    if (cache) {
        dict_write_cache(j->slug, out, out_len);
        dict_mem_put(j->word, out, out_len);
    }

    AcquireSRWLockExclusive(&g_dict_mu);
    if (j->seq == g_dict_seq && out_len > 0 && out_len < sizeof(g_dict_tsv)) {
        memcpy(g_dict_tsv, out, out_len + 1u);
        g_dict_len = out_len;
    }
    ReleaseSRWLockExclusive(&g_dict_mu);

    if (j->host) {
        (void)blood_ui_post_event(j->host, DICT_EV_MENU, 0u, DICT_MENU_READY, 0);
    }
    free(j);
    return 0;
}

uint64_t switchblade_mac_dict_lookup(const uint8_t *q, uint64_t ql, uint8_t *buf, uint64_t cap) {
    if (!q || ql == 0 || !buf || cap == 0) return 0;
    char word[DICT_WORD_CAP], slug[DICT_SLUG_CAP];
    if (!dict_clean_word(q, ql, word, sizeof(word), slug, sizeof(slug))) return 0;
    char tsv[DICT_TSV_CAP];
    size_t n = dict_lookup_sync(word, slug, tsv, sizeof(tsv));
    if (n == 0) return 0;
    if (n >= (size_t)cap) n = dict_utf8_floor(tsv, n, (size_t)cap - 1u);
    if (n) memcpy(buf, tsv, n);
    buf[n] = 0;
    return (uint64_t)n;
}

uint64_t switchblade_mac_dict_request(uint64_t host, const uint8_t *q, uint64_t ql) {
    if (!host || !q || ql == 0 || ql > 80u) return 0;
    char word[DICT_WORD_CAP], slug[DICT_SLUG_CAP];
    if (!dict_clean_word(q, ql, word, sizeof(word), slug, sizeof(slug))) return 0;
    DictJob *j = (DictJob *)calloc(1, sizeof(DictJob));
    if (!j) return 0;
    j->host = host;
    snprintf(j->word, sizeof(j->word), "%s", word);
    snprintf(j->slug, sizeof(j->slug), "%s", slug);
    AcquireSRWLockExclusive(&g_dict_mu);
    j->seq = ++g_dict_seq;
    g_dict_len = 0; // Discard any undrained result from an earlier explicit lookup.
    ReleaseSRWLockExclusive(&g_dict_mu);
    HANDLE th = CreateThread(NULL, 0, dict_worker, j, 0, NULL);
    if (!th) {
        free(j);
        return 0;
    }
    CloseHandle(th);
    return 1;
}

uint64_t switchblade_mac_dict_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0) return 0;
    size_t n = 0;
    AcquireSRWLockExclusive(&g_dict_mu);
    n = g_dict_len;
    if (n >= (size_t)cap) n = dict_utf8_floor(g_dict_tsv, n, (size_t)cap - 1u);
    if (n) memcpy(buf, g_dict_tsv, n);
    buf[n] = 0;
    g_dict_len = 0;
    ReleaseSRWLockExclusive(&g_dict_mu);
    return (uint64_t)n;
}
