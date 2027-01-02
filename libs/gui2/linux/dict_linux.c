// Linux Dictionary + Thesaurus + Etymology engine:
// 30-day offline disk cache (~/.cache/switchblade/dict/<slug>.tsv) + safe waitpid-reaped curl
// (dictionaryapi.dev + Datamuse ml + en.wiktionary.org extracts for etymology) -> DICT_V1 TSV.
#define _GNU_SOURCE
#include "gui2_linux.h"
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

static void dict_copy_str(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = 0; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static void dict_trim_clean(char *s) {
    if (!s) return;
    size_t len = strlen(s);
    size_t i = 0, o = 0;
    bool prev_sp = true;
    while (i < len) {
        unsigned char c = (unsigned char)s[i++];
        if (c == '\t' || c == '\r' || c == '\n' || c < 0x20u || c == 0x7Fu) c = ' ';
        if (c == ' ') {
            if (!prev_sp) { s[o++] = ' '; prev_sp = true; }
        } else {
            s[o++] = (char)c;
            prev_sp = false;
        }
    }
    while (o > 0 && s[o - 1] == ' ') o--;
    s[o] = 0;
}

static void dict_clean_phonetic(char *s) {
    if (!s) return;
    dict_trim_clean(s);
    size_t n = strlen(s);
    if (n >= 2u && ((s[0] == '/' && s[n - 1u] == '/') ||
                    (s[0] == '[' && s[n - 1u] == ']'))) {
        memmove(s, s + 1, n - 2u);
        s[n - 2u] = 0;
        dict_trim_clean(s);
    }
}

static const char *dict_json_find_key(const char *json, const char *key) {
    if (!json || !key) return NULL;
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    size_t plen = strlen(pat);
    const char *p = json;
    while ((p = strstr(p, pat)) != NULL) {
        const char *q = p + plen;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        if (*q == ':') {
            q++;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
            return q;
        }
        p += plen;
    }
    return NULL;
}

static size_t dict_utf8_encode(uint32_t cp, char *out, size_t rem) {
    if (cp == 0u || (cp >= 0xD800u && cp <= 0xDFFFu)) return 0;
    if (cp < 0x80u && rem >= 1) { out[0] = (char)cp; return 1; }
    if (cp < 0x800u && rem >= 2) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u && rem >= 3) {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    if (cp <= 0x10FFFFu && rem >= 4) {
        out[0] = (char)(0xF0u | (cp >> 18));
        out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (char)(0x80u | (cp & 0x3Fu));
        return 4;
    }
    return 0;
}

static int dict_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool dict_json_str_ex(const char *json, const char *key, char *out, size_t cap, bool keep_nl) {
    if (!out || cap == 0) return false;
    out[0] = 0;
    const char *v = dict_json_find_key(json, key);
    if (!v || *v != '"') return false;
    v++;
    size_t o = 0;
    while (*v && *v != '"' && o + 4 < cap) {
        if (*v == '\\' && v[1]) {
            v++;
            if (*v == 'n') { out[o++] = keep_nl ? '\n' : ' '; v++; }
            else if (*v == 'r' || *v == 't') { out[o++] = ' '; v++; }
            else if (*v == 'u' && v[1] && v[2] && v[3] && v[4]) {
                int h0 = dict_hex_val(v[1]), h1 = dict_hex_val(v[2]), h2 = dict_hex_val(v[3]), h3 = dict_hex_val(v[4]);
                if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                    uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    v += 5;
                    if (cp == 0u || (cp >= 0xDC00u && cp <= 0xDFFFu)) {
                        out[0] = 0;
                        return false;
                    }
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (v[0] != '\\' || v[1] != 'u' || !v[2] || !v[3] || !v[4] || !v[5]) {
                            out[0] = 0;
                            return false;
                        }
                        int l0 = dict_hex_val(v[2]), l1 = dict_hex_val(v[3]), l2 = dict_hex_val(v[4]), l3 = dict_hex_val(v[5]);
                        if (l0 < 0 || l1 < 0 || l2 < 0 || l3 < 0) {
                            out[0] = 0;
                            return false;
                        }
                        uint32_t lo = (uint32_t)((l0 << 12) | (l1 << 8) | (l2 << 4) | l3);
                        if (lo < 0xDC00u || lo > 0xDFFFu) {
                            out[0] = 0;
                            return false;
                        }
                        cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                        v += 6;
                    }
                    o += dict_utf8_encode(cp, out + o, cap - 1 - o);
                } else { v++; }
            } else { out[o++] = *v++; }
        } else {
            unsigned char b = (unsigned char)*v;
            if (b >= 0x80u) {
                size_t clen = (b >= 0xF0u) ? 4u : (b >= 0xE0u) ? 3u : (b >= 0xC2u) ? 2u : 0u;
                size_t k = 1u;
                while (k < clen && ((unsigned char)v[k] & 0xC0u) == 0x80u) k++;
                if (clen == 0u || k != clen) { v++; continue; }
                if (o + clen >= cap) break;
                memcpy(out + o, v, clen);
                o += clen;
                v += clen;
            } else {
                out[o++] = *v++;
            }
        }
    }
    bool truncated = (*v != '\0' && *v != '"');
    bool had_trail_ws = (o > 0u && ((unsigned char)out[o - 1u] <= 0x20u || out[o - 1u] == 0x7F));
    bool next_is_ws = (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n' ||
                       (*v == '\\' && (v[1] == 'n' || v[1] == 'r' || v[1] == 't')));
    out[o] = 0;
    if (!keep_nl) {
        dict_trim_clean(out);
        if (truncated && cap >= 4u) {
            size_t n = strlen(out);
            size_t limit = cap - 4u;
            bool cut_more = (n > limit);
            if (cut_more) n = gui2_linux_utf8_floor((const uint8_t *)out, n, limit);
            if (cut_more || (!had_trail_ws && !next_is_ws)) {
                size_t sp = n;
                while (sp > 0u && out[sp - 1u] != ' ') sp--;
                if (sp > 0u && sp - 1u >= n / 2u) n = sp - 1u;
            }
            while (n > 0u && out[n - 1u] == ' ') n--;
            memcpy(out + n, "\xE2\x80\xA6", 3u);
            out[n + 3u] = 0;
        }
    }
    return out[0] != 0;
}

static bool dict_json_str(const char *json, const char *key, char *out, size_t cap) {
    return dict_json_str_ex(json, key, out, cap, false);
}

static const char *dict_json_array_end(const char *p) {
    if (!p || *p != '[') return NULL;
    int depth = 0;
    bool in_str = false;
    for (; *p; p++) {
        if (in_str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') in_str = false;
            continue;
        }
        if (*p == '"') in_str = true;
        else if (*p == '[') depth++;
        else if (*p == ']' && --depth == 0) return p;
    }
    return NULL;
}

// Read top-level "phonetic", falling back to the first non-empty phonetics[].text.
static void ldict_extract_phonetic(const char *j_def, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!j_def) return;
    if (dict_json_str(j_def, "phonetic", out, cap)) {
        dict_clean_phonetic(out);
        if (out[0]) return;
    }
    const char *cur = j_def;
    const char *arr = NULL;
    while ((arr = dict_json_find_key(cur, "phonetics")) != NULL) {
        if (!*arr) break;
        if (*arr != '[') { cur = arr + 1; continue; }
        const char *end = dict_json_array_end(arr);
        if (!end) break;
        const char *p = arr + 1;
        while (p < end) {
            const char *k = strstr(p, "\"text\"");
            if (!k || k >= end) break;
            const char *v = dict_json_find_key(k, "text");
            if (v && v < end && dict_json_str(k, "text", out, cap)) {
                dict_clean_phonetic(out);
                if (out[0]) return;
            }
            p = k + 6;
        }
        cur = end + 1;
    }
    out[0] = 0;
}

static pthread_mutex_t g_ldict_mu = PTHREAD_MUTEX_INITIALIZER;
static char            g_ldict_tsv[65536];
static size_t          g_ldict_len = 0;
static uint64_t        g_ldict_seq = 0;

// Decode one non-ASCII UTF-8 scalar (2..4 bytes); returns 0 for invalid, overlong, or surrogate input.
static size_t ldict_utf8_decode(const uint8_t *s, size_t rem, uint32_t *cp_out) {
    if (rem < 2u) return 0;
    uint8_t b0 = s[0];
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if ((s[1] & 0xC0u) != 0x80u) return 0;
        *cp_out = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(s[1] & 0x3Fu);
        return 2u;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu && rem >= 3u) {
        if ((s[1] & 0xC0u) != 0x80u || (s[2] & 0xC0u) != 0x80u) return 0;
        uint32_t cp = ((uint32_t)(b0 & 0x0Fu) << 12) | ((uint32_t)(s[1] & 0x3Fu) << 6) | (uint32_t)(s[2] & 0x3Fu);
        if (cp < 0x0800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return 0;
        *cp_out = cp;
        return 3u;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u && rem >= 4u) {
        if ((s[1] & 0xC0u) != 0x80u || (s[2] & 0xC0u) != 0x80u || (s[3] & 0xC0u) != 0x80u) return 0;
        uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(s[1] & 0x3Fu) << 12) |
                      ((uint32_t)(s[2] & 0x3Fu) << 6) | (uint32_t)(s[3] & 0x3Fu);
        if (cp < 0x10000u || cp > 0x10FFFFu) return 0;
        *cp_out = cp;
        return 4u;
    }
    return 0;
}

static bool ldict_sanitize_word(const uint8_t *q, uint64_t len, char *out, size_t cap, char *slug, size_t slug_cap) {
    static const char hex[] = "0123456789abcdef";
    if (!q || len == 0 || len > 80 || cap < 8 || slug_cap < 8) return false;
    size_t o = 0, s = 0;
    bool prev_sp = true;
    bool has_alnum = false;
    for (uint64_t i = 0; i < len; ) {
        unsigned char c = q[i];
        if (c == ' ' || c == '\t') {
            if (!prev_sp) {
                if (o + 1 >= cap || s + 1 >= slug_cap) return false;
                out[o++] = ' '; slug[s++] = '_'; prev_sp = true;
            }
            i++;
            continue;
        }
        bool is_alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (is_alnum || c == '-' || c == '\'') {
            // Preserve caller case: Wiktionary titles are case-sensitive (e.g. January, German vs german).
            if (o + 1 >= cap || s + 1 >= slug_cap) return false;
            char ch = (char)c;
            out[o++] = ch;
            slug[s++] = (ch == '\'' ? '_' : ch);
            if (is_alnum) has_alnum = true;
            prev_sp = false;
            i++;
        } else if (c == '.') {
            // Allow abbreviations like e.g., i.e., a.m.; percent-encode in slug to avoid dotfiles/dot-segments.
            if (o + 1 >= cap || s + 3 >= slug_cap) return false;
            out[o++] = '.';
            slug[s++] = '%';
            slug[s++] = '2';
            slug[s++] = 'e';
            prev_sp = false;
            i++;
        } else if (c >= 0x80u) {
            uint32_t cp = 0;
            size_t n = ldict_utf8_decode(q + i, (size_t)(len - i), &cp);
            // Allow non-ASCII letters and combining marks (e.g. naïve, café); reject C1 controls,
            // Latin-1 symbols/operators, and Unicode line/BOM separators.
            if (n == 0 || cp < 0x00C0u || cp == 0x00D7u || cp == 0x00F7u ||
                cp == 0x2028u || cp == 0x2029u || cp == 0xFEFFu) {
                return false;
            }
            char enc[4];
            size_t en = dict_utf8_encode(cp, enc, sizeof(enc));
            if (en == 0 || o + en >= cap || s + en * 3u >= slug_cap) return false;
            for (size_t k = 0; k < en; k++) {
                unsigned char eb = (unsigned char)enc[k];
                out[o++] = (char)eb;
                slug[s++] = '%';
                slug[s++] = hex[eb >> 4];
                slug[s++] = hex[eb & 0x0Fu];
            }
            has_alnum = true;
            prev_sp = false;
            i += (uint64_t)n;
        } else {
            return false;
        }
    }
    while (o > 0 && out[o - 1] == ' ') o--;
    while (s > 0 && slug[s - 1] == '_') s--;
    out[o] = 0; slug[s] = 0;
    return has_alnum && o > 0 && s > 0;
}

static bool ldict_cache_path(const char *slug, char *out, size_t cap) {
    const char *home = getenv("HOME");
    if (!home || !home[0] || !slug || !slug[0]) return false;
    int w = snprintf(out, cap, "%s/.cache/switchblade/dict/%s.tsv", home, slug);
    return w > 0 && (size_t)w < cap;
}

// On-disk marker (stripped on read) so entries cached before phonetics[].text fallback refresh once.
#define LDICT_CACHE_MAGIC "#sb-dict-cache-v2\n"

static size_t ldict_read_cache(const char *slug, char *out, size_t cap) {
    if (!out || cap < 2u) return 0;
    char p[768];
    if (!ldict_cache_path(slug, p, sizeof(p))) return 0;
    struct stat st;
    if (stat(p, &st) != 0) return 0;
    if (time(NULL) - st.st_mtime > 30 * 86400) return 0;
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    const size_t mlen = sizeof(LDICT_CACHE_MAGIC) - 1u;
    char hdr[sizeof(LDICT_CACHE_MAGIC) - 1u];
    if (fread(hdr, 1, mlen, f) != mlen || memcmp(hdr, LDICT_CACHE_MAGIC, mlen) != 0) {
        fclose(f);
        return 0;
    }
    size_t n = fread(out, 1, cap - 1u, f);
    bool hit_cap = (n == cap - 1u && fgetc(f) != EOF);
    fclose(f);
    if (hit_cap) {
        while (n > 0u && ((unsigned char)out[n - 1u] & 0xC0u) == 0x80u) n--;
        if (n > 0u && (unsigned char)out[n - 1u] >= 0xC0u) n--;
    }
    out[n] = 0;
    // Ignore stale empty/partial entries written without a real definition.
    if (strncmp(out, "DICT_V1\tOK\t", 11) != 0 || strstr(out, "\nDEF\t") == NULL) {
        out[0] = 0;
        return 0;
    }
    return n;
}

static void ldict_write_cache(const char *slug, const char *data, size_t len) {
    char p[768];
    if (!slug || !data || len == 0 || !ldict_cache_path(slug, p, sizeof(p))) return;
    const size_t mlen = sizeof(LDICT_CACHE_MAGIC) - 1u;
    uint8_t *buf = (uint8_t *)malloc(mlen + len);
    if (!buf) return;
    memcpy(buf, LDICT_CACHE_MAGIC, mlen);
    memcpy(buf + mlen, data, len);
    (void)gui2_linux_write_private_bytes(p, buf, mlen + len);
    free(buf);
}

static char *ldict_curl_get(const char *url, size_t max_b, bool *reached_out) {
    if (reached_out) *reached_out = false;
    if (!url || !url[0] || !gui2_linux_has_cmd("curl")) return NULL;
    size_t cap = max_b + 8u; // room for trailing "\n%{http_code}" + NUL
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;
    char *argv[] = {
        (char *)"curl", (char *)"--silent", (char *)"--fail",
        (char *)"--write-out", (char *)"\n%{http_code}",
        (char *)"--proto", (char *)"=https",
        (char *)"--connect-timeout", (char *)"2",
        (char *)"--max-time", (char *)"3",
        (char *)"-A", (char *)"Switchblade/0.2 (+https://github.com/anomalyco/switchblade)",
        (char *)"--", (char *)url, NULL
    };
    Gui2LinuxChildOpts opts = { .timeout_ms = 4000, .merge_stderr = false, .drain_to_eof = true };
    int code = 127;
    size_t got = gui2_linux_run_child(argv, &opts, buf, cap, &code);
    int http_status = 0;
    if (got >= 4u && buf[got - 4u] == '\n' &&
        isdigit((unsigned char)buf[got - 3u]) &&
        isdigit((unsigned char)buf[got - 2u]) &&
        isdigit((unsigned char)buf[got - 1u])) {
        http_status = (buf[got - 3u] - '0') * 100 +
                      (buf[got - 2u] - '0') * 10 +
                      (buf[got - 1u] - '0');
        got -= 4u;
        buf[got] = 0;
    }
    // Match dict_win.c: only HTTP 2xx and 404 count as an answer about the word.
    // curl --fail also exits 22 on 429/5xx, which must surface as ERR so the user can retry.
    if (code == 22) {
        if (reached_out && http_status == 404) *reached_out = true;
        free(buf);
        return NULL;
    }
    if (code != 0 || got == 0 || (http_status != 0 && (http_status < 200 || http_status >= 300))) {
        free(buf);
        return NULL;
    }
    if (reached_out) *reached_out = true;
    return buf;
}

static void ldict_urlencode(const char *src, char *dst, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    if (!dst || cap == 0) return;
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            if (o + 1 >= cap) break;
            dst[o++] = (char)c;
        } else {
            if (o + 3 >= cap) break;
            dst[o++] = '%';
            dst[o++] = hex[c >> 4];
            dst[o++] = hex[c & 0x0Fu];
        }
    }
    dst[o] = 0;
}

// Parse a MediaWiki heading line in [line, eol). Returns heading level (2..6) and trimmed title span.
static int ldict_parse_heading(const char *line, const char *eol, const char **title_out, size_t *tlen_out) {
    while (line < eol && *line == ' ') line++;
    while (eol > line && eol[-1] == ' ') eol--;
    int lvl = 0;
    while (line + lvl < eol && line[lvl] == '=') lvl++;
    if (lvl < 2 || lvl > 6 || (size_t)(eol - line) <= (size_t)(lvl * 2)) return 0;
    for (int i = 0; i < lvl; i++) {
        if (eol[-1 - i] != '=') return 0;
    }
    const char *ts = line + lvl;
    const char *te = eol - lvl;
    while (ts < te && *ts == ' ') ts++;
    while (te > ts && te[-1] == ' ') te--;
    if (ts >= te) return 0;
    *title_out = ts;
    *tlen_out = (size_t)(te - ts);
    return lvl;
}

static bool ldict_is_etym_title(const char *t, size_t n) {
    if (n == 9u && memcmp(t, "Etymology", 9u) == 0) return true;
    if (n > 10u && memcmp(t, "Etymology ", 10u) == 0) {
        for (size_t i = 10u; i < n; i++) {
            if (t[i] < '0' || t[i] > '9') return false;
        }
        return true;
    }
    return false;
}

// Extract the first English-section Etymology body from a newline-preserving Wiktionary extract.
static bool ldict_extract_etymology(const char *ext, char *out, size_t cap) {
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
        if (ldict_parse_heading(p, eol, &t, &tn) == 2) {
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
        int lvl = ldict_parse_heading(p, eol, &t, &tn);
        if (lvl >= 3 && ldict_is_etym_title(t, tn)) {
            const char *body = next;
            const char *stop = sec_end;
            for (const char *q = body; q < sec_end; ) {
                const char *qnl = (const char *)memchr(q, '\n', (size_t)(sec_end - q));
                const char *qeol = qnl ? qnl : sec_end;
                const char *qt = NULL;
                size_t qtn = 0;
                if (ldict_parse_heading(q, qeol, &qt, &qtn) >= 2) {
                    stop = q;
                    break;
                }
                q = qnl ? qnl + 1 : sec_end;
            }
            size_t el = gui2_linux_utf8_floor((const uint8_t *)body, (size_t)(stop - body), cap - 1u);
            memcpy(out, body, el);
            out[el] = 0;
            dict_trim_clean(out);
            return out[0] != 0;
        }
        p = next;
    }
    return false;
}

static size_t ldict_append(char *buf, size_t cap, size_t pos, const char *s) {
    if (!s || pos + 1 >= cap) return pos;
    size_t n = strlen(s);
    if (n > cap - 1 - pos) n = cap - 1 - pos;
    memcpy(buf + pos, s, n);
    pos += n;
    buf[pos] = 0;
    return pos;
}

typedef struct { uint64_t host; uint64_t seq; char word[96]; char slug[256]; } LDictJob;

static void *ldict_thread(void *arg) {
    LDictJob *j = (LDictJob *)arg;
    char enc[256]; ldict_urlencode(j->word, enc, sizeof(enc));

    char u_def[512], u_syn[512], u_wik[512];
    snprintf(u_def, sizeof(u_def), "https://api.dictionaryapi.dev/api/v2/entries/en/%s", enc);
    snprintf(u_syn, sizeof(u_syn), "https://api.datamuse.com/words?ml=%s&max=20", enc);
    snprintf(u_wik, sizeof(u_wik), "https://en.wiktionary.org/w/api.php?action=query&titles=%s&prop=extracts&explaintext=1&format=json", enc);

    bool def_reached = false;
    char *j_def = ldict_curl_get(u_def, 65536, &def_reached);
    char *j_syn = ldict_curl_get(u_syn, 32768, NULL);
    char *j_wik = ldict_curl_get(u_wik, 65536, NULL);

    char out[65536];
    size_t pos = 0;
    out[0] = 0;
    int defs = 0;
    bool has_etym = false;

    if (j_def || j_syn || j_wik) {
        char phon[96] = {0};
        ldict_extract_phonetic(j_def, phon, sizeof(phon));
        pos = ldict_append(out, sizeof(out), pos, "DICT_V1\tOK\tWiktionary · Datamuse\n");
        char hline[320];
        snprintf(hline, sizeof(hline), "HEAD\t%s\t\t%s\t\n", j->word, phon);
        pos = ldict_append(out, sizeof(out), pos, hline);

        // Parse definitions from dictionaryapi.dev JSON
        if (j_def) {
            const char *p = j_def;
            char last_pos[48] = {0};
            int sn = 1;
            while ((p = strstr(p, "\"partOfSpeech\"")) != NULL && defs < 8) {
                char pos_s[48] = {0};
                dict_json_str(p, "partOfSpeech", pos_s, sizeof(pos_s));
                if (pos_s[0] && strcmp(pos_s, last_pos) != 0) {
                    dict_copy_str(last_pos, sizeof(last_pos), pos_s);
                    char pl[96]; snprintf(pl, sizeof(pl), "POS\t%s\t\n", pos_s);
                    pos = ldict_append(out, sizeof(out), pos, pl);
                    sn = 1;
                }
                const char *next_pos = strstr(p + 14, "\"partOfSpeech\"");
                const char *dp = p;
                while ((dp = strstr(dp, "\"definition\"")) != NULL && (!next_pos || dp < next_pos) && defs < 8) {
                    char df[384] = {0}, ex[256] = {0};
                    dict_json_str(dp, "definition", df, sizeof(df));
                    const char *nx = strstr(dp + 12, "\"definition\"");
                    const char *ep = strstr(dp, "\"example\"");
                    if (ep && (!nx || ep < nx) && (!next_pos || ep < next_pos)) dict_json_str(ep, "example", ex, sizeof(ex));
                    if (df[0]) {
                        char dl[720];
                        snprintf(dl, sizeof(dl), "DEF\t%d\t0\t\t%s\t%s\t\n", sn++, df, ex);
                        pos = ldict_append(out, sizeof(out), pos, dl);
                        defs++;
                    }
                    dp += 12;
                }
                p += 14;
            }
        }

        // Parse synonyms from Datamuse JSON
        if (j_syn && strstr(j_syn, "\"word\"")) {
            const char *p = j_syn;
            int count = 0;
            while ((p = strstr(p, "\"word\"")) != NULL && count < 18) {
                char w[64] = {0};
                dict_json_str(p, "word", w, sizeof(w));
                const char *nx = strstr(p + 6, "\"word\"");
                bool is_core = (count < 5);
                const char *pr = strstr(p, "primary_rel");
                if (pr && (!nx || pr < nx)) is_core = true;
                if (w[0] && strcasecmp(w, j->word) != 0) {
                    if (count == 0) {
                        pos = ldict_append(out, sizeof(out), pos, "THES_POS\tsynonyms\nTHES_SENSE\t1\t\n");
                    }
                    char sl[128];
                    snprintf(sl, sizeof(sl), "SYN\t0\t%d\t\t%s\n", is_core ? 1 : 0, w);
                    pos = ldict_append(out, sizeof(out), pos, sl);
                    count++;
                }
                p += 6;
            }
        }

        // Parse English === Etymology === from Wiktionary extract
        if (j_wik) {
            size_t ext_cap = 32768u;
            char *ext = (char *)malloc(ext_cap);
            if (ext) {
                char eb[512];
                if (dict_json_str_ex(j_wik, "extract", ext, ext_cap, true) &&
                    ldict_extract_etymology(ext, eb, sizeof(eb))) {
                    char eln[600];
                    snprintf(eln, sizeof(eln), "ETYM\t\t%s\n", eb);
                    pos = ldict_append(out, sizeof(out), pos, eln);
                    has_etym = true;
                }
                free(ext);
            }
        }
    }

    // Synonyms alone (or empty HTTP 200 payloads like Datamuse "[]" and Wiktionary "missing")
    // are not a valid entry. Only cache complete lookups that fetched a real definition so a
    // transient outage on any service cannot pin a missing/partial entry for 30 days.
    if (defs == 0 && !has_etym) {
        out[0] = 0;
        const char *hdr = def_reached
            ? "DICT_V1\tMISS\tWiktionary · Datamuse\n"
            : "DICT_V1\tERR\tWiktionary · Datamuse\n";
        pos = ldict_append(out, sizeof(out), 0, hdr);
    } else if (defs > 0 && j_def && j_syn && j_wik) {
        ldict_write_cache(j->slug, out, pos);
    }

    free(j_def); free(j_syn); free(j_wik);
    bool publish = false;
    pthread_mutex_lock(&g_ldict_mu);
    if (j->seq == g_ldict_seq && pos > 0) {
        memcpy(g_ldict_tsv, out, pos + 1);
        g_ldict_len = pos;
        publish = true;
    }
    pthread_mutex_unlock(&g_ldict_mu);
    if (publish) gui2_linux_shell_post_menu(j->host, GUI2_MENU_DICT_READY, 0);
    free(j);
    return NULL;
}

uint64_t switchblade_mac_dict_lookup(const uint8_t *q, uint64_t ql, uint8_t *buf, uint64_t cap) {
    char word[96], slug[256];
    if (!buf || cap == 0 || !ldict_sanitize_word(q, ql, word, sizeof(word), slug, sizeof(slug))) return 0;
    return (uint64_t)ldict_read_cache(slug, (char *)buf, (size_t)cap);
}

uint64_t switchblade_mac_dict_request(uint64_t host, const uint8_t *q, uint64_t ql) {
    if (!host) return 0;
    char word[96], slug[256];
    bool ok = ldict_sanitize_word(q, ql, word, sizeof(word), slug, sizeof(slug));
    // Always invalidate any in-flight or unread result so a refused or newer query
    // can never inherit the previous word's reply.
    pthread_mutex_lock(&g_ldict_mu);
    uint64_t seq = ++g_ldict_seq;
    g_ldict_len = 0;
    pthread_mutex_unlock(&g_ldict_mu);
    if (!ok) return 0;
    LDictJob *j = (LDictJob *)calloc(1, sizeof(LDictJob));
    if (!j) return 0;
    j->host = host;
    j->seq = seq;
    dict_copy_str(j->word, sizeof(j->word), word);
    dict_copy_str(j->slug, sizeof(j->slug), slug);
    pthread_t th;
    if (pthread_create(&th, NULL, ldict_thread, j) != 0) { free(j); return 0; }
    pthread_detach(th);
    return 1;
}

uint64_t switchblade_mac_dict_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0) return 0;
    pthread_mutex_lock(&g_ldict_mu);
    size_t n = gui2_linux_utf8_floor((const uint8_t *)g_ldict_tsv, g_ldict_len, (size_t)cap);
    if (n > 0) memcpy(buf, g_ldict_tsv, n);
    g_ldict_len = 0;
    pthread_mutex_unlock(&g_ldict_mu);
    return (uint64_t)n;
}
