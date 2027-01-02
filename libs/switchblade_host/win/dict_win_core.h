// Pure UTF-8, lookup-word sanitization, and URL-encoding helpers for dict_win.c.
// No Win32 headers, so tests/dict_win_core_test.c can compile and run on any host.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

static inline size_t dict_utf8_encode(uint32_t cp, char *out) {
    if (cp < 0x80u) {
        out[0] = (char)cp;
        return 1u;
    }
    if (cp < 0x800u) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2u;
    }
    if (cp < 0x10000u) {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3u;
    }
    out[0] = (char)(0xF0u | (cp >> 18));
    out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = (char)(0x80u | (cp & 0x3Fu));
    return 4u;
}

// Decode one non-ASCII UTF-8 scalar (2..4 bytes); returns 0 for invalid, overlong, or surrogate input.
static inline size_t dict_utf8_decode(const uint8_t *s, size_t rem, uint32_t *cp_out) {
    if (rem < 2u) return 0u;
    uint8_t b0 = s[0];
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if ((s[1] & 0xC0u) != 0x80u) return 0u;
        *cp_out = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(s[1] & 0x3Fu);
        return 2u;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu && rem >= 3u) {
        if ((s[1] & 0xC0u) != 0x80u || (s[2] & 0xC0u) != 0x80u) return 0u;
        uint32_t cp = ((uint32_t)(b0 & 0x0Fu) << 12) | ((uint32_t)(s[1] & 0x3Fu) << 6) | (uint32_t)(s[2] & 0x3Fu);
        if (cp < 0x0800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return 0u;
        *cp_out = cp;
        return 3u;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u && rem >= 4u) {
        if ((s[1] & 0xC0u) != 0x80u || (s[2] & 0xC0u) != 0x80u || (s[3] & 0xC0u) != 0x80u) return 0u;
        uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(s[1] & 0x3Fu) << 12) |
                      ((uint32_t)(s[2] & 0x3Fu) << 6) | (uint32_t)(s[3] & 0x3Fu);
        if (cp < 0x10000u || cp > 0x10FFFFu) return 0u;
        *cp_out = cp;
        return 4u;
    }
    return 0u;
}

// Sanitize a lookup query into `word` (sent to dictionary/Wiktionary APIs) and `slug` (used for
// `<slug>.tsv` on Windows). Caller case is preserved because Wiktionary titles are case-sensitive
// (e.g. January, Paris, German vs german). Uppercase ASCII letters, periods, and non-ASCII UTF-8
// bytes are percent-encoded in `slug` using lowercase hex so case-distinct words never collide on
// case-insensitive Windows filesystems and abbreviations never form dotfiles or dot-segments.
static inline bool dict_clean_word(const uint8_t *q, uint64_t len, char *word, size_t word_cap,
                                   char *slug, size_t slug_cap) {
    static const char hex[] = "0123456789abcdef";
    if (!q || len == 0u || len > 80u || !word || word_cap < 8u || !slug || slug_cap < 8u) return false;
    size_t o = 0u, s = 0u;
    bool prev_sp = true;
    bool has_alnum = false;
    for (uint64_t i = 0u; i < len; ) {
        unsigned char c = q[i];
        if (c == ' ' || c == '\t') {
            if (!prev_sp) {
                if (o + 1u >= word_cap || s + 1u >= slug_cap) return false;
                word[o++] = ' ';
                slug[s++] = '_';
                prev_sp = true;
            }
            i++;
            continue;
        }
        bool is_upper = (c >= 'A' && c <= 'Z');
        bool is_alnum = is_upper || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (is_alnum || c == '-' || c == '\'') {
            if (o + 1u >= word_cap) return false;
            if (is_upper) {
                if (s + 3u >= slug_cap) return false;
                slug[s++] = '%';
                slug[s++] = hex[c >> 4];
                slug[s++] = hex[c & 0x0Fu];
            } else {
                if (s + 1u >= slug_cap) return false;
                slug[s++] = (c == '\'' ? '_' : (char)c);
            }
            word[o++] = (char)c;
            if (is_alnum) has_alnum = true;
            prev_sp = false;
            i++;
            continue;
        }
        if (c == '.') {
            // Allow abbreviations like e.g., i.e., a.m.; percent-encode in slug to avoid
            // dotfiles, dot-segments, and trailing-dot stripping on Windows.
            if (o + 1u >= word_cap || s + 3u >= slug_cap) return false;
            word[o++] = '.';
            slug[s++] = '%';
            slug[s++] = '2';
            slug[s++] = 'e';
            prev_sp = false;
            i++;
            continue;
        }
        if (c >= 0x80u) {
            uint32_t cp = 0u;
            size_t n = dict_utf8_decode(q + i, (size_t)(len - i), &cp);
            // Allow non-ASCII letters and combining marks (e.g. naive/cafe with accents); reject
            // C1 controls, Latin-1 symbols/operators, and Unicode line/BOM separators.
            if (n == 0u || cp < 0x00C0u || cp == 0x00D7u || cp == 0x00F7u ||
                cp == 0x2028u || cp == 0x2029u || cp == 0xFEFFu) {
                return false;
            }
            char enc[4];
            size_t en = dict_utf8_encode(cp, enc);
            if (en == 0u || o + en >= word_cap || s + en * 3u >= slug_cap) return false;
            for (size_t k = 0u; k < en; k++) {
                unsigned char eb = (unsigned char)enc[k];
                word[o++] = (char)eb;
                slug[s++] = '%';
                slug[s++] = hex[eb >> 4];
                slug[s++] = hex[eb & 0x0Fu];
            }
            has_alnum = true;
            prev_sp = false;
            i += (uint64_t)n;
            continue;
        }
        return false;
    }
    while (o > 0u && word[o - 1u] == ' ') o--;
    while (s > 0u && slug[s - 1u] == '_') s--;
    word[o] = 0;
    slug[s] = 0;
    return has_alnum && o > 0u && s > 0u;
}

static inline void dict_urlencode(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    size_t o = 0u;
    for (const unsigned char *p = (const unsigned char *)src; *p && o + 4u < cap; p++) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[o++] = (char)c;
        } else if (c == ' ') {
            dst[o++] = '%';
            dst[o++] = '2';
            dst[o++] = '0';
        } else {
            static const char hex[] = "0123456789ABCDEF";
            dst[o++] = '%';
            dst[o++] = hex[c >> 4];
            dst[o++] = hex[c & 0x0Fu];
        }
    }
    dst[o] = 0;
}
