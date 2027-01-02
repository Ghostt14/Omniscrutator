// Native Windows Schedule/calendar provider (libs/switchblade_host/win/schedule_win.c).
//
// Reads and writes the local classic Outlook calendar through Outlook's COM automation model.
// This is deliberately a local provider, not a network calendar: no account, token or server
// URL is required, and no request leaves the PC. When the Outlook.Application COM class is not
// registered (no classic Outlook installed/configured) every read reports
// "STATUS\tunavailable" and every write reports SWITCHBLADE_MENU_SCHEDULE_CREATE_DONE code 5,
// so the UI can show an honest unavailable state instead of a fabricated empty calendar.
//
// Reads run on one shared worker thread at MTA and publish a complete TSV snapshot behind an
// SRWLOCK, then post SWITCHBLADE_MENU_SCHEDULE_READY. Writes run on a short detached thread
// (Outlook can take seconds to start) and post SWITCHBLADE_MENU_SCHEDULE_CREATE_DONE.
// Outlook's Items.IncludeRecurrences + Sort("[Start]") + Restrict(<range>) expands recurring
// appointments into occurrences, exactly like EventKit does on macOS.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <shellapi.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>

#include "schedule_win_core.h"

// Menu wake codes from libs/switchblade_host/mac/switchblade_abi.h (the Windows C build does
// not include that header; net_win.c redeclares the same subset).
#define SB_EV_MENU 9u
#define SB_MENU_SCHEDULE_READY 302
#define SB_MENU_SCHEDULE_CREATE_DONE 327

#define SCHED_BUF_CAP (512u * 1024u)
#define SCHED_MAX_EVENTS 800u
#define SCHED_MAX_DAYS 1460u
#define SCHED_MAX_FIELD_CHARS 8192u
#define SCHED_MAX_BODY_CHARS 65536u
// Matches SB_SCHED_URL_MAX_BYTES in libs/switchblade_host/mac/sys_schedule_mac.m.
#define SCHED_URL_MAX_BYTES 2048u

// Outlook object model constants (OlRecurrenceType: 3 is olRecursMonthNth, 4 is unused).
#define OL_FOLDER_CALENDAR 9
#define OL_APPOINTMENT_ITEM 1
#define OL_APPOINTMENT_CLASS 26
#define OL_RECUR_DAILY 0
#define OL_RECUR_WEEKLY 1
#define OL_RECUR_MONTHLY 2
#define OL_RECUR_YEARLY 5

extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);

static SRWLOCK g_sched_lock = SRWLOCK_INIT;
static char g_sched_buf[SCHED_BUF_CAP];
static size_t g_sched_len;
static uint64_t g_sched_host;
static uint64_t g_sched_days = 90u;
static bool g_sched_allow_launch;
static bool g_sched_pending;
static HANDLE g_sched_wake;
static HANDLE g_sched_thread;
static INIT_ONCE g_sched_once = INIT_ONCE_STATIC_INIT;

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    bool full;
} SchedOut;

static size_t sched_utf8_floor(const char *s, size_t n, size_t max_len) {
    if (n <= max_len) return n;
    size_t at = max_len;
    while (at > 0u && ((unsigned char)s[at] & 0xC0u) == 0x80u) at--;
    return at;
}

static void sched_sanitize(char *s) {
    for (size_t i = 0u; s[i] != 0; i++) {
        if (s[i] == '\t' || s[i] == '\n' || s[i] == '\r') s[i] = ' ';
    }
}

static void sched_out_put(SchedOut *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sched_out_put(SchedOut *o, const char *fmt, ...) {
    if (o->full) return;
    char line[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= sizeof(line) || o->len + (size_t)n > o->cap) {
        o->full = true;
        return;
    }
    memcpy(o->buf + o->len, line, (size_t)n);
    o->len += (size_t)n;
}

static char *sched_unavailable_tsv(size_t *out_len) {
    static const char text[] = "STATUS\tunavailable\n";
    size_t n = sizeof(text) - 1u;
    char *p = (char *)malloc(n + 1u);
    if (!p) {
        *out_len = 0u;
        return NULL;
    }
    memcpy(p, text, n + 1u);
    *out_len = n;
    return p;
}

static bool sched_outlook_registered(void) {
    CLSID clsid;
    return SUCCEEDED(CLSIDFromProgID(L"Outlook.Application", &clsid));
}

// ---------------------------------------------------------------------------
// IDispatch plumbing. Everything goes through the automation model, so no
// Outlook type library or version-specific vtable is linked.
// ---------------------------------------------------------------------------

static void sched_release(IDispatch *o) {
    if (o) (void)o->lpVtbl->Release(o);
}

static HRESULT sched_disp_id(IDispatch *o, const wchar_t *name, DISPID *id) {
    LPOLESTR names[1];
    names[0] = (LPOLESTR)name;
    return o->lpVtbl->GetIDsOfNames(o, &IID_NULL, names, 1u, LOCALE_USER_DEFAULT, id);
}

static HRESULT sched_invoke(IDispatch *o, const wchar_t *name, WORD flags, VARIANT *args,
                            UINT nargs, VARIANT *out) {
    DISPID id;
    HRESULT hr = sched_disp_id(o, name, &id);
    if (FAILED(hr)) return hr;
    DISPPARAMS dp;
    dp.rgvarg = args;
    dp.rgdispidNamedArgs = NULL;
    dp.cArgs = nargs;
    dp.cNamedArgs = 0u;
    return o->lpVtbl->Invoke(o, id, &IID_NULL, LOCALE_USER_DEFAULT, flags, &dp, out, NULL, NULL);
}

static HRESULT sched_put(IDispatch *o, const wchar_t *name, VARIANT *value) {
    DISPID id;
    HRESULT hr = sched_disp_id(o, name, &id);
    if (FAILED(hr)) return hr;
    DISPID put_id = DISPID_PROPERTYPUT;
    DISPPARAMS dp;
    dp.rgvarg = value;
    dp.rgdispidNamedArgs = &put_id;
    dp.cArgs = 1u;
    dp.cNamedArgs = 1u;
    return o->lpVtbl->Invoke(o, id, &IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYPUT, &dp,
                             NULL, NULL, NULL);
}

static HRESULT sched_get(IDispatch *o, const wchar_t *name, VARIANT *out) {
    return sched_invoke(o, name, DISPATCH_PROPERTYGET, NULL, 0u, out);
}

static IDispatch *sched_get_obj(IDispatch *o, const wchar_t *name) {
    VARIANT v;
    VariantInit(&v);
    IDispatch *result = NULL;
    if (SUCCEEDED(sched_get(o, name, &v)) && V_VT(&v) == VT_DISPATCH && V_DISPATCH(&v)) {
        result = V_DISPATCH(&v);
        (void)result->lpVtbl->AddRef(result);
    }
    VariantClear(&v);
    return result;
}

static IDispatch *sched_call_obj(IDispatch *o, const wchar_t *name, VARIANT *args, UINT nargs) {
    VARIANT v;
    VariantInit(&v);
    IDispatch *result = NULL;
    if (SUCCEEDED(sched_invoke(o, name, DISPATCH_METHOD, args, nargs, &v)) &&
        V_VT(&v) == VT_DISPATCH && V_DISPATCH(&v)) {
        result = V_DISPATCH(&v);
        (void)result->lpVtbl->AddRef(result);
    }
    VariantClear(&v);
    return result;
}

static bool sched_get_bstr(IDispatch *o, const wchar_t *name, BSTR *out) {
    *out = NULL;
    VARIANT v;
    VariantInit(&v);
    bool ok = false;
    if (SUCCEEDED(sched_get(o, name, &v))) {
        VARIANT tmp;
        VariantInit(&tmp);
        if (SUCCEEDED(VariantChangeType(&tmp, &v, 0u, VT_BSTR))) {
            *out = V_BSTR(&tmp);
            V_BSTR(&tmp) = NULL;
            ok = *out != NULL;
        }
        VariantClear(&tmp);
    }
    VariantClear(&v);
    return ok;
}

static bool sched_get_long(IDispatch *o, const wchar_t *name, long *out) {
    VARIANT v;
    VariantInit(&v);
    bool ok = false;
    if (SUCCEEDED(sched_get(o, name, &v))) {
        VARIANT tmp;
        VariantInit(&tmp);
        if (SUCCEEDED(VariantChangeType(&tmp, &v, 0u, VT_I4))) {
            *out = V_I4(&tmp);
            ok = true;
        }
        VariantClear(&tmp);
    }
    VariantClear(&v);
    return ok;
}

static bool sched_get_bool(IDispatch *o, const wchar_t *name, bool *out) {
    VARIANT v;
    VariantInit(&v);
    bool ok = false;
    if (SUCCEEDED(sched_get(o, name, &v))) {
        VARIANT tmp;
        VariantInit(&tmp);
        if (SUCCEEDED(VariantChangeType(&tmp, &v, 0u, VT_BOOL))) {
            *out = V_BOOL(&tmp) != VARIANT_FALSE;
            ok = true;
        }
        VariantClear(&tmp);
    }
    VariantClear(&v);
    return ok;
}

static bool sched_get_date(IDispatch *o, const wchar_t *name, double *out) {
    VARIANT v;
    VariantInit(&v);
    bool ok = false;
    if (SUCCEEDED(sched_get(o, name, &v))) {
        VARIANT tmp;
        VariantInit(&tmp);
        if (SUCCEEDED(VariantChangeType(&tmp, &v, 0u, VT_DATE))) {
            *out = V_DATE(&tmp);
            ok = true;
        }
        VariantClear(&tmp);
    }
    VariantClear(&v);
    return ok;
}

static HRESULT sched_put_bstr(IDispatch *o, const wchar_t *name, const wchar_t *text) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BSTR;
    v.bstrVal = SysAllocString(text);
    if (!v.bstrVal) return E_OUTOFMEMORY;
    HRESULT hr = sched_put(o, name, &v);
    VariantClear(&v);
    return hr;
}

static HRESULT sched_put_long(IDispatch *o, const wchar_t *name, long value) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = value;
    return sched_put(o, name, &v);
}

static HRESULT sched_put_bool(IDispatch *o, const wchar_t *name, bool value) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BOOL;
    v.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
    return sched_put(o, name, &v);
}

static HRESULT sched_put_date(IDispatch *o, const wchar_t *name, double value) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_DATE;
    v.date = value;
    return sched_put(o, name, &v);
}

// ---------------------------------------------------------------------------
// UTF-8 <-> UTF-16 and TSV field shaping.
// ---------------------------------------------------------------------------

static wchar_t *sched_wide_from_utf8(const uint8_t *src, uint64_t len) {
    if (!src || len == 0u || len > 0x7fffffffu) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src, (int)len,
                                   NULL, 0);
    if (need <= 0) {
        need = MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, NULL, 0);
    }
    if (need <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!w) return NULL;
    int got = MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, w, need);
    if (got <= 0) {
        free(w);
        return NULL;
    }
    w[got] = 0;
    return w;
}

static char *sched_utf8_from_bstr(BSTR b, UINT max_chars, size_t *out_len) {
    if (out_len) *out_len = 0u;
    if (!b) return NULL;
    UINT chars = SysStringLen(b);
    if (chars > max_chars) {
        chars = max_chars;
        if (chars > 0u && (uint32_t)b[chars - 1u] >= 0xD800u && (uint32_t)b[chars - 1u] <= 0xDBFFu) chars--;
    }
    if (chars == 0u) return NULL;
    int need = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, b, (int)chars, NULL, 0, NULL,
                                   NULL);
    if (need <= 0) need = WideCharToMultiByte(CP_UTF8, 0, b, (int)chars, NULL, 0, NULL, NULL);
    if (need <= 0) return NULL;
    char *tmp = (char *)malloc((size_t)need + 1u);
    if (!tmp) return NULL;
    int got = WideCharToMultiByte(CP_UTF8, 0, b, (int)chars, tmp, need, NULL, NULL);
    if (got <= 0) {
        free(tmp);
        return NULL;
    }
    tmp[got] = 0;
    if (out_len) *out_len = (size_t)got;
    return tmp;
}

static void sched_copy_field(const char *src, size_t src_len, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    dst[0] = 0;
    if (!src || src_len == 0u) return;
    size_t n = sched_utf8_floor(src, src_len, cap - 1u);
    memcpy(dst, src, n);
    dst[n] = 0;
    sched_sanitize(dst);
}

static void sched_field_from_bstr(BSTR b, char *dst, size_t cap) {
    if (!dst || cap == 0u) return;
    dst[0] = 0;
    size_t len = 0u;
    char *tmp = sched_utf8_from_bstr(b, SCHED_MAX_FIELD_CHARS, &len);
    if (!tmp) return;
    sched_copy_field(tmp, len, dst, cap);
    free(tmp);
}

static uint8_t sched_ascii_lower(uint8_t c) {
    return (c >= 'A' && c <= 'Z') ? (uint8_t)(c + ('a' - 'A')) : c;
}

static bool sched_is_ascii_alnum(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static bool sched_is_url_delim(uint8_t c) {
    return c <= 0x20u || c == 0x7Fu || c == '<' || c == '>' || c == '"';
}

static bool sched_is_lead_trim(uint8_t c) {
    return c == '<' || c == '"' || c == '\'' || c == '(' || c == '[';
}

static bool sched_is_trail_trim(uint8_t c) {
    return c == '>' || c == '"' || c == '\'' || c == ')' || c == ']' ||
           c == '.' || c == ',' || c == ';' || c == ':' || c == '!';
}

static bool sched_match_ci_at(const uint8_t *s, size_t n, size_t at, const char *lit) {
    size_t llen = strlen(lit);
    if (at > n || n - at < llen) return false;
    for (size_t i = 0u; i < llen; i++) {
        if (sched_ascii_lower(s[at + i]) != (uint8_t)lit[i]) return false;
    }
    return true;
}

static size_t sched_url_scheme_start(const uint8_t *s, size_t n) {
    static const char *const k_schemes[] = {
        "https://", "http://", "zoommtg://", "zoomus://",
        "msteams://", "facetime://", "facetime-audio://"
    };
    for (size_t i = 0u; i < n; i++) {
        if (i > 0u && sched_is_ascii_alnum(s[i - 1u])) continue;
        for (size_t k = 0u; k < sizeof(k_schemes) / sizeof(k_schemes[0]); k++) {
            if (sched_match_ci_at(s, n, i, k_schemes[k])) return i;
        }
    }
    return 0u;
}

static bool sched_has_room_after(const uint8_t *s, size_t n, const char *marker, size_t *out_pos) {
    size_t mlen = strlen(marker);
    if (n <= mlen) return false;
    for (size_t i = 0u; i < n - mlen; i++) {
        if (sched_match_ci_at(s, n, i, marker)) {
            uint8_t b = s[i + mlen];
            if (b == '/' || b == '?' || b == '#') return false;
            if (out_pos) *out_pos = i;
            return true;
        }
    }
    return false;
}

// Mirrors `sched_classify_url` in src/calendar/schedule.blood so the first complete meeting URL
// is promoted from untruncated Location or Body before the 191/383-byte display previews clip it.
static bool sched_extract_meeting_url(const char *text, size_t len, char *dst, size_t cap) {
    if (!dst || cap == 0u) return false;
    dst[0] = 0;
    if (!text || len == 0u) return false;
    static const char *const k_app_schemes[] = {
        "zoommtg://", "zoomus://", "msteams://", "facetime://", "facetime-audio://"
    };
    static const char *const k_markers[] = {
        "meet.google.com/", "g.co/meet/",
        "zoom.us/j/", "zoom.us/w/", "zoom.us/my/",
        "teams.microsoft.com/l/meetup-join/", "teams.microsoft.com/meet/",
        "teams.live.com/l/meetup-join/", "teams.live.com/meet/",
        "facetime.apple.com/"
    };
    const uint8_t *p = (const uint8_t *)text;
    size_t at = 0u;
    while (at < len) {
        while (at < len && sched_is_url_delim(p[at])) at++;
        size_t st = at;
        while (at < len && !sched_is_url_delim(p[at])) at++;
        size_t end = at;
        while (st < end && sched_is_lead_trim(p[st])) st++;
        while (end > st && sched_is_trail_trim(p[end - 1u])) end--;
        if (end <= st) continue;
        st += sched_url_scheme_start(p + st, end - st);
        size_t n = end - st;
        if (n < 8u) continue;
        const uint8_t *tok = p + st;
        bool matched = false;
        for (size_t i = 0u; i < sizeof(k_app_schemes) / sizeof(k_app_schemes[0]); i++) {
            size_t slen = strlen(k_app_schemes[i]);
            if (n > slen && sched_match_ci_at(tok, n, 0u, k_app_schemes[i])) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            bool has_http = sched_match_ci_at(tok, n, 0u, "https://") ||
                            sched_match_ci_at(tok, n, 0u, "http://");
            for (size_t i = 0u; i < sizeof(k_markers) / sizeof(k_markers[0]); i++) {
                size_t mpos = 0u;
                if (sched_has_room_after(tok, n, k_markers[i], &mpos)) {
                    if (!has_http) {
                        while (mpos > 0u && (sched_is_ascii_alnum(tok[mpos - 1u]) ||
                                             tok[mpos - 1u] == '.' || tok[mpos - 1u] == '-')) {
                            mpos--;
                        }
                        tok += mpos;
                        n -= mpos;
                    }
                    matched = true;
                    break;
                }
            }
        }
        if (matched) {
            sched_copy_field((const char *)tok, n, dst, cap);
            return dst[0] != 0;
        }
    }
    return false;
}

static uint64_t sched_hash_byte(uint64_t h, uint8_t b) {
    h ^= (uint64_t)b;
    return h * 1099511628211ull;
}

static uint64_t sched_hash_add(uint64_t h, const char *s) {
    if (!s) return h;
    for (size_t i = 0u; s[i] != 0; i++) {
        h = sched_hash_byte(h, (uint8_t)s[i]);
    }
    return h;
}

// Mirrors switchblade_schedule_dedupe_key on macOS: collapse identical copies while keeping
// simultaneous same-title meetings with distinct links, rooms, notes, or all-day flags.
// URL, location, and notes stay case-sensitive for link tokens; NUL separates every field.
static uint64_t sched_dedupe_hash(int64_t start_s, int64_t end_s, bool all_day,
                                  const char *title, const char *url,
                                  const char *location, const char *notes) {
    uint64_t h = 1469598103934665603ull;
    h ^= (uint64_t)start_s;
    h *= 1099511628211ull;
    h ^= (uint64_t)end_s;
    h *= 1099511628211ull;
    h = sched_hash_byte(h, all_day ? 1u : 0u);
    if (title) {
        for (size_t i = 0u; title[i] != 0; i++) {
            h = sched_hash_byte(h, sched_ascii_lower((uint8_t)title[i]));
        }
    }
    h = sched_hash_byte(h, 0u);
    h = sched_hash_add(h, url);
    h = sched_hash_byte(h, 0u);
    h = sched_hash_add(h, location);
    h = sched_hash_byte(h, 0u);
    h = sched_hash_add(h, notes);
    return h;
}

// ---------------------------------------------------------------------------
// Local wall-clock -> epoch seconds with the offset in effect at that instant.
// ---------------------------------------------------------------------------

static int64_t sched_systemtime_epoch(const SYSTEMTIME *st) {
    FILETIME ft;
    if (!SystemTimeToFileTime(st, &ft)) return -1;
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    if (u.QuadPart < 116444736000000000ull) return -1;
    return (int64_t)(u.QuadPart / 10000000ull) - 11644473600ll;
}

static int64_t sched_local_epoch(const SYSTEMTIME *local, int64_t *offset_s) {
    *offset_s = 0;
    int64_t wall = sched_systemtime_epoch(local);
    if (wall < 0) return -1;
    SYSTEMTIME utc;
    if (TzSpecificLocalTimeToSystemTime(NULL, (SYSTEMTIME *)local, &utc)) {
        int64_t real = sched_systemtime_epoch(&utc);
        if (real >= 0) {
            *offset_s = wall - real;
            return real;
        }
    }
    TIME_ZONE_INFORMATION tzi;
    DWORD kind = GetTimeZoneInformation(&tzi);
    LONG bias = tzi.Bias;
    if (kind == TIME_ZONE_ID_DAYLIGHT) {
        bias += tzi.DaylightBias;
    } else if (kind == TIME_ZONE_ID_STANDARD) {
        bias += tzi.StandardBias;
    }
    *offset_s = -(int64_t)bias * 60ll;
    return wall + (int64_t)bias * 60ll;
}

static bool sched_format_local_bound(uint64_t ticks, wchar_t *date, int date_cap,
                                     wchar_t *clock, int clock_cap) {
    ULARGE_INTEGER u;
    u.QuadPart = ticks;
    FILETIME ft;
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    SYSTEMTIME st;
    if (!FileTimeToSystemTime(&ft, &st)) return false;
    if (!GetDateFormatW(LOCALE_USER_DEFAULT, DATE_SHORTDATE, &st, NULL, date, date_cap)) {
        return false;
    }
    return GetTimeFormatW(LOCALE_USER_DEFAULT, TIME_NOSECONDS, &st, NULL, clock, clock_cap) != 0;
}

static bool sched_make_restrict(uint64_t days, wchar_t *out, size_t cap) {
    static const uint64_t k_day_ticks = 864000000000ull;
    SYSTEMTIME st;
    GetLocalTime(&st);
    st.wHour = 0;
    st.wMinute = 0;
    st.wSecond = 0;
    st.wMilliseconds = 0;
    FILETIME ft;
    if (!SystemTimeToFileTime(&st, &ft)) return false;
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    // Match any appointment overlapping the window so multi-day events started before yesterday
    // stay visible while in progress, and bound [Start] so open-ended recurrences terminate.
    uint64_t from_ticks = u.QuadPart >= k_day_ticks ? u.QuadPart - k_day_ticks : 0u;
    uint64_t span_days = (days > SCHED_MAX_DAYS ? SCHED_MAX_DAYS : days) + 2u;
    uint64_t add_ticks = span_days * k_day_ticks;
    if (UINT64_MAX - u.QuadPart < add_ticks) return false;
    uint64_t to_ticks = u.QuadPart + add_ticks;
    wchar_t from_date[80];
    wchar_t from_clock[40];
    wchar_t to_date[80];
    wchar_t to_clock[40];
    if (!sched_format_local_bound(from_ticks, from_date, 80, from_clock, 40)) return false;
    if (!sched_format_local_bound(to_ticks, to_date, 80, to_clock, 40)) return false;
    int n = swprintf(out, cap, L"[Start] <= '%ls %ls' AND [End] >= '%ls %ls'",
                     to_date, to_clock, from_date, from_clock);
    return n > 0 && (size_t)n < cap;
}

static IDispatch *sched_items_in_range(IDispatch *items, uint64_t days, bool *sorted) {
    *sorted = false;
    // Outlook requires sorting ascending by [Start] before enabling IncludeRecurrences and calling
    // Restrict so recurring appointments expand reliably.
    VARIANT sort_arg;
    VariantInit(&sort_arg);
    sort_arg.vt = VT_BSTR;
    sort_arg.bstrVal = SysAllocString(L"[Start]");
    if (sort_arg.bstrVal) {
        *sorted = SUCCEEDED(sched_invoke(items, L"Sort", DISPATCH_METHOD, &sort_arg, 1u, NULL));
        VariantClear(&sort_arg);
    }
    (void)sched_put_bool(items, L"IncludeRecurrences", true);
    wchar_t filter[320];
    if (!sched_make_restrict(days, filter, 320u)) {
        // Without a Restrict the collection may not expand recurrences; scan it rather than
        // assuming the horizon break is safe.
        *sorted = false;
        (void)items->lpVtbl->AddRef(items);
        return items;
    }
    VARIANT filter_arg;
    VariantInit(&filter_arg);
    filter_arg.vt = VT_BSTR;
    filter_arg.bstrVal = SysAllocString(filter);
    if (!filter_arg.bstrVal) {
        *sorted = false;
        (void)items->lpVtbl->AddRef(items);
        return items;
    }
    VARIANT result;
    VariantInit(&result);
    IDispatch *range = NULL;
    if (SUCCEEDED(sched_invoke(items, L"Restrict", DISPATCH_METHOD, &filter_arg, 1u, &result)) &&
        V_VT(&result) == VT_DISPATCH && V_DISPATCH(&result)) {
        range = V_DISPATCH(&result);
        (void)range->lpVtbl->AddRef(range);
    }
    VariantClear(&result);
    VariantClear(&filter_arg);
    if (!range) {
        *sorted = false;
        (void)items->lpVtbl->AddRef(items);
        return items;
    }
    // Some Outlook builds require the recurrences flag and sort on the restricted collection too.
    (void)sched_put_bool(range, L"IncludeRecurrences", true);
    VARIANT range_sort;
    VariantInit(&range_sort);
    range_sort.vt = VT_BSTR;
    range_sort.bstrVal = SysAllocString(L"[Start]");
    if (range_sort.bstrVal) {
        if (FAILED(sched_invoke(range, L"Sort", DISPATCH_METHOD, &range_sort, 1u, NULL))) {
            *sorted = false;
        }
        VariantClear(&range_sort);
    } else {
        *sorted = false;
    }
    return range;
}

static IDispatch *sched_outlook_app(bool allow_launch) {
    CLSID clsid;
    if (FAILED(CLSIDFromProgID(L"Outlook.Application", &clsid))) return NULL;
    IDispatch *app = NULL;
    // A process check before CoCreateInstance races with Outlook quitting. For a
    // background refresh only bind to the already-running automation object.
    if (!allow_launch) {
        IUnknown *active = NULL;
        if (FAILED(GetActiveObject(&clsid, NULL, &active)) || !active) return NULL;
        HRESULT hr = active->lpVtbl->QueryInterface(active, &IID_IDispatch, (void **)&app);
        active->lpVtbl->Release(active);
        return SUCCEEDED(hr) ? app : NULL;
    }
    if (FAILED(CoCreateInstance(&clsid, NULL, CLSCTX_LOCAL_SERVER, &IID_IDispatch,
                                (void **)&app))) {
        return NULL;
    }
    return app;
}

// ---------------------------------------------------------------------------
// Read: one complete TSV snapshot.
// ---------------------------------------------------------------------------

static char *sched_fetch_outlook(uint64_t days, bool allow_launch, size_t *out_len) {
    *out_len = 0u;

    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool uninit = (co == S_OK || co == S_FALSE);
    if (FAILED(co) && co != RPC_E_CHANGED_MODE) return sched_unavailable_tsv(out_len);

    char *buf = (char *)malloc(SCHED_BUF_CAP);
    if (!buf) {
        if (uninit) CoUninitialize();
        return sched_unavailable_tsv(out_len);
    }
    SchedOut out;
    out.buf = buf;
    out.cap = SCHED_BUF_CAP - 1u;
    out.len = 0u;
    out.full = false;

    IDispatch *app = sched_outlook_app(allow_launch);
    IDispatch *session = app ? sched_get_obj(app, L"Session") : NULL;
    VARIANT folder_arg;
    VariantInit(&folder_arg);
    folder_arg.vt = VT_I4;
    folder_arg.lVal = OL_FOLDER_CALENDAR;
    IDispatch *folder = session ? sched_call_obj(session, L"GetDefaultFolder", &folder_arg, 1u)
                                : NULL;
    VariantClear(&folder_arg);
    IDispatch *items = folder ? sched_get_obj(folder, L"Items") : NULL;
    if (!items) {
        sched_release(folder);
        sched_release(session);
        sched_release(app);
        if (uninit) CoUninitialize();
        free(buf);
        return allow_launch ? sched_unavailable_tsv(out_len) : NULL;
    }

    char cal_name[64] = {0};
    BSTR folder_name = NULL;
    if (sched_get_bstr(folder, L"Name", &folder_name)) {
        sched_field_from_bstr(folder_name, cal_name, sizeof(cal_name));
        SysFreeString(folder_name);
    }
    if (cal_name[0] == 0) {
        memcpy(cal_name, "Outlook", 8u);
    }

    (void)sched_out_put(&out, "STATUS\tok\n");

    uint64_t clamped_days = days > SCHED_MAX_DAYS ? SCHED_MAX_DAYS : days;
    bool sorted = false;
    IDispatch *range = sched_items_in_range(items, clamped_days, &sorted);
    time_t now_t = time(NULL);
    int64_t now = (int64_t)now_t;
    int64_t horizon = now + (int64_t)clamped_days * 86400ll;
    SYSTEMTIME today_st;
    GetLocalTime(&today_st);
    today_st.wHour = 0;
    today_st.wMinute = 0;
    today_st.wSecond = 0;
    today_st.wMilliseconds = 0;
    int64_t today_tz = 0;
    int64_t today_start_s = sched_local_epoch(&today_st, &today_tz);
    uint64_t seen[SCHED_MAX_EVENTS];
    size_t seen_count = 0u;
    uint64_t count = 0u;

    IDispatch *item = range ? sched_call_obj(range, L"GetFirst", NULL, 0u) : NULL;
    while (item) {
        IDispatch *next = sched_call_obj(range, L"GetNext", NULL, 0u);
        long cls = 0;
        bool keep = sched_get_long(item, L"Class", &cls) && cls == OL_APPOINTMENT_CLASS;
        if (keep) {
            long meeting_status = 0;
            long response_status = 0;
            bool has_ms = sched_get_long(item, L"MeetingStatus", &meeting_status);
            bool has_rs = false;
            if (sched_win_keep_status(has_ms, meeting_status, false, 0)) {
                has_rs = sched_get_long(item, L"ResponseStatus", &response_status);
            }
            keep = sched_win_keep_status(has_ms, meeting_status, has_rs, response_status);
        }
        double start_date = 0.0;
        double end_date = 0.0;
        SYSTEMTIME start_st;
        SYSTEMTIME end_st;
        if (keep) {
            keep = sched_get_date(item, L"Start", &start_date) &&
                   sched_get_date(item, L"End", &end_date) &&
                   VariantTimeToSystemTime(start_date, &start_st) &&
                   VariantTimeToSystemTime(end_date, &end_st);
        }
        int64_t start_s = -1;
        int64_t end_s = -1;
        int64_t start_tz = 0;
        int64_t end_tz = 0;
        bool all_day = false;
        if (keep) {
            start_s = sched_local_epoch(&start_st, &start_tz);
            end_s = sched_local_epoch(&end_st, &end_tz);
            if (start_s >= 0 && end_s >= start_s) {
                (void)sched_get_bool(item, L"AllDayEvent", &all_day);
            }
            keep = sched_win_normalize_span(start_s, &end_s, start_tz, &end_tz, all_day);
        }
        if (!keep || end_s < now - 86400ll ||
            (all_day && today_start_s >= 0 && end_s <= today_start_s)) {
            sched_release(item);
            item = next;
            continue;
        }
        if (sorted && start_s > horizon + 86400ll) {
            sched_release(item);
            sched_release(next);
            item = NULL;
            break;
        }

        char title[144];
        char location[192];
        char url[SCHED_URL_MAX_BYTES + 1u];
        char notes[384];
        title[0] = 0;
        location[0] = 0;
        url[0] = 0;
        notes[0] = 0;
        BSTR subject = NULL;
        BSTR where = NULL;
        BSTR body = NULL;
        if (sched_get_bstr(item, L"Subject", &subject)) {
            sched_field_from_bstr(subject, title, sizeof(title));
            SysFreeString(subject);
        }
        if (sched_get_bstr(item, L"Location", &where)) {
            size_t wlen = 0u;
            char *wutf8 = sched_utf8_from_bstr(where, SCHED_MAX_FIELD_CHARS, &wlen);
            if (wutf8) {
                sched_copy_field(wutf8, wlen, location, sizeof(location));
                (void)sched_extract_meeting_url(wutf8, wlen, url, sizeof(url));
                free(wutf8);
            }
            SysFreeString(where);
        }
        if (sched_get_bstr(item, L"Body", &body)) {
            size_t blen = 0u;
            char *butf8 = sched_utf8_from_bstr(body, SCHED_MAX_BODY_CHARS, &blen);
            if (butf8) {
                sched_copy_field(butf8, blen, notes, sizeof(notes));
                if (url[0] == 0) {
                    (void)sched_extract_meeting_url(butf8, blen, url, sizeof(url));
                }
                free(butf8);
            }
            SysFreeString(body);
        }
        if (title[0] == 0) {
            memcpy(title, "(Untitled)", 11u);
        }

        uint64_t hash = sched_dedupe_hash(start_s, end_s, all_day, title, url, location, notes);
        bool duplicate = false;
        for (size_t i = 0u; i < seen_count; i++) {
            if (seen[i] == hash) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            sched_release(item);
            item = next;
            continue;
        }
        if (seen_count < SCHED_MAX_EVENTS) seen[seen_count++] = hash;

        (void)sched_out_put(&out, "EV\t%lld\t%lld\t%d\t96\t165\t250\t%s\t%s\t%s\t%s\t%s\t\t%lld\t%lld\n",
                            (long long)start_s, (long long)end_s, all_day ? 1 : 0, cal_name,
                            title, location, url, notes, (long long)start_tz, (long long)end_tz);
        count++;
        sched_release(item);
        item = next;
        if (count >= SCHED_MAX_EVENTS || out.full) break;
    }
    sched_release(item);
    sched_release(range);
    sched_release(items);
    sched_release(folder);
    sched_release(session);
    sched_release(app);
    if (uninit) CoUninitialize();

    buf[out.len] = 0;
    *out_len = out.len;
    return buf;
}

// ---------------------------------------------------------------------------
// Shared read worker.
// ---------------------------------------------------------------------------

static void sched_publish(const char *tsv, size_t len) {
    if (!tsv) return;
    if (len >= sizeof(g_sched_buf)) len = sizeof(g_sched_buf) - 1u;
    AcquireSRWLockExclusive(&g_sched_lock);
    memcpy(g_sched_buf, tsv, len);
    g_sched_buf[len] = 0;
    g_sched_len = len;
    ReleaseSRWLockExclusive(&g_sched_lock);
}

static void sched_post(uint64_t host, int32_t a, int64_t b) {
    if (host == 0u) return;
    (void)blood_ui_post_event(host, SB_EV_MENU, 0u, (int64_t)a, b);
}

static DWORD WINAPI sched_worker(LPVOID param) {
    (void)param;
    for (;;) {
        if (WaitForSingleObject(g_sched_wake, INFINITE) != WAIT_OBJECT_0) continue;
        uint64_t host;
        uint64_t days;
        AcquireSRWLockExclusive(&g_sched_lock);
        if (!g_sched_pending) {
            ReleaseSRWLockExclusive(&g_sched_lock);
            continue;
        }
        host = g_sched_host;
        days = g_sched_days;
        bool allow_launch = g_sched_allow_launch;
        g_sched_allow_launch = false;
        g_sched_pending = false;
        ReleaseSRWLockExclusive(&g_sched_lock);
        size_t len = 0u;
        char *tsv = sched_fetch_outlook(days, allow_launch, &len);
        if (!tsv && !allow_launch) {
            // Outlook closed: retain the last snapshot if present, otherwise report unavailable,
            // and always post READY so callers do not stay stuck loading.
            AcquireSRWLockShared(&g_sched_lock);
            bool have_prev = g_sched_len > 0u;
            ReleaseSRWLockShared(&g_sched_lock);
            if (!have_prev) {
                tsv = sched_unavailable_tsv(&len);
                sched_publish(tsv, len);
                free(tsv);
            }
            sched_post(host, SB_MENU_SCHEDULE_READY, 0);
            continue;
        }
        if (!tsv) tsv = sched_unavailable_tsv(&len);
        sched_publish(tsv, len);
        free(tsv);
        sched_post(host, SB_MENU_SCHEDULE_READY, 0);
    }
    return 0u;
}

static BOOL CALLBACK sched_start(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    g_sched_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_sched_wake) return FALSE;
    g_sched_thread = CreateThread(NULL, 0u, sched_worker, NULL, 0u, NULL);
    if (!g_sched_thread) {
        CloseHandle(g_sched_wake);
        g_sched_wake = NULL;
        return FALSE;
    }
    return TRUE;
}

uint64_t switchblade_mac_schedule_request(uint64_t host, uint64_t days, uint64_t flags) {
    bool allow_launch = (flags & 2u) != 0u;
    if (days == 0u || days > SCHED_MAX_DAYS) days = days == 0u ? 90u : SCHED_MAX_DAYS;
    AcquireSRWLockExclusive(&g_sched_lock);
    if (host != 0u) g_sched_host = host;
    g_sched_days = days;
    g_sched_pending = true;
    g_sched_allow_launch |= allow_launch;
    ReleaseSRWLockExclusive(&g_sched_lock);
    if (!InitOnceExecuteOnce(&g_sched_once, sched_start, NULL, NULL) || !g_sched_wake) {
        size_t len = 0u;
        char *tsv = sched_unavailable_tsv(&len);
        sched_publish(tsv, len);
        free(tsv);
        sched_post(host, SB_MENU_SCHEDULE_READY, 0);
        return 1u;
    }
    (void)SetEvent(g_sched_wake);
    return 1u;
}

uint64_t switchblade_mac_schedule_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0u) return 0u;
    AcquireSRWLockShared(&g_sched_lock);
    size_t n = g_sched_len;
    if (n >= (size_t)cap) n = (size_t)cap - 1u;
    memcpy(buf, g_sched_buf, n);
    buf[n] = 0;
    ReleaseSRWLockShared(&g_sched_lock);
    return (uint64_t)n;
}

// ---------------------------------------------------------------------------
// Write: Create Event on the default Outlook calendar.
// ---------------------------------------------------------------------------

typedef struct {
    uint64_t host;
    wchar_t *title;
    int64_t year;
    uint64_t month;
    uint64_t day;
    uint64_t hour;
    uint64_t minute;
    uint64_t duration_min;
    uint64_t recur_packed;
} SchedCreateJob;

static int sched_create_outlook(const SchedCreateJob *job) {
    if (job->year < 1601 || job->year > 9999 || job->month < 1u || job->month > 12u ||
        job->day < 1u || job->day > 31u || job->hour > 23u || job->minute > 59u) {
        return 3;
    }
    uint64_t all_day = (job->recur_packed >> 16) & 1u;
    uint64_t recur_code = job->recur_packed & 0xffu;
    uint64_t weekday_mask = (job->recur_packed >> 8) & 0x7fu;
    if (!all_day && job->duration_min == 0u) return 3;

    SYSTEMTIME st;
    ZeroMemory(&st, sizeof(st));
    st.wYear = (WORD)job->year;
    st.wMonth = (WORD)job->month;
    st.wDay = (WORD)job->day;
    st.wHour = (WORD)job->hour;
    st.wMinute = (WORD)job->minute;
    double start_date = 0.0;
    if (!SystemTimeToVariantTime(&st, &start_date)) return 3;
    double end_date = start_date + (all_day ? 1.0 : (double)job->duration_min / 1440.0);

    IDispatch *app = sched_outlook_app(true);
    if (!app) return 5;
    IDispatch *session = sched_get_obj(app, L"Session");
    if (!session) {
        sched_release(app);
        return 5;
    }
    VARIANT folder_arg;
    VariantInit(&folder_arg);
    folder_arg.vt = VT_I4;
    folder_arg.lVal = OL_FOLDER_CALENDAR;
    IDispatch *folder = sched_call_obj(session, L"GetDefaultFolder", &folder_arg, 1u);
    VariantClear(&folder_arg);
    if (!folder) {
        sched_release(session);
        sched_release(app);
        return 2;
    }
    VARIANT item_arg;
    VariantInit(&item_arg);
    item_arg.vt = VT_I4;
    item_arg.lVal = OL_APPOINTMENT_ITEM;
    IDispatch *item = sched_call_obj(app, L"CreateItem", &item_arg, 1u);
    VariantClear(&item_arg);
    int code = 4;
    if (item) {
        bool shaped = SUCCEEDED(sched_put_bstr(item, L"Subject", job->title)) &&
                      SUCCEEDED(sched_put_date(item, L"Start", start_date)) &&
                      SUCCEEDED(sched_put_date(item, L"End", end_date)) &&
                      SUCCEEDED(sched_put_bool(item, L"AllDayEvent", all_day != 0u));
        bool recur_ok = true;
        if (shaped && recur_code >= 1u && recur_code <= 4u) {
            IDispatch *rec = sched_call_obj(item, L"GetRecurrencePattern", NULL, 0u);
            if (!rec) {
                recur_ok = false;
            } else {
                long kind = recur_code == 1u ? OL_RECUR_DAILY
                          : recur_code == 2u ? OL_RECUR_WEEKLY
                          : recur_code == 3u ? OL_RECUR_MONTHLY
                                             : OL_RECUR_YEARLY;
                recur_ok = SUCCEEDED(sched_put_long(rec, L"RecurrenceType", kind)) &&
                           SUCCEEDED(sched_put_date(rec, L"PatternStartDate", (double)(long long)start_date));
                // Classic Outlook stores olRecursYearly Interval in months (12) despite docs
                // stating years, and initializes a new yearly pattern to every year; leave
                // Interval at its default for yearly events.
                if (recur_ok && recur_code != 4u) {
                    recur_ok = SUCCEEDED(sched_put_long(rec, L"Interval", 1l));
                }
                if (recur_ok) {
                    recur_ok = SUCCEEDED(sched_put_bool(rec, L"NoEndDate", true));
                }
                if (recur_ok && recur_code == 2u && weekday_mask != 0u) {
                    recur_ok = SUCCEEDED(sched_put_long(rec, L"DayOfWeekMask", (long)weekday_mask));
                } else if (recur_ok && recur_code == 4u) {
                    // Set MonthOfYear before DayOfMonth so 31st-of-month dates are accepted.
                    recur_ok = SUCCEEDED(sched_put_long(rec, L"MonthOfYear", (long)job->month)) &&
                               SUCCEEDED(sched_put_long(rec, L"DayOfMonth", (long)job->day));
                }
                sched_release(rec);
            }
        }
        if (shaped && recur_ok) {
            if (SUCCEEDED(sched_invoke(item, L"Save", DISPATCH_METHOD, NULL, 0u, NULL))) code = 0;
        }
        sched_release(item);
    }
    sched_release(folder);
    sched_release(session);
    sched_release(app);
    return code;
}

static DWORD WINAPI sched_create_worker(LPVOID param) {
    SchedCreateJob *job = (SchedCreateJob *)param;
    if (!job) return 0u;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    bool uninit = (co == S_OK || co == S_FALSE);
    int code = FAILED(co) && co != RPC_E_CHANGED_MODE ? 5 : sched_create_outlook(job);
    sched_post(job->host, SB_MENU_SCHEDULE_CREATE_DONE, (int64_t)code);
    if (code == 0) {
        uint64_t days;
        AcquireSRWLockShared(&g_sched_lock);
        days = g_sched_days;
        ReleaseSRWLockShared(&g_sched_lock);
        (void)switchblade_mac_schedule_request(job->host, days, 0u);
    }
    if (uninit) CoUninitialize();
    free(job->title);
    free(job);
    return 0u;
}

uint64_t switchblade_mac_schedule_create(uint64_t host, const uint8_t *title, uint64_t title_len,
                                         int64_t year, uint64_t month, uint64_t day,
                                         uint64_t hour, uint64_t minute, uint64_t duration_min,
                                         uint64_t recur_packed) {
    if (host == 0u || !title || title_len == 0u) return 0u;
    wchar_t *wtitle = sched_wide_from_utf8(title, title_len);
    if (!wtitle || wtitle[0] == 0) {
        free(wtitle);
        return 0u;
    }
    if (!sched_outlook_registered()) {
        sched_post(host, SB_MENU_SCHEDULE_CREATE_DONE, 5);
        free(wtitle);
        return 1u;
    }
    SchedCreateJob *job = (SchedCreateJob *)calloc(1u, sizeof(SchedCreateJob));
    if (!job) {
        sched_post(host, SB_MENU_SCHEDULE_CREATE_DONE, 4);
        free(wtitle);
        return 1u;
    }
    job->host = host;
    job->title = wtitle;
    job->year = year;
    job->month = month;
    job->day = day;
    job->hour = hour;
    job->minute = minute;
    job->duration_min = duration_min;
    job->recur_packed = recur_packed;
    HANDLE thread = CreateThread(NULL, 0u, sched_create_worker, job, 0u, NULL);
    if (!thread) {
        sched_post(host, SB_MENU_SCHEDULE_CREATE_DONE, 4);
        free(job->title);
        free(job);
        return 1u;
    }
    CloseHandle(thread);
    return 1u;
}

// ---------------------------------------------------------------------------
// Open the calendar folder in Outlook (macOS opens Calendar.app).
// ---------------------------------------------------------------------------

static bool sched_open_outlookcal(void) {
    HINSTANCE rc = ShellExecuteW(NULL, L"open", L"outlookcal:", NULL, NULL, SW_SHOWNORMAL);
    return (intptr_t)rc > 32;
}

static DWORD WINAPI sched_open_worker(LPVOID param) {
    (void)param;
    bool opened = false;
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(co)) {
        IDispatch *app = sched_outlook_app(true);
        IDispatch *session = app ? sched_get_obj(app, L"Session") : NULL;
        VARIANT folder_arg;
        VariantInit(&folder_arg);
        folder_arg.vt = VT_I4;
        folder_arg.lVal = OL_FOLDER_CALENDAR;
        IDispatch *folder = session ? sched_call_obj(session, L"GetDefaultFolder", &folder_arg, 1u)
                                    : NULL;
        VariantClear(&folder_arg);
        if (folder) {
            opened = SUCCEEDED(sched_invoke(folder, L"Display", DISPATCH_METHOD, NULL, 0u, NULL));
            sched_release(folder);
        }
        sched_release(session);
        sched_release(app);
    }
    if (!opened) (void)sched_open_outlookcal();
    if (SUCCEEDED(co)) CoUninitialize();
    return 0u;
}

uint64_t switchblade_mac_open_calendar_app(void) {
    if (!sched_outlook_registered()) return sched_open_outlookcal() ? 1u : 0u;
    HANDLE thread = CreateThread(NULL, 0u, sched_open_worker, NULL, 0u, NULL);
    if (!thread) return sched_open_outlookcal() ? 1u : 0u;
    CloseHandle(thread);
    return 1u;
}
