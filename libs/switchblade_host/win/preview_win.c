// Native Windows file Quick Look: a topmost, non-activating Win32 preview window that decodes
// images with WIC, shows text/UTF-16, lists folders and falls back to safe metadata for other
// formats. It opens files read-only with shared access and never shell-opens, executes or plays
// the previewed file. Space/Esc/Ctrl+Y are handled by the Blood launcher, which toggles this window.
//
// The same content/render code powers switchblade_win_preview_render_offscreen, so focused tests
// can prove image and text rendering without creating a window or touching a real user file.
#define WIN32_LEAN_AND_MEAN 1
#define _WIN32_WINNT 0x0A00
#define COBJMACROS 1
#include <windows.h>
#include <dwmapi.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <objbase.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef FILE_ATTRIBUTE_RECALL_ON_OPEN
#define FILE_ATTRIBUTE_RECALL_ON_OPEN 0x00040000u
#endif
#ifndef FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
#define FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS 0x00400000u
#endif

#include "switchblade_abi.h"
#include "preview_core.h"

// Public lifecycle hooks used by panel_win.c and the focused C test.
void switchblade_win_preview_close(void);
void switchblade_win_preview_destroy(void);
void switchblade_win_preview_set_panel(void *panel);
uint64_t switchblade_win_preview_visible(void);

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#define SBP_DWMWCP_ROUND 2

#define SBP_CLASS L"SwitchbladeFilePreview"
#define SBP_TEXT_BYTES (256u * 1024u)
#define SBP_MAX_IMAGE_DIM 16384u
#define SBP_MAX_IMAGE_PIXELS (64u * 1024u * 1024u)
#define SBP_MAX_FOLDER_ITEMS 200u
#define SBP_MAX_FOLDER_SCAN 100000u
#define SBP_WINDOW_W_DIP 760
#define SBP_WINDOW_H_DIP 560

typedef enum {
    SBP_CONTENT_NONE = 0,
    SBP_CONTENT_IMAGE,
    SBP_CONTENT_TEXT,
    SBP_CONTENT_FOLDER,
    SBP_CONTENT_META,
} SbContentKind;

typedef struct {
    wchar_t *path;
    wchar_t *title;
    wchar_t *subtitle;
    wchar_t *body;
    bool body_truncated;
    SbContentKind kind;
    uint32_t img_w;
    uint32_t img_h;
    uint8_t *img_bgra;
} PreviewContent;

typedef struct {
    PreviewContent content;
    HWND hwnd;
    HWND panel;
    bool visible;
    bool suppress_dpi_suggested;
    int scroll;
    int max_scroll;
    int wheel_accum;
    bool light_theme;
    HFONT font_title;
    HFONT font_body;
    HFONT font_mono;
    HFONT font_small;
    int font_dpi;
    HDC memdc;
    HBITMAP bitmap;
    void *bits;
    int cache_w;
    int cache_h;
    bool cache_valid;
} Preview;

static Preview g_preview;

// ---------------------------------------------------------------------------------------------
// Small allocation and wide-string helpers
// ---------------------------------------------------------------------------------------------

static wchar_t *preview_wcsdup(const wchar_t *s) {
    if (!s) return NULL;
    size_t n = wcslen(s) + 1u;
    wchar_t *p = (wchar_t *)malloc(n * sizeof(wchar_t));
    if (!p) return NULL;
    memcpy(p, s, n * sizeof(wchar_t));
    return p;
}

typedef struct {
    wchar_t *p;
    size_t len;
    size_t cap;
} WBuf;

static void wbuf_free(WBuf *b) {
    free(b->p);
    b->p = NULL;
    b->len = 0u;
    b->cap = 0u;
}

static bool wbuf_reserve(WBuf *b, size_t extra) {
    if (extra > SIZE_MAX - b->len - 2u) return false;
    size_t need = b->len + extra + 1u;
    if (need <= b->cap) return true;
    size_t cap = b->cap ? b->cap : 256u;
    while (cap < need) {
        if (cap > SIZE_MAX / 2u) return false;
        cap *= 2u;
    }
    wchar_t *np = (wchar_t *)realloc(b->p, cap * sizeof(wchar_t));
    if (!np) return false;
    b->p = np;
    b->cap = cap;
    return true;
}

static bool wbuf_append(WBuf *b, const wchar_t *s) {
    if (!s) return true;
    size_t n = wcslen(s);
    if (!wbuf_reserve(b, n)) return false;
    memcpy(b->p + b->len, s, n * sizeof(wchar_t));
    b->len += n;
    b->p[b->len] = 0;
    return true;
}

static bool wbuf_appendf(WBuf *b, const wchar_t *fmt, ...) {
    wchar_t tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vswprintf(tmp, (size_t)(sizeof(tmp) / sizeof(tmp[0])), fmt, ap);
    va_end(ap);
    if (n < 0) return false;
    return wbuf_append(b, tmp);
}

static wchar_t *preview_utf8_to_wide(const uint8_t *s, uint64_t n) {
    if (!s || n == 0u || n > 0x7fffffffu) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)n, w, need) != need) {
        free(w);
        return NULL;
    }
    w[need] = 0;
    return w;
}

static bool preview_headless(void) {
    wchar_t v[16];
    DWORD n = GetEnvironmentVariableW(L"SWITCHBLADE_HEADLESS", v, (DWORD)(sizeof(v) / sizeof(v[0])));
    if (n == 0u || n >= (DWORD)(sizeof(v) / sizeof(v[0]))) return false;
    return v[0] != 0 && wcscmp(v, L"0") != 0;
}

// ---------------------------------------------------------------------------------------------
// COM / WIC
// ---------------------------------------------------------------------------------------------

typedef struct {
    bool uninit;
} PreviewCom;

static bool preview_com_enter(PreviewCom *c) {
    c->uninit = false;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (hr == RPC_E_CHANGED_MODE) return true;
    if (FAILED(hr)) return false;
    c->uninit = true;
    return true;
}

static void preview_com_leave(PreviewCom c) {
    if (c.uninit) CoUninitialize();
}

static IWICImagingFactory *preview_wic_factory(void) {
    IWICImagingFactory *f = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                  &IID_IWICImagingFactory, (void **)&f);
    return SUCCEEDED(hr) ? f : NULL;
}

// ---------------------------------------------------------------------------------------------
// Content lifetime
// ---------------------------------------------------------------------------------------------

static void preview_content_clear(PreviewContent *c) {
    free(c->path);
    free(c->title);
    free(c->subtitle);
    free(c->body);
    free(c->img_bgra);
    memset(c, 0, sizeof(*c));
}

static void preview_content_move(PreviewContent *dst, PreviewContent *src) {
    preview_content_clear(dst);
    *dst = *src;
    memset(src, 0, sizeof(*src));
}

// ---------------------------------------------------------------------------------------------
// File facts, text, folders and metadata
// ---------------------------------------------------------------------------------------------

typedef struct {
    uint64_t size;
    FILETIME mtime;
    bool has_time;
} PreviewFacts;

static void preview_facts(const wchar_t *path, PreviewFacts *f) {
    memset(f, 0, sizeof(*f));
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &d)) return;
    f->size = ((uint64_t)d.nFileSizeHigh << 32) | (uint64_t)d.nFileSizeLow;
    f->mtime = d.ftLastWriteTime;
    f->has_time = d.ftLastWriteTime.dwLowDateTime != 0u || d.ftLastWriteTime.dwHighDateTime != 0u;
}

static void preview_size_label(uint64_t bytes, wchar_t *out, size_t cap) {
    if (cap == 0u) return;
    if (bytes < 1024u) {
        swprintf(out, cap, L"%llu B", (unsigned long long)bytes);
    } else if (bytes < 1024u * 1024u) {
        swprintf(out, cap, L"%.1f KB", (double)bytes / 1024.0);
    } else if (bytes < 1024u * 1024u * 1024u) {
        swprintf(out, cap, L"%.1f MB", (double)bytes / (1024.0 * 1024.0));
    } else {
        swprintf(out, cap, L"%.1f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    }
}

static void preview_time_label(FILETIME ft, wchar_t *out, size_t cap) {
    if (cap == 0u) return;
    out[0] = 0;
    SYSTEMTIME utc, st;
    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(NULL, &utc, &st)) return;
    swprintf(out, cap, L"%04u-%02u-%02u %02u:%02u",
             (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
             (unsigned)st.wHour, (unsigned)st.wMinute);
}

static bool preview_is_light_theme(void) {
    DWORD val = 0u;
    DWORD cb = sizeof(val);
    LSTATUS st = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &val, &cb);
    return st == ERROR_SUCCESS && val != 0u;
}

static wchar_t *preview_build_subtitle(SbPreviewKind kind, bool is_dir, const PreviewFacts *f) {
    wchar_t size[64] = {0};
    wchar_t date[64] = {0};
    if (!is_dir) preview_size_label(f->size, size, sizeof(size) / sizeof(size[0]));
    if (f->has_time) preview_time_label(f->mtime, date, sizeof(date) / sizeof(date[0]));
    wchar_t buf[256] = {0};
    if (is_dir) {
        if (f->has_time) swprintf(buf, 256u, L"Folder \u00b7 %ls", date);
        else swprintf(buf, 256u, L"Folder");
    } else if (f->has_time) {
        swprintf(buf, 256u, L"%ls \u00b7 %ls \u00b7 %ls", sbp_kind_label(kind), size, date);
    } else {
        swprintf(buf, 256u, L"%ls \u00b7 %ls", sbp_kind_label(kind), size);
    }
    return preview_wcsdup(buf);
}

static bool preview_looks_binary(const uint8_t *buf, size_t off, size_t got) {
    size_t ctrl = 0u;
    size_t nul = 0u;
    for (size_t i = off; i < got; i++) {
        uint8_t b = buf[i];
        if (b == 0u) nul++;
        else if (b < 0x20u && b != '\t' && b != '\n' && b != '\r' && b != 12u) ctrl++;
    }
    return nul > 0u || (ctrl > 8u && ctrl * 200u > (got - off));
}

static void preview_clean_wide(wchar_t *w, size_t n) {
    size_t out = 0u;
    for (size_t i = 0u; i < n; i++) {
        wchar_t c = w[i];
        if (c == L'\r') {
            if (i + 1u < n && w[i + 1u] == L'\n') continue;
            c = L'\n';
        }
        if (c == 0 || (c < 0x20 && c != L'\n' && c != L'\t') || c == 0x7f) c = L' ';
        if (c >= 0xD800 && c <= 0xDBFF) {
            if (i + 1u < n && w[i + 1u] >= 0xDC00 && w[i + 1u] <= 0xDFFF) {
                w[out++] = c;
                w[out++] = w[++i];
                continue;
            }
            c = (wchar_t)0xFFFD;
        } else if (c >= 0xDC00 && c <= 0xDFFF) {
            c = (wchar_t)0xFFFD;
        }
        w[out++] = c;
    }
    w[out] = 0;
}

static wchar_t *preview_utf16_to_wide(const uint8_t *buf, size_t got, bool big_endian) {
    size_t off = 2u;
    if (got < off) off = got;
    size_t words = (got - off) / 2u;
    wchar_t *w = (wchar_t *)malloc((words + 1u) * sizeof(wchar_t));
    if (!w) return NULL;
    for (size_t i = 0u; i < words; i++) {
        uint8_t a = buf[off + i * 2u];
        uint8_t b = buf[off + i * 2u + 1u];
        uint16_t u = big_endian ? (uint16_t)(((uint16_t)a << 8) | (uint16_t)b)
                                : (uint16_t)(((uint16_t)b << 8) | (uint16_t)a);
        w[i] = (wchar_t)u;
    }
    preview_clean_wide(w, words);
    return w;
}

// Returns false only when the file cannot be opened; *binary reports binary content. Text is
// capped at SBP_TEXT_BYTES and *truncated records a larger file. When allow_ansi is true and there
// is no UTF-8 BOM, non-UTF-8 bytes that pass preview_looks_binary fall back to ansi_cp.
static bool preview_read_text_cp(const wchar_t *path, bool allow_ansi, UINT ansi_cp,
                                 wchar_t **out, bool *truncated, bool *binary) {
    *out = NULL;
    *truncated = false;
    *binary = false;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_NO_RECALL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(h, &size)) {
        CloseHandle(h);
        return false;
    }
    if (size.QuadPart == 0) {
        CloseHandle(h);
        *out = preview_wcsdup(L"");
        return *out != NULL;
    }
    size_t want = size.QuadPart > (LONGLONG)SBP_TEXT_BYTES ? SBP_TEXT_BYTES : (size_t)size.QuadPart;
    if (want == 0u) want = 1u;
    uint8_t *buf = (uint8_t *)malloc(want);
    if (!buf) {
        CloseHandle(h);
        return false;
    }
    DWORD got = 0u;
    BOOL ok = ReadFile(h, buf, (DWORD)want, &got, NULL);
    CloseHandle(h);
    if (!ok) {
        free(buf);
        return false;
    }
    *truncated = size.QuadPart > (LONGLONG)got;
    if (got == 0u) {
        free(buf);
        *out = preview_wcsdup(L"");
        return *out != NULL;
    }
    size_t off = 0u;
    bool utf16 = false;
    bool big_endian = false;
    if (got >= 3u && buf[0] == 0xEFu && buf[1] == 0xBBu && buf[2] == 0xBFu) {
        off = 3u;
    } else if (got >= 2u && buf[0] == 0xFFu && buf[1] == 0xFEu) {
        off = 2u;
        utf16 = true;
    } else if (got >= 2u && buf[0] == 0xFEu && buf[1] == 0xFFu) {
        off = 2u;
        utf16 = true;
        big_endian = true;
    }
    if (utf16) {
        *out = preview_utf16_to_wide(buf, got, big_endian);
        free(buf);
        return *out != NULL;
    }
    if ((size_t)got <= off) {
        free(buf);
        *out = preview_wcsdup(L"");
        return *out != NULL;
    }
    size_t raw_len = (size_t)got - off;
    size_t ulen = raw_len;
    if (*truncated) {
        ulen = sbp_utf8_trim_incomplete_tail(buf + off, ulen);
        if (ulen == 0u) {
            free(buf);
            *out = preview_wcsdup(L"");
            return *out != NULL;
        }
    }
    if (preview_looks_binary(buf, off, off + ulen)) {
        *binary = true;
        free(buf);
        return true;
    }
    UINT cp = CP_UTF8;
    size_t dlen = ulen;
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)buf + off,
                                   (int)dlen, NULL, 0);
    if (need <= 0 && allow_ansi && off == 0u && ansi_cp != 0u && ansi_cp != CP_UTF8) {
        if (!preview_looks_binary(buf, 0u, raw_len)) {
            cp = ansi_cp;
            dlen = raw_len;
            need = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, (const char *)buf,
                                       (int)dlen, NULL, 0);
            if (need <= 0 && *truncated && dlen > 1u && IsDBCSLeadByteEx(cp, buf[dlen - 1u])) {
                dlen--;
                need = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, (const char *)buf,
                                           (int)dlen, NULL, 0);
            }
        }
    }
    if (need <= 0) {
        *binary = true;
        free(buf);
        return true;
    }
    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!w) {
        free(buf);
        return false;
    }
    if (MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, (const char *)buf + off,
                            (int)dlen, w, need) != need) {
        free(w);
        free(buf);
        *binary = true;
        return true;
    }
    free(buf);
    w[need] = 0;
    preview_clean_wide(w, (size_t)need);
    *out = w;
    return true;
}

static bool preview_list_folder(const wchar_t *path, wchar_t **out, bool *truncated) {
    *out = NULL;
    *truncated = false;
    size_t n = wcslen(path);
    wchar_t *pattern = (wchar_t *)malloc((n + 3u) * sizeof(wchar_t));
    if (!pattern) return false;
    memcpy(pattern, path, (n + 1u) * sizeof(wchar_t));
    size_t end = n;
    while (end > 0u && (pattern[end - 1u] == L'\\' || pattern[end - 1u] == L'/')) end--;
    pattern[end] = L'\\';
    pattern[end + 1u] = L'*';
    pattern[end + 2u] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    free(pattern);
    if (h == INVALID_HANDLE_VALUE) return false;
    WBuf listing = {0};
    uint64_t total = 0u;
    size_t listed = 0u;
    for (;;) {
        if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
            total++;
            if (listed < SBP_MAX_FOLDER_ITEMS) {
                bool dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                if (!wbuf_appendf(&listing, L"%ls%ls\n", fd.cFileName, dir ? L"\\" : L"")) {
                    wbuf_free(&listing);
                    FindClose(h);
                    return false;
                }
                listed++;
            }
        }
        if (total >= SBP_MAX_FOLDER_SCAN) {
            *truncated = true;
            break;
        }
        if (!FindNextFileW(h, &fd)) break;
    }
    FindClose(h);
    WBuf body = {0};
    if (!wbuf_appendf(&body, L"%llu item%ls%ls\n\n", (unsigned long long)total,
                      total == 1u ? L"" : L"s", total > listed ? L" (first 200 shown)" : L"")) {
        wbuf_free(&body);
        wbuf_free(&listing);
        return false;
    }
    if (listed > 0u && !wbuf_append(&body, listing.p)) {
        wbuf_free(&body);
        wbuf_free(&listing);
        return false;
    }
    wbuf_free(&listing);
    *truncated = *truncated || total > listed;
    *out = body.p;
    return true;
}

static wchar_t *preview_meta_text(SbPreviewKind kind, const wchar_t *note, const PreviewFacts *f) {
    WBuf b = {0};
    if (!wbuf_appendf(&b, L"%ls\n\n", sbp_kind_label(kind))) goto fail;
    if (f->size > 0u) {
        wchar_t sz[64];
        preview_size_label(f->size, sz, sizeof(sz) / sizeof(sz[0]));
        if (!wbuf_appendf(&b, L"Size: %ls\n", sz)) goto fail;
    }
    if (f->has_time) {
        wchar_t dt[64];
        preview_time_label(f->mtime, dt, sizeof(dt) / sizeof(dt[0]));
        if (!wbuf_appendf(&b, L"Modified: %ls\n", dt)) goto fail;
    }
    if (!wbuf_append(&b, L"\n")) goto fail;
    if (note && !wbuf_append(&b, note)) goto fail;
    if (note && !wbuf_append(&b, L"\n")) goto fail;
    if (!wbuf_append(&b, L"\nSwitchblade previews this file read-only and never runs it.\n")) goto fail;
    return b.p;
fail:
    wbuf_free(&b);
    return NULL;
}

static void preview_composite_over_card(uint8_t *px, uint32_t w, uint32_t h, bool light) {
    const unsigned bg_b = light ? 0xFFu : 0x2Eu;
    const unsigned bg_g = light ? 0xFFu : 0x2Au;
    const unsigned bg_r = light ? 0xFFu : 0x28u;
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0u; i < n; i++) {
        unsigned a = px[i * 4u + 3u];
        if (a == 255u) continue;
        unsigned inv = 255u - a;
        px[i * 4u + 0u] = (uint8_t)((px[i * 4u + 0u] * a + bg_b * inv + 127u) / 255u);
        px[i * 4u + 1u] = (uint8_t)((px[i * 4u + 1u] * a + bg_g * inv + 127u) / 255u);
        px[i * 4u + 2u] = (uint8_t)((px[i * 4u + 2u] * a + bg_r * inv + 127u) / 255u);
        px[i * 4u + 3u] = 255u;
    }
}

static void preview_unpremultiply_bgra(uint8_t *px, size_t n) {
    for (size_t i = 0u; i < n; i++) {
        uint8_t *p = px + i * 4u;
        uint32_t a = p[3];
        if (a == 0u) {
            p[0] = p[1] = p[2] = 0u;
        } else if (a < 255u) {
            uint32_t b = ((uint32_t)p[0] * 255u + a / 2u) / a;
            uint32_t g = ((uint32_t)p[1] * 255u + a / 2u) / a;
            uint32_t r = ((uint32_t)p[2] * 255u + a / 2u) / a;
            p[0] = (uint8_t)(b > 255u ? 255u : b);
            p[1] = (uint8_t)(g > 255u ? 255u : g);
            p[2] = (uint8_t)(r > 255u ? 255u : r);
        }
    }
}

static uint16_t preview_read_orientation(IWICBitmapFrameDecode *frame) {
    static const wchar_t *const queries[] = {
        L"/app1/ifd/{ushort=274}",
        L"/ifd/{ushort=274}",
        L"System.Photo.Orientation",
    };
    IWICMetadataQueryReader *reader = NULL;
    uint16_t orient = 1u;
    if (SUCCEEDED(IWICBitmapFrameDecode_GetMetadataQueryReader(frame, &reader)) && reader) {
        for (size_t i = 0u; i < sizeof(queries) / sizeof(queries[0]); i++) {
            PROPVARIANT var;
            PropVariantInit(&var);
            bool found = SUCCEEDED(IWICMetadataQueryReader_GetMetadataByName(reader, queries[i], &var)) &&
                         var.vt == VT_UI2 && var.uiVal >= 1u && var.uiVal <= 8u;
            if (found) orient = var.uiVal;
            PropVariantClear(&var);
            if (found) break;
        }
        IWICMetadataQueryReader_Release(reader);
    }
    return orient;
}

static uint8_t *preview_apply_orientation(const uint8_t *src, uint32_t sw, uint32_t sh,
                                          uint16_t orient, uint32_t *ow, uint32_t *oh) {
    if (orient == 1u) { *ow = sw; *oh = sh; return NULL; }
    bool swap = orient >= 5u;
    uint32_t dw = swap ? sh : sw;
    uint32_t dh = swap ? sw : sh;
    uint8_t *dst = (uint8_t *)malloc((size_t)dw * (size_t)dh * 4u);
    if (!dst) return NULL;
    for (uint32_t y = 0u; y < dh; y++) {
        for (uint32_t x = 0u; x < dw; x++) {
            uint32_t sx, sy;
            switch (orient) {
                case 2u: sx = sw - 1u - x; sy = y; break;
                case 3u: sx = sw - 1u - x; sy = sh - 1u - y; break;
                case 4u: sx = x; sy = sh - 1u - y; break;
                case 5u: sx = y; sy = x; break;
                case 6u: sx = y; sy = sh - 1u - x; break;
                case 7u: sx = sw - 1u - y; sy = sh - 1u - x; break;
                default: sx = sw - 1u - y; sy = x; break;
            }
            memcpy(dst + ((size_t)y * dw + x) * 4u, src + ((size_t)sy * sw + sx) * 4u, 4u);
        }
    }
    *ow = dw;
    *oh = dh;
    return dst;
}

static UINT preview_wic_pick_frame(IWICBitmapDecoder *dec, uint32_t target_dim) {
    GUID container;
    memset(&container, 0, sizeof(container));
    if (FAILED(IWICBitmapDecoder_GetContainerFormat(dec, &container)) ||
        !IsEqualGUID(&container, &GUID_ContainerFormatIco)) {
        return 0u;
    }
    UINT count = 0u;
    if (FAILED(IWICBitmapDecoder_GetFrameCount(dec, &count)) || count <= 1u) return 0u;
    if (count > 64u) count = 64u;
    UINT best_ge = UINT_MAX, best_ge_dim = UINT_MAX;
    UINT best_lt = 0u, best_lt_dim = 0u;
    uint32_t want = target_dim ? target_dim : 256u;
    for (UINT i = 0u; i < count; i++) {
        IWICBitmapFrameDecode *fr = NULL;
        if (FAILED(IWICBitmapDecoder_GetFrame(dec, i, &fr)) || !fr) continue;
        UINT fw = 0u, fh = 0u;
        if (SUCCEEDED(IWICBitmapFrameDecode_GetSize(fr, &fw, &fh)) && fw > 0u && fh > 0u) {
            UINT dim = fw > fh ? fw : fh;
            if (dim >= want) {
                if (dim < best_ge_dim) { best_ge_dim = dim; best_ge = i; }
            } else if (dim >= best_lt_dim) {
                best_lt_dim = dim;
                best_lt = i;
            }
        }
        IWICBitmapFrameDecode_Release(fr);
    }
    return best_ge != UINT_MAX ? best_ge : best_lt;
}

static bool preview_decode_image(const wchar_t *path, uint32_t max_w, uint32_t max_h,
                                 uint32_t *out_w, uint32_t *out_h, uint8_t **out_px) {
    *out_w = 0u;
    *out_h = 0u;
    *out_px = NULL;
    HANDLE fh = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_NO_RECALL, NULL);
    if (fh == INVALID_HANDLE_VALUE) return false;
    PreviewCom com;
    if (!preview_com_enter(&com)) { CloseHandle(fh); return false; }
    IWICImagingFactory *fac = preview_wic_factory();
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICFormatConverter *conv = NULL;
    IWICFormatConverter *conv2 = NULL;
    IWICBitmapScaler *scaler = NULL;
    uint8_t *px = NULL;
    bool ok = false;
    uint32_t cap_w = max_w >= 64u ? (max_w > 4096u ? 4096u : max_w) : 1520u;
    uint32_t cap_h = max_h >= 64u ? (max_h > 4096u ? 4096u : max_h) : 1120u;
    if (!fac) goto done;
    if (FAILED(IWICImagingFactory_CreateDecoderFromFileHandle(fac, (ULONG_PTR)fh, NULL,
                                                              WICDecodeMetadataCacheOnDemand, &dec)) || !dec) goto done;
    UINT fix = preview_wic_pick_frame(dec, cap_w > cap_h ? cap_w : cap_h);
    if (FAILED(IWICBitmapDecoder_GetFrame(dec, fix, &frame)) || !frame) goto done;
    UINT w = 0u, h = 0u;
    if (FAILED(IWICBitmapFrameDecode_GetSize(frame, &w, &h)) ||
        w == 0u || h == 0u || w > SBP_MAX_IMAGE_DIM || h > SBP_MAX_IMAGE_DIM ||
        (uint64_t)w * (uint64_t)h > SBP_MAX_IMAGE_PIXELS) goto done;
    uint16_t orient = preview_read_orientation(frame);
    if (orient >= 5u) { uint32_t t = cap_w; cap_w = cap_h; cap_h = t; }
    if (FAILED(IWICImagingFactory_CreateFormatConverter(fac, &conv)) || !conv) goto done;
    if (FAILED(IWICFormatConverter_Initialize(conv, (IWICBitmapSource *)frame,
                                              &GUID_WICPixelFormat32bppPBGRA,
                                              WICBitmapDitherTypeNone, NULL, 0.0,
                                              WICBitmapPaletteTypeCustom))) goto done;
    IWICBitmapSource *src = (IWICBitmapSource *)conv;
    uint32_t dw = (uint32_t)w, dh = (uint32_t)h;
    if (dw > cap_w || dh > cap_h) {
        double sc = fmin((double)cap_w / (double)dw, (double)cap_h / (double)dh);
        dw = (uint32_t)fmax(1.0, round((double)dw * sc));
        dh = (uint32_t)fmax(1.0, round((double)dh * sc));
        if (FAILED(IWICImagingFactory_CreateBitmapScaler(fac, &scaler)) || !scaler) goto done;
        if (FAILED(IWICBitmapScaler_Initialize(scaler, src, dw, dh, WICBitmapInterpolationModeFant))) goto done;
        src = (IWICBitmapSource *)scaler;
    }
    WICPixelFormatGUID fmt;
    memset(&fmt, 0, sizeof(fmt));
    if (FAILED(IWICBitmapSource_GetPixelFormat(src, &fmt))) goto done;
    bool is_pbgra = IsEqualGUID(&fmt, &GUID_WICPixelFormat32bppPBGRA);
    if (!is_pbgra && !IsEqualGUID(&fmt, &GUID_WICPixelFormat32bppBGRA)) {
        if (FAILED(IWICImagingFactory_CreateFormatConverter(fac, &conv2)) || !conv2) goto done;
        if (FAILED(IWICFormatConverter_Initialize(conv2, src, &GUID_WICPixelFormat32bppBGRA,
                                                  WICBitmapDitherTypeNone, NULL, 0.0,
                                                  WICBitmapPaletteTypeCustom))) goto done;
        src = (IWICBitmapSource *)conv2;
    }
    size_t stride = (size_t)dw * 4u;
    size_t bytes = stride * (size_t)dh;
    px = (uint8_t *)malloc(bytes);
    if (!px || FAILED(IWICBitmapSource_CopyPixels(src, NULL, (UINT)stride, (UINT)bytes, px))) goto done;
    if (is_pbgra) preview_unpremultiply_bgra(px, (size_t)dw * (size_t)dh);
    if (orient != 1u) {
        uint32_t tw = 0u, th = 0u;
        uint8_t *rot = preview_apply_orientation(px, dw, dh, orient, &tw, &th);
        if (rot) { free(px); px = rot; dw = tw; dh = th; }
    }
    *out_w = dw;
    *out_h = dh;
    *out_px = px;
    px = NULL;
    ok = true;
done:
    free(px);
    if (conv2) IWICFormatConverter_Release(conv2);
    if (scaler) IWICBitmapScaler_Release(scaler);
    if (conv) IWICFormatConverter_Release(conv);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (dec) IWICBitmapDecoder_Release(dec);
    if (fac) IWICImagingFactory_Release(fac);
    CloseHandle(fh);
    preview_com_leave(com);
    return ok;
}

static bool preview_shell_thumbnail(const wchar_t *path, uint32_t max_w, uint32_t max_h,
                                    bool cloud_only, uint32_t *out_w, uint32_t *out_h,
                                    uint8_t **out_px) {
    *out_w = 0u;
    *out_h = 0u;
    *out_px = NULL;
    PreviewCom com;
    if (!preview_com_enter(&com)) return false;
    IShellItemImageFactory *fac = NULL;
    HBITMAP hbm = NULL;
    bool ok = false;
    if (SUCCEEDED(SHCreateItemFromParsingName(path, NULL, &IID_IShellItemImageFactory, (void **)&fac)) && fac) {
        SIZE sz;
        sz.cx = (LONG)(max_w >= 128u ? (max_w > 1024u ? 1024u : max_w) : 760u);
        sz.cy = (LONG)(max_h >= 128u ? (max_h > 1024u ? 1024u : max_h) : 560u);
        SIIGBF flags = SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK | SIIGBF_RESIZETOFIT;
        if (cloud_only) flags |= SIIGBF_INCACHEONLY;
        if (SUCCEEDED(IShellItemImageFactory_GetImage(fac, sz, flags, &hbm)) && hbm) {
            BITMAP bm;
            memset(&bm, 0, sizeof(bm));
            if (GetObjectW(hbm, (int)sizeof(bm), &bm) > 0 && bm.bmWidth > 0 && bm.bmHeight > 0 &&
                bm.bmWidth <= 4096 && bm.bmHeight <= 4096) {
                uint32_t w = (uint32_t)bm.bmWidth, h = (uint32_t)bm.bmHeight;
                HDC dc = CreateCompatibleDC(NULL);
                uint8_t *px = (uint8_t *)calloc((size_t)w * (size_t)h, 4u);
                if (dc && px) {
                    BITMAPINFO bi;
                    memset(&bi, 0, sizeof(bi));
                    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bi.bmiHeader.biWidth = (LONG)w;
                    bi.bmiHeader.biHeight = -(LONG)h;
                    bi.bmiHeader.biPlanes = 1u;
                    bi.bmiHeader.biBitCount = 32u;
                    bi.bmiHeader.biCompression = BI_RGB;
                    if (GetDIBits(dc, hbm, 0u, h, px, &bi, DIB_RGB_COLORS) != 0) {
                        bool any_alpha = false;
                        size_t n = (size_t)w * (size_t)h;
                        for (size_t i = 0u; i < n; i++) {
                            if (px[i * 4u + 3u] != 0u) { any_alpha = true; break; }
                        }
                        if (!any_alpha) {
                            for (size_t i = 0u; i < n; i++) px[i * 4u + 3u] = 255u;
                        } else {
                            preview_unpremultiply_bgra(px, n);
                        }
                        *out_w = w;
                        *out_h = h;
                        *out_px = px;
                        px = NULL;
                        ok = true;
                    }
                }
                free(px);
                if (dc) DeleteDC(dc);
            }
            DeleteObject(hbm);
        }
        IShellItemImageFactory_Release(fac);
    }
    preview_com_leave(com);
    return ok;
}

static bool preview_load_content(PreviewContent *c, const wchar_t *path,
                                 uint32_t max_w, uint32_t max_h, bool light) {
    preview_content_clear(c);
    if (!sbp_path_safe(path)) return false;
    DWORD attrs = GetFileAttributesW(path);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DEVICE) != 0u) return false;
    bool cloud_only = (attrs & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS |
                                FILE_ATTRIBUTE_RECALL_ON_OPEN)) != 0u;
    bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
    SbPreviewKind kind = is_dir ? SBP_KIND_OTHER : sbp_kind_for(path);
    // Never hydrate an online-only file just to show a transient preview; only allow a cached
    // shell thumbnail for visual formats.
    if (cloud_only && (is_dir || (kind != SBP_KIND_IMAGE && kind != SBP_KIND_PDF &&
                                  kind != SBP_KIND_DOCUMENT && kind != SBP_KIND_MEDIA))) {
        return false;
    }
    c->path = preview_wcsdup(path);
    c->title = preview_wcsdup(sbp_basename(path));
    if (!c->path || !c->title) goto fail;
    PreviewFacts facts;
    preview_facts(path, &facts);
    c->subtitle = preview_build_subtitle(kind, is_dir, &facts);
    if (!c->subtitle) goto fail;
    if (cloud_only) {
        if (preview_shell_thumbnail(path, max_w, max_h, true, &c->img_w, &c->img_h, &c->img_bgra)) {
            preview_composite_over_card(c->img_bgra, c->img_w, c->img_h, light);
            c->kind = SBP_CONTENT_IMAGE;
            return true;
        }
        goto fail;
    }
    if (is_dir) {
        c->kind = SBP_CONTENT_FOLDER;
        if (!preview_list_folder(path, &c->body, &c->body_truncated)) {
            c->body = preview_wcsdup(L"Folder is empty or cannot be read.");
            c->body_truncated = false;
        }
        if (!c->body) goto fail;
        return true;
    }
    if (kind == SBP_KIND_IMAGE) {
        if (preview_decode_image(path, max_w, max_h, &c->img_w, &c->img_h, &c->img_bgra)) {
            preview_composite_over_card(c->img_bgra, c->img_w, c->img_h, light);
            c->kind = SBP_CONTENT_IMAGE;
            return true;
        }
        c->kind = SBP_CONTENT_META;
        c->body = preview_meta_text(kind, L"The image could not be decoded safely.", &facts);
        if (!c->body) goto fail;
        return true;
    }
    if (kind == SBP_KIND_PDF || kind == SBP_KIND_DOCUMENT || kind == SBP_KIND_MEDIA) {
        if (preview_shell_thumbnail(path, max_w, max_h, false, &c->img_w, &c->img_h, &c->img_bgra)) {
            preview_composite_over_card(c->img_bgra, c->img_w, c->img_h, light);
            c->kind = SBP_CONTENT_IMAGE;
            return true;
        }
    }
    if (kind == SBP_KIND_TEXT || kind == SBP_KIND_OTHER) {
        wchar_t *text = NULL;
        bool truncated = false;
        bool binary = false;
        if (preview_read_text_cp(path, kind == SBP_KIND_TEXT, GetACP(), &text, &truncated, &binary)) {
            if (!binary) {
                c->kind = SBP_CONTENT_TEXT;
                c->body = text;
                c->body_truncated = truncated;
                if (!c->body) goto fail;
                return true;
            }
            free(text);
            c->kind = SBP_CONTENT_META;
            c->body = preview_meta_text(kind, L"Binary file; showing metadata.", &facts);
            if (!c->body) goto fail;
            return true;
        }
        c->kind = SBP_CONTENT_META;
        c->body = preview_meta_text(kind, L"The file could not be read.", &facts);
        if (!c->body) goto fail;
        return true;
    }
    const wchar_t *note = L"No inline renderer for this format.";
    if (kind == SBP_KIND_PDF) note = L"PDF pages are not rendered in this build; showing document metadata.";
    else if (kind == SBP_KIND_ARCHIVE) note = L"Archive contents are not extracted.";
    else if (kind == SBP_KIND_MEDIA) note = L"Playback is not started.";
    else if (kind == SBP_KIND_DOCUMENT) note = L"Document metadata only.";
    else if (kind == SBP_KIND_EXECUTABLE) note = L"Executable metadata only. Nothing is launched.";
    c->kind = SBP_CONTENT_META;
    c->body = preview_meta_text(kind, note, &facts);
    if (!c->body) goto fail;
    return true;
fail:
    preview_content_clear(c);
    return false;
}

// ---------------------------------------------------------------------------------------------
// Fonts and rendering
// ---------------------------------------------------------------------------------------------

static HFONT preview_make_font(int pt, int dpi, int weight, const wchar_t *face) {
    return CreateFontW(-MulDiv(pt, dpi, 72), 0, 0, 0, weight, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
}

static void preview_fonts_free(Preview *p) {
    if (p->font_title) DeleteObject(p->font_title);
    if (p->font_body) DeleteObject(p->font_body);
    if (p->font_mono) DeleteObject(p->font_mono);
    if (p->font_small) DeleteObject(p->font_small);
    p->font_title = NULL;
    p->font_body = NULL;
    p->font_mono = NULL;
    p->font_small = NULL;
    p->font_dpi = 0;
}

static void preview_fonts_init(Preview *p, int dpi) {
    if (p->font_dpi == dpi && p->font_body) return;
    preview_fonts_free(p);
    p->font_title = preview_make_font(20, dpi, FW_SEMIBOLD, L"Segoe UI");
    p->font_body = preview_make_font(13, dpi, FW_NORMAL, L"Segoe UI");
    p->font_mono = CreateFontW(-MulDiv(11, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Cascadia Mono");
    if (p->font_mono) {
        HDC tdc = CreateCompatibleDC(NULL);
        if (tdc) {
            HGDIOBJ old = SelectObject(tdc, p->font_mono);
            wchar_t face[64] = { 0 };
            GetTextFaceW(tdc, 64, face);
            SelectObject(tdc, old);
            DeleteDC(tdc);
            if (_wcsicmp(face, L"Cascadia Mono") != 0) {
                DeleteObject(p->font_mono);
                p->font_mono = NULL;
            }
        }
    }
    if (!p->font_mono) p->font_mono = preview_make_font(12, dpi, FW_NORMAL, L"Consolas");
    p->font_small = preview_make_font(11, dpi, FW_NORMAL, L"Segoe UI");
    p->font_dpi = dpi;
}

static HGDIOBJ preview_pick_font(HFONT f) {
    return f ? (HGDIOBJ)f : GetStockObject(DEFAULT_GUI_FONT);
}

static void preview_fill(uint32_t *px, int w, int h, uint32_t color) {
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0u; i < n; i++) px[i] = color;
}

static int preview_measure_text(HDC dc, const wchar_t *text, int width) {
    if (!text || !text[0] || width <= 0) return 0;
    RECT r = {0, 0, width, 0};
    DrawTextW(dc, text, -1, &r, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_EDITCONTROL
                                 | DT_NOPREFIX | DT_EXPANDTABS | DT_CALCRECT);
    return (int)(r.bottom - r.top);
}

static void preview_draw_text(Preview *p, HDC dc, RECT body) {
    if (!p->content.body) return;
    int text_h = preview_measure_text(dc, p->content.body, (int)(body.right - body.left));
    int body_h = (int)(body.bottom - body.top);
    p->max_scroll = text_h > body_h ? text_h - body_h : 0;
    if (p->scroll > p->max_scroll) p->scroll = p->max_scroll;
    if (p->scroll < 0) p->scroll = 0;
    int saved = SaveDC(dc);
    IntersectClipRect(dc, body.left, body.top, body.right, body.bottom);
    RECT tr = body;
    tr.top -= p->scroll;
    DrawTextW(dc, p->content.body, -1, &tr, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_EDITCONTROL
                                                | DT_NOPREFIX | DT_EXPANDTABS);
    RestoreDC(dc, saved);
}

static void preview_draw_image(Preview *p, HDC dc, RECT body) {
    p->max_scroll = 0;
    p->scroll = 0;
    if (!p->content.img_bgra || p->content.img_w == 0u || p->content.img_h == 0u) return;
    int bw = (int)(body.right - body.left);
    int bh = (int)(body.bottom - body.top);
    if (bw <= 0 || bh <= 0) return;
    double sx = (double)bw / (double)p->content.img_w;
    double sy = (double)bh / (double)p->content.img_h;
    double s = sx < sy ? sx : sy;
    if (s > 1.0) s = 1.0;
    int dw = (int)((double)p->content.img_w * s);
    int dh = (int)((double)p->content.img_h * s);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    int x = body.left + (bw - dw) / 2;
    int y = body.top + (bh - dh) / 2;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = (LONG)p->content.img_w;
    bi.bmiHeader.biHeight = -(LONG)p->content.img_h;
    bi.bmiHeader.biPlanes = 1u;
    bi.bmiHeader.biBitCount = 32u;
    bi.bmiHeader.biCompression = BI_RGB;
    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, NULL);
    (void)StretchDIBits(dc, x, y, dw, dh, 0, 0, (int)p->content.img_w, (int)p->content.img_h,
                        p->content.img_bgra, &bi, DIB_RGB_COLORS, SRCCOPY);
}

static void preview_render(Preview *p, HDC dc, uint32_t *bits, int w, int h, int dpi) {
    bool light = p->light_theme;
    uint32_t bg_px = light ? 0xFFF3F3F3u : 0xFF202124u;
    COLORREF hdr_col = light ? RGB(0xE9, 0xE9, 0xEC) : RGB(0x2A, 0x2C, 0x30);
    COLORREF card_col = light ? RGB(0xFF, 0xFF, 0xFF) : RGB(0x28, 0x2A, 0x2E);
    COLORREF border_col = light ? RGB(0xD4, 0xD6, 0xDC) : RGB(0x3A, 0x3D, 0x42);
    COLORREF title_col = light ? RGB(0x18, 0x1A, 0x1F) : RGB(0xF2, 0xF2, 0xF2);
    COLORREF sub_col = light ? RGB(0x5A, 0x60, 0x6B) : RGB(0xA0, 0xA4, 0xAA);
    COLORREF body_col = light ? RGB(0x20, 0x23, 0x2A) : RGB(0xE8, 0xEA, 0xED);
    COLORREF foot_col = light ? RGB(0x66, 0x6C, 0x77) : RGB(0x8A, 0x8F, 0x96);

    GdiFlush();
    preview_fill(bits, w, h, bg_px);
    int pad = MulDiv(24, dpi, 96);
    int line_pad = MulDiv(2, dpi, 96);
    int gap = MulDiv(2, dpi, 96);
    int vpad = MulDiv(10, dpi, 96);
    // Size header text rects from real font metrics so descenders (g, j, p, q, y) never clip at
    // 100%-200% DPI (Segoe UI 20 pt em-height excludes internal leading and has ~36 DIP tmHeight).
    HGDIOBJ old_font = SelectObject(dc, preview_pick_font(p->font_title));
    TEXTMETRICW tm_title;
    int title_h = GetTextMetricsW(dc, &tm_title)
        ? (int)(tm_title.tmHeight + tm_title.tmExternalLeading) + line_pad
        : MulDiv(38, dpi, 96);
    SelectObject(dc, preview_pick_font(p->font_small));
    TEXTMETRICW tm_sub;
    int sub_h = GetTextMetricsW(dc, &tm_sub)
        ? (int)(tm_sub.tmHeight + tm_sub.tmExternalLeading) + line_pad
        : MulDiv(22, dpi, 96);
    int header_h = MulDiv(78, dpi, 96);
    int min_header_h = title_h + gap + sub_h + vpad * 2;
    if (header_h < min_header_h) header_h = min_header_h;
    int footer_h = MulDiv(36, dpi, 96);
    HBRUSH header_brush = CreateSolidBrush(hdr_col);
    RECT hr = {0, 0, w, header_h};
    FillRect(dc, &hr, header_brush);
    DeleteObject(header_brush);
    RECT card = {pad, header_h + pad / 2, w - pad, h - footer_h - pad / 2};
    if (card.right <= card.left || card.bottom <= card.top) {
        SelectObject(dc, old_font);
        GdiFlush();
        for (size_t i = 0u; i < (size_t)w * (size_t)h; i++) bits[i] |= 0xFF000000u;
        return;
    }
    HBRUSH card_brush = CreateSolidBrush(card_col);
    FillRect(dc, &card, card_brush);
    DeleteObject(card_brush);
    HBRUSH border_brush = CreateSolidBrush(border_col);
    FrameRect(dc, &card, border_brush);
    DeleteObject(border_brush);

    int text_top = (header_h - (title_h + gap + sub_h)) / 2;
    if (text_top < 0) text_top = 0;
    SelectObject(dc, preview_pick_font(p->font_title));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, title_col);
    RECT tr = {pad, text_top, w - pad, text_top + title_h};
    DrawTextW(dc, p->content.title ? p->content.title : L"Preview", -1, &tr,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dc, preview_pick_font(p->font_small));
    SetTextColor(dc, sub_col);
    RECT sr = {pad, tr.bottom + gap, w - pad, tr.bottom + gap + sub_h};
    DrawTextW(dc, p->content.subtitle ? p->content.subtitle : L"", -1, &sr,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

    RECT inner = {card.left + pad / 2, card.top + pad / 2, card.right - pad / 2, card.bottom - pad / 2};
    if (p->content.kind == SBP_CONTENT_IMAGE) {
        preview_draw_image(p, dc, inner);
    } else {
        bool mono = p->content.kind == SBP_CONTENT_TEXT || p->content.kind == SBP_CONTENT_FOLDER;
        SelectObject(dc, preview_pick_font(mono ? p->font_mono : p->font_body));
        SetTextColor(dc, body_col);
        preview_draw_text(p, dc, inner);
    }

    SelectObject(dc, preview_pick_font(p->font_small));
    SetTextColor(dc, foot_col);
    RECT fl = {pad, h - footer_h, w / 2, h - 4};
    DrawTextW(dc, p->content.body_truncated ? L"Preview limited to a safe excerpt" : L"", -1, &fl,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    RECT fr = {w / 2, h - footer_h, w - pad, h - 4};
    DrawTextW(dc, L"Space or Esc closes  \u00b7  Ctrl+Y toggles", -1, &fr,
              DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, old_font);
    GdiFlush();
    for (size_t i = 0u; i < (size_t)w * (size_t)h; i++) bits[i] |= 0xFF000000u;
}

// ---------------------------------------------------------------------------------------------
// Window lifecycle
// ---------------------------------------------------------------------------------------------

static int preview_window_dpi(HWND hwnd) {
    UINT dpi = hwnd ? GetDpiForWindow(hwnd) : GetDpiForSystem();
    return dpi >= 48u ? (int)dpi : 96;
}

static LRESULT CALLBACK preview_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

static bool preview_class_ready(void) {
    static bool ready = false;
    if (ready) return true;
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DROPSHADOW;
    wc.lpfnWndProc = preview_wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = SBP_CLASS;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    ready = true;
    return true;
}

static void preview_paint(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);
    int w = (int)(rc.right - rc.left);
    int h = (int)(rc.bottom - rc.top);
    if (w <= 0 || h <= 0) {
        EndPaint(hwnd, &ps);
        return;
    }
    Preview *p = &g_preview;
    if (!p->memdc) p->memdc = CreateCompatibleDC(NULL);
    if (!p->memdc) {
        EndPaint(hwnd, &ps);
        return;
    }
    if (!p->bitmap || p->cache_w != w || p->cache_h != h) {
        BITMAPINFO bi;
        memset(&bi, 0, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = (LONG)w;
        bi.bmiHeader.biHeight = -(LONG)h;
        bi.bmiHeader.biPlanes = 1u;
        bi.bmiHeader.biBitCount = 32u;
        bi.bmiHeader.biCompression = BI_RGB;
        void *bits = NULL;
        HBITMAP bmp = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0u);
        if (!bmp) {
            EndPaint(hwnd, &ps);
            return;
        }
        SelectObject(p->memdc, bmp);
        if (p->bitmap) DeleteObject(p->bitmap);
        p->bitmap = bmp;
        p->bits = bits;
        p->cache_w = w;
        p->cache_h = h;
        p->cache_valid = false;
    }
    if (!p->cache_valid) {
        int dpi = preview_window_dpi(hwnd);
        preview_fonts_init(p, dpi);
        preview_render(p, p->memdc, (uint32_t *)p->bits, w, h, dpi);
        p->cache_valid = true;
    }
    BitBlt(dc, 0, 0, w, h, p->memdc, 0, 0, SRCCOPY);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK preview_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT:
            preview_paint(hwnd);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_SIZE:
            g_preview.cache_valid = false;
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        case WM_DPICHANGED: {
            const RECT *r = (const RECT *)lp;
            if (sbp_should_apply_dpi_rect(g_preview.suppress_dpi_suggested, r != NULL)) {
                SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            g_preview.cache_valid = false;
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            int step = MulDiv(60, preview_window_dpi(hwnd), 96);
            g_preview.wheel_accum += delta * step;
            int dy = g_preview.wheel_accum / WHEEL_DELTA;
            g_preview.wheel_accum -= dy * WHEEL_DELTA;
            if (dy != 0) {
                g_preview.scroll -= dy;
                if (g_preview.scroll < 0) g_preview.scroll = 0;
                if (g_preview.scroll > g_preview.max_scroll) g_preview.scroll = g_preview.max_scroll;
                g_preview.cache_valid = false;
                InvalidateRect(hwnd, NULL, FALSE);
            }
            return 0;
        }
        case WM_SETCURSOR:
            SetCursor(LoadCursorW(NULL, IDC_ARROW));
            return TRUE;
        case WM_NCHITTEST:
            return HTCLIENT;
        case WM_CLOSE:
            switchblade_win_preview_close();
            return 0;
        case WM_DESTROY:
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

typedef struct {
    int x;
    int y;
    int w;
    int h;
} PreviewBounds;

static bool preview_bounds_for_panel(PreviewBounds *b) {
    HWND owner = g_preview.panel;
    int dpi = preview_window_dpi(owner);
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    HMONITOR mon = MonitorFromWindow(owner ? owner : GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY);
    if (!GetMonitorInfoW(mon, &mi)) return false;
    int work_w = (int)(mi.rcWork.right - mi.rcWork.left);
    int work_h = (int)(mi.rcWork.bottom - mi.rcWork.top);
    int w = MulDiv(SBP_WINDOW_W_DIP, dpi, 96);
    int h = MulDiv(SBP_WINDOW_H_DIP, dpi, 96);
    int max_w = work_w - 48;
    int max_h = work_h - 48;
    if (max_w < 480) max_w = 480;
    if (max_h < 360) max_h = 360;
    if (w > max_w) w = max_w;
    if (h > max_h) h = max_h;
    if (w < 480) w = 480;
    if (h < 360) h = 360;
    b->w = w;
    b->h = h;
    b->x = mi.rcWork.left + (work_w - w) / 2;
    b->y = mi.rcWork.top + (work_h - h) / 2;
    return true;
}

static bool preview_place_window(void) {
    if (!g_preview.hwnd) return false;
    PreviewBounds b;
    if (!preview_bounds_for_panel(&b)) return false;
    // Bounds are already scaled for the panel's target DPI; suppress WM_DPICHANGED's suggested
    // rect during this move so a cross-DPI transition cannot double-scale the window.
    bool prev_suppress = g_preview.suppress_dpi_suggested;
    g_preview.suppress_dpi_suggested = true;
    BOOL ok = SetWindowPos(g_preview.hwnd, HWND_TOPMOST, b.x, b.y, b.w, b.h,
                           SWP_NOACTIVATE | SWP_SHOWWINDOW);
    g_preview.suppress_dpi_suggested = prev_suppress;
    return ok != 0;
}

static bool preview_window_create(void) {
    if (!preview_class_ready()) return false;
    PreviewBounds b;
    if (!preview_bounds_for_panel(&b)) return false;
    HWND owner = g_preview.panel;
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
                                SBP_CLASS, L"Switchblade Preview", WS_POPUP,
                                b.x, b.y, b.w, b.h, owner, NULL, GetModuleHandleW(NULL), NULL);
    if (!hwnd) return false;
    BOOL dark = g_preview.light_theme ? FALSE : TRUE;
    (void)DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    int corner = SBP_DWMWCP_ROUND;
    (void)DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    g_preview.hwnd = hwnd;
    return true;
}

static void preview_close_internal(bool destroy) {
    if (g_preview.hwnd && g_preview.visible) ShowWindow(g_preview.hwnd, SW_HIDE);
    g_preview.visible = false;
    preview_content_clear(&g_preview.content);
    g_preview.scroll = 0;
    g_preview.max_scroll = 0;
    g_preview.wheel_accum = 0;
    g_preview.cache_valid = false;
    // Drop the offscreen DIB backing store on close; WM_PAINT recreates it lazily on reopen.
    if (g_preview.memdc) {
        DeleteDC(g_preview.memdc);
        g_preview.memdc = NULL;
    }
    if (g_preview.bitmap) {
        DeleteObject(g_preview.bitmap);
        g_preview.bitmap = NULL;
    }
    g_preview.bits = NULL;
    g_preview.cache_w = 0;
    g_preview.cache_h = 0;
    if (!destroy) return;
    HWND hwnd = g_preview.hwnd;
    g_preview.hwnd = NULL;
    if (hwnd) DestroyWindow(hwnd);
    preview_fonts_free(&g_preview);
    g_preview.panel = NULL;
}

static bool preview_load_into(Preview *p, const wchar_t *path) {
    int dpi = preview_window_dpi(p->panel ? p->panel : p->hwnd);
    uint32_t max_w = (uint32_t)MulDiv(SBP_WINDOW_W_DIP, dpi, 96);
    uint32_t max_h = (uint32_t)MulDiv(SBP_WINDOW_H_DIP, dpi, 96);
    bool light = preview_is_light_theme();
    PreviewContent next;
    memset(&next, 0, sizeof(next));
    if (!preview_load_content(&next, path, max_w, max_h, light)) return false;
    preview_content_move(&p->content, &next);
    p->light_theme = light;
    p->scroll = 0;
    p->max_scroll = 0;
    p->wheel_accum = 0;
    p->cache_valid = false;
    if (p->hwnd) {
        BOOL dark = light ? FALSE : TRUE;
        (void)DwmSetWindowAttribute(p->hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    }
    return true;
}

void switchblade_win_preview_close(void) {
    preview_close_internal(false);
}

void switchblade_win_preview_destroy(void) {
    preview_close_internal(true);
}

void switchblade_win_preview_set_panel(void *panel) {
    g_preview.panel = (HWND)panel;
    if (g_preview.hwnd && g_preview.panel) {
        SetWindowLongPtrW(g_preview.hwnd, GWLP_HWNDPARENT, (LONG_PTR)g_preview.panel);
    }
}

uint64_t switchblade_win_preview_visible(void) {
    return g_preview.visible ? 1u : 0u;
}

// ---------------------------------------------------------------------------------------------
// Host ABI
// ---------------------------------------------------------------------------------------------

uint64_t switchblade_mac_quicklook(uint64_t host, const uint8_t *path, uint64_t path_len) {
    (void)host;
    if (preview_headless()) return 0u;
    if (!path_len) {
        preview_close_internal(false);
        return 1u;
    }
    if (!path || path_len > 32767u) return 0u;
    wchar_t *wp = preview_utf8_to_wide(path, path_len);
    if (!wp) return 0u;
    if (!sbp_path_safe(wp)) {
        free(wp);
        return 0u;
    }
    if (g_preview.visible && g_preview.content.path && _wcsicmp(g_preview.content.path, wp) == 0) {
        preview_close_internal(false);
        free(wp);
        return 1u;
    }
    if (!preview_load_into(&g_preview, wp)) {
        free(wp);
        return 0u;
    }
    free(wp);
    if (!g_preview.hwnd) {
        if (!preview_window_create()) {
            preview_content_clear(&g_preview.content);
            return 0u;
        }
    }
    if (g_preview.content.title) SetWindowTextW(g_preview.hwnd, g_preview.content.title);
    g_preview.cache_valid = false;
    if (!preview_place_window()) {
        preview_content_clear(&g_preview.content);
        return 0u;
    }
    InvalidateRect(g_preview.hwnd, NULL, FALSE);
    g_preview.visible = true;
    return 1u;
}

// ---------------------------------------------------------------------------------------------
// Offscreen render (focused C tests: no window, no user files)
// ---------------------------------------------------------------------------------------------

static bool preview_encode_png(const wchar_t *out, int w, int h, const void *bits) {
    PreviewCom com;
    if (!preview_com_enter(&com)) return false;
    IWICImagingFactory *fac = preview_wic_factory();
    IWICStream *stream = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    IPropertyBag2 *opts = NULL;
    bool ok = false;
    if (fac) {
        if (SUCCEEDED(IWICImagingFactory_CreateStream(fac, &stream))) {
            if (SUCCEEDED(IWICStream_InitializeFromFilename(stream, out, GENERIC_WRITE))) {
                if (SUCCEEDED(IWICImagingFactory_CreateEncoder(fac, &GUID_ContainerFormatPng, NULL, &enc))) {
                    if (SUCCEEDED(IWICBitmapEncoder_Initialize(enc, (IStream *)stream, WICBitmapEncoderNoCache))) {
                        if (SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(enc, &frame, &opts))) {
                            if (SUCCEEDED(IWICBitmapFrameEncode_Initialize(frame, opts))) {
                                if (SUCCEEDED(IWICBitmapFrameEncode_SetSize(frame, (UINT)w, (UINT)h))) {
                                    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
                                    if (SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(frame, &fmt))) {
                                        UINT stride = (UINT)w * 4u;
                                        UINT bytes = stride * (UINT)h;
                                        if (SUCCEEDED(IWICBitmapFrameEncode_WritePixels(frame, (UINT)h, stride, bytes, (BYTE *)bits))
                                            && SUCCEEDED(IWICBitmapFrameEncode_Commit(frame))
                                            && SUCCEEDED(IWICBitmapEncoder_Commit(enc))) {
                                            ok = true;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    if (opts) IPropertyBag2_Release(opts);
    if (frame) IWICBitmapFrameEncode_Release(frame);
    if (enc) IWICBitmapEncoder_Release(enc);
    if (stream) IWICStream_Release(stream);
    if (fac) IWICImagingFactory_Release(fac);
    preview_com_leave(com);
    return ok;
}

uint64_t switchblade_win_preview_render_offscreen_dpi(const uint8_t *path, uint64_t path_len,
                                                      const uint8_t *out_png, uint64_t out_len,
                                                      uint64_t width, uint64_t height,
                                                      uint64_t dpi_in) {
    if (!path || path_len == 0u || !out_png || out_len == 0u) return 0u;
    int dpi = (dpi_in >= 48u && dpi_in <= 480u) ? (int)dpi_in : 96;
    wchar_t *wp = preview_utf8_to_wide(path, path_len);
    wchar_t *out = preview_utf8_to_wide(out_png, out_len);
    if (!wp || !out) {
        free(wp);
        free(out);
        return 0u;
    }
    int w = (int)(width ? width : 900u);
    int h = (int)(height ? height : 680u);
    if (w < 200) w = 200;
    if (h < 200) h = 200;
    if (w > 4096) w = 4096;
    if (h > 4096) h = 4096;
    PreviewContent content;
    memset(&content, 0, sizeof(content));
    bool light = preview_is_light_theme();
    if (!preview_load_content(&content, wp, (uint32_t)w, (uint32_t)h, light)) {
        free(wp);
        free(out);
        return 0u;
    }
    HDC dc = CreateCompatibleDC(NULL);
    if (!dc) {
        preview_content_clear(&content);
        free(wp);
        free(out);
        return 0u;
    }
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = (LONG)w;
    bi.bmiHeader.biHeight = -(LONG)h;
    bi.bmiHeader.biPlanes = 1u;
    bi.bmiHeader.biBitCount = 32u;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    HBITMAP bmp = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0u);
    if (!bmp) {
        DeleteDC(dc);
        preview_content_clear(&content);
        free(wp);
        free(out);
        return 0u;
    }
    SelectObject(dc, bmp);
    Preview local;
    memset(&local, 0, sizeof(local));
    local.content = content;
    local.light_theme = light;
    preview_fonts_init(&local, dpi);
    preview_render(&local, dc, (uint32_t *)bits, w, h, dpi);
    bool ok = preview_encode_png(out, w, h, bits);
    preview_fonts_free(&local);
    DeleteDC(dc);
    DeleteObject(bmp);
    preview_content_clear(&content);
    free(wp);
    free(out);
    return ok ? 1u : 0u;
}

uint64_t switchblade_win_preview_render_offscreen(const uint8_t *path, uint64_t path_len,
                                                  const uint8_t *out_png, uint64_t out_len,
                                                  uint64_t width, uint64_t height) {
    return switchblade_win_preview_render_offscreen_dpi(path, path_len, out_png, out_len, width, height, 96u);
}

#ifdef PREVIEW_WIN_TEST_HOOKS
bool sbp_test_read_text_cp(const wchar_t *path, bool allow_ansi, UINT ansi_cp,
                           wchar_t **out, bool *truncated, bool *binary) {
    return preview_read_text_cp(path, allow_ansi, ansi_cp, out, truncated, binary);
}
#endif
