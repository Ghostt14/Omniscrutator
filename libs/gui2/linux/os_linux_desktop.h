// Desktop Entry Specification 1.5 helpers for visibility filtering and D-Bus activation.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Reads one line of a .desktop file into `buf` (up to `cap - 1` bytes), draining any
// overflow through the next linefeed or EOF so the tail of a long comment or value is
// never parsed as a separate key or group header, and strips trailing CR/LF.
static inline bool os_lin_desktop_read_line(FILE *f, char *buf, size_t cap) {
    if (!f || !buf || cap < 2u) return false;
    if (!fgets(buf, (int)cap, f)) return false;
    size_t ll = strlen(buf);
    if (ll == cap - 1u && buf[ll - 1u] != '\n') {
        int ch;
        while ((ch = fgetc(f)) != EOF && ch != '\n') {}
    }
    while (ll > 0u && (buf[ll - 1u] == '\n' || buf[ll - 1u] == '\r')) buf[--ll] = '\0';
    return true;
}

#define OS_LIN_DESKTOP_EXEC_MAX_ARGS   4096u
#define OS_LIN_DESKTOP_EXEC_MAX_BYTES  131072u
#define OS_LIN_DESKTOP_ID_SET_MAX_CAP  524288u // power of two; 50% max load -> 262,144 IDs (4 MiB)

typedef enum {
    OS_LIN_DESKTOP_ID_ADDED = 0,
    OS_LIN_DESKTOP_ID_SEEN  = 1,
    OS_LIN_DESKTOP_ID_FULL  = 2,
} OsLinDesktopIdStatus;

// Dynamically growing open-addressing set of non-zero 64-bit desktop-file-ID hashes
// (0 marks an empty slot). Keeps higher-precedence Hidden=true / NoDisplay=true masks
// across large XDG trees without a small fixed cap.
typedef struct {
    uint64_t *slots;
    size_t    len;
    size_t    cap;
} OsLinDesktopIdSet;

static inline void os_lin_desktop_id_set_free(OsLinDesktopIdSet *s) {
    if (!s) return;
    free(s->slots);
    s->slots = NULL;
    s->len = 0u;
    s->cap = 0u;
}

static inline OsLinDesktopIdStatus os_lin_desktop_id_set_add(OsLinDesktopIdSet *s, uint64_t hash) {
    if (!s) return OS_LIN_DESKTOP_ID_FULL;
    if (hash == 0u) hash = 1u;
    if (s->cap > 0u) {
        size_t mask = s->cap - 1u;
        size_t idx = (size_t)((hash ^ (hash >> 32)) & (uint64_t)mask);
        while (s->slots[idx] != 0u) {
            if (s->slots[idx] == hash) return OS_LIN_DESKTOP_ID_SEEN;
            idx = (idx + 1u) & mask;
        }
        if ((s->len + 1u) * 2u <= s->cap) {
            s->slots[idx] = hash;
            s->len++;
            return OS_LIN_DESKTOP_ID_ADDED;
        }
    }
    if (s->cap >= OS_LIN_DESKTOP_ID_SET_MAX_CAP) return OS_LIN_DESKTOP_ID_FULL;
    size_t new_cap = s->cap ? s->cap * 2u : 512u;
    if (new_cap > OS_LIN_DESKTOP_ID_SET_MAX_CAP) new_cap = OS_LIN_DESKTOP_ID_SET_MAX_CAP;
    uint64_t *ns = (uint64_t *)calloc(new_cap, sizeof(uint64_t));
    if (!ns) return OS_LIN_DESKTOP_ID_FULL;
    size_t nmask = new_cap - 1u;
    for (size_t i = 0u; i < s->cap; i++) {
        uint64_t h = s->slots[i];
        if (h == 0u) continue;
        size_t idx = (size_t)((h ^ (h >> 32)) & (uint64_t)nmask);
        while (ns[idx] != 0u) idx = (idx + 1u) & nmask;
        ns[idx] = h;
    }
    free(s->slots);
    s->slots = ns;
    s->cap = new_cap;
    size_t idx = (size_t)((hash ^ (hash >> 32)) & (uint64_t)nmask);
    while (s->slots[idx] != 0u) idx = (idx + 1u) & nmask;
    s->slots[idx] = hash;
    s->len++;
    return OS_LIN_DESKTOP_ID_ADDED;
}

// True when ';'-separated desktop list contains `item` (length `item_len`).
static inline bool os_lin_desktop_list_has(const char *list, const char *item, size_t item_len) {
    if (!list || !list[0] || !item || item_len == 0u) return false;
    for (const char *p = list; *p; ) {
        size_t pl = strcspn(p, ";");
        if (pl == item_len && memcmp(p, item, pl) == 0) return true;
        p += pl + (p[pl] == ';' ? 1u : 0u);
    }
    return false;
}

// Desktop Entry Spec 1.5 section 6 (OnlyShowIn / NotShowIn):
// Walk ':'-separated XDG_CURRENT_DESKTOP entries in order; the first entry matching
// OnlyShowIn shows the file, and the first matching NotShowIn hides it. When no entry
// matches (including when XDG_CURRENT_DESKTOP is unset or empty), hide if OnlyShowIn
// is present and show otherwise.
static inline bool os_lin_desktop_should_show(bool has_only_in, const char *only_in,
                                              const char *not_in, const char *cur_desktop) {
    if (cur_desktop && cur_desktop[0]) {
        for (const char *c = cur_desktop; *c; ) {
            size_t cl = strcspn(c, ":");
            if (cl > 0u) {
                if (has_only_in && os_lin_desktop_list_has(only_in, c, cl)) return true;
                if (os_lin_desktop_list_has(not_in, c, cl)) return false;
            }
            c += cl + (c[cl] == ':' ? 1u : 0u);
        }
    }
    return !has_only_in;
}

// True when `name[0..len)` is a valid D-Bus well-known bus name (at least two non-empty
// '.'-separated elements, ASCII [A-Za-z0-9_-], no element starting with a digit, <= 255 bytes).
static inline bool os_lin_is_valid_dbus_name(const char *name, size_t len) {
    if (!name || len == 0u || len > 255u) return false;
    size_t dots = 0u;
    size_t elem_len = 0u;
    for (size_t i = 0u; i < len; i++) {
        char ch = name[i];
        if (ch == '.') {
            if (elem_len == 0u) return false;
            dots++;
            elem_len = 0u;
            continue;
        }
        bool is_alpha = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
        bool is_digit = (ch >= '0' && ch <= '9');
        bool is_punct = (ch == '_' || ch == '-');
        if (!is_alpha && !is_digit && !is_punct) return false;
        if (elem_len == 0u && is_digit) return false;
        elem_len++;
    }
    return elem_len > 0u && dots >= 1u;
}

// Extract the desktop file ID (basename without trailing ".desktop") when it is a valid
// D-Bus well-known bus name that cannot be mistaken for a CLI option flag.
static inline bool os_lin_desktop_path_dbus_id(const char *path, char *out, size_t out_sz) {
    if (!path || !out || out_sz == 0u) return false;
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    size_t blen = strlen(base);
    if (blen <= 8u || strcmp(base + blen - 8u, ".desktop") != 0) return false;
    size_t id_len = blen - 8u;
    if (id_len >= out_sz || base[0] == '-' || !os_lin_is_valid_dbus_name(base, id_len)) return false;
    memcpy(out, base, id_len);
    out[id_len] = '\0';
    return true;
}

// Undo the Freedesktop Desktop Entry 1.5 section 4 string-value escapes
// (\s, \n, \t, \r, \\). When `is_list` is true, unescaped ';' becomes `list_sep`
// and '\;' becomes a literal ';' in the same pass so "\\;" remains a literal
// backslash followed by a separator. Unknown \x sequences are kept verbatim so
// non-conforming single-escaped Exec lines still parse.
static inline size_t os_lin_desktop_unescape_value(
    const char *src, char *dst, size_t dst_sz, bool is_list, char list_sep
) {
    if (!dst || dst_sz == 0u) return 0u;
    if (!src) { dst[0] = '\0'; return 0u; }
    size_t o = 0u;
    for (size_t i = 0u; src[i] && o + 1u < dst_sz; ) {
        if (src[i] == '\\' && src[i + 1u]) {
            char n = src[i + 1u];
            char rep = 0;
            if (n == 's') rep = ' ';
            else if (n == 'n') rep = '\n';
            else if (n == 't') rep = '\t';
            else if (n == 'r') rep = '\r';
            else if (n == '\\') rep = '\\';
            else if (is_list && n == ';') rep = ';';
            if (rep != 0) {
                dst[o++] = rep;
                i += 2u;
                continue;
            }
        } else if (is_list && src[i] == ';') {
            dst[o++] = list_sep;
            i++;
            continue;
        }
        dst[o++] = src[i++];
    }
    dst[o] = '\0';
    return o;
}

static inline size_t os_lin_desktop_unescape_string(const char *src, char *dst, size_t dst_sz) {
    return os_lin_desktop_unescape_value(src, dst, dst_sz, false, 0);
}

static inline size_t os_lin_desktop_unescape_list(
    const char *src, char *dst, size_t dst_sz, char list_sep
) {
    return os_lin_desktop_unescape_value(src, dst, dst_sz, true, list_sep);
}

typedef struct {
    const char *lang;
    size_t      lang_len;
    const char *country;
    size_t      country_len;
    const char *mod;
    size_t      mod_len;
} OsLinDesktopLocale;

// Parse `lang[_COUNTRY][.ENCODING][@MODIFIER]` (Desktop Entry Spec 1.5 section 5),
// stripping `.ENCODING`. Returns false when empty or when a present separator is
// followed by an empty component.
static inline bool os_lin_desktop_locale_parse(const char *s, size_t len, OsLinDesktopLocale *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!s || len == 0u) return false;
    size_t head = len;
    const char *at = (const char *)memchr(s, '@', head);
    if (at) {
        size_t pos = (size_t)(at - s);
        if (pos + 1u >= head) return false;
        out->mod = at + 1;
        out->mod_len = head - pos - 1u;
        head = pos;
    }
    const char *dot = (const char *)memchr(s, '.', head);
    if (dot) {
        size_t pos = (size_t)(dot - s);
        if (pos + 1u >= head) return false;
        head = pos;
    }
    const char *us = (const char *)memchr(s, '_', head);
    if (us) {
        size_t pos = (size_t)(us - s);
        if (pos + 1u >= head) return false;
        out->country = us + 1;
        out->country_len = head - pos - 1u;
        head = pos;
    }
    if (head == 0u) return false;
    out->lang = s;
    out->lang_len = head;
    return true;
}

// Resolve the active LC_MESSAGES locale using POSIX precedence
// (LC_ALL > LC_MESSAGES > LANG, skipping unset or empty values). C and POSIX
// select only unlocalized default keys (lang_len == 0).
static inline void os_lin_desktop_locale_from_env(OsLinDesktopLocale *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    const char *raw = getenv("LC_ALL");
    if (!raw || !raw[0]) raw = getenv("LC_MESSAGES");
    if (!raw || !raw[0]) raw = getenv("LANG");
    if (!raw || !raw[0]) return;
    if (!os_lin_desktop_locale_parse(raw, strlen(raw), out)) {
        memset(out, 0, sizeof(*out));
        return;
    }
    if (out->country_len == 0u && out->mod_len == 0u &&
        ((out->lang_len == 1u && out->lang[0] == 'C') ||
         (out->lang_len == 5u && memcmp(out->lang, "POSIX", 5u) == 0))) {
        memset(out, 0, sizeof(*out));
    }
}

// Desktop Entry Spec 1.5 section 5 match precedence for `base` / `base[LOCALE]`:
//   5 = lang_COUNTRY@MODIFIER, 4 = lang_COUNTRY, 3 = lang@MODIFIER,
//   2 = lang, 1 = unlocalized `base`, 0 = no match.
static inline int os_lin_desktop_locale_key_rank(const char *key, const char *base,
                                                 const OsLinDesktopLocale *loc) {
    if (!key || !base) return 0;
    size_t blen = strlen(base);
    if (strncmp(key, base, blen) != 0) return 0;
    if (key[blen] == '\0') return 1;
    if (key[blen] != '[' || !loc || loc->lang_len == 0u) return 0;
    const char *p = key + blen + 1u;
    size_t plen = strlen(p);
    if (plen < 2u || p[plen - 1u] != ']') return 0;
    plen--;
    if (memchr(p, ']', plen) != NULL || memchr(p, '[', plen) != NULL) return 0;
    OsLinDesktopLocale k;
    if (!os_lin_desktop_locale_parse(p, plen, &k)) return 0;
    if (k.lang_len != loc->lang_len || memcmp(k.lang, loc->lang, k.lang_len) != 0) return 0;
    if (k.country_len > 0u &&
        (k.country_len != loc->country_len || memcmp(k.country, loc->country, k.country_len) != 0)) {
        return 0;
    }
    if (k.mod_len > 0u &&
        (k.mod_len != loc->mod_len || memcmp(k.mod, loc->mod, k.mod_len) != 0)) {
        return 0;
    }
    if (k.country_len > 0u && k.mod_len > 0u) return 5;
    if (k.country_len > 0u) return 4;
    if (k.mod_len > 0u) return 3;
    return 2;
}

// Update `dst` (unescaped) when `key` matches `base` or `base[LOCALE]` with strictly
// higher precedence than `*best_rank` and a non-empty value. Returns true whenever `key`
// is `base` or starts with `base[`.
static inline bool os_lin_desktop_pick_localized_value(
    const char *key, const char *base, const char *val,
    const OsLinDesktopLocale *loc, int *best_rank, char *dst, size_t dst_sz,
    bool is_list, char list_sep
) {
    if (!key || !base) return false;
    size_t blen = strlen(base);
    if (strncmp(key, base, blen) != 0 || (key[blen] != '\0' && key[blen] != '[')) return false;
    int rank = os_lin_desktop_locale_key_rank(key, base, loc);
    if (rank > 0 && best_rank && rank > *best_rank && val && val[0]) {
        (void)os_lin_desktop_unescape_value(val, dst, dst_sz, is_list, list_sep);
        *best_rank = rank;
    }
    return true;
}

static inline bool os_lin_desktop_pick_localized(
    const char *key, const char *base, const char *val,
    const OsLinDesktopLocale *loc, int *best_rank, char *dst, size_t dst_sz
) {
    return os_lin_desktop_pick_localized_value(key, base, val, loc, best_rank, dst, dst_sz, false, 0);
}

static inline bool os_lin_desktop_pick_localized_list(
    const char *key, const char *base, const char *val,
    const OsLinDesktopLocale *loc, int *best_rank, char *dst, size_t dst_sz, char list_sep
) {
    return os_lin_desktop_pick_localized_value(key, base, val, loc, best_rank, dst, dst_sz, true, list_sep);
}

typedef struct {
    const char *chdir_to;     // last -C/--chdir operand in this env call, or NULL
    bool        path_changed; // true when -i/-, -u PATH, or PATH= appeared
    const char *path_value;   // new PATH when path_changed is true, or NULL if unset
} OsLinEnvStep;

// Advance *idx past `env` options and leading NAME=VALUE operands to the wrapped command
// (POSIX / GNU env(1), no shell), optionally recording the resulting directory and PATH change.
// Returns false on unknown flags (including -S) or missing option operands so callers fail closed.
static inline bool os_lin_skip_env_args_ex(char *const *argv, size_t argc, size_t *idx,
                                           OsLinEnvStep *step) {
    if (!argv || !idx || *idx >= argc) return false;
    OsLinEnvStep s = { NULL, false, NULL };
    size_t i = *idx + 1u;
    while (i < argc && argv[i]) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) { i++; break; }
        if (strcmp(a, "-") == 0) { s.path_changed = true; s.path_value = NULL; i++; break; }
        if (strcmp(a, "-i") == 0 || strcmp(a, "--ignore-environment") == 0) {
            s.path_changed = true; s.path_value = NULL; i++;
        } else if (strcmp(a, "-0") == 0 || strcmp(a, "--null") == 0 ||
                   strcmp(a, "-v") == 0 || strcmp(a, "--debug") == 0) {
            i++;
        } else if (strncmp(a, "--unset=", 8u) == 0) {
            if (strcmp(a + 8, "PATH") == 0) { s.path_changed = true; s.path_value = NULL; }
            i++;
        } else if (strncmp(a, "--chdir=", 8u) == 0) {
            s.chdir_to = a + 8; i++;
        } else if (strcmp(a, "-u") == 0 || strcmp(a, "--unset") == 0) {
            if (i + 1u >= argc || !argv[i + 1u]) return false;
            if (strcmp(argv[i + 1u], "PATH") == 0) { s.path_changed = true; s.path_value = NULL; }
            i += 2u;
        } else if (strcmp(a, "-C") == 0 || strcmp(a, "--chdir") == 0) {
            if (i + 1u >= argc || !argv[i + 1u]) return false;
            s.chdir_to = argv[i + 1u]; i += 2u;
        } else if (a[0] == '-' && a[1] == 'u' && a[2] != '\0') {
            if (strcmp(a + 2, "PATH") == 0) { s.path_changed = true; s.path_value = NULL; }
            i++;
        } else if (a[0] == '-' && a[1] == 'C' && a[2] != '\0') {
            s.chdir_to = a + 2; i++;
        } else if (a[0] != '-' && a[0] != '=' && strchr(a, '=') != NULL) {
            if (strncmp(a, "PATH=", 5u) == 0) { s.path_changed = true; s.path_value = a + 5; }
            i++;
        } else if (a[0] == '-') {
            return false;
        } else {
            break;
        }
    }
    while (i < argc && argv[i] && argv[i][0] != '=' && strchr(argv[i], '=') != NULL) {
        if (strncmp(argv[i], "PATH=", 5u) == 0) { s.path_changed = true; s.path_value = argv[i] + 5; }
        i++;
    }
    if (step) *step = s;
    *idx = i;
    return true;
}

static inline bool os_lin_skip_env_args(char *const *argv, size_t argc, size_t *idx) {
    return os_lin_skip_env_args_ex(argv, argc, idx, NULL);
}

typedef struct {
    char  *pool;
    size_t pool_len;
    char **argv;
    size_t argc;
} OsLinExecArgv;

static inline void os_lin_exec_argv_free(OsLinExecArgv *a) {
    if (!a) return;
    free(a->argv);
    free(a->pool);
    a->argv = NULL;
    a->pool = NULL;
    a->pool_len = 0u;
    a->argc = 0u;
}

typedef struct {
    char   *pool;
    size_t  pool_len;
    size_t  pool_cap;
    size_t *offs;
    size_t  argc;
    size_t  argv_cap;
} OsLinExecBuf;

static inline bool os_lin_exec_buf_reserve_pool(OsLinExecBuf *b, size_t extra) {
    if (extra > OS_LIN_DESKTOP_EXEC_MAX_BYTES - b->pool_len) return false;
    size_t need = b->pool_len + extra;
    if (need <= b->pool_cap) return true;
    size_t cap = b->pool_cap ? b->pool_cap : 256u;
    while (cap < need) {
        cap = (cap > OS_LIN_DESKTOP_EXEC_MAX_BYTES / 2u) ? OS_LIN_DESKTOP_EXEC_MAX_BYTES : cap * 2u;
    }
    char *np = (char *)realloc(b->pool, cap);
    if (!np) return false;
    b->pool = np;
    b->pool_cap = cap;
    return true;
}

static inline bool os_lin_exec_buf_putc(OsLinExecBuf *b, char c) {
    if (!os_lin_exec_buf_reserve_pool(b, 1u)) return false;
    b->pool[b->pool_len++] = c;
    return true;
}

static inline bool os_lin_exec_buf_puts(OsLinExecBuf *b, const char *s, size_t n) {
    if (n == 0u) return true;
    if (!os_lin_exec_buf_reserve_pool(b, n)) return false;
    memcpy(b->pool + b->pool_len, s, n);
    b->pool_len += n;
    return true;
}

static inline bool os_lin_exec_buf_push_arg(OsLinExecBuf *b, size_t off) {
    if (b->argc >= OS_LIN_DESKTOP_EXEC_MAX_ARGS) return false;
    if (b->argc == b->argv_cap) {
        size_t cap = b->argv_cap ? b->argv_cap * 2u : 32u;
        if (cap > OS_LIN_DESKTOP_EXEC_MAX_ARGS) cap = OS_LIN_DESKTOP_EXEC_MAX_ARGS;
        size_t *no = (size_t *)realloc(b->offs, cap * sizeof(size_t));
        if (!no) return false;
        b->offs = no;
        b->argv_cap = cap;
    }
    b->offs[b->argc++] = off;
    return true;
}

static inline bool os_lin_desktop_is_drop_field_code(char c) {
    return c == 'f' || c == 'F' || c == 'u' || c == 'U' ||
           c == 'd' || c == 'D' || c == 'n' || c == 'N' ||
           c == 'v' || c == 'm';
}

// Parse a raw Freedesktop Desktop Entry Exec= value directly into a dynamically grown
// NULL-terminated argv[] (no Bourne shell). Applies general string-value unescaping first,
// then Exec quoting and field codes. Fails closed (returns false) instead of silently
// dropping arguments or truncating tokens when exceeding the safety bounds or on OOM.
static inline bool os_lin_parse_desktop_exec_argv_alloc(
    const char *exec_line, const char *name, const char *icon, const char *desktop_path,
    OsLinExecArgv *out
) {
    if (!out) return false;
    out->pool = NULL;
    out->pool_len = 0u;
    out->argv = NULL;
    out->argc = 0u;
    if (!exec_line) return false;

    size_t raw_len = strlen(exec_line);
    if (raw_len > OS_LIN_DESKTOP_EXEC_MAX_BYTES) return false;
    char stack_buf[2048];
    char *heap_buf = NULL;
    char *line = stack_buf;
    size_t line_sz = sizeof(stack_buf);
    if (raw_len + 1u > sizeof(stack_buf)) {
        heap_buf = (char *)malloc(raw_len + 1u);
        if (!heap_buf) return false;
        line = heap_buf;
        line_sz = raw_len + 1u;
    }
    (void)os_lin_desktop_unescape_string(exec_line, line, line_sz);

    OsLinExecBuf b = { 0 };
    size_t i = 0u;
    while (line[i]) {
        while (line[i] == ' ' || line[i] == '\t') i++;
        if (!line[i]) break;
        size_t tok_start = b.pool_len;
        char quote = 0;
        bool drop_tok = false;
        bool has_literal = false;
        bool emit_icon = false;
        while (line[i]) {
            char c = line[i];
            if (quote) {
                if (quote == '"' && c == '\\' && line[i + 1u]) {
                    char next = line[i + 1u];
                    if (next == '"' || next == '`' || next == '$' || next == '\\') {
                        if (!os_lin_exec_buf_putc(&b, next)) goto fail;
                        has_literal = true;
                        i += 2u;
                        continue;
                    }
                }
                if (c == quote) { quote = 0; i++; continue; }
            } else {
                if (c == ' ' || c == '\t') break;
                if (c == '"' || c == '\'') { quote = c; i++; continue; }
                if (c == '\\' && line[i + 1u]) {
                    if (!os_lin_exec_buf_putc(&b, line[i + 1u])) goto fail;
                    has_literal = true;
                    i += 2u;
                    continue;
                }
            }
            if (c == '%' && line[i + 1u]) {
                char fc = line[i + 1u];
                if (fc == '%') {
                    if (!os_lin_exec_buf_putc(&b, '%')) goto fail;
                    has_literal = true;
                    i += 2u;
                    continue;
                }
                if (fc == 'i') {
                    char after = line[i + 2u];
                    if (icon && icon[0] && !quote && !has_literal &&
                        (after == '\0' || after == ' ' || after == '\t')) {
                        emit_icon = true;
                    } else {
                        drop_tok = true;
                    }
                    i += 2u;
                    continue;
                }
                if (fc == 'c') {
                    if (name && name[0]) {
                        if (!os_lin_exec_buf_puts(&b, name, strlen(name))) goto fail;
                        has_literal = true;
                    } else {
                        drop_tok = true;
                    }
                    i += 2u;
                    continue;
                }
                if (fc == 'k') {
                    if (desktop_path && desktop_path[0]) {
                        if (!os_lin_exec_buf_puts(&b, desktop_path, strlen(desktop_path))) goto fail;
                        has_literal = true;
                    } else {
                        drop_tok = true;
                    }
                    i += 2u;
                    continue;
                }
                if (os_lin_desktop_is_drop_field_code(fc)) {
                    drop_tok = true;
                    i += 2u;
                    continue;
                }
            }
            if (!os_lin_exec_buf_putc(&b, c)) goto fail;
            has_literal = true;
            i++;
        }
        if (emit_icon) {
            b.pool_len = tok_start;
            size_t ilen = strlen(icon);
            size_t o1 = b.pool_len;
            if (!os_lin_exec_buf_puts(&b, "--icon", 7u) || !os_lin_exec_buf_push_arg(&b, o1)) goto fail;
            size_t o2 = b.pool_len;
            if (!os_lin_exec_buf_puts(&b, icon, ilen + 1u) || !os_lin_exec_buf_push_arg(&b, o2)) goto fail;
            continue;
        }
        if (drop_tok) {
            b.pool_len = tok_start;
            continue;
        }
        if (!os_lin_exec_buf_putc(&b, '\0') || !os_lin_exec_buf_push_arg(&b, tok_start)) goto fail;
    }

    char **argv = (char **)malloc((b.argc + 1u) * sizeof(char *));
    if (!argv) goto fail;
    for (size_t k = 0u; k < b.argc; k++) argv[k] = b.pool + b.offs[k];
    argv[b.argc] = NULL;
    free(b.offs);
    free(heap_buf);
    out->pool = b.pool;
    out->pool_len = b.pool_len;
    out->argv = argv;
    out->argc = b.argc;
    return true;

fail:
    free(b.offs);
    free(b.pool);
    free(heap_buf);
    return false;
}
