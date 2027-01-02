// Bounded, zero-dependency XPM3 icon decoder into a Cairo ARGB32 surface
// (included by libs/gui2/linux/icon_linux_render.c).
#pragma once

#include "icon_linux_internal.h"
#include <cairo/cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SB_XPM_MAX_FILE_BYTES (2LL * 1024LL * 1024LL)
#define SB_XPM_MAX_DIM        1024u
#define SB_XPM_MAX_COLORS     16384u
#define SB_XPM_MAX_CPP        8u
#define SB_XPM_MAX_STR_BYTES  16384u

typedef struct {
    uint32_t argb;
    uint8_t  key[SB_XPM_MAX_CPP];
    bool     used;
} SbXpmColorSlot;

typedef struct {
    const char *name;
    uint32_t    rgb;
} SbXpmNamedColor;

// Standard X11 rgb.txt color names (lowercase, spaces removed, "grey" folded to "gray").
static const SbXpmNamedColor sb_xpm_named_colors[] = {
    { "aliceblue", 0xF0F8FFu },      { "antiquewhite", 0xFAEBD7u },   { "aqua", 0x00FFFFu },
    { "aquamarine", 0x7FFFD4u },     { "azure", 0xF0FFFFu },          { "beige", 0xF5F5DCu },
    { "bisque", 0xFFE4C4u },         { "black", 0x000000u },          { "blanchedalmond", 0xFFEBCDu },
    { "blue", 0x0000FFu },           { "blueviolet", 0x8A2BE2u },     { "brown", 0xA52A2Au },
    { "burlywood", 0xDEB887u },      { "cadetblue", 0x5F9EA0u },      { "chartreuse", 0x7FFF00u },
    { "chocolate", 0xD2691Eu },      { "coral", 0xFF7F50u },          { "cornflowerblue", 0x6495EDu },
    { "cornsilk", 0xFFF8DCu },       { "crimson", 0xDC143Cu },        { "cyan", 0x00FFFFu },
    { "darkblue", 0x00008Bu },       { "darkcyan", 0x008B8Bu },       { "darkgoldenrod", 0xB8860Bu },
    { "darkgray", 0xA9A9A9u },       { "darkgreen", 0x006400u },      { "darkkhaki", 0xBDB76Bu },
    { "darkmagenta", 0x8B008Bu },    { "darkolivegreen", 0x556B2Fu }, { "darkorange", 0xFF8C00u },
    { "darkorchid", 0x9932CCu },     { "darkred", 0x8B0000u },        { "darksalmon", 0xE9967Au },
    { "darkseagreen", 0x8FBC8Fu },   { "darkslateblue", 0x483D8Bu },  { "darkslategray", 0x2F4F4Fu },
    { "darkturquoise", 0x00CED1u },  { "darkviolet", 0x9400D3u },     { "deeppink", 0xFF1493u },
    { "deepskyblue", 0x00BFFFu },    { "dimgray", 0x696969u },        { "dodgerblue", 0x1E90FFu },
    { "firebrick", 0xB22222u },      { "floralwhite", 0xFFFAF0u },    { "forestgreen", 0x228B22u },
    { "fuchsia", 0xFF00FFu },        { "gainsboro", 0xDCDCDCu },      { "ghostwhite", 0xF8F8FFu },
    { "gold", 0xFFD700u },           { "goldenrod", 0xDAA520u },      { "gray", 0xBEBEBEu },
    { "green", 0x00FF00u },          { "greenyellow", 0xADFF2Fu },    { "honeydew", 0xF0FFF0u },
    { "hotpink", 0xFF69B4u },        { "indianred", 0xCD5C5Cu },      { "indigo", 0x4B0082u },
    { "ivory", 0xFFFFF0u },          { "khaki", 0xF0E68Cu },          { "lavender", 0xE6E6FAu },
    { "lavenderblush", 0xFFF0F5u },  { "lawngreen", 0x7CFC00u },      { "lemonchiffon", 0xFFFACDu },
    { "lightblue", 0xADD8E6u },      { "lightcoral", 0xF08080u },     { "lightcyan", 0xE0FFFFu },
    { "lightgoldenrodyellow", 0xFAFAD2u }, { "lightgray", 0xD3D3D3u }, { "lightgreen", 0x90EE90u },
    { "lightpink", 0xFFB6C1u },      { "lightsalmon", 0xFFA07Au },    { "lightseagreen", 0x20B2AAu },
    { "lightskyblue", 0x87CEFAu },   { "lightslategray", 0x778899u }, { "lightsteelblue", 0xB0C4DEu },
    { "lightyellow", 0xFFFFE0u },    { "lime", 0x00FF00u },           { "limegreen", 0x32CD32u },
    { "linen", 0xFAF0E6u },          { "magenta", 0xFF00FFu },        { "maroon", 0xB03060u },
    { "mediumaquamarine", 0x66CDAAu }, { "mediumblue", 0x0000CDu },   { "mediumorchid", 0xBA55D3u },
    { "mediumpurple", 0x9370DBu },   { "mediumseagreen", 0x3CB371u }, { "mediumslateblue", 0x7B68EEu },
    { "mediumspringgreen", 0x00FA9Au }, { "mediumturquoise", 0x48D1CCu }, { "mediumvioletred", 0xC71585u },
    { "midnightblue", 0x191970u },   { "mintcream", 0xF5FFFAu },      { "mistyrose", 0xFFE4E1u },
    { "moccasin", 0xFFE4B5u },       { "navajowhite", 0xFFDEADu },    { "navy", 0x000080u },
    { "navyblue", 0x000080u },       { "oldlace", 0xFDF5E6u },        { "olive", 0x808000u },
    { "olivedrab", 0x6B8E23u },      { "orange", 0xFFA500u },         { "orangered", 0xFF4500u },
    { "orchid", 0xDA70D6u },         { "palegoldenrod", 0xEEE8AAu },  { "palegreen", 0x98FB98u },
    { "paleturquoise", 0xAFEEEEu },  { "palevioletred", 0xDB7093u },  { "papayawhip", 0xFFEFD5u },
    { "peachpuff", 0xFFDAB9u },      { "peru", 0xCD853Fu },           { "pink", 0xFFC0CBu },
    { "plum", 0xDDA0DDu },           { "powderblue", 0xB0E0E6u },     { "purple", 0xA020F0u },
    { "red", 0xFF0000u },            { "rosybrown", 0xBC8F8Fu },      { "royalblue", 0x4169E1u },
    { "saddlebrown", 0x8B4513u },    { "salmon", 0xFA8072u },         { "sandybrown", 0xF4A460u },
    { "seagreen", 0x2E8B57u },       { "seashell", 0xFFF5EEu },       { "sienna", 0xA0522Du },
    { "silver", 0xC0C0C0u },         { "skyblue", 0x87CEEBu },        { "slateblue", 0x6A5ACDu },
    { "slategray", 0x708090u },      { "snow", 0xFFFAFAu },           { "springgreen", 0x00FF7Fu },
    { "steelblue", 0x4682B4u },      { "tan", 0xD2B48Cu },            { "teal", 0x008080u },
    { "thistle", 0xD8BFD8u },        { "tomato", 0xFF6347u },         { "turquoise", 0x40E0D0u },
    { "violet", 0xEE82EEu },         { "violetred", 0xD02090u },      { "wheat", 0xF5DEB3u },
    { "white", 0xFFFFFFu },          { "whitesmoke", 0xF5F5F5u },     { "yellow", 0xFFFF00u },
    { "yellowgreen", 0x9ACD32u },
};

static inline bool sb_xpm_is_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static inline int sb_xpm_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static inline bool sb_xpm_parse_hex_chan(const char *s, size_t digits, uint32_t *out8) {
    uint32_t v = 0u;
    for (size_t i = 0; i < digits; i++) {
        int d = sb_xpm_hex_val(s[i]);
        if (d < 0) return false;
        v = (v << 4) | (uint32_t)d;
    }
    if (digits == 1u) *out8 = v * 17u;
    else if (digits == 2u) *out8 = v;
    else if (digits == 3u) *out8 = v >> 4;
    else if (digits == 4u) *out8 = v >> 8;
    else return false;
    return true;
}

static inline bool sb_xpm_parse_color(const char *s, size_t len, uint32_t *out_argb) {
    while (len > 0u && (s[0] == ' ' || s[0] == '\t')) { s++; len--; }
    while (len > 0u && (s[len - 1u] == ' ' || s[len - 1u] == '\t')) len--;
    if (len == 0u) return false;

    if (s[0] == '#') {
        size_t hlen = len - 1u;
        if (hlen != 3u && hlen != 6u && hlen != 9u && hlen != 12u) return false;
        size_t d = hlen / 3u;
        uint32_t r = 0u, g = 0u, b = 0u;
        if (!sb_xpm_parse_hex_chan(s + 1u, d, &r) ||
            !sb_xpm_parse_hex_chan(s + 1u + d, d, &g) ||
            !sb_xpm_parse_hex_chan(s + 1u + 2u * d, d, &b)) {
            return false;
        }
        *out_argb = 0xFF000000u | (r << 16) | (g << 8) | b;
        return true;
    }

    char norm[40];
    size_t n = 0u;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == ' ' || c == '\t') continue;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        if (n + 1u >= sizeof(norm)) return false;
        norm[n++] = (char)c;
    }
    norm[n] = '\0';
    if (n == 0u) return false;
    if (strcmp(norm, "none") == 0) {
        *out_argb = 0u;
        return true;
    }
    for (size_t i = 0; i + 4u <= n; i++) {
        if (memcmp(norm + i, "grey", 4u) == 0) norm[i + 2u] = 'a';
    }
    if (n >= 5u && n <= 7u && memcmp(norm, "gray", 4u) == 0) {
        uint32_t pct = 0u;
        bool all_digits = true;
        for (size_t i = 4u; i < n; i++) {
            if (norm[i] < '0' || norm[i] > '9') { all_digits = false; break; }
            pct = pct * 10u + (uint32_t)(norm[i] - '0');
        }
        if (all_digits && pct <= 100u) {
            uint32_t v = (pct * 255u + 50u) / 100u;
            *out_argb = 0xFF000000u | (v << 16) | (v << 8) | v;
            return true;
        }
    }
    size_t count = sizeof(sb_xpm_named_colors) / sizeof(sb_xpm_named_colors[0]);
    for (size_t i = 0; i < count; i++) {
        if (strcmp(norm, sb_xpm_named_colors[i].name) == 0) {
            *out_argb = 0xFF000000u | sb_xpm_named_colors[i].rgb;
            return true;
        }
    }
    return false;
}

// Return priority rank for an XPM color-key token (0 for symbolic 's', -1 if not a key).
static inline int sb_xpm_key_rank(const char *tok, size_t len) {
    if (len == 1u) {
        if (tok[0] == 'c') return 4;
        if (tok[0] == 'g') return 3;
        if (tok[0] == 'm') return 1;
        if (tok[0] == 's') return 0;
    } else if (len == 2u && tok[0] == 'g' && tok[1] == '4') {
        return 2;
    }
    return -1;
}

static inline bool sb_xpm_parse_color_entry(const char *s, size_t len, uint32_t cpp, uint32_t *out_argb) {
    if (len <= (size_t)cpp) return false;
    const char *p = s + cpp;
    const char *end = s + len;
    if (*p != ' ' && *p != '\t') return false;

    int best_rank = -1;
    uint32_t best_argb = 0u;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p >= end) break;
        const char *ks = p;
        while (p < end && *p != ' ' && *p != '\t') p++;
        int rank = sb_xpm_key_rank(ks, (size_t)(p - ks));
        if (rank < 0) return false;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        const char *vs = p;
        const char *ve = p;
        while (p < end) {
            const char *ts = p;
            while (p < end && *p != ' ' && *p != '\t') p++;
            if (ts > vs && sb_xpm_key_rank(ts, (size_t)(p - ts)) >= 0) {
                p = ts;
                break;
            }
            ve = p;
            while (p < end && (*p == ' ' || *p == '\t')) p++;
        }
        if (ve == vs) return false;
        if (rank > 0 && rank > best_rank) {
            uint32_t argb = 0u;
            if (sb_xpm_parse_color(vs, (size_t)(ve - vs), &argb)) {
                best_rank = rank;
                best_argb = argb;
            }
        }
    }
    if (best_rank <= 0) return false;
    *out_argb = best_argb;
    return true;
}

static inline bool sb_xpm_skip_comment(const char **cur, const char *end) {
    const char *p = *cur;
    if (p + 1 >= end || p[0] != '/') return false;
    if (p[1] == '*') {
        p += 2;
        while (p + 1 < end && !(p[0] == '*' && p[1] == '/')) p++;
        if (p + 1 >= end) return false;
        *cur = p + 2;
        return true;
    }
    if (p[1] == '/') {
        p += 2;
        while (p < end && *p != '\n') p++;
        *cur = p;
        return true;
    }
    return false;
}

static inline bool sb_xpm_next_string(
    const char **cur, const char *end, char **buf, size_t *cap, size_t *out_len
) {
    const char *p = *cur;
    while (p < end) {
        if (sb_xpm_is_ws(*p) || *p == ',') { p++; continue; }
        if (*p == '/' && p + 1 < end && (p[1] == '*' || p[1] == '/')) {
            if (!sb_xpm_skip_comment(&p, end)) return false;
            continue;
        }
        break;
    }
    if (p >= end || *p != '"') return false;
    p++;
    size_t n = 0u;
    while (p < end && *p != '"') {
        char ch = *p++;
        if (ch == '\n' || ch == '\r' || ch == '\0') return false;
        if (ch == '\\') {
            if (p >= end) return false;
            char esc = *p++;
            if (esc == '"' || esc == '\\') ch = esc;
            else if (esc == 't') ch = '\t';
            else return false;
        }
        if (n >= SB_XPM_MAX_STR_BYTES) return false;
        if (n + 1u >= *cap) {
            size_t ncap = *cap ? (*cap * 2u) : 256u;
            if (ncap > SB_XPM_MAX_STR_BYTES + 1u) ncap = SB_XPM_MAX_STR_BYTES + 1u;
            char *grown = (char *)realloc(*buf, ncap);
            if (!grown) return false;
            *buf = grown;
            *cap = ncap;
        }
        (*buf)[n++] = ch;
    }
    if (p >= end || *p != '"') return false;
    if (*cap == 0u) {
        *buf = (char *)malloc(16u);
        if (!*buf) return false;
        *cap = 16u;
    }
    (*buf)[n] = '\0';
    *cur = p + 1;
    *out_len = n;
    return true;
}

static inline bool sb_xpm_parse_u32(const char **cur, const char *end, uint32_t *out) {
    const char *p = *cur;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p >= end || *p < '0' || *p > '9') return false;
    uint64_t v = 0u;
    while (p < end && *p >= '0' && *p <= '9') {
        v = v * 10u + (uint64_t)(*p - '0');
        if (v > UINT32_MAX) return false;
        p++;
    }
    if (p < end && *p != ' ' && *p != '\t') return false;
    *cur = p;
    *out = (uint32_t)v;
    return true;
}

static inline bool sb_xpm_parse_i32(const char **cur, const char *end) {
    const char *p = *cur;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    bool neg = false;
    if (p < end && *p == '-') { neg = true; p++; }
    if (p >= end || *p < '0' || *p > '9') return false;
    uint64_t lim = neg ? ((uint64_t)INT32_MAX + 1u) : (uint64_t)INT32_MAX;
    uint64_t v = 0u;
    while (p < end && *p >= '0' && *p <= '9') {
        v = v * 10u + (uint64_t)(*p - '0');
        if (v > lim) return false;
        p++;
    }
    if (p < end && *p != ' ' && *p != '\t') return false;
    *cur = p;
    return true;
}

static inline bool sb_xpm_parse_header(
    const char *s, size_t len, size_t file_len,
    uint32_t *w, uint32_t *h, uint32_t *ncolors, uint32_t *cpp
) {
    const char *p = s, *end = s + len;
    if (!sb_xpm_parse_u32(&p, end, w) || !sb_xpm_parse_u32(&p, end, h) ||
        !sb_xpm_parse_u32(&p, end, ncolors) || !sb_xpm_parse_u32(&p, end, cpp)) {
        return false;
    }
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p < end) {
        if ((size_t)(end - p) >= 6u && memcmp(p, "XPMEXT", 6u) == 0 &&
            (p + 6 == end || p[6] == ' ' || p[6] == '\t')) {
            p += 6;
        } else {
            if (!sb_xpm_parse_i32(&p, end) || !sb_xpm_parse_i32(&p, end)) return false;
            while (p < end && (*p == ' ' || *p == '\t')) p++;
            if (p < end && (size_t)(end - p) >= 6u && memcmp(p, "XPMEXT", 6u) == 0 &&
                (p + 6 == end || p[6] == ' ' || p[6] == '\t')) {
                p += 6;
            }
        }
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p != end) return false;
    }
    if (*w == 0u || *w > SB_XPM_MAX_DIM || *h == 0u || *h > SB_XPM_MAX_DIM) return false;
    if (*ncolors == 0u || *ncolors > SB_XPM_MAX_COLORS) return false;
    if (*cpp == 0u || *cpp > SB_XPM_MAX_CPP) return false;
    uint64_t px_bytes = (uint64_t)(*w) * (uint64_t)(*h) * (uint64_t)(*cpp);
    uint64_t col_bytes = (uint64_t)(*ncolors) * ((uint64_t)(*cpp) + 4u);
    if (px_bytes > (uint64_t)file_len || col_bytes > (uint64_t)file_len) return false;
    return true;
}

static inline cairo_surface_t *sb_icon_load_xpm_surface(const char *path) {
    if (!path || !path[0]) return NULL;
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < 16 || st.st_size > SB_XPM_MAX_FILE_BYTES) {
        close(fd);
        return NULL;
    }
    size_t flen = (size_t)st.st_size;
    char *raw = (char *)malloc(flen);
    if (!raw) { close(fd); return NULL; }
    size_t got = 0u;
    while (got < flen) {
        ssize_t r = read(fd, raw + got, flen - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(raw); close(fd); return NULL;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (got != flen || memchr(raw, '\0', flen) != NULL) {
        free(raw);
        return NULL;
    }

    const char *p = raw, *end = raw + flen;
    while (p < end && sb_xpm_is_ws(*p)) p++;
    if ((size_t)(end - p) < 9u || memcmp(p, "/* XPM */", 9u) != 0) {
        free(raw);
        return NULL;
    }
    p += 9;
    while (p < end && *p != '{') {
        if (*p == '/' && p + 1 < end && (p[1] == '*' || p[1] == '/')) {
            if (!sb_xpm_skip_comment(&p, end)) { free(raw); return NULL; }
            continue;
        }
        if (*p == '"') { free(raw); return NULL; }
        p++;
    }
    if (p >= end || *p != '{') { free(raw); return NULL; }
    p++;

    char *sbuf = NULL;
    size_t scap = 0u, slen = 0u;
    SbXpmColorSlot *table = NULL;
    cairo_surface_t *img = NULL;
    uint32_t w = 0u, h = 0u, ncolors = 0u, cpp = 0u;

    if (!sb_xpm_next_string(&p, end, &sbuf, &scap, &slen) ||
        !sb_xpm_parse_header(sbuf, slen, flen, &w, &h, &ncolors, &cpp)) {
        goto fail;
    }

    uint32_t tcap = 16u;
    while (tcap < ncolors * 2u) tcap <<= 1;
    uint32_t tmask = tcap - 1u;
    table = (SbXpmColorSlot *)calloc((size_t)tcap, sizeof(*table));
    if (!table) goto fail;

    for (uint32_t ci = 0u; ci < ncolors; ci++) {
        uint32_t argb = 0u;
        if (!sb_xpm_next_string(&p, end, &sbuf, &scap, &slen) ||
            !sb_xpm_parse_color_entry(sbuf, slen, cpp, &argb)) {
            goto fail;
        }
        const uint8_t *key = (const uint8_t *)sbuf;
        uint32_t slot = (uint32_t)sb_icon_fnv1a_bytes(key, cpp) & tmask;
        while (table[slot].used && memcmp(table[slot].key, key, cpp) != 0) {
            slot = (slot + 1u) & tmask;
        }
        memcpy(table[slot].key, key, cpp);
        table[slot].argb = argb;
        table[slot].used = true;
    }

    img = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)w, (int)h);
    if (!img || cairo_surface_status(img) != CAIRO_STATUS_SUCCESS) goto fail;
    uint8_t *dst = cairo_image_surface_get_data(img);
    int stride = cairo_image_surface_get_stride(img);
    if (!dst || stride < (int)(w * 4u)) goto fail;

    size_t row_bytes = (size_t)w * (size_t)cpp;
    for (uint32_t y = 0u; y < h; y++) {
        if (!sb_xpm_next_string(&p, end, &sbuf, &scap, &slen) || slen != row_bytes) goto fail;
        uint32_t *row = (uint32_t *)(dst + (size_t)y * (size_t)stride);
        for (uint32_t x = 0u; x < w; x++) {
            const uint8_t *key = (const uint8_t *)sbuf + (size_t)x * (size_t)cpp;
            uint32_t slot = (uint32_t)sb_icon_fnv1a_bytes(key, cpp) & tmask;
            while (table[slot].used && memcmp(table[slot].key, key, cpp) != 0) {
                slot = (slot + 1u) & tmask;
            }
            if (!table[slot].used) goto fail;
            row[x] = table[slot].argb;
        }
    }

    cairo_surface_mark_dirty(img);
    free(table);
    free(sbuf);
    free(raw);
    return img;

fail:
    if (img) cairo_surface_destroy(img);
    free(table);
    free(sbuf);
    free(raw);
    return NULL;
}
