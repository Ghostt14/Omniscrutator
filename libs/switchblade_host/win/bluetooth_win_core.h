// Pure, OS-independent helpers for bluetooth_win.c: 48-bit address parsing, FILETIME
// conversion, and dual-mode (BR/EDR + LE) device fact merging (#1339). No Win32 headers.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

#define BT_WIN_MAX_ITEMS 64
#define BT_WIN_NAME_CAP  248u

typedef struct {
    uint64_t addr;
    wchar_t  name[BT_WIN_NAME_CAP];
    uint32_t cod;
    int      connected;
    // Windows' reported percentage (1..100), or 0 when the device does not publish one.
    int      battery;
    int64_t  recent_s;
} BtWinFact;

static inline int bt_hex_val(wchar_t c) {
    if (c >= L'0' && c <= L'9') return (int)(c - L'0');
    if (c >= L'a' && c <= L'f') return (int)(c - L'a') + 10;
    if (c >= L'A' && c <= L'F') return (int)(c - L'A') + 10;
    return -1;
}

static inline int bt_token_end(wchar_t c) {
    return c == 0 || c == L'\\' || c == L'&' || c == L'_' || c == L' ';
}

// Parse a 48-bit Bluetooth address formatted as 12 hex digits ("F44EFD00C255") or
// 6 colon/hyphen-separated octets ("F4:4E:FD:00:C2:55"). Rejects zero and trailing junk.
static inline int bt_parse_addr_w(const wchar_t *s, uint64_t *out) {
    if (!s || !out) return 0;
    while (*s == L' ' || *s == L'\t') s++;
    uint64_t v = 0u;
    int digits = 0;
    wchar_t sep = 0;
    for (const wchar_t *p = s; *p; p++) {
        if (*p == L' ' || *p == L'\t' || *p == L'\r' || *p == L'\n') {
            while (*p == L' ' || *p == L'\t' || *p == L'\r' || *p == L'\n') p++;
            if (*p != 0) return 0;
            break;
        }
        if (*p == L':' || *p == L'-') {
            if (digits == 0 || digits >= 12 || (digits & 1) != 0) return 0;
            if (p[-1] == L':' || p[-1] == L'-') return 0;
            if (sep == 0) {
                if (digits != 2) return 0;
                sep = *p;
            } else if (*p != sep) {
                return 0;
            }
            continue;
        }
        int h = bt_hex_val(*p);
        if (h < 0 || digits >= 12) return 0;
        if (sep != 0 && digits >= 2 && (digits & 1) == 0 && p[-1] != sep) return 0;
        v = (v << 4) | (uint64_t)h;
        digits++;
    }
    if (digits != 12 || v == 0u || v > 0xFFFFFFFFFFFFULL) return 0;
    *out = v;
    return 1;
}

// Read the 12-hex Bluetooth address out of a BTHENUM/BTHLE/BTHLEDevice instance id.
// Addresses appear as `...&001122334401_C00000000` or `BTHLE\DEV_001122334401\...`;
// GUID segments (preceded by `-`) are never address tokens.
static inline int bt_instance_addr(const wchar_t *inst, uint64_t *out) {
    if (!inst || !out) return 0;
    for (const wchar_t *p = inst; *p; p++) {
        if (p != inst && !bt_token_end(p[-1])) continue;
        uint64_t v = 0u;
        int nonzero = 0;
        int ok = 1;
        for (int i = 0; i < 12; i++) {
            int h = bt_hex_val(p[i]);
            if (h < 0) { ok = 0; break; }
            v = (v << 4) | (uint64_t)h;
            if (h != 0) nonzero = 1;
        }
        if (!ok || !nonzero || !bt_token_end(p[12])) continue;
        *out = v;
        return 1;
    }
    return 0;
}

static inline int64_t bt_epoch_from_ft100ns(uint64_t ft100ns) {
    if (ft100ns < 116444736000000000ULL) return 0;
    return (int64_t)((ft100ns - 116444736000000000ULL) / 10000000ULL);
}

static inline void bt_wcopy_trim(wchar_t *dst, size_t cap, const wchar_t *src) {
    if (!dst || cap == 0u) return;
    dst[0] = 0;
    if (!src) return;
    size_t n = 0u;
    while (n + 1u < cap && src[n] != 0) n++;
    if (n > 0u) memcpy(dst, src, n * sizeof(wchar_t));
    dst[n] = 0;
    while (n > 0u) {
        wchar_t c = dst[n - 1u];
        if (c != L' ' && c != L'\t' && c != L'\r' && c != L'\n') break;
        dst[--n] = 0;
    }
    size_t lead = 0u;
    while (dst[lead] == L' ' || dst[lead] == L'\t') lead++;
    if (lead > 0u) memmove(dst, dst + lead, (n + 1u - lead) * sizeof(wchar_t));
}

// Insert or merge a classic or LE device fact by 48-bit address so dual-mode devices
// (and devices seen on multiple radios) appear once with combined state.
static inline void bt_fact_upsert(
    BtWinFact *facts, size_t *n, uint64_t addr, const wchar_t *name,
    uint32_t cod, int connected, int64_t recent_s
) {
    if (!facts || !n) return;
    if (addr == 0u || addr > 0xFFFFFFFFFFFFULL) return;
    for (size_t i = 0u; i < *n; i++) {
        if (facts[i].addr != addr) continue;
        if (connected) facts[i].connected = 1;
        if (recent_s > facts[i].recent_s) facts[i].recent_s = recent_s;
        if (facts[i].cod == 0u && cod != 0u) facts[i].cod = cod;
        if (facts[i].name[0] == 0 && name && name[0] != 0) {
            bt_wcopy_trim(facts[i].name, BT_WIN_NAME_CAP, name);
        }
        return;
    }
    if (*n >= BT_WIN_MAX_ITEMS) return;
    BtWinFact *f = &facts[*n];
    memset(f, 0, sizeof(*f));
    f->addr = addr;
    bt_wcopy_trim(f->name, BT_WIN_NAME_CAP, name);
    f->cod = cod;
    f->connected = connected ? 1 : 0;
    f->recent_s = recent_s;
    *n = *n + 1u;
}
