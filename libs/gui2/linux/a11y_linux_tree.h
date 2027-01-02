// Validated, cycle-safe accessibility tree, UTF-8 code-point helpers, and
// AT-SPI2 role/state mappings for Linux (libs/gui2/linux/a11y_linux_tree.h).
#pragma once

#include "../../ui/ui_host_abi.h"
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Re-verify UiA11yNode ABI invariants at the Linux AT-SPI2 boundary.
_Static_assert(sizeof(UiA11yNode) == 64, "UiA11yNode: size");
_Static_assert(_Alignof(UiA11yNode) == 8, "UiA11yNode: align");
_Static_assert(offsetof(UiA11yNode, id) == 0, "UiA11yNode.id");
_Static_assert(offsetof(UiA11yNode, parent) == 8, "UiA11yNode.parent");
_Static_assert(offsetof(UiA11yNode, x) == 16, "UiA11yNode.x");
_Static_assert(offsetof(UiA11yNode, y) == 20, "UiA11yNode.y");
_Static_assert(offsetof(UiA11yNode, w) == 24, "UiA11yNode.w");
_Static_assert(offsetof(UiA11yNode, h) == 28, "UiA11yNode.h");
_Static_assert(offsetof(UiA11yNode, label_at) == 32, "UiA11yNode.label_at");
_Static_assert(offsetof(UiA11yNode, label_len) == 36, "UiA11yNode.label_len");
_Static_assert(offsetof(UiA11yNode, value_at) == 40, "UiA11yNode.value_at");
_Static_assert(offsetof(UiA11yNode, value_len) == 44, "UiA11yNode.value_len");
_Static_assert(offsetof(UiA11yNode, pos_in_set) == 48, "UiA11yNode.pos_in_set");
_Static_assert(offsetof(UiA11yNode, set_size) == 52, "UiA11yNode.set_size");
_Static_assert(offsetof(UiA11yNode, role) == 56, "UiA11yNode.role");
_Static_assert(offsetof(UiA11yNode, flags) == 57, "UiA11yNode.flags");

#define SB_A11Y_MAX_NODES          16384u
#define SB_A11Y_MAX_TEXT_BYTES     (16u * 1024u * 1024u)
#define SB_A11Y_MAX_ANNOUNCE_BYTES (64u * 1024u)
#define SB_A11Y_MAX_DEPTH          128u
#define SB_A11Y_PATH_PREFIX        "/org/a11y/atspi/accessible/"
#define SB_A11Y_ROOT_PATH          "/org/a11y/atspi/accessible/root"
#define SB_A11Y_CACHE_PATH         "/org/a11y/atspi/cache"
#define SB_A11Y_NULL_PATH          "/org/a11y/atspi/null"
#define SB_A11Y_PATH_BUF           64u
#define SB_A11Y_NONE               UINT32_MAX

// AT-SPI2 constants matching at-spi2-core atspi-constants.h.
#define SB_ATSPI_ROLE_DIALOG      16u
#define SB_ATSPI_ROLE_LABEL       29u
#define SB_ATSPI_ROLE_LIST        31u
#define SB_ATSPI_ROLE_LIST_ITEM   32u
#define SB_ATSPI_ROLE_BUTTON      43u
#define SB_ATSPI_ROLE_SCROLL_PANE 49u
#define SB_ATSPI_ROLE_TABLE       55u
#define SB_ATSPI_ROLE_UNKNOWN     67u
#define SB_ATSPI_ROLE_APPLICATION 75u
#define SB_ATSPI_ROLE_EMBEDDED    78u
#define SB_ATSPI_ROLE_ENTRY       79u
#define SB_ATSPI_ROLE_HEADING     83u
#define SB_ATSPI_ROLE_GROUPING    99u
#define SB_ATSPI_ROLE_SWITCH      130u

#define SB_ATSPI_STATE_ACTIVE      1u
#define SB_ATSPI_STATE_CHECKED     4u
#define SB_ATSPI_STATE_EDITABLE    7u
#define SB_ATSPI_STATE_ENABLED     8u
#define SB_ATSPI_STATE_EXPANDABLE  9u
#define SB_ATSPI_STATE_EXPANDED    10u
#define SB_ATSPI_STATE_FOCUSABLE   11u
#define SB_ATSPI_STATE_FOCUSED     12u
#define SB_ATSPI_STATE_MODAL       16u
#define SB_ATSPI_STATE_SELECTABLE  22u
#define SB_ATSPI_STATE_SELECTED    23u
#define SB_ATSPI_STATE_SENSITIVE   24u
#define SB_ATSPI_STATE_SHOWING     25u
#define SB_ATSPI_STATE_SINGLE_LINE 26u
#define SB_ATSPI_STATE_VISIBLE     30u
#define SB_ATSPI_STATE_CHECKABLE   41u

#define SB_ATSPI_LIVE_POLITE    1
#define SB_ATSPI_LIVE_ASSERTIVE 2

#define SB_ATSPI_GRAN_CHAR      0u
#define SB_ATSPI_GRAN_WORD      1u
#define SB_ATSPI_GRAN_SENTENCE  2u
#define SB_ATSPI_GRAN_LINE      3u
#define SB_ATSPI_GRAN_PARAGRAPH 4u

#define SB_ATSPI_COORD_SCREEN 0u
#define SB_ATSPI_COORD_WINDOW 1u
#define SB_ATSPI_COORD_PARENT 2u

#define SB_ATSPI_LAYER_WIDGET 3u
#define SB_ATSPI_LAYER_POPUP  5u
#define SB_ATSPI_LAYER_WINDOW 7u

static inline bool sb_a11y_valid_host_handle(uint64_t host) {
    uint32_t gen = (uint32_t)(host >> 32);
    uint32_t slot1 = (uint32_t)(host & 0xFFFFFFFFu);
    return gen != 0u && slot1 >= 1u && slot1 <= UI_MAX_WINDOWS;
}

// Strict UTF-8 check rejecting overlongs, surrogates, > U+10FFFF, and embedded NUL
// (D-Bus STRING values disallow both invalid UTF-8 and embedded NUL bytes).
static inline bool sb_a11y_utf8_valid_no_nul(const uint8_t *s, size_t len) {
    if (len == 0) return true;
    if (!s) return false;
    size_t i = 0;
    while (i < len) {
        uint8_t b0 = s[i];
        if (b0 == 0u) return false;
        if (b0 < 0x80u) { i += 1; continue; }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1 >= len || (s[i + 1] & 0xC0u) != 0x80u) return false;
            i += 2;
        } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2 >= len) return false;
            uint8_t b1 = s[i + 1], b2 = s[i + 2];
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
            if (b0 == 0xE0u && b1 < 0xA0u) return false;
            if (b0 == 0xEDu && b1 >= 0xA0u) return false;
            i += 3;
        } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3 >= len) return false;
            uint8_t b1 = s[i + 1], b2 = s[i + 2], b3 = s[i + 3];
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return false;
            if (b0 == 0xF0u && b1 < 0x90u) return false;
            if (b0 == 0xF4u && b1 >= 0x90u) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

static inline char *sb_a11y_dup_bytes(const uint8_t *s, size_t len) {
    char *out = (char *)malloc(len + 1u);
    if (!out) return NULL;
    if (len > 0 && s) memcpy(out, s, len);
    out[len] = '\0';
    return out;
}

static inline size_t sb_a11y_utf8_step(const char *s, size_t byte_len, size_t pos) {
    if (pos >= byte_len) return byte_len;
    uint8_t b = (uint8_t)s[pos];
    size_t w = (b < 0x80u) ? 1u : ((b & 0xE0u) == 0xC0u) ? 2u : ((b & 0xF0u) == 0xE0u) ? 3u : 4u;
    return (pos + w <= byte_len) ? (pos + w) : byte_len;
}

static inline int32_t sb_a11y_utf8_cp_count(const char *s, size_t byte_len) {
    if (!s || byte_len == 0) return 0;
    size_t n = 0;
    for (size_t i = 0; i < byte_len; i++) {
        if (((uint8_t)s[i] & 0xC0u) != 0x80u) n++;
    }
    return (n > (size_t)INT32_MAX) ? INT32_MAX : (int32_t)n;
}

static inline size_t sb_a11y_utf8_cp_to_byte(const char *s, size_t byte_len, int32_t cp_idx) {
    if (!s || cp_idx <= 0) return 0;
    size_t pos = 0;
    int32_t cur = 0;
    while (pos < byte_len && cur < cp_idx) {
        pos = sb_a11y_utf8_step(s, byte_len, pos);
        cur++;
    }
    return pos;
}

static inline bool sb_a11y_is_ascii_space(uint8_t b) {
    return b == ' ' || b == '\t' || b == '\n' || b == '\r' || b == '\v' || b == '\f';
}

// Returns a newly allocated UTF-8 substring for [start_cp, end_cp) (end_cp == -1 means end).
static inline char *sb_a11y_utf8_slice_cp(const char *s, size_t byte_len,
                                          int32_t start_cp, int32_t end_cp) {
    int32_t total = sb_a11y_utf8_cp_count(s, byte_len);
    if (start_cp < 0 || start_cp > total) return sb_a11y_dup_bytes(NULL, 0);
    if (end_cp == -1 || end_cp > total) end_cp = total;
    if (end_cp < start_cp) return sb_a11y_dup_bytes(NULL, 0);
    size_t b0 = sb_a11y_utf8_cp_to_byte(s, byte_len, start_cp);
    size_t b1 = sb_a11y_utf8_cp_to_byte(s, byte_len, end_cp);
    return sb_a11y_dup_bytes((const uint8_t *)(s + b0), b1 - b0);
}

// Computes AT-SPI2 Text.GetStringAtOffset in Unicode code-point indices.
static inline char *sb_a11y_utf8_at_offset(const char *s, size_t byte_len, int32_t offset,
                                           uint32_t gran, int32_t *out_start, int32_t *out_end) {
    *out_start = 0;
    *out_end = 0;
    int32_t total = sb_a11y_utf8_cp_count(s, byte_len);
    if (!s || offset < 0 || offset >= total) return sb_a11y_dup_bytes(NULL, 0);

    size_t *offs = (size_t *)malloc(((size_t)total + 1u) * sizeof(size_t));
    if (!offs) return sb_a11y_dup_bytes(NULL, 0);
    size_t pos = 0;
    for (int32_t i = 0; i < total; i++) {
        offs[i] = pos;
        pos = sb_a11y_utf8_step(s, byte_len, pos);
    }
    offs[total] = byte_len;

    int32_t lo = offset, hi = offset + 1;
    if (gran == SB_ATSPI_GRAN_WORD) {
        bool sp = sb_a11y_is_ascii_space((uint8_t)s[offs[offset]]);
        while (lo > 0 && sb_a11y_is_ascii_space((uint8_t)s[offs[lo - 1]]) == sp) lo--;
        while (hi < total && sb_a11y_is_ascii_space((uint8_t)s[offs[hi]]) == sp) hi++;
    } else if (gran == SB_ATSPI_GRAN_SENTENCE) {
        while (lo > 0) {
            uint8_t prev = (uint8_t)s[offs[lo - 1]];
            if (prev == '\n' || prev == '.' || prev == '!' || prev == '?') break;
            lo--;
        }
        while (hi < total) {
            uint8_t cur = (uint8_t)s[offs[hi - 1]];
            if (cur == '\n' || cur == '.' || cur == '!' || cur == '?') break;
            hi++;
        }
    } else if (gran == SB_ATSPI_GRAN_LINE || gran == SB_ATSPI_GRAN_PARAGRAPH) {
        while (lo > 0 && s[offs[lo - 1]] != '\n') lo--;
        while (hi < total && s[offs[hi - 1]] != '\n') hi++;
    }

    size_t b0 = offs[lo], b1 = offs[hi];
    free(offs);
    *out_start = lo;
    *out_end = hi;
    return sb_a11y_dup_bytes((const uint8_t *)(s + b0), b1 - b0);
}

static inline void sb_a11y_node_path(uint64_t id, char buf[SB_A11Y_PATH_BUF]) {
    if (id == 0uLL) {
        snprintf(buf, SB_A11Y_PATH_BUF, "%s", SB_A11Y_ROOT_PATH);
    } else {
        snprintf(buf, SB_A11Y_PATH_BUF, SB_A11Y_PATH_PREFIX "%" PRIu64, id);
    }
}

// Pure C11 decimal parser (avoids glibc 2.38 __isoc23_strtoull) with overflow check.
static inline bool sb_a11y_parse_node_path(const char *path, uint64_t *out_id) {
    if (!path) return false;
    size_t plen = sizeof(SB_A11Y_PATH_PREFIX) - 1u;
    if (strncmp(path, SB_A11Y_PATH_PREFIX, plen) != 0) return false;
    const char *s = path + plen;
    if (s[0] < '1' || s[0] > '9') return false;
    uint64_t v = 0;
    for (size_t i = 0; s[i] != '\0'; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        uint64_t d = (uint64_t)(s[i] - '0');
        if (v > (UINT64_MAX - d) / 10uLL) return false;
        v = v * 10uLL + d;
    }
    *out_id = v;
    return true;
}

static inline uint32_t sb_a11y_atspi_role(uint8_t role) {
    switch (role) {
        case UI_A11Y_ROLE_GROUP:       return SB_ATSPI_ROLE_GROUPING;
        case UI_A11Y_ROLE_GRID:        return SB_ATSPI_ROLE_TABLE;
        case UI_A11Y_ROLE_SCROLL_VIEW: return SB_ATSPI_ROLE_SCROLL_PANE;
        case UI_A11Y_ROLE_LIST:        return SB_ATSPI_ROLE_LIST;
        case UI_A11Y_ROLE_LIST_ITEM:   return SB_ATSPI_ROLE_LIST_ITEM;
        case UI_A11Y_ROLE_HEADING:     return SB_ATSPI_ROLE_HEADING;
        case UI_A11Y_ROLE_LABEL:       return SB_ATSPI_ROLE_LABEL;
        case UI_A11Y_ROLE_BUTTON:      return SB_ATSPI_ROLE_BUTTON;
        case UI_A11Y_ROLE_TEXT_FIELD:  return SB_ATSPI_ROLE_ENTRY;
        case UI_A11Y_ROLE_SWITCH:      return SB_ATSPI_ROLE_SWITCH;
        case UI_A11Y_ROLE_DIALOG:      return SB_ATSPI_ROLE_DIALOG;
        case UI_A11Y_ROLE_EMBED:       return SB_ATSPI_ROLE_EMBEDDED;
        default:                       return SB_ATSPI_ROLE_UNKNOWN;
    }
}

static inline const char *sb_a11y_role_name(uint32_t atspi_role) {
    switch (atspi_role) {
        case SB_ATSPI_ROLE_APPLICATION: return "application";
        case SB_ATSPI_ROLE_GROUPING:    return "grouping";
        case SB_ATSPI_ROLE_TABLE:       return "table";
        case SB_ATSPI_ROLE_SCROLL_PANE: return "scroll pane";
        case SB_ATSPI_ROLE_LIST:        return "list";
        case SB_ATSPI_ROLE_LIST_ITEM:   return "list item";
        case SB_ATSPI_ROLE_HEADING:     return "heading";
        case SB_ATSPI_ROLE_LABEL:       return "label";
        case SB_ATSPI_ROLE_BUTTON:      return "push button";
        case SB_ATSPI_ROLE_ENTRY:       return "entry";
        case SB_ATSPI_ROLE_SWITCH:      return "switch";
        case SB_ATSPI_ROLE_DIALOG:      return "dialog";
        case SB_ATSPI_ROLE_EMBEDDED:    return "embedded";
        default:                        return "unknown";
    }
}

static inline void sb_a11y_state_set(uint32_t words[2], uint32_t bit) {
    if (bit < 64u) words[bit / 32u] |= (1u << (bit % 32u));
}

typedef struct SbA11yNode {
    uint64_t  id;
    uint64_t  parent_id;
    uint32_t  eff_parent;   // index in tree->nodes, or SB_A11Y_NONE (child of root)
    int32_t   index_in_parent;
    float     x, y, w, h;
    uint32_t  pos_in_set;
    uint32_t  set_size;
    uint8_t   role;
    uint8_t   flags;
    char     *label;
    size_t    label_len;
    char     *value;
    size_t    value_len;
    uint32_t *children;
    uint32_t  child_count;
    uint32_t  child_cap;
} SbA11yNode;

typedef struct SbA11yTree {
    SbA11yNode *nodes;
    uint32_t    count;
    uint32_t    cap;
    uint32_t   *roots;
    uint32_t    root_count;
    uint32_t    root_cap;
    uint32_t   *ht_slots;   // open-addressing map: id -> index in nodes (SB_A11Y_NONE = empty)
    uint32_t    ht_cap;
    uint64_t    focus_id;
} SbA11yTree;

static inline bool sb_a11y_node_has_text(const SbA11yNode *n) {
    if (!n) return false;
    return n->role == UI_A11Y_ROLE_TEXT_FIELD || n->role == UI_A11Y_ROLE_LABEL ||
           n->role == UI_A11Y_ROLE_HEADING || n->value_len > 0;
}

static inline const char *sb_a11y_node_text(const SbA11yNode *n, size_t *out_len) {
    if (!n) { if (out_len) *out_len = 0; return ""; }
    if (n->role == UI_A11Y_ROLE_TEXT_FIELD || n->value_len > 0) {
        if (out_len) *out_len = n->value_len;
        return n->value ? n->value : "";
    }
    if (n->role == UI_A11Y_ROLE_LABEL || n->role == UI_A11Y_ROLE_HEADING) {
        if (out_len) *out_len = n->label_len;
        return n->label ? n->label : "";
    }
    if (out_len) *out_len = 0;
    return "";
}

static inline void sb_a11y_node_states(const SbA11yNode *n, bool focused, uint32_t words[2]) {
    words[0] = 0u;
    words[1] = 0u;
    sb_a11y_state_set(words, SB_ATSPI_STATE_VISIBLE);
    sb_a11y_state_set(words, SB_ATSPI_STATE_SHOWING);
    if (!n) {
        sb_a11y_state_set(words, SB_ATSPI_STATE_ENABLED);
        sb_a11y_state_set(words, SB_ATSPI_STATE_SENSITIVE);
        if (focused) sb_a11y_state_set(words, SB_ATSPI_STATE_ACTIVE);
        return;
    }
    bool disabled = (n->flags & UI_A11Y_FLAG_DISABLED) != 0u;
    if (!disabled) {
        sb_a11y_state_set(words, SB_ATSPI_STATE_ENABLED);
        sb_a11y_state_set(words, SB_ATSPI_STATE_SENSITIVE);
    }
    if ((n->flags & UI_A11Y_FLAG_CHECKED) != 0u) sb_a11y_state_set(words, SB_ATSPI_STATE_CHECKED);
    if (n->role == UI_A11Y_ROLE_SWITCH) sb_a11y_state_set(words, SB_ATSPI_STATE_CHECKABLE);
    if ((n->flags & UI_A11Y_FLAG_EXPANDED) != 0u) {
        sb_a11y_state_set(words, SB_ATSPI_STATE_EXPANDABLE);
        sb_a11y_state_set(words, SB_ATSPI_STATE_EXPANDED);
    }
    if ((n->flags & UI_A11Y_FLAG_SELECTABLE) != 0u || n->role == UI_A11Y_ROLE_LIST_ITEM) {
        sb_a11y_state_set(words, SB_ATSPI_STATE_SELECTABLE);
    }
    if ((n->flags & UI_A11Y_FLAG_SELECTED) != 0u) sb_a11y_state_set(words, SB_ATSPI_STATE_SELECTED);
    if (n->role == UI_A11Y_ROLE_TEXT_FIELD) {
        sb_a11y_state_set(words, SB_ATSPI_STATE_SINGLE_LINE);
        if (!disabled) sb_a11y_state_set(words, SB_ATSPI_STATE_EDITABLE);
    }
    if (n->role == UI_A11Y_ROLE_DIALOG) sb_a11y_state_set(words, SB_ATSPI_STATE_MODAL);
    bool focusable = !disabled && (n->role == UI_A11Y_ROLE_BUTTON || n->role == UI_A11Y_ROLE_TEXT_FIELD ||
                                   n->role == UI_A11Y_ROLE_SWITCH || n->role == UI_A11Y_ROLE_LIST_ITEM ||
                                   (n->flags & UI_A11Y_FLAG_SELECTABLE) != 0u || focused);
    if (focusable) sb_a11y_state_set(words, SB_ATSPI_STATE_FOCUSABLE);
    if (focused) sb_a11y_state_set(words, SB_ATSPI_STATE_FOCUSED);
}

static inline uint64_t sb_a11y_hash_u64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9uLL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebuLL;
    return x ^ (x >> 31);
}

static inline void sb_a11y_node_free_fields(SbA11yNode *n) {
    free(n->label);
    free(n->value);
    free(n->children);
    memset(n, 0, sizeof(*n));
}

static inline void sb_a11y_tree_free(SbA11yTree *t) {
    if (!t) return;
    for (uint32_t i = 0; i < t->count; i++) sb_a11y_node_free_fields(&t->nodes[i]);
    free(t->nodes);
    free(t->roots);
    free(t->ht_slots);
    memset(t, 0, sizeof(*t));
}

static inline bool sb_a11y_tree_rehash(SbA11yTree *t, uint32_t min_items) {
    uint32_t want = 16u;
    while (want < min_items * 2u) {
        if (want > (1u << 20)) return false;
        want *= 2u;
    }
    if (want > t->ht_cap) {
        uint32_t *ns = (uint32_t *)malloc((size_t)want * sizeof(uint32_t));
        if (!ns) return false;
        free(t->ht_slots);
        t->ht_slots = ns;
        t->ht_cap = want;
    }
    for (uint32_t i = 0; i < t->ht_cap; i++) t->ht_slots[i] = SB_A11Y_NONE;
    uint32_t mask = t->ht_cap - 1u;
    for (uint32_t i = 0; i < t->count; i++) {
        uint32_t s = (uint32_t)sb_a11y_hash_u64(t->nodes[i].id) & mask;
        while (t->ht_slots[s] != SB_A11Y_NONE) s = (s + 1u) & mask;
        t->ht_slots[s] = i;
    }
    return true;
}

static inline uint32_t sb_a11y_tree_find(const SbA11yTree *t, uint64_t id) {
    if (!t || id == 0uLL || t->count == 0u || t->ht_cap == 0u) return SB_A11Y_NONE;
    uint32_t mask = t->ht_cap - 1u;
    uint32_t s = (uint32_t)sb_a11y_hash_u64(id) & mask;
    for (uint32_t probe = 0; probe < t->ht_cap; probe++) {
        uint32_t idx = t->ht_slots[s];
        if (idx == SB_A11Y_NONE) return SB_A11Y_NONE;
        if (t->nodes[idx].id == id) return idx;
        s = (s + 1u) & mask;
    }
    return SB_A11Y_NONE;
}

static inline bool sb_a11y_push_u32(uint32_t **arr, uint32_t *len, uint32_t *cap, uint32_t v) {
    if (*len == *cap) {
        uint32_t nc = (*cap == 0u) ? 4u : (*cap * 2u);
        uint32_t *na = (uint32_t *)realloc(*arr, (size_t)nc * sizeof(uint32_t));
        if (!na) return false;
        *arr = na;
        *cap = nc;
    }
    (*arr)[(*len)++] = v;
    return true;
}

// Rebuilds parent/child links in declaration order, breaking cycles and attaching
// orphans or overly deep chains directly to the application root.
static inline bool sb_a11y_tree_rebuild_links(SbA11yTree *t) {
    if (!sb_a11y_tree_rehash(t, t->count)) return false;
    t->root_count = 0u;
    for (uint32_t i = 0; i < t->count; i++) {
        t->nodes[i].child_count = 0u;
        t->nodes[i].eff_parent = SB_A11Y_NONE;
        t->nodes[i].index_in_parent = -1;
    }
    if (t->count == 0u) return true;
    uint8_t *state = (uint8_t *)calloc(t->count, 1u); // 0=unvisited, 1=visiting, 2=done
    if (!state) return false;
    for (uint32_t i = 0; i < t->count; i++) {
        uint32_t p = sb_a11y_tree_find(t, t->nodes[i].parent_id);
        t->nodes[i].eff_parent = (p == i) ? SB_A11Y_NONE : p;
    }
    uint32_t *path = (uint32_t *)malloc((size_t)t->count * sizeof(uint32_t));
    if (!path) { free(state); return false; }
    for (uint32_t start = 0; start < t->count; start++) {
        if (state[start] == 2u) continue;
        uint32_t plen = 0u, cur = start;
        while (cur != SB_A11Y_NONE && state[cur] == 0u) {
            state[cur] = 1u;
            path[plen++] = cur;
            uint32_t next = t->nodes[cur].eff_parent;
            if (next != SB_A11Y_NONE && (state[next] == 1u || plen >= SB_A11Y_MAX_DEPTH)) {
                t->nodes[cur].eff_parent = SB_A11Y_NONE;
                break;
            }
            cur = next;
        }
        for (uint32_t k = 0; k < plen; k++) state[path[k]] = 2u;
    }
    free(path);
    free(state);

    for (uint32_t i = 0; i < t->count; i++) {
        uint32_t p = t->nodes[i].eff_parent;
        if (p == SB_A11Y_NONE) {
            t->nodes[i].index_in_parent = (int32_t)t->root_count;
            if (!sb_a11y_push_u32(&t->roots, &t->root_count, &t->root_cap, i)) return false;
        } else {
            SbA11yNode *pn = &t->nodes[p];
            t->nodes[i].index_in_parent = (int32_t)pn->child_count;
            if (!sb_a11y_push_u32(&pn->children, &pn->child_count, &pn->child_cap, i)) return false;
        }
    }
    return true;
}

static inline bool sb_a11y_slice_ok(const uint8_t *bytes, uint64_t total, uint32_t at, uint32_t len) {
    if (len == 0u) return (uint64_t)at <= total;
    if (!bytes) return false;
    uint64_t start = (uint64_t)at, span = (uint64_t)len;
    if (start > total || span > total - start) return false;
    return sb_a11y_utf8_valid_no_nul(bytes + start, (size_t)span);
}

static inline bool sb_a11y_validate_update(
    const UiA11yNode *nodes, uint64_t node_count,
    const uint64_t *removed, uint64_t removed_count,
    const uint8_t *text_bytes, uint64_t text_len
) {
    if (node_count > SB_A11Y_MAX_NODES || removed_count > SB_A11Y_MAX_NODES) return false;
    if (text_len > SB_A11Y_MAX_TEXT_BYTES) return false;
    if (node_count > 0u && !nodes) return false;
    if (removed_count > 0u && !removed) return false;
    if (text_len > 0u && !text_bytes) return false;
    for (uint64_t i = 0; i < node_count; i++) {
        if (!sb_a11y_slice_ok(text_bytes, text_len, nodes[i].label_at, nodes[i].label_len)) return false;
        if (!sb_a11y_slice_ok(text_bytes, text_len, nodes[i].value_at, nodes[i].value_len)) return false;
    }
    return true;
}

static inline float sb_a11y_clean_coord(float v) { return isfinite(v) ? v : 0.0f; }
static inline float sb_a11y_clean_dim(float v) { return (isfinite(v) && v > 0.0f) ? v : 0.0f; }

static inline int32_t sb_a11y_clamp_i32(double v) {
    if (!isfinite(v)) return 0;
    if (v <= (double)INT32_MIN) return INT32_MIN;
    if (v >= (double)INT32_MAX) return INT32_MAX;
    return (int32_t)llround(v);
}

// Applies a pre-validated incremental update to `t`.
static inline bool sb_a11y_tree_apply(
    SbA11yTree *t,
    const UiA11yNode *nodes, uint64_t node_count,
    const uint64_t *removed, uint64_t removed_count,
    const uint8_t *text_bytes, uint64_t text_len,
    uint64_t focus_id, bool has_focus
) {
    (void)text_len;
    bool need_links = false;

    if (removed_count > 0u && t->count > 0u) {
        bool any = false;
        for (uint64_t i = 0; i < removed_count; i++) {
            if (removed[i] == 0uLL) continue;
            uint32_t idx = sb_a11y_tree_find(t, removed[i]);
            if (idx != SB_A11Y_NONE && t->nodes[idx].id != 0uLL) {
                sb_a11y_node_free_fields(&t->nodes[idx]);
                any = true;
            }
            if (t->focus_id == removed[i]) t->focus_id = 0uLL;
        }
        if (any) {
            uint32_t w = 0u;
            for (uint32_t r = 0; r < t->count; r++) {
                if (t->nodes[r].id != 0uLL) {
                    if (w != r) t->nodes[w] = t->nodes[r];
                    w++;
                }
            }
            t->count = w;
            if (!sb_a11y_tree_rehash(t, t->count)) return false;
            need_links = true;
        }
    }

    for (uint64_t i = 0; i < node_count; i++) {
        const UiA11yNode *src = &nodes[i];
        if (src->id == 0uLL) continue;
        char *nl = sb_a11y_dup_bytes(text_bytes ? text_bytes + src->label_at : NULL, src->label_len);
        char *nv = sb_a11y_dup_bytes(text_bytes ? text_bytes + src->value_at : NULL, src->value_len);
        if (!nl || !nv) {
            free(nl); free(nv);
            if (need_links) (void)sb_a11y_tree_rebuild_links(t);
            return false;
        }
        uint32_t idx = sb_a11y_tree_find(t, src->id);
        if (idx == SB_A11Y_NONE) {
            if (t->count >= SB_A11Y_MAX_NODES) {
                free(nl); free(nv);
                if (need_links) (void)sb_a11y_tree_rebuild_links(t);
                return false;
            }
            if (t->count == t->cap) {
                uint32_t nc = (t->cap == 0u) ? 32u : (t->cap * 2u);
                if (nc > SB_A11Y_MAX_NODES) nc = SB_A11Y_MAX_NODES;
                SbA11yNode *nn = (SbA11yNode *)realloc(t->nodes, (size_t)nc * sizeof(SbA11yNode));
                if (!nn) {
                    free(nl); free(nv);
                    if (need_links) (void)sb_a11y_tree_rebuild_links(t);
                    return false;
                }
                t->nodes = nn;
                t->cap = nc;
            }
            idx = t->count;
            memset(&t->nodes[idx], 0, sizeof(SbA11yNode));
            t->nodes[idx].id = src->id;
            t->nodes[idx].eff_parent = SB_A11Y_NONE;
            t->nodes[idx].index_in_parent = -1;
            t->count++;
            if ((t->count * 2u) > t->ht_cap) {
                if (!sb_a11y_tree_rehash(t, t->count)) {
                    t->count--; free(nl); free(nv);
                    if (need_links) (void)sb_a11y_tree_rebuild_links(t);
                    return false;
                }
            } else {
                uint32_t mask = t->ht_cap - 1u;
                uint32_t s = (uint32_t)sb_a11y_hash_u64(src->id) & mask;
                while (t->ht_slots[s] != SB_A11Y_NONE) s = (s + 1u) & mask;
                t->ht_slots[s] = idx;
            }
            need_links = true;
        }
        SbA11yNode *dst = &t->nodes[idx];
        if (dst->parent_id != src->parent) need_links = true;
        dst->parent_id = src->parent;
        dst->x = sb_a11y_clean_coord(src->x);
        dst->y = sb_a11y_clean_coord(src->y);
        dst->w = sb_a11y_clean_dim(src->w);
        dst->h = sb_a11y_clean_dim(src->h);
        dst->pos_in_set = src->pos_in_set;
        dst->set_size = src->set_size;
        dst->role = src->role;
        dst->flags = src->flags;
        free(dst->label);
        free(dst->value);
        dst->label = nl;
        dst->label_len = src->label_len;
        dst->value = nv;
        dst->value_len = src->value_len;
    }

    if (need_links && !sb_a11y_tree_rebuild_links(t)) return false;
    if (has_focus) {
        t->focus_id = (focus_id != 0uLL && sb_a11y_tree_find(t, focus_id) != SB_A11Y_NONE)
                          ? focus_id : 0uLL;
    }
    return true;
}

static inline bool sb_a11y_tree_clone(const SbA11yTree *src, SbA11yTree *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->focus_id = src->focus_id;
    if (src->count == 0u) return true;
    dst->nodes = (SbA11yNode *)calloc(src->count, sizeof(SbA11yNode));
    if (!dst->nodes) return false;
    dst->cap = src->count;
    for (uint32_t i = 0; i < src->count; i++) {
        const SbA11yNode *sn = &src->nodes[i];
        SbA11yNode *dn = &dst->nodes[i];
        *dn = *sn;
        dn->label = sb_a11y_dup_bytes((const uint8_t *)sn->label, sn->label_len);
        dn->value = sb_a11y_dup_bytes((const uint8_t *)sn->value, sn->value_len);
        dn->children = NULL;
        dn->child_cap = 0u;
        dn->child_count = 0u;
        dst->count = i + 1u;
        if (!dn->label || !dn->value) { sb_a11y_tree_free(dst); return false; }
        if (sn->child_count > 0u) {
            dn->children = (uint32_t *)malloc((size_t)sn->child_count * sizeof(uint32_t));
            if (!dn->children) { sb_a11y_tree_free(dst); return false; }
            memcpy(dn->children, sn->children, (size_t)sn->child_count * sizeof(uint32_t));
            dn->child_count = sn->child_count;
            dn->child_cap = sn->child_count;
        }
    }
    if (src->root_count > 0u) {
        dst->roots = (uint32_t *)malloc((size_t)src->root_count * sizeof(uint32_t));
        if (!dst->roots) { sb_a11y_tree_free(dst); return false; }
        memcpy(dst->roots, src->roots, (size_t)src->root_count * sizeof(uint32_t));
        dst->root_count = src->root_count;
        dst->root_cap = src->root_count;
    }
    if (!sb_a11y_tree_rehash(dst, dst->count)) { sb_a11y_tree_free(dst); return false; }
    return true;
}

static inline void sb_a11y_tree_extents(const SbA11yTree *t, uint32_t idx, uint32_t coord_type,
                                        int32_t *ox, int32_t *oy, int32_t *ow, int32_t *oh) {
    if (!t || idx == SB_A11Y_NONE || idx >= t->count) {
        *ox = 0; *oy = 0; *ow = 0; *oh = 0;
        return;
    }
    const SbA11yNode *n = &t->nodes[idx];
    double x = n->x, y = n->y;
    if (coord_type != SB_ATSPI_COORD_PARENT) {
        uint32_t p = n->eff_parent;
        for (uint32_t depth = 0; p != SB_A11Y_NONE && depth < SB_A11Y_MAX_DEPTH; depth++) {
            x += t->nodes[p].x;
            y += t->nodes[p].y;
            p = t->nodes[p].eff_parent;
        }
    }
    *ox = sb_a11y_clamp_i32(x);
    *oy = sb_a11y_clamp_i32(y);
    *ow = sb_a11y_clamp_i32(n->w);
    *oh = sb_a11y_clamp_i32(n->h);
}
