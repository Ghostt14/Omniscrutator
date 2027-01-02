// libs: shell32.lib ole32.lib oleaut32.lib uuid.lib windowscodecs.lib user32.lib gdi32.lib
//       dwrite.lib winhttp.lib normaliz.lib (d2d1.dll is loaded lazily from System32 for color emoji only)
// Windows app/file icons & thumbnails (libs/switchblade_host/win/icons_win.c).
//
// Drop-in Windows counterpart of libs/gui2/linux/icon_linux.c plus the thumb-slot half of
// libs/switchblade_host/mac/thumb_mac.m:
//   * gui2_linux_icon_*        -> 2048x2048 BGRA8-premultiplied icon atlas (same keys/slots/format)
//   * switchblade_mac_resolve_thumb / evict_thumb -> async file/app thumbnails through blood_ui_image
//   * switchblade_mac_app_icon_path -> <exe dir>\icons\<slug>.png
//
// Icons come from SHCreateItemFromParsingName + IShellItemImageFactory::GetImage (exe, .lnk,
// Store "shell:AppsFolder\<AUMID>" and any file path); image thumbnails are decoded through WIC
// (EXIF orientation aware), and HBITMAPs are converted to straight-alpha RGBA8 off the UI thread.
// The atlas stores the exact Cairo ARGB32 layout Linux uses (little-endian BGRA, premultiplied),
// so a shared renderer sees identical pixels.
//
// SF Symbols render as white tintable alpha masks from Segoe Fluent Icons (Segoe MDL2 Assets
// fallback), emoji render in color through Segoe UI Emoji, and the Switchblade mark uses the
// repo's exact slash vector. Windows has no flag glyphs, so country and England/Scotland/Wales
// flag sequences render as crisp letter codes (PL, JP, ENG, SCO, WAL), matching the system picker.
// Mac-only demo bundles that do not exist on Windows get distinct native-looking tiles, while
// unknown files use shell file associations before a document badge.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <shlguid.h>
#include <knownfolders.h>
#include <shellapi.h>
#include <commoncontrols.h>
#include <wincodec.h>
#include <winhttp.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "gui2_linux.h"
#include "icons_win_core.h"
#include "icons_win_dwrite.h"
#include "icons_win_art.h"
#include "app_icons_embed_win.h"
#include "clip_blob_mem.h"
#include "thumb_budget_core.h"

#define SBW_ATLAS_INIT_DIM     1024u
#define SBW_ATLAS_DIM          GUI2_LINUX_ICON_ATLAS_DIM
#define SBW_MAP_CAP            2048u
#define SBW_MAX_SPEC           2048u
#define SBW_MAX_ICON_PX        256u
#define SBW_MAX_THUMB_PX       4096u
#define SBW_MAX_IMAGE_PIXELS   (64uLL * 1024uLL * 1024uLL)
// Slots 241..256 are reserved for animated GIF playback (src/gif/gif_anim.blood).
#define SBW_SLOT_CAP           240u
#define SBW_READY_CAP          128u
#define SBW_INFLIGHT_CAP       256u
#define SBW_JOB_CAP            128u
#define SBW_FNV_PRIME          1099511628211uLL

#ifndef FILE_ATTRIBUTE_RECALL_ON_OPEN
#define FILE_ATTRIBUTE_RECALL_ON_OPEN 0x00040000u
#endif
#ifndef FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
#define FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS 0x00400000u
#endif
#ifndef SIIGBF_ICONBACKGROUND
#define SIIGBF_ICONBACKGROUND 0x00000080
#endif

_Static_assert(SBW_ATTR_INVALID == INVALID_FILE_ATTRIBUTES, "SBW_ATTR_INVALID mismatch");
_Static_assert(SBW_ATTR_DIRECTORY == FILE_ATTRIBUTE_DIRECTORY, "SBW_ATTR_DIRECTORY mismatch");
_Static_assert(SBW_ATTR_OFFLINE == FILE_ATTRIBUTE_OFFLINE, "SBW_ATTR_OFFLINE mismatch");
_Static_assert(SBW_ATTR_RECALL_ON_OPEN == FILE_ATTRIBUTE_RECALL_ON_OPEN, "SBW_ATTR_RECALL_ON_OPEN mismatch");
_Static_assert(SBW_ATTR_RECALL_ON_DATA_ACCESS == FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS, "SBW_ATTR_RECALL_ON_DATA_ACCESS mismatch");
_Static_assert(SBW_DRIVE_REMOVABLE == DRIVE_REMOVABLE, "SBW_DRIVE_REMOVABLE mismatch");
_Static_assert(SBW_DRIVE_FIXED == DRIVE_FIXED, "SBW_DRIVE_FIXED mismatch");
_Static_assert(SBW_DRIVE_RAMDISK == DRIVE_RAMDISK, "SBW_DRIVE_RAMDISK mismatch");

// ----------------------------------------------------------------------------
// UTF-8 <-> UTF-16
// ----------------------------------------------------------------------------

static wchar_t *sbw_utf8_to_wide(const uint8_t *s, uint64_t n) {
    if (!s || n == 0u || n > 0x7fffffffu || memchr(s, 0, (size_t)n) != NULL) return NULL;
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

static bool sbw_wide_into_utf8(const wchar_t *w, uint8_t *out, uint64_t cap) {
    if (!w || !out || cap < 2u) return false;
    int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (need <= 1) return false;
    uint64_t n = (uint64_t)(need - 1);
    if (n > cap - 1u) return false;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, (char *)out, (int)(n + 1u), NULL, NULL) <= 0) return false;
    out[n] = 0;
    return true;
}

static bool sbw_wcat(wchar_t *dst, size_t cap, const wchar_t *src) {
    if (!dst || !src || cap == 0u) return false;
    size_t n = wcslen(dst);
    size_t add = wcslen(src);
    if (n + add + 1u > cap) return false;
    memcpy(dst + n, src, (add + 1u) * sizeof(wchar_t));
    return true;
}

// ----------------------------------------------------------------------------
// Small utilities
// ----------------------------------------------------------------------------

static uint64_t sbw_fnv1a(const uint8_t *p, uint64_t n) {
    uint64_t h = 14695981039346656037uLL;
    for (uint64_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= SBW_FNV_PRIME;
    }
    return h ? h : 1uLL;
}

// Case-insensitive (ASCII), separator-normalized hash for Windows paths and shell specs.
static uint64_t sbw_fnv1a_path(const uint8_t *p, uint64_t n) {
    uint64_t h = 14695981039346656037uLL;
    for (uint64_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        if (c == '/') c = '\\';
        else if (c >= 'A' && c <= 'Z') c = (uint8_t)(c - 'A' + 'a');
        h ^= c;
        h *= SBW_FNV_PRIME;
    }
    return h ? h : 1uLL;
}

static bool sbw_has_prefix_ci(const wchar_t *s, const wchar_t *prefix) {
    while (*prefix) {
        wchar_t a = *s++, b = *prefix++;
        if (a >= L'A' && a <= L'Z') a = (wchar_t)(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = (wchar_t)(b - L'A' + L'a');
        if (a != b) return false;
    }
    return true;
}

static bool sbw_ends_ci(const wchar_t *s, const wchar_t *suffix) {
    size_t n = wcslen(s), m = wcslen(suffix);
    if (m > n) return false;
    return _wcsicmp(s + (n - m), suffix) == 0;
}

static bool sbw_is_cloud_only_attrs(DWORD attrs) {
    return sbw_attrs_is_cloud_only((uint32_t)attrs);
}

static bool sbw_is_cloud_only_wide(const wchar_t *path) {
    if (!path || !path[0]) return false;
    if (sbw_has_prefix_ci(path, L"shell:") || sbw_has_prefix_ci(path, L"ms-settings:")) return false;
    return sbw_is_cloud_only_attrs(GetFileAttributesW(path));
}

static bool sbw_is_bare_token(const wchar_t *w) {
    if (!w || !w[0]) return false;
    return !wcschr(w, L'\\') && !wcschr(w, L'/') && !wcschr(w, L':') && !wcschr(w, L'!');
}

// Effective Switchblade panel appearance pushed from panel_win.c:
// -1 = unset (fall back to Windows AppsUseLightTheme), 0 = Dark, 1 = Light.
static volatile LONG g_sbw_light_override = -1;
static volatile LONG g_sbw_theme_gen = 0;

void switchblade_win_icons_set_light_theme(bool light) {
    LONG next = light ? 1 : 0;
    LONG prev = InterlockedExchange(&g_sbw_light_override, next);
    if (prev != next) {
        (void)InterlockedIncrement(&g_sbw_theme_gen);
    }
}

static LONG sbw_theme_gen(void) {
    return InterlockedCompareExchange(&g_sbw_theme_gen, 0, 0);
}

static bool sbw_is_light_theme(void) {
    LONG ov = InterlockedCompareExchange(&g_sbw_light_override, 0, 0);
    if (ov == 0) return false;
    if (ov == 1) return true;
    DWORD val = 0u;
    DWORD cb = sizeof(val);
    LSTATUS st = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &val, &cb);
    return st == ERROR_SUCCESS && val != 0u;
}

static bool sbw_wide_is_image(const wchar_t *path) {
    static const wchar_t *exts[] = {
        L".png", L".jpg", L".jpeg", L".jpe", L".gif", L".bmp", L".dib",
        L".tif", L".tiff", L".ico", L".webp", L".heic", L".heif", L".avif", L".jxl",
    };
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        if (sbw_ends_ci(path, exts[i])) return true;
    }
    return false;
}

// UTF-8 spec -> wide shell parsing name. Normalizes '/' -> '\' for filesystem/shell paths, and
// turns bare AUMIDs (Publisher!App) into shell:AppsFolder\<AUMID>.
static wchar_t *sbw_spec_wide(const uint8_t *spec, uint64_t len) {
    if (!spec || len == 0u || len > SBW_MAX_SPEC) return NULL;
    wchar_t *w = sbw_utf8_to_wide(spec, len);
    if (!w) return NULL;
    if (!sbw_has_prefix_ci(w, L"http://") && !sbw_has_prefix_ci(w, L"https://") &&
        !sbw_has_prefix_ci(w, L"ms-settings:")) {
        for (wchar_t *p = w; *p; p++) {
            if (*p == L'/') *p = L'\\';
        }
    }
    if (w[0] && !sbw_has_prefix_ci(w, L"shell:")) {
        bool aumid = !wcschr(w, L'\\') && !wcschr(w, L'/') && !wcschr(w, L':') && wcschr(w, L'!') != NULL;
        if (aumid) {
            static const wchar_t prefix[] = L"shell:AppsFolder\\";
            size_t plen = sizeof(prefix) / sizeof(prefix[0]) - 1u;
            size_t wl = wcslen(w);
            wchar_t *pref = (wchar_t *)malloc((plen + wl + 1u) * sizeof(wchar_t));
            if (!pref) { free(w); return NULL; }
            memcpy(pref, prefix, plen * sizeof(wchar_t));
            memcpy(pref + plen, w, (wl + 1u) * sizeof(wchar_t));
            free(w);
            w = pref;
        }
    }
    return w;
}

// ----------------------------------------------------------------------------
// Per-thread COM guard
// ----------------------------------------------------------------------------

typedef struct {
    bool uninit;
} SbwCom;

static SbwCom sbw_com_enter(void) {
    SbwCom g;
    g.uninit = false;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (hr == S_OK || hr == S_FALSE) g.uninit = true;
    return g;
}

static void sbw_com_leave(SbwCom g) {
    if (g.uninit) CoUninitialize();
}

// ----------------------------------------------------------------------------
// WIC: PNG writer + image decoder (straight-alpha RGBA8)
// ----------------------------------------------------------------------------

// Cached only on persistent COM worker threads and released before CoUninitialize().
static _Thread_local IWICImagingFactory *tl_wic_factory = NULL;
static _Thread_local bool tl_wic_cache_enabled = false;

static void sbw_wic_thread_enable_cache(void) {
    tl_wic_cache_enabled = true;
}

static void sbw_wic_thread_release(void) {
    if (tl_wic_factory) {
        IWICImagingFactory_Release(tl_wic_factory);
        tl_wic_factory = NULL;
    }
    tl_wic_cache_enabled = false;
}

static IWICImagingFactory *sbw_wic_factory(void) {
    if (tl_wic_cache_enabled && tl_wic_factory) {
        IWICImagingFactory_AddRef(tl_wic_factory);
        return tl_wic_factory;
    }
    IWICImagingFactory *f = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                  &IID_IWICImagingFactory, (void **)&f);
    if (FAILED(hr) || !f) return NULL;
    if (tl_wic_cache_enabled) {
        IWICImagingFactory_AddRef(f);
        tl_wic_factory = f;
    }
    return f;
}

static bool sbw_write_png_wide(const wchar_t *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    if (!path || !rgba || w == 0u || h == 0u || w > SBW_MAX_THUMB_PX || h > SBW_MAX_THUMB_PX) return false;
    SbwCom com = sbw_com_enter();
    IWICImagingFactory *fac = sbw_wic_factory();
    if (!fac) { sbw_com_leave(com); return false; }
    IWICStream *stream = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    IPropertyBag2 *opts = NULL;
    bool ok = false;
    uint8_t *bgra = NULL;
    size_t n = (size_t)w * (size_t)h;
    bgra = (uint8_t *)malloc(n * 4u);
    if (!bgra) goto done;
    for (size_t i = 0; i < n; i++) {
        bgra[i * 4u + 0u] = rgba[i * 4u + 2u];
        bgra[i * 4u + 1u] = rgba[i * 4u + 1u];
        bgra[i * 4u + 2u] = rgba[i * 4u + 0u];
        bgra[i * 4u + 3u] = rgba[i * 4u + 3u];
    }
    if (FAILED(IWICImagingFactory_CreateStream(fac, &stream))) goto done;
    if (FAILED(IWICStream_InitializeFromFilename(stream, path, GENERIC_WRITE))) goto done;
    if (FAILED(IWICImagingFactory_CreateEncoder(fac, &GUID_ContainerFormatPng, NULL, &enc))) goto done;
    if (FAILED(IWICBitmapEncoder_Initialize(enc, (IStream *)stream, WICBitmapEncoderNoCache))) goto done;
    if (FAILED(IWICBitmapEncoder_CreateNewFrame(enc, &frame, &opts))) goto done;
    if (FAILED(IWICBitmapFrameEncode_Initialize(frame, opts))) goto done;
    if (FAILED(IWICBitmapFrameEncode_SetSize(frame, w, h))) goto done;
    {
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        if (FAILED(IWICBitmapFrameEncode_SetPixelFormat(frame, &fmt))) goto done;
    }
    if (FAILED(IWICBitmapFrameEncode_WritePixels(frame, h, w * 4u, (UINT)(n * 4u), bgra))) goto done;
    if (FAILED(IWICBitmapFrameEncode_Commit(frame))) goto done;
    if (FAILED(IWICBitmapEncoder_Commit(enc))) goto done;
    ok = true;
done:
    free(bgra);
    if (opts) IPropertyBag2_Release(opts);
    if (frame) IWICBitmapFrameEncode_Release(frame);
    if (enc) IWICBitmapEncoder_Release(enc);
    if (stream) IWICStream_Release(stream);
    IWICImagingFactory_Release(fac);
    sbw_com_leave(com);
    return ok;
}

static void sbw_unpremultiply(uint8_t *px, size_t n);

static uint16_t sbw_read_orientation(IWICBitmapFrameDecode *frame) {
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

static uint8_t *sbw_apply_orientation(const uint8_t *src, uint32_t sw, uint32_t sh, uint16_t orient,
                                      uint32_t *ow, uint32_t *oh) {
    if (orient == 1u) { *ow = sw; *oh = sh; return NULL; }
    bool swap = (orient >= 5u);
    uint32_t dw = swap ? sh : sw;
    uint32_t dh = swap ? sw : sh;
    uint8_t *dst = (uint8_t *)calloc((size_t)dw * (size_t)dh, 4u);
    if (!dst) return NULL;
    for (uint32_t y = 0; y < dh; y++) {
        for (uint32_t x = 0; x < dw; x++) {
            uint32_t sx, sy;
            switch (orient) {
                case 2u: sx = sw - 1u - x; sy = y; break;
                case 3u: sx = sw - 1u - x; sy = sh - 1u - y; break;
                case 4u: sx = x; sy = sh - 1u - y; break;
                case 5u: sx = y; sy = x; break;
                case 6u: sx = y; sy = sh - 1u - x; break;
                case 7u: sx = sw - 1u - y; sy = sh - 1u - x; break;
                default: sx = sw - 1u - y; sy = x; break; // 8
            }
            memcpy(dst + ((size_t)y * dw + x) * 4u, src + ((size_t)sy * sw + sx) * 4u, 4u);
        }
    }
    *ow = dw;
    *oh = dh;
    return dst;
}

static UINT sbw_wic_pick_frame(IWICBitmapDecoder *dec, uint32_t target_dim) {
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

static uint8_t *sbw_wic_decode_source(const wchar_t *path, uint8_t *mem, size_t mem_len,
                                      uint32_t max_dim, uint32_t *ow, uint32_t *oh) {
    if (!ow || !oh) return NULL;
    HANDLE fh = INVALID_HANDLE_VALUE;
    if (!mem) {
        if (!path || !path[0]) return NULL;
        // Never hydrate OneDrive / cloud-only placeholder files.
        DWORD attrs = GetFileAttributesW(path);
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u ||
            sbw_is_cloud_only_attrs(attrs)) {
            return NULL;
        }
        fh = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_NO_RECALL, NULL);
        if (fh == INVALID_HANDLE_VALUE) return NULL;
    } else if (mem_len == 0u || mem_len > SB_CLIP_BLOB_MAX_ITEM_BYTES) {
        return NULL;
    }

    SbwCom com = sbw_com_enter();
    IWICImagingFactory *fac = sbw_wic_factory();
    if (!fac) { if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh); sbw_com_leave(com); return NULL; }
    IWICStream *mstream = NULL;
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICFormatConverter *conv = NULL;
    IWICFormatConverter *conv2 = NULL;
    IWICBitmapScaler *scaler = NULL;
    IWICBitmapSource *source = NULL;
    uint8_t *rgba = NULL;
    uint32_t sw = 0, sh = 0, dw = 0, dh = 0;
    uint16_t orient = 1u;
    uint32_t limit = max_dim ? max_dim : 2048u;
    if (limit < 16u) limit = 16u;
    if (limit > 4096u) limit = 4096u;

    if (mem) {
        if (FAILED(IWICImagingFactory_CreateStream(fac, &mstream))) goto done;
        if (FAILED(IWICStream_InitializeFromMemory(mstream, (BYTE *)mem, (DWORD)mem_len))) goto done;
        if (FAILED(IWICImagingFactory_CreateDecoderFromStream(fac, (IStream *)mstream, NULL,
                                                              WICDecodeMetadataCacheOnDemand, &dec))) goto done;
    } else {
        if (FAILED(IWICImagingFactory_CreateDecoderFromFileHandle(fac, (ULONG_PTR)fh, NULL,
                                                                  WICDecodeMetadataCacheOnDemand, &dec))) goto done;
    }
    UINT fix = sbw_wic_pick_frame(dec, limit);
    if (FAILED(IWICBitmapDecoder_GetFrame(dec, fix, &frame))) goto done;
    if (FAILED(IWICBitmapFrameDecode_GetSize(frame, &sw, &sh)) ||
        sw == 0u || sh == 0u || sw > 16384u || sh > 16384u ||
        (uint64_t)sw * (uint64_t)sh > SBW_MAX_IMAGE_PIXELS) goto done;
    orient = sbw_read_orientation(frame);
    // Convert to 32bppPBGRA before scaling: IWICBitmapScaler (Fant) silently switches a
    // 32bppRGBA source to 32bppBGRA (swapping red and blue!), and premultiplied scaling also
    // avoids dark/colored fringes along transparent edges.
    if (FAILED(IWICImagingFactory_CreateFormatConverter(fac, &conv))) goto done;
    if (FAILED(IWICFormatConverter_Initialize(conv, (IWICBitmapSource *)frame, &GUID_WICPixelFormat32bppPBGRA,
                                              WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom))) goto done;
    source = (IWICBitmapSource *)conv;
    dw = sw;
    dh = sh;
    if (sw > limit || sh > limit) {
        double sc = fmin((double)limit / (double)sw, (double)limit / (double)sh);
        dw = (uint32_t)fmax(1.0, round((double)sw * sc));
        dh = (uint32_t)fmax(1.0, round((double)sh * sc));
        if (FAILED(IWICImagingFactory_CreateBitmapScaler(fac, &scaler))) goto done;
        if (FAILED(IWICBitmapScaler_Initialize(scaler, source, dw, dh, WICBitmapInterpolationModeFant))) goto done;
        source = (IWICBitmapSource *)scaler;
    }
    WICPixelFormatGUID out_fmt;
    memset(&out_fmt, 0, sizeof(out_fmt));
    if (FAILED(IWICBitmapSource_GetPixelFormat(source, &out_fmt))) goto done;
    bool is_pbgra = IsEqualGUID(&out_fmt, &GUID_WICPixelFormat32bppPBGRA);
    bool is_bgra = IsEqualGUID(&out_fmt, &GUID_WICPixelFormat32bppBGRA);
    if (!is_pbgra && !is_bgra) {
        if (FAILED(IWICImagingFactory_CreateFormatConverter(fac, &conv2))) goto done;
        if (FAILED(IWICFormatConverter_Initialize(conv2, source, &GUID_WICPixelFormat32bppBGRA,
                                                  WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom))) goto done;
        source = (IWICBitmapSource *)conv2;
        is_bgra = true;
    }
    size_t npix = (size_t)dw * (size_t)dh;
    rgba = (uint8_t *)malloc(npix * 4u);
    if (!rgba) goto done;
    if (FAILED(IWICBitmapSource_CopyPixels(source, NULL, dw * 4u, (UINT)(npix * 4u), rgba))) {
        free(rgba);
        rgba = NULL;
        goto done;
    }
    // BGRA -> RGBA (and unpremultiply when source is PBGRA).
    for (size_t i = 0u; i < npix; i++) {
        uint8_t b = rgba[i * 4u + 0u];
        rgba[i * 4u + 0u] = rgba[i * 4u + 2u];
        rgba[i * 4u + 2u] = b;
    }
    if (is_pbgra) sbw_unpremultiply(rgba, npix);
    if (orient != 1u) {
        uint32_t tw = 0, th = 0;
        uint8_t *t = sbw_apply_orientation(rgba, dw, dh, orient, &tw, &th);
        if (t) { free(rgba); rgba = t; dw = tw; dh = th; }
    }
    *ow = dw;
    *oh = dh;
done:
    if (conv2) IWICFormatConverter_Release(conv2);
    if (scaler) IWICBitmapScaler_Release(scaler);
    if (conv) IWICFormatConverter_Release(conv);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (dec) IWICBitmapDecoder_Release(dec);
    if (mstream) IWICStream_Release(mstream);
    IWICImagingFactory_Release(fac);
    if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh);
    sbw_com_leave(com);
    return rgba;
}

static uint8_t *sbw_wic_decode_wide(const wchar_t *path, uint32_t max_dim, uint32_t *ow, uint32_t *oh) {
    return sbw_wic_decode_source(path, NULL, 0u, max_dim, ow, oh);
}

// ----------------------------------------------------------------------------
// Shell icon / thumbnail extraction -> straight-alpha RGBA8
// ----------------------------------------------------------------------------

static void sbw_unpremultiply(uint8_t *px, size_t n) {
    for (size_t i = 0; i < n; i++) {
        uint8_t *p = px + i * 4u;
        uint32_t a = p[3];
        if (a == 0u) {
            p[0] = 0u; p[1] = 0u; p[2] = 0u;
        } else if (a < 255u) {
            uint32_t r = ((uint32_t)p[0] * 255u + a / 2u) / a;
            uint32_t g = ((uint32_t)p[1] * 255u + a / 2u) / a;
            uint32_t b = ((uint32_t)p[2] * 255u + a / 2u) / a;
            p[0] = (uint8_t)(r > 255u ? 255u : r);
            p[1] = (uint8_t)(g > 255u ? 255u : g);
            p[2] = (uint8_t)(b > 255u ? 255u : b);
        }
    }
}

// IShellItemImageFactory::GetImage returns 32bpp HBITMAPs with all-zero alpha (opaque RGB),
// premultiplied alpha, or straight alpha (common with SIIGBF_ICONONLY). Any semi-transparent
// pixel with a color channel above alpha cannot be premultiplied, so keep straight-alpha
// bitmaps as-is and only clear RGB on fully transparent pixels.
static void sbw_normalize_hbitmap_alpha(uint8_t *px, size_t n) {
    bool any_alpha = false;
    bool straight_alpha = false;
    for (size_t i = 0u; i < n; i++) {
        const uint8_t *p = px + i * 4u;
        uint8_t a = p[3];
        if (a == 0u) continue;
        any_alpha = true;
        if (a < 255u && (p[0] > a || p[1] > a || p[2] > a)) {
            straight_alpha = true;
            break;
        }
    }
    if (!any_alpha) {
        for (size_t i = 0u; i < n; i++) px[i * 4u + 3u] = 255u;
    } else if (straight_alpha) {
        for (size_t i = 0u; i < n; i++) {
            uint8_t *p = px + i * 4u;
            if (p[3] == 0u) { p[0] = 0u; p[1] = 0u; p[2] = 0u; }
        }
    } else {
        sbw_unpremultiply(px, n);
    }
}

static bool sbw_hbitmap_to_rgba(HBITMAP hbm, uint8_t **out, uint32_t *ow, uint32_t *oh) {
    if (!hbm || !out || !ow || !oh) return false;
    GdiFlush();
    BITMAP bm;
    memset(&bm, 0, sizeof(bm));
    if (GetObjectW(hbm, (int)sizeof(bm), &bm) == 0 || bm.bmWidth <= 0 || bm.bmHeight <= 0) return false;
    uint32_t w = (uint32_t)bm.bmWidth;
    uint32_t h = (uint32_t)bm.bmHeight;
    if (w > 16384u || h > 16384u || (uint64_t)w * (uint64_t)h > SBW_MAX_IMAGE_PIXELS) return false;
    HDC dc = CreateCompatibleDC(NULL);
    if (!dc) return false;
    // Always copy via GetDIBits with a negative biHeight (top-down). GetObjectW on a DIBSECTION
    // always reports a positive dsBmih.biHeight even for top-down DIBs (KB186586), so reading
    // bmBits directly and flipping when biHeight > 0 turns top-down shell thumbnails upside down.
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = (LONG)w;
    bmi.bmiHeader.biHeight = -(LONG)h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    size_t npix = (size_t)w * (size_t)h;
    uint8_t *px = (uint8_t *)calloc(npix, 4u);
    if (!px) { DeleteDC(dc); return false; }
    if (GetDIBits(dc, hbm, 0u, h, px, &bmi, DIB_RGB_COLORS) == 0) {
        DeleteDC(dc);
        free(px);
        return false;
    }
    DeleteDC(dc);
    for (size_t i = 0u; i < npix; i++) {
        uint8_t b = px[i * 4u + 0u];
        px[i * 4u + 0u] = px[i * 4u + 2u];
        px[i * 4u + 2u] = b;
    }
    sbw_normalize_hbitmap_alpha(px, npix);
    *out = px;
    *ow = w;
    *oh = h;
    return true;
}

// Convert HICON via WIC so straight-alpha 32bpp icons, AND-masked legacy icons and monochrome
// icons are all preserved accurately without wrongly unpremultiplying straight-alpha hbmColor.
static bool sbw_hicon_to_rgba(HICON icon, uint8_t **out, uint32_t *ow, uint32_t *oh) {
    if (!icon || !out || !ow || !oh) return false;
    SbwCom com = sbw_com_enter();
    IWICImagingFactory *fac = sbw_wic_factory();
    IWICBitmap *bmp = NULL;
    IWICFormatConverter *conv = NULL;
    uint8_t *px = NULL;
    bool ok = false;
    if (fac && SUCCEEDED(IWICImagingFactory_CreateBitmapFromHICON(fac, icon, &bmp)) && bmp) {
        UINT w = 0u, h = 0u;
        if (SUCCEEDED(IWICBitmap_GetSize(bmp, &w, &h)) && w > 0u && h > 0u && w <= 2048u && h <= 2048u &&
            SUCCEEDED(IWICImagingFactory_CreateFormatConverter(fac, &conv)) && conv &&
            SUCCEEDED(IWICFormatConverter_Initialize(conv, (IWICBitmapSource *)bmp,
                                                     &GUID_WICPixelFormat32bppBGRA,
                                                     WICBitmapDitherTypeNone, NULL, 0.0,
                                                     WICBitmapPaletteTypeCustom))) {
            size_t n = (size_t)w * (size_t)h;
            px = (uint8_t *)malloc(n * 4u);
            if (px && SUCCEEDED(IWICBitmapSource_CopyPixels((IWICBitmapSource *)conv, NULL,
                                                           w * 4u, (UINT)(n * 4u), px))) {
                for (size_t i = 0u; i < n; i++) {
                    uint8_t b = px[i * 4u + 0u];
                    px[i * 4u + 0u] = px[i * 4u + 2u];
                    px[i * 4u + 2u] = b;
                }
                *out = px;
                *ow = (uint32_t)w;
                *oh = (uint32_t)h;
                px = NULL;
                ok = true;
            }
        }
    }
    free(px);
    if (conv) IWICFormatConverter_Release(conv);
    if (bmp) IWICBitmap_Release(bmp);
    if (fac) IWICImagingFactory_Release(fac);
    sbw_com_leave(com);
    return ok;
}

static bool sbw_is_white_on_transparent(const uint8_t *rgba, uint32_t w, uint32_t h) {
    size_t n = (size_t)w * (size_t)h;
    size_t opaque = 0u, white = 0u, transp = 0u;
    for (size_t i = 0u; i < n; i++) {
        uint8_t a = rgba[i * 4u + 3u];
        if (a < 32u) { transp++; continue; }
        if (a < 160u) continue;
        opaque++;
        uint8_t r = rgba[i * 4u + 0u], g = rgba[i * 4u + 1u], b = rgba[i * 4u + 2u];
        if (r >= 225u && g >= 225u && b >= 225u) white++;
    }
    return opaque > 0u && transp * 4u >= n && white * 100u >= opaque * 90u;
}

static void sbw_add_subtle_plate(uint8_t *rgba, uint32_t w, uint32_t h) {
    double side = (double)(w < h ? w : h);
    double pad = side * 0.04;
    double rad = side * 0.20;
    for (uint32_t y = 0u; y < h; y++) {
        for (uint32_t x = 0u; x < w; x++) {
            double d = sbwart_sdf_rrect((double)x + 0.5 - pad, (double)y + 0.5 - pad,
                                        (double)w - pad * 2.0, (double)h - pad * 2.0, rad);
            double cov = sbwart_clampd(0.5 - d, 0.0, 1.0);
            if (cov <= 0.0) continue;
            uint8_t *p = rgba + ((size_t)y * w + x) * 4u;
            double sa = (double)p[3] / 255.0;
            double ba = cov;
            double oa = sa + ba * (1.0 - sa);
            if (oa <= 0.0) continue;
            const double br = 68.0, bg = 76.0, bb = 90.0;
            p[0] = (uint8_t)sbwart_clampd(((double)p[0] * sa + br * ba * (1.0 - sa)) / oa, 0.0, 255.0);
            p[1] = (uint8_t)sbwart_clampd(((double)p[1] * sa + bg * ba * (1.0 - sa)) / oa, 0.0, 255.0);
            p[2] = (uint8_t)sbwart_clampd(((double)p[2] * sa + bb * ba * (1.0 - sa)) / oa, 0.0, 255.0);
            p[3] = (uint8_t)sbwart_clampd(oa * 255.0, 0.0, 255.0);
        }
    }
}

static bool sbw_shell_image_wide_ex(const wchar_t *parse, bool icon_only, bool thumb_only,
                                    bool cache_only, uint32_t want_w, uint32_t want_h,
                                    uint8_t **out, uint32_t *ow, uint32_t *oh) {
    SbwCom com = sbw_com_enter();
    IShellItemImageFactory *fac = NULL;
    HBITMAP hbm = NULL;
    bool ok = false;
    bool cloud = sbw_is_cloud_only_wide(parse);
    SIIGBF extra = (cache_only || cloud) ? SIIGBF_INCACHEONLY : 0;
    HRESULT hr = SHCreateItemFromParsingName(parse, NULL, &IID_IShellItemImageFactory, (void **)&fac);
    if (FAILED(hr) || !fac) { sbw_com_leave(com); return false; }
    uint32_t cap = icon_only ? SBW_MAX_ICON_PX : 2048u;
    if (want_w == 0u) want_w = 256u;
    if (want_h == 0u) want_h = 256u;
    if (want_w > cap) want_w = cap;
    if (want_h > cap) want_h = cap;
    SIZE sz;
    sz.cx = (LONG)want_w;
    sz.cy = (LONG)want_h;
    if (icon_only) {
        hr = IShellItemImageFactory_GetImage(fac, sz, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK | extra, &hbm);
    } else {
        hr = IShellItemImageFactory_GetImage(fac, sz, SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK | SIIGBF_RESIZETOFIT | extra, &hbm);
        if (!thumb_only && (FAILED(hr) || !hbm)) {
            hr = IShellItemImageFactory_GetImage(fac, sz, SIIGBF_BIGGERSIZEOK | SIIGBF_RESIZETOFIT | extra, &hbm);
        }
    }
    if (SUCCEEDED(hr) && hbm) {
        ok = sbw_hbitmap_to_rgba(hbm, out, ow, oh);
        DeleteObject(hbm);
    }
    // Keep white-on-transparent UWP/MSIX glyphs legible when the panel is in Light mode.
    if (ok && icon_only && sbw_has_prefix_ci(parse, L"shell:AppsFolder\\") &&
        sbw_is_light_theme() && sbw_is_white_on_transparent(*out, *ow, *oh)) {
        HBITMAP hbm_bg = NULL;
        if (SUCCEEDED(IShellItemImageFactory_GetImage(
                fac, sz, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK | SIIGBF_ICONBACKGROUND | extra, &hbm_bg)) && hbm_bg) {
            uint8_t *bg_px = NULL;
            uint32_t bw = 0u, bh = 0u;
            if (sbw_hbitmap_to_rgba(hbm_bg, &bg_px, &bw, &bh) && bg_px) {
                free(*out);
                *out = bg_px;
                *ow = bw;
                *oh = bh;
            }
            DeleteObject(hbm_bg);
        }
        if (sbw_is_white_on_transparent(*out, *ow, *oh)) {
            sbw_add_subtle_plate(*out, *ow, *oh);
        }
    }
    IShellItemImageFactory_Release(fac);
    sbw_com_leave(com);
    return ok;
}

static bool sbw_shell_image_wide(const wchar_t *parse, bool icon_only, uint32_t want_w, uint32_t want_h,
                                 uint8_t **out, uint32_t *ow, uint32_t *oh) {
    return sbw_shell_image_wide_ex(parse, icon_only, false, false, want_w, want_h, out, ow, oh);
}

// ----------------------------------------------------------------------------
// Software blits / shapes (straight-alpha RGBA8)
// ----------------------------------------------------------------------------

static double sbw_clampd(double v, double lo, double hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static double sbw_sdf_rrect(double x, double y, double w, double h, double r) {
    double hw = w * 0.5, hh = h * 0.5;
    if (r > hw) r = hw;
    if (r > hh) r = hh;
    if (r < 0.0) r = 0.0;
    double qx = fabs(x - hw) - (hw - r);
    double qy = fabs(y - hh) - (hh - r);
    double ax = qx > 0.0 ? qx : 0.0;
    double ay = qy > 0.0 ? qy : 0.0;
    double outside = sqrt(ax * ax + ay * ay);
    double inside = fmin(fmax(qx, qy), 0.0);
    return outside + inside - r;
}

static void sbw_blend(uint8_t *p, double r, double g, double b, double a) {
    if (a <= 0.0) return;
    double da = (double)p[3] / 255.0;
    double oa = a + da * (1.0 - a);
    if (oa <= 0.0) { p[0] = 0u; p[1] = 0u; p[2] = 0u; p[3] = 0u; return; }
    double sr = r * 255.0, sg = g * 255.0, sb = b * 255.0;
    double dr = (double)p[0], dg = (double)p[1], db = (double)p[2];
    p[0] = (uint8_t)sbw_clampd((sr * a + dr * da * (1.0 - a)) / oa, 0.0, 255.0);
    p[1] = (uint8_t)sbw_clampd((sg * a + dg * da * (1.0 - a)) / oa, 0.0, 255.0);
    p[2] = (uint8_t)sbw_clampd((sb * a + db * da * (1.0 - a)) / oa, 0.0, 255.0);
    p[3] = (uint8_t)sbw_clampd(oa * 255.0, 0.0, 255.0);
}

static void sbw_sample_premul(const uint8_t *src, uint32_t sw, uint32_t sh, double sx, double sy, uint8_t out[4]) {
    double csx = sbw_clampd(sx, 0.0, (double)(sw - 1u));
    double csy = sbw_clampd(sy, 0.0, (double)(sh - 1u));
    uint32_t x0 = (uint32_t)floor(csx), y0 = (uint32_t)floor(csy);
    uint32_t x1 = x0 + 1u < sw ? x0 + 1u : x0;
    uint32_t y1 = y0 + 1u < sh ? y0 + 1u : y0;
    double fx = csx - (double)x0, fy = csy - (double)y0;
    const uint8_t *p00 = src + ((size_t)y0 * sw + x0) * 4u;
    const uint8_t *p10 = src + ((size_t)y0 * sw + x1) * 4u;
    const uint8_t *p01 = src + ((size_t)y1 * sw + x0) * 4u;
    const uint8_t *p11 = src + ((size_t)y1 * sw + x1) * 4u;
    double w00 = (1.0 - fx) * (1.0 - fy), w10 = fx * (1.0 - fy);
    double w01 = (1.0 - fx) * fy, w11 = fx * fy;
    double a = ((double)p00[3] * w00 + (double)p10[3] * w10 + (double)p01[3] * w01 + (double)p11[3] * w11) / 255.0;
    if (a <= 0.0001) { out[0] = 0u; out[1] = 0u; out[2] = 0u; out[3] = 0u; return; }
    double r = ((double)p00[0] * w00 * (double)p00[3] + (double)p10[0] * w10 * (double)p10[3] +
                (double)p01[0] * w01 * (double)p01[3] + (double)p11[0] * w11 * (double)p11[3]);
    double g = ((double)p00[1] * w00 * (double)p00[3] + (double)p10[1] * w10 * (double)p10[3] +
                (double)p01[1] * w01 * (double)p01[3] + (double)p11[1] * w11 * (double)p11[3]);
    double b = ((double)p00[2] * w00 * (double)p00[3] + (double)p10[2] * w10 * (double)p10[3] +
                (double)p01[2] * w01 * (double)p01[3] + (double)p11[2] * w11 * (double)p11[3]);
    double denom = a * 255.0;
    out[0] = (uint8_t)sbw_clampd(r / denom, 0.0, 255.0);
    out[1] = (uint8_t)sbw_clampd(g / denom, 0.0, 255.0);
    out[2] = (uint8_t)sbw_clampd(b / denom, 0.0, 255.0);
    out[3] = (uint8_t)sbw_clampd(a * 255.0, 0.0, 255.0);
}

// Shell icons often fill the entire bitmap, unlike app bundles with built-in padding.
// Apply the row's optical inset only to oversized artwork, once on atlas insertion.
#define SBW_FIT_APP_ICON 3
static double sbw_icon_scale(const uint8_t *src, uint32_t w, uint32_t h) {
    uint32_t left = w, top = h, right = 0, bottom = 0;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            if (src[((size_t)y * w + x) * 4u + 3u] < 64u) continue;
            if (x < left) left = x;
            if (y < top) top = y;
            if (x >= right) right = x + 1;
            if (y >= bottom) bottom = y + 1;
        }
    }
    if (right <= left || bottom <= top) return 1.0;
    double coverage = fmax((double)(right - left) / w, (double)(bottom - top) / h);
    return fmin(1.0, 0.84 / coverage);
}

static void sbw_sample_area_premul(const uint8_t *src, uint32_t sw, uint32_t sh,
                                   double sx0, double sy0, double sx1, double sy1,
                                   uint8_t out[4]) {
    double x0 = sbw_clampd(sx0, 0.0, (double)sw);
    double y0 = sbw_clampd(sy0, 0.0, (double)sh);
    double x1 = sbw_clampd(sx1, 0.0, (double)sw);
    double y1 = sbw_clampd(sy1, 0.0, (double)sh);
    if (x1 <= x0 || y1 <= y0) { out[0] = out[1] = out[2] = out[3] = 0u; return; }
    uint32_t ix0 = (uint32_t)floor(x0), iy0 = (uint32_t)floor(y0);
    uint32_t ix1 = (uint32_t)ceil(x1), iy1 = (uint32_t)ceil(y1);
    if (ix1 > sw) ix1 = sw;
    if (iy1 > sh) iy1 = sh;
    double pr = 0.0, pg = 0.0, pb = 0.0, pa = 0.0;
    double total_w = (sx1 - sx0) * (sy1 - sy0);
    if (total_w <= 1e-12) { out[0] = out[1] = out[2] = out[3] = 0u; return; }
    for (uint32_t y = iy0; y < iy1; y++) {
        double wy = fmin((double)(y + 1u), y1) - fmax((double)y, y0);
        if (wy <= 0.0) continue;
        const uint8_t *row = src + (size_t)y * sw * 4u;
        for (uint32_t x = ix0; x < ix1; x++) {
            double wx = fmin((double)(x + 1u), x1) - fmax((double)x, x0);
            if (wx <= 0.0) continue;
            double wt = wx * wy;
            const uint8_t *p = row + (size_t)x * 4u;
            double a = (double)p[3] * wt;
            pa += a;
            pr += (double)p[0] * a;
            pg += (double)p[1] * a;
            pb += (double)p[2] * a;
        }
    }
    double avg_a = pa / total_w;
    if (avg_a <= 0.05 || pa <= 1e-9) { out[0] = out[1] = out[2] = out[3] = 0u; return; }
    out[0] = (uint8_t)sbw_clampd(floor(pr / pa + 0.5), 0.0, 255.0);
    out[1] = (uint8_t)sbw_clampd(floor(pg / pa + 0.5), 0.0, 255.0);
    out[2] = (uint8_t)sbw_clampd(floor(pb / pa + 0.5), 0.0, 255.0);
    out[3] = (uint8_t)sbw_clampd(floor(avg_a + 0.5), 0.0, 255.0);
}

// mode: 0 contain, 1 cover, 2 stretch, SBW_FIT_APP_ICON optically fit.
static void sbw_blit(const uint8_t *src, uint32_t sw, uint32_t sh,
                     uint8_t *dst, uint32_t dw, uint32_t dh,
                     int mode, double radius, bool rim) {
    if (!src || sw == 0u || sh == 0u || !dst || dw == 0u || dh == 0u) return;
    double ox = 0.0, oy = 0.0, rw = (double)dw, rh = (double)dh;
    if (mode != 2) {
        double sc = (mode == 1) ? fmax((double)dw / (double)sw, (double)dh / (double)sh)
                                : fmin((double)dw / (double)sw, (double)dh / (double)sh);
        if (mode == SBW_FIT_APP_ICON && dw >= 24u && dh >= 24u) sc *= sbw_icon_scale(src, sw, sh);
        rw = (double)sw * sc;
        rh = (double)sh * sc;
        ox = ((double)dw - rw) * 0.5;
        oy = ((double)dh - rh) * 0.5;
    }
    if (rw <= 0.0 || rh <= 0.0) return;
    bool downscale = ((double)sw > rw * 1.15) || ((double)sh > rh * 1.15);
    double inv_rw = (double)sw / rw;
    double inv_rh = (double)sh / rh;
    for (uint32_t y = 0; y < dh; y++) {
        for (uint32_t x = 0; x < dw; x++) {
            double d = radius > 0.0 ? sbw_sdf_rrect((double)x + 0.5, (double)y + 0.5, (double)dw, (double)dh, radius) : -1.0;
            double cov = radius > 0.0 ? sbw_clampd(0.5 - d, 0.0, 1.0) : 1.0;
            if (cov <= 0.0) continue;
            uint8_t px[4];
            if (downscale) {
                double sx0 = ((double)x - ox) * inv_rw;
                double sy0 = ((double)y - oy) * inv_rh;
                double sx1 = ((double)(x + 1u) - ox) * inv_rw;
                double sy1 = ((double)(y + 1u) - oy) * inv_rh;
                if (sx1 <= 0.0 || sy1 <= 0.0 || sx0 >= (double)sw || sy0 >= (double)sh) continue;
                sbw_sample_area_premul(src, sw, sh, sx0, sy0, sx1, sy1, px);
            } else {
                double sx = ((double)x + 0.5 - ox) * inv_rw - 0.5;
                double sy = ((double)y + 0.5 - oy) * inv_rh - 0.5;
                if (mode != 1 && (sx < -0.5 || sy < -0.5 || sx > (double)sw - 0.5 || sy > (double)sh - 0.5)) continue;
                sbw_sample_premul(src, sw, sh, sx, sy, px);
            }
            double a = (double)px[3] / 255.0 * cov;
            if (a <= 0.0) continue;
            uint8_t *p = dst + ((size_t)y * dw + x) * 4u;
            p[0] = px[0];
            p[1] = px[1];
            p[2] = px[2];
            p[3] = (uint8_t)sbw_clampd(floor(a * 255.0 + 0.5), 0.0, 255.0);
            if (rim && radius > 0.0 && d < 0.0 && d > -1.5) {
                double t = (-d) / 1.5;
                sbw_blend(p, 1.0, 1.0, 1.0, 0.22 * cov * (1.0 - 0.5 * t));
            }
        }
    }
}

// ----------------------------------------------------------------------------
// Fallback app/file art (mac-only demo bundles and files without a shell icon)
// ----------------------------------------------------------------------------

static bool sbw_find_bundled_icon(const wchar_t *stem, uint8_t *out, uint64_t out_cap);

static const wchar_t *sbw_ext_wide(const wchar_t *path) {
    if (!path) return NULL;
    const wchar_t *base = path;
    for (const wchar_t *p = path; *p; p++) {
        if (*p == L'\\' || *p == L'/') base = p + 1;
    }
    const wchar_t *dot = wcsrchr(base, L'.');
    if (!dot || dot == base || dot[1] == 0) return NULL;
    return dot;
}

static void sbw_stem_wide(const wchar_t *path, wchar_t *out, size_t cap) {
    if (!out || cap < 2u) return;
    out[0] = 0;
    if (!path) return;
    const wchar_t *base = path;
    for (const wchar_t *p = path; *p; p++) {
        if (*p == L'\\' || *p == L'/') base = p + 1;
    }
    size_t n = wcslen(base);
    while (n > 0u && (base[n - 1u] == L'\\' || base[n - 1u] == L'/' || base[n - 1u] == L' ')) n--;
    if (n >= 4u && _wcsicmp(base + n - 4u, L".app") == 0) n -= 4u;
    else {
        const wchar_t *dot = wcsrchr(base, L'.');
        if (dot && dot > base) n = (size_t)(dot - base);
    }
    if (n + 1u > cap) n = cap - 1u;
    memcpy(out, base, n * sizeof(wchar_t));
    out[n] = 0;
}

static bool sbw_bundled_icon_rgba(const wchar_t *stem, uint32_t pw, uint32_t ph,
                                   uint8_t **out, uint32_t *ow, uint32_t *oh) {
    if (!stem || !stem[0] || !out || !ow || !oh) return false;
    uint8_t asset_u8[1024];
    if (!sbw_find_bundled_icon(stem, asset_u8, sizeof(asset_u8))) return false;
    wchar_t *asset_w = sbw_utf8_to_wide(asset_u8, (uint64_t)strlen((const char *)asset_u8));
    if (!asset_w) return false;
    uint8_t *src = NULL;
    uint32_t sw = 0, sh = 0;
    uint32_t limit = (pw > ph ? pw : ph) * 2u;
    if (limit < 256u) limit = 256u;
    if (limit > 2048u) limit = 2048u;
    src = sbw_wic_decode_wide(asset_w, limit, &sw, &sh);
    free(asset_w);
    if (!src) return false;
    uint8_t *dst = (uint8_t *)calloc((size_t)pw * (size_t)ph, 4u);
    if (!dst) { free(src); return false; }
    sbw_blit(src, sw, sh, dst, pw, ph, 0, 0.0, false);
    free(src);
    *out = dst;
    *ow = pw;
    *oh = ph;
    return true;
}

// SHIL_JUMBO pins legacy 32/48px icons into the top-left of a 256x256 transparent canvas.
// Detect and crop them to their real square bounds so they are not shrunk into a corner.
static void sbw_crop_jumbo_if_pinned(uint8_t **io_px, uint32_t *io_w, uint32_t *io_h) {
    uint8_t *src = *io_px;
    uint32_t sw = *io_w, sh = *io_h;
    if (!src || sw < 128u || sh < 128u) return;
    uint32_t minx = sw, miny = sh, maxx = 0u, maxy = 0u;
    bool any = false;
    for (uint32_t y = 0u; y < sh; y++) {
        const uint8_t *row = src + (size_t)y * sw * 4u;
        for (uint32_t x = 0u; x < sw; x++) {
            if (row[x * 4u + 3u] > 8u) {
                if (x < minx) minx = x;
                if (y < miny) miny = y;
                if (x > maxx) maxx = x;
                if (y > maxy) maxy = y;
                any = true;
            }
        }
    }
    if (!any) return;
    if (maxx >= (sw * 45u) / 100u || maxy >= (sh * 45u) / 100u) return;
    uint32_t side = (maxx + 1u) > (maxy + 1u) ? (maxx + 1u) : (maxy + 1u);
    if (side <= 32u) side = 32u;
    else if (side <= 48u) side = 48u;
    else if (side <= 64u) side = 64u;
    if (side >= sw || side >= sh) return;
    uint8_t *crop = (uint8_t *)malloc((size_t)side * side * 4u);
    if (!crop) return;
    for (uint32_t y = 0u; y < side; y++) {
        memcpy(crop + (size_t)y * side * 4u, src + (size_t)y * sw * 4u, (size_t)side * 4u);
    }
    free(src);
    *io_px = crop;
    *io_w = side;
    *io_h = side;
}

static bool sbw_sys_icon_rgba_raw(int icon_index, uint32_t want_w, uint32_t want_h,
                                  uint8_t **out, uint32_t *ow, uint32_t *oh) {
    uint32_t mx = want_w > want_h ? want_w : want_h;
    int order[4];
    int norder = 0;
    if (mx > 0u && mx <= 16u) {
        order[norder++] = SHIL_SMALL;
        order[norder++] = SHIL_LARGE;
    } else if (mx > 0u && mx <= 32u) {
        order[norder++] = SHIL_LARGE;
        order[norder++] = SHIL_EXTRALARGE;
        order[norder++] = SHIL_JUMBO;
    } else if (mx > 0u && mx <= 48u) {
        order[norder++] = SHIL_EXTRALARGE;
        order[norder++] = SHIL_JUMBO;
        order[norder++] = SHIL_LARGE;
    } else {
        order[norder++] = SHIL_JUMBO;
        order[norder++] = SHIL_EXTRALARGE;
        order[norder++] = SHIL_LARGE;
    }
    HICON icon = NULL;
    int used_shil = -1;
    for (int i = 0; i < norder && !icon; i++) {
        IImageList *list = NULL;
        if (SUCCEEDED(SHGetImageList(order[i], &IID_IImageList, (void **)&list)) && list) {
            if (SUCCEEDED(IImageList_GetIcon(list, icon_index, ILD_TRANSPARENT, &icon)) && icon) {
                used_shil = order[i];
            }
            IImageList_Release(list);
        }
    }
    if (!icon) return false;
    uint8_t *src = NULL;
    uint32_t sw = 0u, sh = 0u;
    bool ok = sbw_hicon_to_rgba(icon, &src, &sw, &sh);
    DestroyIcon(icon);
    if (!ok || !src) return false;
    if (used_shil == SHIL_JUMBO) sbw_crop_jumbo_if_pinned(&src, &sw, &sh);
    *out = src;
    *ow = sw;
    *oh = sh;
    return true;
}

static bool sbw_stock_icon_rgba(SHSTOCKICONID siid, uint32_t want_w, uint32_t want_h,
                                uint8_t **out, uint32_t *ow, uint32_t *oh) {
    if (!out || !ow || !oh) return false;
    SbwCom com = sbw_com_enter();
    SHSTOCKICONINFO sii;
    memset(&sii, 0, sizeof(sii));
    sii.cbSize = sizeof(sii);
    bool ok = false;
    if (SUCCEEDED(SHGetStockIconInfo(siid, SHGSI_SYSICONINDEX, &sii))) {
        ok = sbw_sys_icon_rgba_raw(sii.iSysImageIndex, want_w, want_h, out, ow, oh);
    }
    sbw_com_leave(com);
    return ok;
}

static bool sbw_shell_assoc_wide_raw(const wchar_t *path, uint32_t want_w, uint32_t want_h,
                                     uint8_t **out, uint32_t *ow, uint32_t *oh) {
    if (!path || !out || !ow || !oh) return false;
    const wchar_t *ext = sbw_ext_wide(path);
    wchar_t fake[64] = L"file";
    if (ext && wcslen(ext) < 24u) {
        if (!sbw_wcat(fake, sizeof(fake) / sizeof(fake[0]), ext)) return false;
    } else if (path[0] == L'.' && path[1] != 0 && wcslen(path) < 24u) {
        if (!sbw_wcat(fake, sizeof(fake) / sizeof(fake[0]), path)) return false;
    } else {
        return false;
    }
    SHFILEINFOW sfi;
    memset(&sfi, 0, sizeof(sfi));
    if (!SHGetFileInfoW(fake, FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi),
                        SHGFI_USEFILEATTRIBUTES | SHGFI_SYSICONINDEX)) {
        return false;
    }
    if (sbw_sys_icon_rgba_raw(sfi.iIcon, want_w, want_h, out, ow, oh)) return true;
    SHFILEINFOW alt;
    memset(&alt, 0, sizeof(alt));
    if (SHGetFileInfoW(fake, FILE_ATTRIBUTE_NORMAL, &alt, sizeof(alt),
                       SHGFI_USEFILEATTRIBUTES | SHGFI_ICON | SHGFI_LARGEICON) && alt.hIcon) {
        bool ok = sbw_hicon_to_rgba(alt.hIcon, out, ow, oh);
        DestroyIcon(alt.hIcon);
        return ok;
    }
    return false;
}

static bool sbw_shell_assoc_wide(const wchar_t *path, uint32_t want_w, uint32_t want_h,
                                 uint8_t **out, uint32_t *ow, uint32_t *oh) {
    SbwCom com = sbw_com_enter();
    bool ok = sbw_shell_assoc_wide_raw(path, want_w, want_h, out, ow, oh);
    sbw_com_leave(com);
    return ok;
}

static bool sbw_wide_is_local_drive(const wchar_t *path) {
    if (!path || !path[0]) return false;
    const wchar_t *p = path;
    if ((p[0] == L'\\' || p[0] == L'/') && (p[1] == L'\\' || p[1] == L'/') &&
        p[2] == L'?' && (p[3] == L'\\' || p[3] == L'/')) {
        p += 4;
    }
    bool drive = (p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z');
    if (!drive || p[1] != L':' || (p[2] != L'\\' && p[2] != L'/')) return false;
    if (wcschr(p + 2, L':') != NULL) return false; // reject NTFS ADS too
    wchar_t root[4] = { p[0], L':', L'\\', 0 };
    return sbw_drive_type_is_local((uint32_t)GetDriveTypeW(root));
}

static bool sbw_expand_local_icon_path(const wchar_t *file_raw, wchar_t *expanded, size_t cap) {
    if (!file_raw || !file_raw[0] || !expanded || cap < 4u) return false;
    DWORD en = ExpandEnvironmentStringsW(file_raw, expanded, (DWORD)cap);
    if (en == 0u || en > cap) return false;
    bool drive = (expanded[0] >= L'A' && expanded[0] <= L'Z') ||
                 (expanded[0] >= L'a' && expanded[0] <= L'z');
    if (!drive || expanded[1] != L':' || (expanded[2] != L'\\' && expanded[2] != L'/')) return false;
    if (wcschr(expanded + 2, L':') != NULL) return false; // reject NTFS ADS too
    wchar_t root[4] = { expanded[0], L':', L'\\', 0 };
    return sbw_drive_type_is_local((uint32_t)GetDriveTypeW(root));
}

static bool sbw_try_local_icon_in_dir(const wchar_t *dir, size_t dir_len,
                                      const wchar_t *name, wchar_t *out, size_t cap) {
    if (!dir || dir_len == 0u) return false;
    if (dir_len >= 2u && dir[0] == L'"' && dir[dir_len - 1u] == L'"') {
        dir++;
        dir_len -= 2u;
    }
    wchar_t dir_buf[1024];
    if (dir_len < 3u || dir_len >= sizeof(dir_buf) / sizeof(dir_buf[0])) return false;
    wmemcpy(dir_buf, dir, dir_len);
    dir_buf[dir_len] = 0;
    // Reject UNC, relative, drive-relative ("C:"), ADS, and mapped network drives before any I/O.
    if (!sbw_wide_is_local_drive(dir_buf)) return false;
    if (!sbw_join_dir_file_wide(dir_buf, dir_len, name, out, cap)) return false;
    if (!sbw_wide_is_local_drive(out)) return false;
    DWORD attrs = GetFileAttributesW(out);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u;
}

static bool sbw_try_local_icon_beside(const wchar_t *file_path, const wchar_t *name,
                                      wchar_t *out, size_t cap) {
    if (!file_path || !file_path[0]) return false;
    const wchar_t *last = NULL;
    for (const wchar_t *p = file_path; *p; p++) {
        if (*p == L'\\' || *p == L'/') last = p;
    }
    if (!last) return false;
    return sbw_try_local_icon_in_dir(file_path, (size_t)(last - file_path) + 1u, name, out, cap);
}

// Resolve a bare .lnk icon filename (such as "notepad.exe" or "shell32.dll") against strictly
// local directories only, never probing UNC or mapped-network PATH entries or the process CWD.
static bool sbw_resolve_bare_icon_local(const wchar_t *name, const wchar_t *target_local,
                                        const wchar_t *lnk_local, wchar_t *out, size_t cap) {
    if (!sbw_is_bare_icon_name_wide(name) || !out || cap < 4u) return false;
    wchar_t sysdir[1024];
    UINT sn = GetSystemDirectoryW(sysdir, (UINT)(sizeof(sysdir) / sizeof(sysdir[0])));
    if (sn > 0u && sn < sizeof(sysdir) / sizeof(sysdir[0]) &&
        sbw_try_local_icon_in_dir(sysdir, (size_t)sn, name, out, cap)) {
        return true;
    }
    UINT wn = GetWindowsDirectoryW(sysdir, (UINT)(sizeof(sysdir) / sizeof(sysdir[0])));
    if (wn > 0u && wn < sizeof(sysdir) / sizeof(sysdir[0]) &&
        sbw_try_local_icon_in_dir(sysdir, (size_t)wn, name, out, cap)) {
        return true;
    }
    if (sbw_try_local_icon_beside(target_local, name, out, cap)) return true;
    if (sbw_try_local_icon_beside(lnk_local, name, out, cap)) return true;

    DWORD need = GetEnvironmentVariableW(L"PATH", NULL, 0u);
    if (need > 1u && need <= 32768u) {
        wchar_t *env = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
        if (env) {
            DWORD got = GetEnvironmentVariableW(L"PATH", env, need);
            bool found = false;
            if (got > 0u && got < need) {
                const wchar_t *p = env;
                unsigned scanned = 0u;
                while (*p && scanned < 64u) {
                    const wchar_t *semi = wcschr(p, L';');
                    size_t seg_len = semi ? (size_t)(semi - p) : wcslen(p);
                    if (seg_len > 0u) {
                        scanned++;
                        if (sbw_try_local_icon_in_dir(p, seg_len, name, out, cap)) {
                            found = true;
                            break;
                        }
                    }
                    if (!semi) break;
                    p = semi + 1;
                }
            }
            free(env);
            if (found) return true;
        }
    }
    return false;
}

static bool sbw_extract_icon_location(const wchar_t *file_raw, int index, uint32_t want,
                                      uint8_t **out, uint32_t *ow, uint32_t *oh) {
    wchar_t expanded[1024];
    if (!sbw_expand_local_icon_path(file_raw, expanded, sizeof(expanded) / sizeof(expanded[0]))) {
        return false;
    }
    const wchar_t *path = expanded;
    if (sbw_is_cloud_only_wide(path)) return false;
    if (index == 0 && sbw_wide_is_image(path)) {
        uint32_t lim = want ? want * 2u : 256u;
        if (lim < 64u) lim = 64u;
        uint8_t *px = sbw_wic_decode_wide(path, lim, ow, oh);
        if (px) { *out = px; return true; }
    }
    UINT sz = want ? (want > 256u ? 256u : want) : 256u;
    if (sz < 16u) sz = 16u;
    HICON hicon = NULL;
    HRESULT hr = SHDefExtractIconW(path, index, 0u, &hicon, NULL, MAKELONG(sz, 16));
    if (hr == S_OK && hicon) {
        bool ok = sbw_hicon_to_rgba(hicon, out, ow, oh);
        DestroyIcon(hicon);
        return ok;
    }
    return false;
}

static bool sbw_url_icon_wide(const wchar_t *path, uint32_t want,
                              uint8_t **out, uint32_t *ow, uint32_t *oh, bool *out_unsafe) {
    if (out_unsafe) *out_unsafe = false;
    if (!sbw_ends_ci(path, L".url") || sbw_is_cloud_only_wide(path)) return false;
    wchar_t icon_file[1024];
    icon_file[0] = 0;
    DWORD n = GetPrivateProfileStringW(L"InternetShortcut", L"IconFile", L"",
                                       icon_file, (DWORD)(sizeof(icon_file) / sizeof(icon_file[0])), path);
    if (n == 0u || !icon_file[0]) return false;
    wchar_t expanded[1024];
    if (!sbw_expand_local_icon_path(icon_file, expanded, sizeof(expanded) / sizeof(expanded[0]))) {
        if (out_unsafe) *out_unsafe = true;
        return false;
    }
    int idx = (int)GetPrivateProfileIntW(L"InternetShortcut", L"IconIndex", 0, path);
    return sbw_extract_icon_location(icon_file, idx, want, out, ow, oh);
}

#ifdef ICONS_WIN_TEST_HOOKS
bool sbw_test_url_icon_wide(const wchar_t *path, uint32_t want,
                            uint8_t **out, uint32_t *ow, uint32_t *oh, bool *out_unsafe) {
    return sbw_url_icon_wide(path, want, out, ow, oh, out_unsafe);
}
#endif

static bool sbw_lnk_icon_wide(const wchar_t *path, uint32_t want, bool explicit_only,
                              uint8_t **out, uint32_t *ow, uint32_t *oh,
                              bool *out_unsafe, bool *out_avoid_io) {
    if (out_unsafe) *out_unsafe = false;
    if (out_avoid_io) *out_avoid_io = false;
    if (!path || !sbw_ends_ci(path, L".lnk")) return false;
    if (!sbw_wide_is_local_drive(path)) {
        if (out_unsafe) *out_unsafe = true;
        if (out_avoid_io) *out_avoid_io = true;
        return false;
    }
    if (sbw_is_cloud_only_wide(path)) return false;
    SbwCom com = sbw_com_enter();
    IShellLinkW *link = NULL;
    IPersistFile *pf = NULL;
    bool ok = false;
    if (SUCCEEDED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER,
                                  &IID_IShellLinkW, (void **)&link)) && link &&
        SUCCEEDED(IShellLinkW_QueryInterface(link, &IID_IPersistFile, (void **)&pf)) && pf &&
        SUCCEEDED(IPersistFile_Load(pf, path, STGM_READ))) {
        wchar_t loc[1024];
        loc[0] = 0;
        int idx = 0;
        bool has_loc = SUCCEEDED(IShellLinkW_GetIconLocation(
                           link, loc, (int)(sizeof(loc) / sizeof(loc[0])), &idx)) && loc[0] != 0;
        wchar_t loc_expanded[1024];
        loc_expanded[0] = 0;
        const wchar_t *loc_use = loc;
        bool loc_local = has_loc &&
            sbw_expand_local_icon_path(loc, loc_expanded,
                                       sizeof(loc_expanded) / sizeof(loc_expanded[0]));

        wchar_t target[1024];
        target[0] = 0;
        bool has_target = (IShellLinkW_GetPath(
                               link, target, (int)(sizeof(target) / sizeof(target[0])),
                               NULL, SLGP_RAWPATH) == S_OK) && target[0] != 0;
        wchar_t target_expanded[1024];
        target_expanded[0] = 0;
        bool target_local = has_target &&
            sbw_expand_local_icon_path(target, target_expanded,
                                       sizeof(target_expanded) / sizeof(target_expanded[0]));

        if (has_loc && !loc_local) {
            wchar_t loc_raw_exp[1024];
            DWORD en = ExpandEnvironmentStringsW(
                loc, loc_raw_exp, (DWORD)(sizeof(loc_raw_exp) / sizeof(loc_raw_exp[0])));
            if (en > 0u && en <= sizeof(loc_raw_exp) / sizeof(loc_raw_exp[0]) &&
                sbw_resolve_bare_icon_local(loc_raw_exp, target_local ? target_expanded : NULL,
                                            path, loc_expanded,
                                            sizeof(loc_expanded) / sizeof(loc_expanded[0]))) {
                loc_local = true;
                loc_use = loc_expanded;
            }
        }

        SbwLnkIconAction act = sbw_lnk_icon_action(
            true, has_loc, loc_local, has_target, target_local, explicit_only);
        if (act == SBW_LNK_ICON_SKIP_UNSAFE) {
            if (out_unsafe) *out_unsafe = true;
        } else if (act == SBW_LNK_ICON_USE_EXPLICIT) {
            ok = sbw_extract_icon_location(loc_use, idx, want, out, ow, oh);
            if (!ok && sbw_lnk_icon_action(true, false, false, has_target, target_local, true) ==
                           SBW_LNK_ICON_SKIP_UNSAFE) {
                if (out_unsafe) *out_unsafe = true;
            }
        } else if (act == SBW_LNK_ICON_USE_TARGET) {
            ok = sbw_extract_icon_location(target, 0, want, out, ow, oh);
        }
    }
    if (pf) IPersistFile_Release(pf);
    if (link) IShellLinkW_Release(link);
    sbw_com_leave(com);
    return ok;
}

#ifdef ICONS_WIN_TEST_HOOKS
bool sbw_test_lnk_icon_wide(const wchar_t *path, uint32_t want, bool explicit_only,
                            uint8_t **out, uint32_t *ow, uint32_t *oh,
                            bool *out_unsafe, bool *out_avoid_io) {
    return sbw_lnk_icon_wide(path, want, explicit_only, out, ow, oh, out_unsafe, out_avoid_io);
}
#endif

static bool sbw_bare_token_icon_rgba(const wchar_t *w, uint32_t want_w, uint32_t want_h,
                                     uint8_t **out, uint32_t *ow, uint32_t *oh) {
    uint32_t pw = want_w ? want_w : 256u;
    uint32_t ph = want_h ? want_h : 256u;
    if (_wcsicmp(w, L"folder") == 0) {
        if (sbw_stock_icon_rgba(SIID_FOLDER, pw, ph, out, ow, oh)) return true;
        uint8_t *dst = (uint8_t *)calloc((size_t)pw * (size_t)ph, 4u);
        if (!dst) return false;
        sbwart_draw_folder(pw, ph, dst);
        *out = dst; *ow = pw; *oh = ph;
        return true;
    }
    const wchar_t *raw = (w[0] == L'.') ? (w + 1) : w;
    if (!raw[0] || _wcsicmp(raw, L"data") == 0) {
        if (sbw_stock_icon_rgba(SIID_DOCNOASSOC, pw, ph, out, ow, oh)) return true;
    } else if (wcslen(raw) < 22u) {
        wchar_t fake[64] = L"file.";
        if (sbw_wcat(fake, sizeof(fake) / sizeof(fake[0]), raw) &&
            sbw_shell_assoc_wide(fake, pw, ph, out, ow, oh)) {
            return true;
        }
        if (sbw_stock_icon_rgba(SIID_DOCNOASSOC, pw, ph, out, ow, oh)) return true;
    }
    char ext_a[8] = { 0 };
    uint32_t en = 0u;
    for (const wchar_t *p = raw; *p && en < 6u; p++) {
        if (*p < 128) ext_a[en++] = (char)*p;
    }
    uint8_t *dst = (uint8_t *)calloc((size_t)pw * (size_t)ph, 4u);
    if (!dst) return false;
    sbwart_draw_document(ext_a, en, pw, ph, dst);
    *out = dst; *ow = pw; *oh = ph;
    return true;
}

// Rasterizes a distinct, recognizable tile for a path whose Windows shell icon is unavailable.
// Bundled assets win, then known app identities, then the file association, then a document badge.
static bool sbw_missing_app_bundle(const wchar_t *path) {
    const wchar_t *ext = sbw_ext_wide(path);
    return ext && _wcsicmp(ext, L".app") == 0 && GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES;
}

static bool sbw_icon_fallback_rgba(const uint8_t *spec, uint64_t spec_len, const wchar_t *w,
                                   uint32_t want_w, uint32_t want_h,
                                   uint8_t **out, uint32_t *ow, uint32_t *oh) {
    if (!spec || spec_len == 0u || !w || !out || !ow || !oh) return false;
    uint32_t pw = want_w ? want_w : 256u;
    uint32_t ph = want_h ? want_h : 256u;
    if (pw < 2u) pw = 2u;
    if (ph < 2u) ph = 2u;
    if (pw > 512u) pw = 512u;
    if (ph > 512u) ph = 512u;

    if (sbw_is_bare_token(w)) {
        return sbw_bare_token_icon_rgba(w, pw, ph, out, ow, oh);
    }

    DWORD attrs = GetFileAttributesW(w);
    bool is_dir = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const wchar_t *ext = sbw_ext_wide(w);
    bool is_app = ext && _wcsicmp(ext, L".app") == 0;

    wchar_t stem[96];
    sbw_stem_wide(w, stem, sizeof(stem) / sizeof(stem[0]));
    if (stem[0] && sbw_bundled_icon_rgba(stem, pw, ph, out, ow, oh)) return true;

    if (is_dir || (w[0] && (w[wcslen(w) - 1u] == L'\\' || w[wcslen(w) - 1u] == L'/'))) {
        if (sbw_stock_icon_rgba(SIID_FOLDER, pw, ph, out, ow, oh)) return true;
        uint8_t *dst = (uint8_t *)calloc((size_t)pw * (size_t)ph, 4u);
        if (!dst) return false;
        sbwart_draw_folder(pw, ph, dst);
        *out = dst;
        *ow = pw;
        *oh = ph;
        return true;
    }

    SbwArtApp kind = sbwart_classify((const char *)spec, (uint32_t)spec_len);
    bool app_like = is_app || !ext || (ext && _wcsicmp(ext, L".exe") == 0);
    if (kind == SBW_ART_SWITCHBLADE && sbw_bundled_icon_rgba(L"vamp", pw, ph, out, ow, oh)) {
        return true;
    }
    if (kind != SBW_ART_GENERIC && app_like) {
        uint8_t *dst = (uint8_t *)calloc((size_t)pw * (size_t)ph, 4u);
        if (!dst) return false;
        sbwart_draw_app(kind, (const char *)spec, (uint32_t)spec_len, pw, ph, dst);
        *out = dst;
        *ow = pw;
        *oh = ph;
        return true;
    }

    if (!is_app && ext) {
        if (sbw_shell_assoc_wide(w, pw, ph, out, ow, oh)) return true;
        if (sbw_stock_icon_rgba(SIID_DOCNOASSOC, pw, ph, out, ow, oh)) return true;
        char ext_a[8] = { 0 };
        uint32_t en = 0u;
        for (const wchar_t *p = ext + 1; *p && en < 6u; p++) {
            if (*p < 128) ext_a[en++] = (char)*p;
        }
        ext_a[en] = 0;
        uint8_t *dst = (uint8_t *)calloc((size_t)pw * (size_t)ph, 4u);
        if (!dst) return false;
        sbwart_draw_document(ext_a, en, pw, ph, dst);
        *out = dst;
        *ow = pw;
        *oh = ph;
        return true;
    }

    uint8_t *dst = (uint8_t *)calloc((size_t)pw * (size_t)ph, 4u);
    if (!dst) return false;
    sbwart_draw_app(SBW_ART_GENERIC, (const char *)spec, (uint32_t)spec_len, pw, ph, dst);
    *out = dst;
    *ow = pw;
    *oh = ph;
    return true;
}

// Extracts a row-sized thumbnail for a local, hydrated image file without touching
// remote/UNC shares, hydrating cloud-only placeholders, or decoding huge files.
// Sets *out_avoid_io when callers should fall back straight to the extension's
// association icon (SHGFI_USEFILEATTRIBUTES) without touching the path again.
static bool sbw_extract_row_image_thumb(const uint8_t *spec, uint64_t spec_len,
                                        const wchar_t *w, uint32_t fw, uint32_t fh,
                                        uint8_t **out, uint32_t *ow, uint32_t *oh,
                                        bool *out_avoid_io) {
    *out_avoid_io = false;
    char drive = sbw_path_local_drive_letter_utf8(spec, (size_t)spec_len);
    bool is_local = false;
    if (drive != 0) {
        wchar_t root[4] = { (wchar_t)drive, L':', L'\\', 0 };
        is_local = sbw_drive_type_is_local((uint32_t)GetDriveTypeW(root));
    }
    if (!is_local) {
        *out_avoid_io = true;
        return false;
    }
    WIN32_FILE_ATTRIBUTE_DATA fad;
    memset(&fad, 0, sizeof(fad));
    uint32_t attrs = SBW_ATTR_INVALID;
    uint64_t file_size = 0u;
    if (GetFileAttributesExW(w, GetFileExInfoStandard, &fad)) {
        attrs = (uint32_t)fad.dwFileAttributes;
        file_size = ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
    }
    SbwThumbPolicy pol = sbw_image_thumb_policy(true, attrs, file_size);
    if (pol == SBW_THUMB_SKIP) {
        if (sbw_attrs_is_cloud_only(attrs)) *out_avoid_io = true;
        return false;
    }
    // Prefer Explorer's disk thumbnail cache first so already-cached photos avoid a full decode.
    // Skip the cache probe for .ico so WIC picks the crispest embedded icon frame.
    bool is_ico = sbw_ends_ci(w, L".ico");
    if (!is_ico && sbw_shell_image_wide_ex(w, false, true, true, fw, fh, out, ow, oh) && *out) {
        return true;
    }
    if (pol == SBW_THUMB_CACHE_ONLY) return false;

    uint32_t fmx = fw > fh ? fw : fh;
    uint32_t limit = fmx < 256u ? 256u : (fmx > 2048u ? 2048u : fmx);
    uint8_t *src = sbw_wic_decode_wide(w, limit, ow, oh);
    if (src) {
        *out = src;
        return true;
    }
    // Fall back to a registered shell thumbnail provider (e.g. HEIC/AVIF/JXL extensions).
    return sbw_shell_image_wide_ex(w, false, true, false, fw, fh, out, ow, oh) && *out != NULL;
}

// Extracts an icon/thumbnail at its best native size (without a redundant pre-blit) so callers
// such as the icon atlas can downsample and apply SBW_FIT_APP_ICON in a single pass.
static bool sbw_extract_icon_raw(const uint8_t *spec, uint64_t spec_len,
                                 uint32_t want_w, uint32_t want_h, bool icon_only,
                                 uint8_t **out_rgba, uint32_t *out_w, uint32_t *out_h) {
    if (!out_rgba || !out_w || !out_h) return false;
    *out_rgba = NULL;
    *out_w = 0u;
    *out_h = 0u;
    wchar_t *w = sbw_spec_wide(spec, spec_len);
    if (!w) return false;
    uint32_t fw = want_w ? want_w : 256u;
    uint32_t fh = want_h ? want_h : 256u;
    uint32_t fmx = fw > fh ? fw : fh;
    uint8_t *src = NULL;
    uint32_t sw = 0u, sh = 0u;
    bool ok = false;

    if (icon_only && sbw_has_prefix_ci(w, L"ms-settings:")) {
        static const wchar_t settings_aumid[] =
            L"shell:AppsFolder\\windows.immersivecontrolpanel_cw5n1h2txyewy!microsoft.windows.immersivecontrolpanel";
        ok = sbw_shell_image_wide(settings_aumid, true, fw, fh, &src, &sw, &sh);
        if (!ok || !src) {
            uint8_t *dst = (uint8_t *)calloc((size_t)fw * (size_t)fh, 4u);
            if (dst) {
                sbwart_draw_app(SBW_ART_SETTINGS, (const char *)spec, (uint32_t)spec_len, fw, fh, dst);
                src = dst; sw = fw; sh = fh; ok = true;
            }
        }
        free(w);
        if (!ok || !src) return false;
        *out_rgba = src; *out_w = sw; *out_h = sh;
        return true;
    }

    // Bare tokens from UI_ICON_FILE (e.g. "folder", "pdf", ".md", "data") are folders or file
    // extensions, never app names to run through sbwart_classify.
    if (icon_only && sbw_is_bare_token(w)) {
        ok = sbw_bare_token_icon_rgba(w, fw, fh, &src, &sw, &sh);
        free(w);
        if (!ok || !src) return false;
        *out_rgba = src; *out_w = sw; *out_h = sh;
        return true;
    }

    bool skip_shell = false;
    bool avoid_io = false;
    if (sbw_wide_is_image(w)) {
        if (icon_only) {
            ok = sbw_extract_row_image_thumb(spec, spec_len, w, fw, fh, &src, &sw, &sh, &avoid_io);
            if (!ok) src = NULL;
            if (avoid_io) skip_shell = true;
        } else if (!sbw_is_cloud_only_wide(w)) {
            uint32_t limit = 0u;
            if (want_w && want_h) {
                limit = fmx * 2u;
                if (limit < 256u) limit = 256u;
                if (limit > 2048u) limit = 2048u;
            }
            src = sbw_wic_decode_wide(w, limit, &sw, &sh);
            ok = src != NULL;
        }
    }
    if (!src && icon_only && sbw_ends_ci(w, L".url")) {
        ok = sbw_url_icon_wide(w, fmx, &src, &sw, &sh, &skip_shell);
    }
    // Control Panel applets (.cpl) are PE DLLs with their real icon at index 0;
    // IShellItemImageFactory returns the generic document-with-gears association icon instead.
    if (!src && icon_only && sbw_ends_ci(w, L".cpl")) {
        ok = sbw_extract_icon_location(w, 0, fmx, &src, &sw, &sh);
    }
    // Prefer an explicit local .lnk icon location (e.g. browser profile .ico) before
    // IShellItemImageFactory, and block shell lookup for non-local/UNC shortcut icons or targets.
    // Shortcuts without an explicit icon location still defer to the shell first.
    if (!src && icon_only && sbw_ends_ci(w, L".lnk")) {
        bool lnk_unsafe = false;
        bool lnk_avoid_io = false;
        ok = sbw_lnk_icon_wide(w, fmx, true, &src, &sw, &sh, &lnk_unsafe, &lnk_avoid_io);
        if (lnk_unsafe || lnk_avoid_io) skip_shell = true;
        if (lnk_avoid_io) avoid_io = true;
    }
    if (!src && !skip_shell && !sbw_missing_app_bundle(w)) {
        ok = sbw_shell_image_wide(w, icon_only, fw, fh, &src, &sw, &sh);
    }
    if (!src && !skip_shell && icon_only && sbw_ends_ci(w, L".lnk")) {
        ok = sbw_lnk_icon_wide(w, fmx, false, &src, &sw, &sh, NULL, NULL);
    }
    if (!src && avoid_io) {
        ok = sbw_shell_assoc_wide(w, fw, fh, &src, &sw, &sh);
        if (!ok || !src) ok = sbw_stock_icon_rgba(SIID_DOCNOASSOC, fw, fh, &src, &sw, &sh);
    }
    if (!src && !avoid_io) {
        ok = sbw_icon_fallback_rgba(spec, spec_len, w, fw, fh, &src, &sw, &sh);
    }
    free(w);
    if (!ok || !src) return false;
    *out_rgba = src;
    *out_w = sw;
    *out_h = sh;
    return true;
}

// ----------------------------------------------------------------------------
// Public dependency-light extraction API (also the harness entry point)
// ----------------------------------------------------------------------------

// Extracts an app/file icon or an image thumbnail as straight-alpha RGBA8.
// icon_only=true uses SIIGBF_ICONONLY (exe/.lnk/AUMID); else image files decode via WIC and other
// files fall back to the shell thumbnail provider. want_w/want_h of 0 keeps the native size.
bool switchblade_win_icon_extract_rgba(const uint8_t *spec, uint64_t spec_len,
                                       uint32_t want_w, uint32_t want_h, bool icon_only,
                                       uint8_t **out_rgba, uint32_t *out_w, uint32_t *out_h) {
    if (!out_rgba || !out_w || !out_h) return false;
    *out_rgba = NULL;
    *out_w = 0u;
    *out_h = 0u;
    uint8_t *src = NULL;
    uint32_t sw = 0u, sh = 0u;
    if (!sbw_extract_icon_raw(spec, spec_len, want_w, want_h, icon_only, &src, &sw, &sh)) return false;
    if (want_w == 0u || want_h == 0u || (sw == want_w && sh == want_h)) {
        *out_rgba = src;
        *out_w = sw;
        *out_h = sh;
        return true;
    }
    uint8_t *dst = (uint8_t *)calloc((size_t)want_w * (size_t)want_h, 4u);
    if (!dst) { free(src); return false; }
    sbw_blit(src, sw, sh, dst, want_w, want_h, 0, 0.0, false);
    free(src);
    *out_rgba = dst;
    *out_w = want_w;
    *out_h = want_h;
    return true;
}

bool switchblade_win_icon_write_png(const char *path_utf8, const uint8_t *rgba, uint32_t w, uint32_t h) {
    if (!path_utf8 || !rgba) return false;
    size_t len = strlen(path_utf8);
    if (len == 0u || len > 30000u) return false;
    wchar_t *wp = sbw_utf8_to_wide((const uint8_t *)path_utf8, (uint64_t)len);
    if (!wp) return false;
    bool ok = sbw_write_png_wide(wp, rgba, w, h);
    free(wp);
    return ok;
}

bool switchblade_win_icon_extract_png(const uint8_t *spec, uint64_t spec_len,
                                      uint32_t want_w, uint32_t want_h, bool icon_only,
                                      const char *out_png_utf8) {
    uint8_t *rgba = NULL;
    uint32_t w = 0, h = 0;
    if (!out_png_utf8) return false;
    if (!switchblade_win_icon_extract_rgba(spec, spec_len, want_w, want_h, icon_only, &rgba, &w, &h)) return false;
    bool ok = switchblade_win_icon_write_png(out_png_utf8, rgba, w, h);
    free(rgba);
    return ok;
}

void switchblade_win_icon_free(void *p) { free(p); }

// ----------------------------------------------------------------------------
// Async thumbnail cache (switchblade_mac_resolve_thumb / evict_thumb)
// ----------------------------------------------------------------------------

typedef struct {
    bool used;
    uint64_t key;
    uint64_t path_hash;
    SbThumbUse use; // LRU stamp and texture bytes
    uint16_t w, h;  // logical size reported in the handle
} SbwSlot;

// Texture size plus the logical size reported to callers; they differ only for previews.
typedef struct {
    uint16_t w, h;
    uint16_t logical_w, logical_h;
} SbwThumbDims;

typedef struct {
    uint64_t key;
    uint64_t path_hash;
    uint64_t host;
    SbwThumbDims dims;
    uint8_t *rgba;
} SbwReady;

typedef struct {
    uint64_t key;
    uint64_t path_hash;
    uint64_t host;
    uint64_t kind;
    uint16_t pw, ph, rad;
    float scale;
    uint8_t *spec;
    uint32_t spec_len;
} SbwJob;

typedef struct {
    SRWLOCK lock;
    HANDLE wake_event;
    HANDLE thread;
    bool thread_started;
    volatile LONG shutdown;
    uint64_t host;
    uint64_t lru_clock;
    SbwSlot slots[SBW_SLOT_CAP];
    SbwIconFailedSet failed;
    uint64_t inflight_keys[SBW_INFLIGHT_CAP];
    uint64_t inflight_phashes[SBW_INFLIGHT_CAP];
    uint32_t inflight_count;
    SbwReady ready[SBW_READY_CAP];
    uint32_t ready_count;
    SbwJob jobs[SBW_JOB_CAP];
    uint32_t job_head, job_count;
} SbwThumbCache;

extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
extern void *ui_win_hwnd_for_host(uint64_t host);

#include "favicon_win.h"

static SbwThumbCache g_thumbs;
static SbwFavPool g_fav;
static INIT_ONCE g_thumbs_once = INIT_ONCE_STATIC_INIT;

static void sbw_fav_commit(void *ctx, uint64_t host, uint64_t key,
                           uint16_t pw, uint16_t ph, uint8_t *rgba) {
    SbwThumbCache *tc = (SbwThumbCache *)ctx;
    bool wake = false;
    AcquireSRWLockExclusive(&tc->lock);
    if (!tc->shutdown && tc->host == host && rgba && tc->ready_count < SBW_READY_CAP) {
        tc->ready[tc->ready_count].key = key;
        tc->ready[tc->ready_count].path_hash = 0uLL;
        tc->ready[tc->ready_count].host = host;
        tc->ready[tc->ready_count].dims = (SbwThumbDims){ pw, ph, pw, ph };
        tc->ready[tc->ready_count].rgba = rgba;
        tc->ready_count++;
        rgba = NULL;
        wake = true;
    }
    ReleaseSRWLockExclusive(&tc->lock);
    free(rgba);
    if (wake && host != 0u) {
        (void)blood_ui_post_event(host, SWITCHBLADE_EV_TICK, 0u, SWITCHBLADE_TICK_ANIMATION, 0);
    }
}

void switchblade_win_icons_shutdown(void);

static void sbw_thumbs_atexit(void) {
    switchblade_win_icons_shutdown();
}

static BOOL CALLBACK sbw_thumbs_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeSRWLock(&g_thumbs.lock);
    g_thumbs.wake_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    sbw_fav_init(&g_fav, sbw_fav_commit, &g_thumbs);
    atexit(sbw_thumbs_atexit);
    return TRUE;
}

static SbwThumbCache *sbw_thumbs(void) {
    InitOnceExecuteOnce(&g_thumbs_once, sbw_thumbs_init, NULL, NULL);
    return &g_thumbs;
}

static uint64_t sbw_thumb_key(uint64_t kind, uint32_t pw, uint32_t ph, uint32_t rad,
                              const uint8_t *spec, uint64_t len) {
    uint64_t h = sbw_fnv1a_path(spec, len);
    h = (h ^ kind) * SBW_FNV_PRIME;
    h = (h ^ pw) * SBW_FNV_PRIME;
    h = (h ^ ph) * SBW_FNV_PRIME;
    h = (h ^ rad) * SBW_FNV_PRIME;
    return h ? h : 1uLL;
}

static bool sbw_mark_inflight_locked(SbwThumbCache *tc, uint64_t key, uint64_t phash) {
    for (uint32_t i = 0; i < tc->inflight_count; i++) {
        if (tc->inflight_keys[i] == key) return false;
    }
    if (tc->inflight_count >= SBW_INFLIGHT_CAP) return false;
    tc->inflight_keys[tc->inflight_count] = key;
    tc->inflight_phashes[tc->inflight_count] = phash;
    tc->inflight_count++;
    return true;
}

static bool sbw_clear_inflight_locked(SbwThumbCache *tc, uint64_t key) {
    for (uint32_t i = 0; i < tc->inflight_count; i++) {
        if (tc->inflight_keys[i] == key) {
            tc->inflight_count--;
            tc->inflight_keys[i] = tc->inflight_keys[tc->inflight_count];
            tc->inflight_phashes[i] = tc->inflight_phashes[tc->inflight_count];
            return true;
        }
    }
    return false;
}

// Evicts least recently used slots until `need` bytes fit the slot cap and the byte budget.
// Evicted slots are cleared at once so a failed upload never leaves a dangling slot; the caller
// releases their textures (listed in `released`) after dropping the lock.
static uint32_t sbw_alloc_slot_locked(SbwThumbCache *tc, uint64_t key, uint32_t need,
                                      uint64_t *released, uint32_t *released_n) {
    const SbThumbUse *use = &tc->slots[0].use;
    *released_n = 0u;
    if (sb_tcache_release_on_hide(key)) {
        // A cancelled decode and its replacement can both land; keep one copy.
        for (uint32_t i = 0u; i < SBW_SLOT_CAP; i++) {
            if (tc->slots[i].used && tc->slots[i].key == key) {
                released[(*released_n)++] = (uint64_t)(i + 1u);
                tc->slots[i] = (SbwSlot){ 0 };
            }
        }
    }
    uint32_t victim;
    while ((victim = sb_tcache_victim(use, sizeof(SbwSlot), SBW_SLOT_CAP, need, SB_TCACHE_BUDGET_BYTES)) < SBW_SLOT_CAP) {
        released[(*released_n)++] = (uint64_t)(victim + 1u);
        tc->slots[victim] = (SbwSlot){ 0 };
    }
    return sb_tcache_free_slot(use, sizeof(SbwSlot), SBW_SLOT_CAP);
}

extern uint64_t blood_ui_image(uint64_t host, uint64_t image, const uint8_t *rgba, uint64_t rgba_len, uint64_t w, uint64_t h);
extern uint64_t blood_ui_image_release(uint64_t host, uint64_t image);
extern float blood_ui_ui_scale(uint64_t host);

static void sbw_thumbs_drain(SbwThumbCache *tc) {
    for (;;) {
        SbwReady rt;
        memset(&rt, 0, sizeof(rt));
        AcquireSRWLockExclusive(&tc->lock);
        if (tc->ready_count == 0u) { ReleaseSRWLockExclusive(&tc->lock); break; }
        rt = tc->ready[--tc->ready_count];
        tc->ready[tc->ready_count].rgba = NULL;
        uint64_t host = tc->host;
        if (!rt.rgba || rt.dims.w == 0u || rt.dims.h == 0u || rt.host != host || host == 0u) {
            ReleaseSRWLockExclusive(&tc->lock);
            free(rt.rgba);
            continue;
        }
        uint32_t need = sb_tcache_bytes(rt.dims.w, rt.dims.h);
        uint64_t released[SBW_SLOT_CAP];
        uint32_t released_n = 0u;
        uint32_t ix = sbw_alloc_slot_locked(tc, rt.key, need, released, &released_n);
        ReleaseSRWLockExclusive(&tc->lock);

        for (uint32_t i = 0u; i < released_n; i++) (void)blood_ui_image_release(host, released[i]);
        bool uploaded = false;
        if (ix < SBW_SLOT_CAP) {
            uint64_t got = blood_ui_image(host, (uint64_t)(ix + 1u), rt.rgba, (uint64_t)need, rt.dims.w, rt.dims.h);
            uploaded = got != 0u;
        }
        free(rt.rgba);
        if (uploaded) {
            AcquireSRWLockExclusive(&tc->lock);
            tc->slots[ix].used = true;
            tc->slots[ix].key = rt.key;
            tc->slots[ix].path_hash = rt.path_hash;
            tc->slots[ix].use.lru = ++tc->lru_clock;
            tc->slots[ix].use.bytes = need;
            tc->slots[ix].w = rt.dims.logical_w;
            tc->slots[ix].h = rt.dims.logical_h;
            ReleaseSRWLockExclusive(&tc->lock);
        }
    }
}

static float sbw_thumb_scale(uint64_t host) {
    float sc = blood_ui_ui_scale(host);
    if (!(sc > 0.0f)) sc = 1.0f;
    HWND hwnd = (HWND)ui_win_hwnd_for_host(host);
    UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 0u;
    float bs = dpi >= 48u ? (float)dpi / 96.0f : 1.0f;
    return sc * bs;
}

// Headless hosts have no HWND to read DPI from and render at 2x (libs/ui/win/shell_win.c).
static float sbw_preview_scale(uint64_t host, float sc) {
    return ui_win_hwnd_for_host(host) ? sc : sc * 2.0f;
}

static bool sbw_decode_thumb(uint64_t kind, const uint8_t *spec, uint32_t spec_len,
                             uint16_t req_pw, uint16_t req_ph, uint16_t rad_milli, float scale,
                             uint8_t **out_rgba, SbwThumbDims *out) {
    if (!spec || spec_len == 0u || kind == SWITCHBLADE_THUMB_FAVICON) return false;
    wchar_t *w = sbw_spec_wide(spec, spec_len);
    if (!w) return false;
    uint8_t *src = NULL;
    uint32_t sw = 0, sh = 0;
    uint32_t mx = req_pw > req_ph ? req_pw : req_ph;
    uint32_t limit = (kind == SWITCHBLADE_THUMB_PREVIEW) ? 1536u
                   : (kind == SWITCHBLADE_THUMB_CARD) ? (mx * 2u < 256u ? 256u : (mx * 2u > 1024u ? 1024u : mx * 2u))
                   : 128u;
    bool is_img = sbw_wide_is_image(w);
    if (is_img) {
        size_t mem_len = 0u;
        uint8_t *mem = sb_clip_blob_copy((const char *)spec, (size_t)spec_len, &mem_len);
        if (mem) {
            src = sbw_wic_decode_source(NULL, mem, mem_len, limit, &sw, &sh);
            sb_clip_blob_wipe(mem, mem_len);
            free(mem);
        } else {
            // Match thumb_mac.m: missing image/GIF paths yield no thumbnail so callers draw their
            // placeholder instead of an upscaled SHGFI_USEFILEATTRIBUTES shell association icon.
            if (GetFileAttributesW(w) == INVALID_FILE_ATTRIBUTES) {
                free(w);
                return false;
            }
            src = sbw_wic_decode_wide(w, limit, &sw, &sh);
        }
    }
    if (!src) {
        uint32_t want = (kind == SWITCHBLADE_THUMB_PREVIEW) ? 1024u : (mx > 512u ? 512u : mx);
        if (want < 128u) want = 128u;
        // For image files, keep SIIGBF_THUMBNAILONLY so an undecodable/empty file (e.g. a failed
        // link-preview OG download) never renders as a stretched generic Photos association icon.
        if (!sbw_missing_app_bundle(w)) (void)sbw_shell_image_wide_ex(w, false, is_img, false, want, want, &src, &sw, &sh);
        if (!src && !is_img) (void)sbw_icon_fallback_rgba(spec, spec_len, w, want, want, &src, &sw, &sh);
    }
    free(w);
    if (!src || sw == 0u || sh == 0u) { free(src); return false; }

    // Match thumb_mac.m: THUMB_PREVIEW reports the decoded size up to 1536 px so
    // materialize_host_media fits it cleanly, while its texture holds only the drawn pixels.
    uint16_t pw = req_pw, ph = req_ph;
    SbPreviewPlan plan = { 0, 0, 0, 0, 0.0 };
    if (kind == SWITCHBLADE_THUMB_PREVIEW) {
        plan = sb_tcache_preview_plan(sw, sh, req_pw, req_ph, rad_milli, scale);
        pw = plan.tex_w;
        ph = plan.tex_h;
    }
    if (pw == 0u || ph == 0u) { free(src); return false; }

    uint8_t *dst = (uint8_t *)calloc((size_t)pw * (size_t)ph, 4u);
    if (!dst) { free(src); return false; }
    double radius = 0.0;
    bool rim = false;
    int mode = 1; // cover
    if (kind == SWITCHBLADE_THUMB_MINI) {
        radius = (double)pw * 0.27;
        rim = true;
    } else if (kind == SWITCHBLADE_THUMB_CARD) {
        double r_pt = rad_milli > 0u ? (double)rad_milli / 16.0 : 8.0;
        radius = fmin(r_pt * (double)scale, (double)fmin(pw, ph) * 0.5);
    } else {
        radius = plan.radius;
        // Stretch over the sub-pixel rounding of a resampled texture so no edge turns translucent.
        mode = (pw == sw && ph == sh) ? 0 : 2;
    }
    sbw_blit(src, sw, sh, dst, pw, ph, mode, radius, rim);
    free(src);
    bool preview = (kind == SWITCHBLADE_THUMB_PREVIEW);
    *out_rgba = dst;
    out->w = pw;
    out->h = ph;
    out->logical_w = preview ? plan.logical_w : pw;
    out->logical_h = preview ? plan.logical_h : ph;
    return true;
}

#ifdef ICONS_WIN_TEST_HOOKS
bool sbw_test_decode_thumb(uint64_t kind, const uint8_t *spec, uint32_t spec_len,
                           uint16_t req_pw, uint16_t req_ph,
                           uint8_t **out_rgba, uint16_t *out_w, uint16_t *out_h) {
    SbwThumbDims d = { 0, 0, 0, 0 };
    if (!sbw_decode_thumb(kind, spec, spec_len, req_pw, req_ph, 0u, 1.0f, out_rgba, &d)) return false;
    *out_w = d.w;
    *out_h = d.h;
    return true;
}
#endif

static bool sbw_decode_job(const SbwJob *job, uint8_t **out_rgba, SbwThumbDims *out) {
    return sbw_decode_thumb(job->kind, job->spec, job->spec_len, job->pw, job->ph, job->rad, job->scale,
                            out_rgba, out);
}

static bool sbw_is_inflight_locked(const SbwThumbCache *tc, uint64_t key) {
    for (uint32_t i = 0; i < tc->inflight_count; i++) {
        if (tc->inflight_keys[i] == key) return true;
    }
    return false;
}

static DWORD WINAPI sbw_thumb_worker(LPVOID param) {
    SbwThumbCache *tc = (SbwThumbCache *)param;
    // Persistent STA with message pumping so shell thumbnail providers never deadlock or churn COM.
    HRESULT chr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    bool uninit = (chr == S_OK || chr == S_FALSE);
    if (uninit) sbw_wic_thread_enable_cache();
    for (;;) {
        if (InterlockedCompareExchange(&tc->shutdown, 0, 0) != 0) break;
        SbwJob job;
        memset(&job, 0, sizeof(job));
        bool have = false;
        bool wanted = true;
        AcquireSRWLockExclusive(&tc->lock);
        if (!tc->shutdown && tc->job_count > 0u) {
            job = tc->jobs[tc->job_head];
            tc->job_head = (tc->job_head + 1u) % SBW_JOB_CAP;
            tc->job_count--;
            have = true;
            // Skip previews and cards cancelled (e.g. by hiding the panel) while still queued.
            if (sb_tcache_release_on_hide(job.key)) wanted = sbw_is_inflight_locked(tc, job.key);
        }
        ReleaseSRWLockExclusive(&tc->lock);

        if (!have) {
            if (tc->shutdown) break;
            DWORD wr = tc->wake_event
                ? MsgWaitForMultipleObjectsEx(1u, &tc->wake_event, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE)
                : WAIT_FAILED;
            if (wr == WAIT_OBJECT_0 + 1u) {
                MSG msg;
                while (PeekMessageW(&msg, NULL, 0u, 0u, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            } else if (wr == WAIT_FAILED) {
                Sleep(10u);
            }
            continue;
        }

        if (!wanted) {
            free(job.spec);
            continue;
        }

        uint8_t *rgba = NULL;
        SbwThumbDims dims = { job.pw, job.ph, job.pw, job.ph };
        bool ok = sbw_decode_job(&job, &rgba, &dims);

        AcquireSRWLockExclusive(&tc->lock);
        bool was_inflight = sbw_clear_inflight_locked(tc, job.key);
        bool wake = false;
        bool dropped = !was_inflight && sb_tcache_release_on_hide(job.key);
        if (!tc->shutdown && !dropped && ok && rgba && tc->ready_count < SBW_READY_CAP) {
            tc->ready[tc->ready_count].key = job.key;
            tc->ready[tc->ready_count].path_hash = job.path_hash;
            tc->ready[tc->ready_count].host = job.host;
            tc->ready[tc->ready_count].dims = dims;
            tc->ready[tc->ready_count].rgba = rgba;
            tc->ready_count++;
            rgba = NULL;
            wake = true;
        } else if (!ok && !tc->shutdown && was_inflight) {
            sbw_icon_failed_add(&tc->failed, job.key, job.path_hash);
        }
        ReleaseSRWLockExclusive(&tc->lock);
        free(rgba);
        free(job.spec);
        if (wake && job.host != 0u) {
            (void)blood_ui_post_event(job.host, SWITCHBLADE_EV_TICK, 0u, SWITCHBLADE_TICK_ANIMATION, 0);
        }
    }
    sbw_wic_thread_release();
    if (uninit) CoUninitialize();
    return 0u;
}

static void sbw_thumbs_make_host(SbwThumbCache *tc, uint64_t host) {
    bool changed = false;
    AcquireSRWLockExclusive(&tc->lock);
    if (tc->host != host) {
        for (uint32_t i = 0; i < SBW_SLOT_CAP; i++) tc->slots[i] = (SbwSlot){ 0 };
        tc->host = host;
        sbw_icon_failed_clear(&tc->failed);
        tc->inflight_count = 0u;
        changed = true;
    }
    ReleaseSRWLockExclusive(&tc->lock);
    if (changed) sbw_fav_reset(&g_fav);
}

static bool sbw_enqueue(SbwThumbCache *tc, const SbwJob *job) {
    bool ok = false;
    AcquireSRWLockExclusive(&tc->lock);
    if (!tc->shutdown && tc->job_count < SBW_JOB_CAP) {
        uint32_t slot = (tc->job_head + tc->job_count) % SBW_JOB_CAP;
        tc->jobs[slot] = *job;
        tc->job_count++;
        if (!tc->thread_started) {
            tc->thread = CreateThread(NULL, 0u, sbw_thumb_worker, tc, 0u, NULL);
            tc->thread_started = tc->thread != NULL;
            if (!tc->thread_started) {
                tc->job_count--;
                memset(&tc->jobs[slot], 0, sizeof(tc->jobs[slot]));
            }
        }
        ok = tc->thread_started;
    }
    ReleaseSRWLockExclusive(&tc->lock);
    if (ok && tc->wake_event) SetEvent(tc->wake_event);
    return ok;
}

uint64_t switchblade_mac_resolve_thumb(
    uint64_t host, uint64_t kind, const uint8_t *spec, uint64_t spec_len,
    uint64_t w_pt_milli, uint64_t h_pt_milli, uint64_t radius_milli
) {
    if (host == 0u || !spec || spec_len == 0u || spec_len > SBW_MAX_SPEC) return 0u;
    if (kind != SWITCHBLADE_THUMB_MINI && kind != SWITCHBLADE_THUMB_FAVICON &&
        kind != SWITCHBLADE_THUMB_CARD && kind != SWITCHBLADE_THUMB_PREVIEW) return 0u;
    SbwThumbCache *tc = sbw_thumbs();
    sbw_thumbs_make_host(tc, host);
    sbw_thumbs_drain(tc);

    float sc = sbw_thumb_scale(host);
    if (!(sc >= 1.0f)) sc = 1.0f;
    float w_pt = (float)w_pt_milli / 16.0f;
    float h_pt = (float)h_pt_milli / 16.0f;
    uint16_t pw = 64u, ph = 64u, rad_key = (uint16_t)(radius_milli > 65535u ? 65535u : radius_milli);
    if (kind == SWITCHBLADE_THUMB_MINI || kind == SWITCHBLADE_THUMB_FAVICON) {
        pw = 64u; ph = 64u; rad_key = 0u;
    } else if (kind == SWITCHBLADE_THUMB_CARD) {
        int rw = (int)roundf(w_pt * sc), rh = (int)roundf(h_pt * sc);
        if (rw < 8) rw = 8;
        if (rh < 8) rh = 8;
        int mx = rw > rh ? rw : rh;
        if (mx > 512) {
            float k = 512.0f / (float)mx;
            rw = (int)fmaxf(8.0f, roundf((float)rw * k));
            rh = (int)fmaxf(8.0f, roundf((float)rh * k));
        }
        pw = (uint16_t)rw; ph = (uint16_t)rh;
    } else {
        pw = (uint16_t)fmaxf(16.0f, fminf(4096.0f, roundf(w_pt)));
        ph = (uint16_t)fmaxf(16.0f, fminf(4096.0f, roundf(h_pt)));
        sc = sbw_preview_scale(host, sc);
    }
    uint64_t phash = (kind == SWITCHBLADE_THUMB_FAVICON) ? 0uLL : sbw_fnv1a_path(spec, spec_len);
    uint64_t key = sb_tcache_tag_key(sbw_thumb_key(kind, pw, ph, rad_key, spec, spec_len), kind, sc);
    AcquireSRWLockExclusive(&tc->lock);
    for (uint32_t i = 0; i < SBW_SLOT_CAP; i++) {
        if (tc->slots[i].used && tc->slots[i].key == key) {
            uint64_t packed = (uint64_t)(i + 1u) | ((uint64_t)tc->slots[i].w << 32) | ((uint64_t)tc->slots[i].h << 48);
            tc->slots[i].use.lru = ++tc->lru_clock;
            ReleaseSRWLockExclusive(&tc->lock);
            return packed;
        }
    }
    if (kind == SWITCHBLADE_THUMB_FAVICON) {
        bool in_ready = false;
        for (uint32_t i = 0u; i < tc->ready_count; i++) {
            if (tc->ready[i].key == key && tc->ready[i].host == host) { in_ready = true; break; }
        }
        ReleaseSRWLockExclusive(&tc->lock);
        if (!in_ready && !sbw_fav_no_network(host)) {
            sbw_fav_request(&g_fav, host, key, pw, ph, spec, (uint32_t)spec_len);
        }
        return 0u;
    }
    if (sbw_icon_failed_contains(&tc->failed, key)) { ReleaseSRWLockExclusive(&tc->lock); return 0u; }
    bool queued = sbw_mark_inflight_locked(tc, key, phash);
    ReleaseSRWLockExclusive(&tc->lock);
    if (!queued) return 0u;

    SbwJob job;
    memset(&job, 0, sizeof(job));
    job.key = key;
    job.path_hash = phash;
    job.host = host;
    job.kind = kind;
    job.pw = pw;
    job.ph = ph;
    job.rad = rad_key;
    job.scale = sc;
    job.spec_len = (uint32_t)spec_len;
    job.spec = (uint8_t *)malloc((size_t)spec_len);
    if (!job.spec) {
        AcquireSRWLockExclusive(&tc->lock);
        (void)sbw_clear_inflight_locked(tc, key);
        ReleaseSRWLockExclusive(&tc->lock);
        return 0u;
    }
    memcpy(job.spec, spec, (size_t)spec_len);
    if (!sbw_enqueue(tc, &job)) {
        free(job.spec);
        AcquireSRWLockExclusive(&tc->lock);
        (void)sbw_clear_inflight_locked(tc, key);
        ReleaseSRWLockExclusive(&tc->lock);
        return 0u;
    }
    return 0u;
}

uint64_t switchblade_mac_evict_thumb(uint64_t host, const uint8_t *path, uint64_t path_len) {
    (void)host;
    SbwThumbCache *tc = sbw_thumbs();
    uint64_t released[SBW_SLOT_CAP];
    uint32_t released_n = 0u;
    bool all = (!path || path_len == 0u);
    uint64_t phash = all ? 0u : sbw_fnv1a_path(path, path_len);
    AcquireSRWLockExclusive(&tc->lock);
    for (uint32_t i = 0; i < SBW_SLOT_CAP; i++) {
        if (tc->slots[i].used && (all || tc->slots[i].path_hash == phash)) {
            released[released_n++] = (uint64_t)(i + 1u);
            tc->slots[i] = (SbwSlot){ 0 };
        }
    }
    for (uint32_t i = 0; i < tc->ready_count;) {
        if (all || tc->ready[i].path_hash == phash) {
            free(tc->ready[i].rgba);
            tc->ready_count--;
            tc->ready[i] = tc->ready[tc->ready_count];
            tc->ready[tc->ready_count].rgba = NULL;
        } else {
            i++;
        }
    }
    for (uint32_t i = 0; i < tc->inflight_count;) {
        if (all || tc->inflight_phashes[i] == phash) {
            tc->inflight_count--;
            tc->inflight_keys[i] = tc->inflight_keys[tc->inflight_count];
            tc->inflight_phashes[i] = tc->inflight_phashes[tc->inflight_count];
        } else {
            i++;
        }
    }
    if (all) sbw_icon_failed_clear(&tc->failed);
    else sbw_icon_failed_evict_hash(&tc->failed, phash, phash);
    uint64_t host_now = tc->host;
    ReleaseSRWLockExclusive(&tc->lock);
    if (all) sbw_fav_reset(&g_fav);
    if (host_now != 0u) {
        for (uint32_t i = 0; i < released_n; i++) (void)blood_ui_image_release(host_now, released[i]);
    }
    return released_n;
}

// Drops cached, ready and in-flight previews and cards when the panel hides. Row icons stay warm.
// Later requests decode normally: the next summon resolves its first frame before the panel shows.
void switchblade_win_thumbs_release_previews(void) {
    SbwThumbCache *tc = sbw_thumbs();
    uint64_t released[SBW_SLOT_CAP];
    uint32_t released_n = 0u;
    AcquireSRWLockExclusive(&tc->lock);
    for (uint32_t i = 0; i < SBW_SLOT_CAP; i++) {
        if (tc->slots[i].used && sb_tcache_release_on_hide(tc->slots[i].key)) {
            released[released_n++] = (uint64_t)(i + 1u);
            tc->slots[i] = (SbwSlot){ 0 };
        }
    }
    for (uint32_t i = 0; i < tc->ready_count;) {
        if (sb_tcache_release_on_hide(tc->ready[i].key)) {
            free(tc->ready[i].rgba);
            tc->ready_count--;
            tc->ready[i] = tc->ready[tc->ready_count];
            tc->ready[tc->ready_count].rgba = NULL;
        } else {
            i++;
        }
    }
    for (uint32_t i = 0; i < tc->inflight_count;) {
        if (sb_tcache_release_on_hide(tc->inflight_keys[i])) (void)sbw_clear_inflight_locked(tc, tc->inflight_keys[i]);
        else i++;
    }
    uint64_t host_now = tc->host;
    ReleaseSRWLockExclusive(&tc->lock);
    if (host_now != 0u) {
        for (uint32_t i = 0; i < released_n; i++) (void)blood_ui_image_release(host_now, released[i]);
    }
}

// Optional explicit teardown for the host integration lane (safe to call once at shutdown).
void switchblade_win_icons_shutdown(void) {
    SbwThumbCache *tc = sbw_thumbs();
    InterlockedExchange(&tc->shutdown, 1);
    sbw_fav_shutdown(&g_fav);
    if (tc->wake_event) SetEvent(tc->wake_event);
    HANDLE th = NULL;
    AcquireSRWLockExclusive(&tc->lock);
    th = tc->thread;
    while (tc->job_count > 0u) {
        free(tc->jobs[tc->job_head].spec);
        tc->jobs[tc->job_head].spec = NULL;
        tc->job_head = (tc->job_head + 1u) % SBW_JOB_CAP;
        tc->job_count--;
    }
    for (uint32_t i = 0u; i < tc->ready_count; i++) {
        free(tc->ready[i].rgba);
        tc->ready[i].rgba = NULL;
    }
    tc->ready_count = 0u;
    ReleaseSRWLockExclusive(&tc->lock);
    if (th) {
        if (WaitForSingleObject(th, 2000u) == WAIT_OBJECT_0) {
            CloseHandle(th);
            AcquireSRWLockExclusive(&tc->lock);
            tc->thread = NULL;
            tc->thread_started = false;
            ReleaseSRWLockExclusive(&tc->lock);
        }
    }
}

// ----------------------------------------------------------------------------
// Icon atlas (drop-in gui2_linux_icon_* from icon_linux.c)
// ----------------------------------------------------------------------------

typedef struct {
    uint64_t key;
    uint64_t src_hash;
    uint16_t u0, v0;
    uint16_t w, h;
    bool used;
    bool evicted;
} IconEntry;

typedef struct SbwIconAsync SbwIconAsync;

struct Gui2LinuxIcon {
    IconEntry map[SBW_MAP_CAP];
    uint8_t *atlas;
    uint32_t dim;
    uint32_t pen_x, pen_y, shelf_h;
    SbwDirtyRect dirty;
    bool reset_pending;
    bool grow_pending;
    bool async_enabled;
    LONG theme_gen;
    uint64_t async_host;
    SbwIconAsync *async;
};

// float32 -> IEEE binary16 via integer math (avoids compiler-rt __truncsfhf2 on MSVC ABI).
static uint16_t sbw_f16_bits(float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, 4u);
    uint32_t sign = (u >> 16) & 0x8000u;
    uint32_t ex = (u >> 23) & 0xFFu;
    uint32_t mant = u & 0x7FFFFFu;
    if (ex == 0xFFu) return (uint16_t)(sign | 0x7C00u | (mant ? 0x0200u : 0u));
    int32_t ne = (int32_t)ex - 127 + 15;
    if (ne >= 31) return (uint16_t)(sign | 0x7C00u);
    if (ne <= 0) {
        if (ne < -10) return (uint16_t)sign;
        mant |= 0x800000u;
        uint32_t shift = (uint32_t)(14 - ne);
        uint32_t round_bit = 1u << (shift - 1u);
        return (uint16_t)(sign | ((mant + round_bit) >> shift));
    }
    uint32_t h = sign | ((uint32_t)ne << 10) | (mant >> 13);
    if ((mant & 0x1000u) != 0u && ((mant & 0x0FFFu) != 0u || (h & 1u) != 0u)) h++;
    return (uint16_t)h;
}

static blood_f16x2 sbw_f16x2(float a, float b) {
    uint16_t bits[2];
    bits[0] = sbw_f16_bits(a);
    bits[1] = sbw_f16_bits(b);
    blood_f16x2 out;
    memcpy(&out, bits, sizeof(out));
    return out;
}

static blood_f16x4 sbw_f16x4(float a, float b, float c, float d) {
    uint16_t bits[4];
    bits[0] = sbw_f16_bits(a);
    bits[1] = sbw_f16_bits(b);
    bits[2] = sbw_f16_bits(c);
    bits[3] = sbw_f16_bits(d);
    blood_f16x4 out;
    memcpy(&out, bits, sizeof(out));
    return out;
}

static float sbw_srgb_to_linear(uint8_t c) {
    float x = (float)c / 255.0f;
    return (x <= 0.04045f) ? (x / 12.92f) : powf((x + 0.055f) / 1.055f, 2.4f);
}

static blood_f16x4 sbw_rgba8_to_p3_premul(const uint8_t rgba[4]) {
    float sr = sbw_srgb_to_linear(rgba[0]);
    float sg = sbw_srgb_to_linear(rgba[1]);
    float sb = sbw_srgb_to_linear(rgba[2]);
    float a = (float)rgba[3] / 255.0f;
    float pr = 0.8224620f * sr + 0.1775380f * sg;
    float pg = 0.0331942f * sr + 0.9668058f * sg;
    float pb = 0.0170826f * sr + 0.0723974f * sg + 0.9105199f * sb;
    return sbw_f16x4(pr * a, pg * a, pb * a, a);
}

static void sbw_draw_tile(uint8_t *dst, uint32_t w, uint32_t h, const char *name, uint32_t nlen) {
    sbwart_generic_tile(dst, w, h, name, nlen);
}

// Request at least SBW_MAX_ICON_PX so SBW_FIT_APP_ICON downsamples once from a
// full-size icon instead of shrinking an already-scaled small shell bitmap.
static uint32_t sbw_icon_source_dim(uint32_t dim) {
    return dim < SBW_MAX_ICON_PX ? SBW_MAX_ICON_PX : dim;
}

#ifdef ICONS_WIN_TEST_HOOKS
// Uploads a synthetic w x h entry through the normal drain path; returns total cached bytes.
uint64_t sbw_test_thumb_insert(uint64_t host, uint64_t n, uint16_t w, uint16_t h) {
    SbwThumbCache *tc = sbw_thumbs();
    sbw_thumbs_make_host(tc, host);
    uint8_t *rgba = (uint8_t *)calloc((size_t)w * (size_t)h, 4u);
    if (!rgba) return 0u;
    AcquireSRWLockExclusive(&tc->lock);
    SbwReady *rt = &tc->ready[tc->ready_count++];
    rt->key = sb_tcache_tag_key(n, SWITCHBLADE_THUMB_PREVIEW, 1.0f);
    rt->path_hash = n;
    rt->host = host;
    rt->dims = (SbwThumbDims){ w, h, w, h };
    rt->rgba = rgba;
    ReleaseSRWLockExclusive(&tc->lock);
    sbw_thumbs_drain(tc);
    AcquireSRWLockExclusive(&tc->lock);
    uint64_t used = sb_tcache_used_bytes(&tc->slots[0].use, sizeof(SbwSlot), SBW_SLOT_CAP);
    ReleaseSRWLockExclusive(&tc->lock);
    return used;
}
void sbw_test_normalize_hbitmap_alpha(uint8_t *px, size_t n) {
    sbw_normalize_hbitmap_alpha(px, n);
}
bool sbw_test_hbitmap_to_rgba(HBITMAP hbm, uint8_t **out, uint32_t *ow, uint32_t *oh) {
    return sbw_hbitmap_to_rgba(hbm, out, ow, oh);
}
uint32_t sbw_test_icon_source_dim(uint32_t dim) {
    return sbw_icon_source_dim(dim);
}
void sbw_test_blit_app_icon(const uint8_t *src, uint32_t sw, uint32_t sh,
                            uint8_t *dst, uint32_t dw, uint32_t dh) {
    sbw_blit(src, sw, sh, dst, dw, dh, SBW_FIT_APP_ICON, 0.0, false);
}
void sbw_test_thumb_mark_failed(uint64_t kind, uint32_t pw, uint32_t ph, uint32_t rad,
                                const uint8_t *path, uint64_t len) {
    SbwThumbCache *tc = sbw_thumbs();
    uint64_t phash = sbw_fnv1a_path(path, len);
    uint64_t key = sb_tcache_tag_key(sbw_thumb_key(kind, pw, ph, rad, path, len), kind, 1.0f);
    AcquireSRWLockExclusive(&tc->lock);
    sbw_icon_failed_add(&tc->failed, key, phash);
    ReleaseSRWLockExclusive(&tc->lock);
}
bool sbw_test_thumb_is_failed(uint64_t kind, uint32_t pw, uint32_t ph, uint32_t rad,
                              const uint8_t *path, uint64_t len) {
    SbwThumbCache *tc = sbw_thumbs();
    uint64_t key = sb_tcache_tag_key(sbw_thumb_key(kind, pw, ph, rad, path, len), kind, 1.0f);
    AcquireSRWLockExclusive(&tc->lock);
    bool failed = sbw_icon_failed_contains(&tc->failed, key);
    ReleaseSRWLockExclusive(&tc->lock);
    return failed;
}
#endif

static void sbw_draw_folder(uint8_t *dst, uint32_t w, uint32_t h) {
    uint8_t *src = NULL;
    uint32_t sw = 0u, sh = 0u;
    if (sbw_stock_icon_rgba(SIID_FOLDER, sbw_icon_source_dim(w), sbw_icon_source_dim(h),
                            &src, &sw, &sh) && src) {
        sbw_blit(src, sw, sh, dst, w, h, SBW_FIT_APP_ICON, 0.0, false);
        free(src);
        return;
    }
    sbwart_draw_folder(w, h, dst);
}

static void sbw_force_white_rgb(uint8_t *rgba, uint32_t w, uint32_t h) {
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0u; i < n; i++) {
        rgba[i * 4u + 0u] = 255u;
        rgba[i * 4u + 1u] = 255u;
        rgba[i * 4u + 2u] = 255u;
    }
}

// Bleed RGB from adjacent visible pixels into transparent (a == 0) pixels so bilinear sampling
// at fractional DPI never pulls in (0, 0, 0) dark fringes.
static void sbw_bleed_transparent_rgb(uint8_t *rgba, uint32_t w, uint32_t h) {
    for (uint32_t y = 0u; y < h; y++) {
        for (uint32_t x = 0u; x < w; x++) {
            uint8_t *p = rgba + ((size_t)y * w + x) * 4u;
            if (p[3] != 0u) continue;
            uint32_t sr = 0u, sg = 0u, sb = 0u, cnt = 0u;
            static const int dx[4] = { -1, 1, 0, 0 };
            static const int dy[4] = { 0, 0, -1, 1 };
            for (int k = 0; k < 4; k++) {
                int nx = (int)x + dx[k], ny = (int)y + dy[k];
                if (nx < 0 || ny < 0 || (uint32_t)nx >= w || (uint32_t)ny >= h) continue;
                const uint8_t *q = rgba + ((size_t)ny * w + (size_t)nx) * 4u;
                if (q[3] > 0u) { sr += q[0]; sg += q[1]; sb += q[2]; cnt++; }
            }
            if (cnt > 0u) {
                p[0] = (uint8_t)(sr / cnt);
                p[1] = (uint8_t)(sg / cnt);
                p[2] = (uint8_t)(sb / cnt);
            }
        }
    }
}

static bool sbw_render_icon_kind(uint8_t kind, uint8_t weight, const uint8_t *str, uint32_t slen,
                                 uint32_t pw, uint32_t ph, uint32_t size_milli, float scale,
                                 uint8_t *dst) {
    char name[512];
    uint32_t cn = slen < (uint32_t)sizeof(name) - 1u ? slen : (uint32_t)sizeof(name) - 1u;
    if (str && cn > 0u) memcpy(name, str, cn);
    name[cn] = 0;

    if (kind == GUI2_ICON_FILE_PATH) {
        uint8_t *src = NULL;
        uint32_t sw = 0, sh = 0;
        // Single-pass downsample folding SBW_FIT_APP_ICON directly into sbw_blit.
        bool got = sbw_extract_icon_raw(str, slen, sbw_icon_source_dim(pw), sbw_icon_source_dim(ph),
                                        true, &src, &sw, &sh);
        if (got) {
            sbw_blit(src, sw, sh, dst, pw, ph, SBW_FIT_APP_ICON, 0.0, false);
            free(src);
        } else {
            sbw_draw_tile(dst, pw, ph, name, cn);
        }
        return true;
    }
    if (kind == GUI2_ICON_IMAGE_FILE || kind == GUI2_ICON_THUMB) {
        wchar_t *w = sbw_spec_wide(str, slen);
        if (!w) return false;
        uint8_t *src = NULL;
        uint32_t sw = 0, sh = 0;
        uint32_t mx = pw > ph ? pw : ph;
        uint32_t limit = mx * 2u;
        if (limit < 256u) limit = 256u;
        if (limit > 2048u) limit = 2048u;
        bool is_img = sbw_wide_is_image(w);
        if (is_img) {
            if (GetFileAttributesW(w) == INVALID_FILE_ATTRIBUTES) { free(w); return false; }
            src = sbw_wic_decode_wide(w, limit, &sw, &sh);
        }
        if (!src) (void)sbw_shell_image_wide_ex(w, false, is_img, false, pw, ph, &src, &sw, &sh);
        if (!src && !is_img) (void)sbw_icon_fallback_rgba(str, slen, w, pw, ph, &src, &sw, &sh);
        free(w);
        if (!src) return false;
        double radius = (kind == GUI2_ICON_THUMB && size_milli > 0u)
                            ? ((double)size_milli / 16.0) * (double)scale
                            : 0.0;
        sbw_blit(src, sw, sh, dst, pw, ph, 1, radius, false);
        free(src);
        return true;
    }
    if (kind == GUI2_ICON_FOLDER) {
        sbw_draw_folder(dst, pw, ph);
        return true;
    }
    if (kind == GUI2_ICON_SF_SYMBOL) {
        bool ok = false;
        if (cn == 16u && memcmp(name, "switchblade.mark", 16u) == 0) {
            sbw_dw_clear_mask(dst, pw, ph);
            sbwart_draw_brand_mark(pw, ph, dst);
            ok = true;
        } else if (cn > 3u && memcmp(name, "sb.", 3u) == 0) {
            ok = switchblade_draw_custom_icon(name, dst, pw, ph);
        } else if (sbwart_draw_vector_symbol(name, cn, pw, ph, dst)) {
            ok = true;
        } else {
            ok = sbw_glyph_symbol(name, cn, weight, pw, ph, dst);
        }
        if (ok) sbw_force_white_rgb(dst, pw, ph);
        return ok;
    }
    if (kind == GUI2_ICON_EMOJI) {
        if (sbw_dw_render_emoji(str, slen, pw, ph, dst)) return true;
        sbwart_draw_emoji_fallback(pw, ph, dst);
        return true;
    }
    if (kind == GUI2_ICON_PREWARM) {
        sbwart_draw_prewarm(pw, ph, dst);
        return true;
    }
    if (kind == GUI2_ICON_EXT) {
        sbwart_draw_extension(pw, ph, dst);
        return true;
    }
    if (kind == GUI2_ICON_FAVICON) {
        sbwart_draw_app(SBW_ART_BROWSER, (const char *)str, slen, pw, ph, dst);
        return true;
    }
    return false;
}

static bool sbw_kind_is_path(uint8_t base_kind) {
    return base_kind == GUI2_ICON_FILE_PATH || base_kind == GUI2_ICON_IMAGE_FILE ||
           base_kind == GUI2_ICON_THUMB || base_kind == GUI2_ICON_PREWARM;
}

static bool sbw_kind_is_async(uint8_t base_kind) {
    return base_kind == GUI2_ICON_FILE_PATH || base_kind == GUI2_ICON_IMAGE_FILE ||
           base_kind == GUI2_ICON_THUMB || base_kind == GUI2_ICON_FOLDER;
}

// ----------------------------------------------------------------------------
// Background STA worker for slow Shell/COM/WIC icon extraction
// ----------------------------------------------------------------------------

#define SBW_ICON_READY_CAP 128u

typedef struct SbwIconReady {
    uint64_t key;
    uint64_t src_hash;
    uint8_t *rgba;
    uint32_t w;
    uint32_t h;
} SbwIconReady;

struct SbwIconAsync {
    SRWLOCK          lock;
    HANDLE           wake_event;
    HANDLE           thread;
    bool             thread_started;
    bool             wake_pending;
    volatile LONG    shutdown;
    volatile LONG    refs; // 1 for owning atlas, +1 while worker thread runs
    uint64_t         host;
    uint64_t         gen;
    SbwIconQueue     queue;
    SbwIconReady     ready[SBW_ICON_READY_CAP];
    uint32_t         ready_count;
    SbwIconFailedSet failed;
};

static SbwIconAsync *sbw_icon_async_create(void) {
    SbwIconAsync *a = (SbwIconAsync *)calloc(1u, sizeof(SbwIconAsync));
    if (!a) return NULL;
    InitializeSRWLock(&a->lock);
    a->wake_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    a->refs = 1;
    a->gen = 1u;
    return a;
}

static void sbw_icon_async_release(SbwIconAsync *a) {
    if (!a) return;
    if (InterlockedDecrement(&a->refs) == 0) {
        if (a->wake_event) CloseHandle(a->wake_event);
        free(a);
    }
}

static DWORD WINAPI sbw_icon_worker(LPVOID param) {
    SbwIconAsync *a = (SbwIconAsync *)param;
    // Persistent STA with message pumping and a cached per-thread WIC factory so Shell
    // icon handlers never deadlock or churn COM/WIC on every extracted icon.
    HRESULT chr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    bool uninit = (chr == S_OK || chr == S_FALSE);
    if (uninit) sbw_wic_thread_enable_cache();

    for (;;) {
        if (InterlockedCompareExchange(&a->shutdown, 0, 0) != 0) break;
        SbwIconJob job;
        memset(&job, 0, sizeof(job));
        bool have = false;
        AcquireSRWLockExclusive(&a->lock);
        if (!a->shutdown) have = sbw_icon_queue_pop_newest(&a->queue, &job);
        ReleaseSRWLockExclusive(&a->lock);

        if (!have) {
            if (InterlockedCompareExchange(&a->shutdown, 0, 0) != 0) break;
            DWORD wr = a->wake_event
                ? MsgWaitForMultipleObjectsEx(1u, &a->wake_event, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE)
                : WAIT_FAILED;
            if (wr == WAIT_OBJECT_0 + 1u) {
                MSG msg;
                while (PeekMessageW(&msg, NULL, 0u, 0u, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            } else if (wr == WAIT_FAILED) {
                Sleep(10u);
            }
            continue;
        }

        uint8_t *canvas = (uint8_t *)calloc((size_t)job.px_w * (size_t)job.px_h, 4u);
        bool ok = false;
        if (canvas) {
            const uint8_t *spec = job.spec ? job.spec : (const uint8_t *)"";
            ok = sbw_render_icon_kind(job.kind, job.weight, spec, job.spec_len,
                                      job.px_w, job.px_h, job.size_milli, job.scale, canvas);
            if (ok) sbw_bleed_transparent_rgb(canvas, job.px_w, job.px_h);
        }

        uint64_t wake_host = 0u;
        AcquireSRWLockExclusive(&a->lock);
        bool keep = sbw_icon_queue_finish_active(&a->queue, job.key) && (job.gen == a->gen);
        if (!a->shutdown && keep) {
            if (ok && canvas) {
                if (a->ready_count < SBW_ICON_READY_CAP) {
                    a->ready[a->ready_count++] = (SbwIconReady){
                        .key = job.key,
                        .src_hash = job.src_hash,
                        .rgba = canvas,
                        .w = job.px_w,
                        .h = job.px_h,
                    };
                    canvas = NULL;
                    if (!a->wake_pending && a->host != 0u) {
                        a->wake_pending = true;
                        wake_host = a->host;
                    }
                }
            } else if (canvas && !ok) {
                sbw_icon_failed_add(&a->failed, job.key, job.src_hash);
            }
        }
        ReleaseSRWLockExclusive(&a->lock);

        free(canvas);
        free(job.spec);
        if (wake_host != 0u) {
            if (blood_ui_post_event(wake_host, SWITCHBLADE_EV_TICK, 0u, SWITCHBLADE_TICK_ANIMATION, 0) == 0u) {
                AcquireSRWLockExclusive(&a->lock);
                a->wake_pending = false;
                ReleaseSRWLockExclusive(&a->lock);
            }
        }
    }

    sbw_wic_thread_release();
    if (uninit) CoUninitialize();
    sbw_icon_async_release(a);
    return 0u;
}

static void sbw_icon_async_enqueue(
    SbwIconAsync *a, uint64_t key, uint64_t src_hash,
    uint8_t kind, uint8_t weight, uint16_t size_milli, float scale,
    const uint8_t *str, uint32_t slen, uint32_t px_w, uint32_t px_h
) {
    if (!a || slen > SBW_MAX_SPEC) return;
    SbwIconJob evicted;
    memset(&evicted, 0, sizeof(evicted));
    bool did_evict = false;
    bool wake = false;

    AcquireSRWLockExclusive(&a->lock);
    if (a->shutdown || sbw_icon_failed_contains(&a->failed, key)) {
        ReleaseSRWLockExclusive(&a->lock);
        return;
    }
    for (uint32_t i = 0u; i < a->ready_count; i++) {
        if (a->ready[i].key == key) {
            ReleaseSRWLockExclusive(&a->lock);
            return;
        }
    }
    if (sbw_icon_queue_touch(&a->queue, key)) {
        ReleaseSRWLockExclusive(&a->lock);
        return;
    }

    uint8_t *spec_copy = NULL;
    if (slen > 0u) {
        spec_copy = (uint8_t *)malloc((size_t)slen);
        if (!spec_copy) {
            ReleaseSRWLockExclusive(&a->lock);
            return;
        }
        memcpy(spec_copy, str, (size_t)slen);
    }
    SbwIconJob job = {
        .key = key,
        .src_hash = src_hash,
        .gen = a->gen,
        .spec = spec_copy,
        .spec_len = slen,
        .px_w = px_w,
        .px_h = px_h,
        .size_milli = size_milli,
        .kind = kind,
        .weight = weight,
        .scale = scale,
    };
    if (sbw_icon_queue_push(&a->queue, &job, &evicted, &did_evict) != SBW_ICON_PUSH_ADDED) {
        free(spec_copy);
    } else {
        if (!a->thread_started) {
            InterlockedIncrement(&a->refs);
            a->thread = CreateThread(NULL, 0u, sbw_icon_worker, a, 0u, NULL);
            if (a->thread) {
                a->thread_started = true;
            } else {
                InterlockedDecrement(&a->refs);
                SbwIconJob undo;
                if (sbw_icon_queue_pop_newest(&a->queue, &undo)) {
                    (void)sbw_icon_queue_finish_active(&a->queue, undo.key);
                    free(undo.spec);
                }
            }
        }
        wake = a->thread_started;
    }
    ReleaseSRWLockExclusive(&a->lock);

    if (did_evict) free(evicted.spec);
    if (wake && a->wake_event) SetEvent(a->wake_event);
}

static void sbw_icon_async_evict_hash(SbwIconAsync *a, uint64_t h1, uint64_t h2) {
    if (!a) return;
    SbwIconJob removed[SBW_ICON_JOB_CAP];
    uint32_t rn = 0u;
    AcquireSRWLockExclusive(&a->lock);
    rn = sbw_icon_queue_evict_hash(&a->queue, h1, h2, removed);
    uint32_t kept = 0u;
    for (uint32_t i = 0u; i < a->ready_count; i++) {
        if (a->ready[i].src_hash == h1 || a->ready[i].src_hash == h2) {
            free(a->ready[i].rgba);
            a->ready[i].rgba = NULL;
        } else {
            if (kept != i) a->ready[kept] = a->ready[i];
            kept++;
        }
    }
    a->ready_count = kept;
    sbw_icon_failed_evict_hash(&a->failed, h1, h2);
    ReleaseSRWLockExclusive(&a->lock);
    for (uint32_t i = 0u; i < rn; i++) free(removed[i].spec);
}

static void sbw_icon_async_invalidate_all(SbwIconAsync *a) {
    if (!a) return;
    AcquireSRWLockExclusive(&a->lock);
    a->gen++;
    if (a->queue.has_active) a->queue.active_evicted = true;
    SbwIconJob j;
    while (sbw_icon_queue_pop_oldest_raw(&a->queue, &j)) free(j.spec);
    for (uint32_t i = 0u; i < a->ready_count; i++) {
        free(a->ready[i].rgba);
        a->ready[i].rgba = NULL;
    }
    a->ready_count = 0u;
    a->wake_pending = false;
    sbw_icon_failed_clear(&a->failed);
    ReleaseSRWLockExclusive(&a->lock);
}

static void sbw_icon_async_destroy(SbwIconAsync *a) {
    if (!a) return;
    InterlockedExchange(&a->shutdown, 1);
    if (a->wake_event) SetEvent(a->wake_event);
    HANDLE th = NULL;
    AcquireSRWLockExclusive(&a->lock);
    a->host = 0u;
    th = a->thread;
    a->thread = NULL;
    SbwIconJob j;
    while (sbw_icon_queue_pop_oldest_raw(&a->queue, &j)) free(j.spec);
    for (uint32_t i = 0u; i < a->ready_count; i++) {
        free(a->ready[i].rgba);
        a->ready[i].rgba = NULL;
    }
    a->ready_count = 0u;
    ReleaseSRWLockExclusive(&a->lock);
    if (th) {
        (void)WaitForSingleObject(th, 2000u);
        CloseHandle(th);
    }
    sbw_icon_async_release(a);
}

static IconEntry *atlas_probe(Gui2LinuxIcon *ic, uint64_t key, uint32_t *out_victim_ix, bool *out_has_victim) {
    uint32_t hix = (uint32_t)((key * 11400714819323198485uLL) >> 53) & (SBW_MAP_CAP - 1u);
    bool has_victim = false;
    uint32_t victim_ix = 0u;
    for (uint32_t probe = 0u; probe < 48u; probe++) {
        uint32_t ix = (hix + probe) & (SBW_MAP_CAP - 1u);
        IconEntry *pe = &ic->map[ix];
        if (pe->used && !pe->evicted && pe->key == key) {
            if (out_has_victim) *out_has_victim = false;
            return pe;
        }
        if (!pe->used || pe->evicted) {
            if (!has_victim) { has_victim = true; victim_ix = ix; }
            if (!pe->used) break;
        }
    }
    if (out_victim_ix) *out_victim_ix = victim_ix;
    if (out_has_victim) *out_has_victim = has_victim;
    return NULL;
}

static void sbw_icon_atlas_mark_full(Gui2LinuxIcon *ic) {
    if (ic->dim < SBW_ATLAS_DIM) {
        if (!ic->grow_pending) {
            ic->grow_pending = true;
            if (ic->async_host != 0u) {
                (void)blood_ui_post_event(ic->async_host, SWITCHBLADE_EV_TICK, 0u,
                                          SWITCHBLADE_TICK_ANIMATION, 0);
            }
        }
    } else {
        ic->reset_pending = true;
    }
}

void gui2_linux_icon_invalidate_all(Gui2LinuxIcon *ic);

// Doubles the icon atlas up to SBW_ATLAS_DIM between frames, copying existing rows into the
// top-left corner so every cached IconEntry's pixel coordinates and 1px gutter stay valid.
static void sbw_icon_atlas_grow(Gui2LinuxIcon *ic) {
    ic->grow_pending = false;
    if (ic->dim >= SBW_ATLAS_DIM) {
        gui2_linux_icon_invalidate_all(ic);
        return;
    }
    uint32_t old_dim = ic->dim;
    uint32_t new_dim = old_dim * 2u;
    if (new_dim > SBW_ATLAS_DIM) new_dim = SBW_ATLAS_DIM;
    uint8_t *next = (uint8_t *)calloc((size_t)new_dim * new_dim * 4u, 1u);
    if (!next) {
        gui2_linux_icon_invalidate_all(ic);
        return;
    }
    size_t old_row = (size_t)old_dim * 4u;
    size_t new_row = (size_t)new_dim * 4u;
    for (uint32_t y = 0u; y < old_dim; y++) {
        memcpy(next + (size_t)y * new_row, ic->atlas + (size_t)y * old_row, old_row);
    }
    free(ic->atlas);
    ic->atlas = next;
    ic->dim = new_dim;
    sbw_dirty_mark_full(&ic->dirty, new_dim);
}

static IconEntry *atlas_insert_rgba(
    Gui2LinuxIcon *ic, uint64_t key, uint64_t src_hash,
    uint32_t px_w, uint32_t px_h, bool tintable, const uint8_t *canvas
) {
    uint32_t victim_ix = 0u;
    bool has_victim = false;
    IconEntry *existing = atlas_probe(ic, key, &victim_ix, &has_victim);
    if (existing) return existing;
    if (!has_victim) {
        ic->reset_pending = true;
        return NULL;
    }

    uint32_t dim = ic->dim;
    uint32_t px = ic->pen_x, py = ic->pen_y, shelf = ic->shelf_h;
    if (px + px_w + 2u >= dim) {
        px = 1u;
        py += shelf + 2u;
        shelf = 0u;
    }
    if (py + px_h + 2u >= dim) {
        sbw_icon_atlas_mark_full(ic);
        return NULL;
    }

    // Keep straight-alpha RGBA8 so libs/ui/win uploads it directly to R8G8B8A8_UNORM_SRGB
    // (image_fs premultiplies in linear space after sRGB decode).
    for (uint32_t y = 0u; y < px_h; y++) {
        const uint8_t *srow = canvas + (size_t)y * px_w * 4u;
        uint8_t *drow = ic->atlas + ((size_t)(py + y) * dim + px) * 4u;
        memcpy(drow, srow, (size_t)px_w * 4u);
    }
    bool wrote_gutter = tintable && px >= 1u && py >= 1u;
    if (wrote_gutter) {
        // Fill the 1px gutter ring with (255,255,255,0) to prevent dark bilinear fringes.
        for (uint32_t x = px - 1u; x <= px + px_w; x++) {
            uint8_t *top = ic->atlas + ((size_t)(py - 1u) * dim + x) * 4u;
            uint8_t *bot = ic->atlas + ((size_t)(py + px_h) * dim + x) * 4u;
            top[0] = top[1] = top[2] = 255u; top[3] = 0u;
            bot[0] = bot[1] = bot[2] = 255u; bot[3] = 0u;
        }
        for (uint32_t y = py; y < py + px_h; y++) {
            uint8_t *lft = ic->atlas + ((size_t)y * dim + (px - 1u)) * 4u;
            uint8_t *rgt = ic->atlas + ((size_t)y * dim + (px + px_w)) * 4u;
            lft[0] = lft[1] = lft[2] = 255u; lft[3] = 0u;
            rgt[0] = rgt[1] = rgt[2] = 255u; rgt[3] = 0u;
        }
    }

    IconEntry *e = &ic->map[victim_ix];
    e->key = key;
    e->used = true;
    e->evicted = false;
    e->src_hash = src_hash;
    e->u0 = (uint16_t)px;
    e->v0 = (uint16_t)py;
    e->w = (uint16_t)px_w;
    e->h = (uint16_t)px_h;
    ic->pen_x = px + px_w + 2u;
    ic->pen_y = py;
    ic->shelf_h = px_h > shelf ? px_h : shelf;
    sbw_dirty_mark_tile(&ic->dirty, dim, px, py, px_w, px_h, wrote_gutter);
    return e;
}

static void sbw_icon_async_drain(Gui2LinuxIcon *ic) {
    if (!ic || !ic->async) return;
    SbwIconAsync *a = ic->async;
    SbwIconReady batch[SBW_ICON_READY_CAP];
    uint32_t n = 0u;
    AcquireSRWLockExclusive(&a->lock);
    n = a->ready_count;
    if (n > 0u) {
        memcpy(batch, a->ready, (size_t)n * sizeof(SbwIconReady));
        a->ready_count = 0u;
    }
    a->wake_pending = false;
    ReleaseSRWLockExclusive(&a->lock);

    for (uint32_t i = 0u; i < n; i++) {
        if (!ic->reset_pending && batch[i].rgba) {
            if (!atlas_insert_rgba(ic, batch[i].key, batch[i].src_hash,
                                   batch[i].w, batch[i].h, false, batch[i].rgba) &&
                ic->grow_pending) {
                // Safe inside begin_frame before any lookup emits UVs for this frame.
                sbw_icon_atlas_grow(ic);
                (void)atlas_insert_rgba(ic, batch[i].key, batch[i].src_hash,
                                        batch[i].w, batch[i].h, false, batch[i].rgba);
            }
        }
        free(batch[i].rgba);
    }
}

static IconEntry *atlas_get_or_raster(
    Gui2LinuxIcon *ic, uint8_t base_kind, uint8_t weight, uint16_t size_milli, float scale,
    const uint8_t *str, uint32_t slen, uint32_t px_w, uint32_t px_h
) {
    if (px_w < 2u) px_w = 2u;
    if (px_h < 2u) px_h = 2u;
    if (base_kind == GUI2_ICON_THUMB) {
        uint32_t mx = px_w > px_h ? px_w : px_h;
        if (mx > 512u) {
            double sc = 512.0 / (double)mx;
            px_w = (uint32_t)fmax(8.0, round((double)px_w * sc));
            px_h = (uint32_t)fmax(8.0, round((double)px_h * sc));
        }
    } else {
        if (px_w > 256u) px_w = 256u;
        if (px_h > 256u) px_h = 256u;
    }

    bool is_path = sbw_kind_is_path(base_kind);
    uint64_t sh = is_path ? sbw_fnv1a_path(str, slen) : sbw_fnv1a(str, slen);
    uint64_t key = sh ^ ((uint64_t)base_kind << 56) ^ ((uint64_t)weight << 48) ^
                   ((uint64_t)size_milli << 32) ^ ((uint64_t)px_w << 16) ^ (uint64_t)px_h;
    if (is_path && sbw_spec_is_store_app_utf8(str, (size_t)slen)) {
        key = sbw_icon_key_with_theme(key, true, sbw_is_light_theme());
    }

    bool has_victim = false;
    IconEntry *hit = atlas_probe(ic, key, NULL, &has_victim);
    if (hit) return hit;
    if (!has_victim) {
        ic->reset_pending = true;
        return NULL;
    }

    uint32_t px = ic->pen_x, py = ic->pen_y, shelf = ic->shelf_h;
    if (px + px_w + 2u >= ic->dim) {
        py += shelf + 2u;
    }
    if (py + px_h + 2u >= ic->dim) {
        sbw_icon_atlas_mark_full(ic);
        return NULL;
    }

    if (ic->async_enabled && ic->async && sbw_kind_is_async(base_kind)) {
        sbw_icon_async_enqueue(ic->async, key, sh, base_kind, weight, size_milli, scale,
                               str, slen, px_w, px_h);
        return NULL;
    }

    uint8_t *canvas = (uint8_t *)calloc((size_t)px_w * (size_t)px_h, 4u);
    if (!canvas) return NULL;
    if (!sbw_render_icon_kind(base_kind, weight, str, slen, px_w, px_h, size_milli, scale, canvas)) {
        free(canvas);
        return NULL;
    }

    bool tintable = (base_kind == GUI2_ICON_SF_SYMBOL);
    if (!tintable) sbw_bleed_transparent_rgb(canvas, px_w, px_h);
    IconEntry *e = atlas_insert_rgba(ic, key, sh, px_w, px_h, tintable, canvas);
    free(canvas);
    return e;
}

Gui2LinuxIcon *gui2_linux_icon_create(void) {
    Gui2LinuxIcon *ic = (Gui2LinuxIcon *)calloc(1, sizeof(Gui2LinuxIcon));
    if (!ic) return NULL;
    ic->dim = SBW_ATLAS_INIT_DIM;
    ic->atlas = (uint8_t *)calloc((size_t)ic->dim * ic->dim * 4u, 1u);
    if (!ic->atlas) { free(ic); return NULL; }
    ic->pen_x = 1u;
    ic->pen_y = 1u;
    ic->shelf_h = 0u;
    ic->theme_gen = sbw_theme_gen();
    sbw_dirty_mark_full(&ic->dirty, ic->dim);
    return ic;
}

void gui2_linux_icon_destroy(Gui2LinuxIcon *ic) {
    if (!ic) return;
    if (ic->async) {
        sbw_icon_async_destroy(ic->async);
        ic->async = NULL;
    }
    free(ic->atlas);
    free(ic);
}

const uint8_t *gui2_linux_icon_atlas_pixels(const Gui2LinuxIcon *ic) {
    return ic ? ic->atlas : NULL;
}

void gui2_linux_icon_evict_path(Gui2LinuxIcon *ic, const uint8_t *path, uint32_t len) {
    if (!ic || !path || len == 0u) return;
    uint64_t sh = sbw_fnv1a_path(path, len);
    uint64_t sh_raw = sbw_fnv1a(path, len);
    for (uint32_t i = 0; i < SBW_MAP_CAP; i++) {
        IconEntry *e = &ic->map[i];
        if (e->used && !e->evicted && (e->src_hash == sh || e->src_hash == sh_raw)) e->evicted = true;
    }
    if (ic->async) sbw_icon_async_evict_hash(ic->async, sh, sh_raw);
}

void gui2_linux_icon_invalidate_all(Gui2LinuxIcon *ic) {
    if (!ic) return;
    memset(ic->map, 0, sizeof(ic->map));
    memset(ic->atlas, 0, (size_t)ic->dim * ic->dim * 4u);
    ic->pen_x = 1u;
    ic->pen_y = 1u;
    ic->shelf_h = 0u;
    sbw_dirty_mark_full(&ic->dirty, ic->dim);
    ic->reset_pending = false;
    ic->grow_pending = false;
    if (ic->async) sbw_icon_async_invalidate_all(ic->async);
}

static void sbw_icon_atlas_sync_theme(Gui2LinuxIcon *ic) {
    LONG gen = sbw_theme_gen();
    if (ic->theme_gen != gen) {
        ic->theme_gen = gen;
        gui2_linux_icon_invalidate_all(ic);
    }
}

static blood_f32x4 sbw_rect_intersect(blood_f32x4 a, blood_f32x4 b) {
    if (b[2] <= 0.0f || b[3] <= 0.0f) return a;
    float x0 = fmaxf(a[0], b[0]), y0 = fmaxf(a[1], b[1]);
    float x1 = fminf(a[0] + a[2], b[0] + b[2]), y1 = fminf(a[1] + a[3], b[1] + b[3]);
    blood_f32x4 out;
    out[0] = x0;
    out[1] = y0;
    out[2] = fmaxf(0.0f, x1 - x0);
    out[3] = fmaxf(0.0f, y1 - y0);
    return out;
}

uint32_t gui2_linux_icon_shape_runs(
    Gui2LinuxIcon *ic,
    const IconRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay_layer,
    float scale,
    GlyphInst *out_insts, uint32_t inst_start, uint32_t inst_cap,
    blood_f32x4 *out_clips, uint32_t *io_clip_count, uint32_t clip_cap,
    bool *out_atlas_dirty
) {
    if (!ic) return 0;
    if (!overlay_layer && inst_start == 0) {
        sbw_icon_atlas_sync_theme(ic);
        if (ic->reset_pending) gui2_linux_icon_invalidate_all(ic);
        else if (ic->grow_pending) sbw_icon_atlas_grow(ic);
    }
    uint32_t in_n = inst_start;
    uint32_t cn = io_clip_count ? *io_clip_count : 0u;
    float inv_dim = 1.0f / (float)ic->dim;

    for (uint32_t ri = 0; ri < run_count && in_n < inst_cap; ri++) {
        const IconRun *ir = &runs[ri];
        bool is_ov = (ir->kind & GUI2_RUN_OV) != 0u;
        if (is_ov != overlay_layer) continue;
        uint8_t base_kind = ir->kind & 0x7Fu;
        if (base_kind == GUI2_ICON_CAMERA_FEED) continue;
        if (ir->byte_len > 0u && (uint64_t)ir->byte_off + (uint64_t)ir->byte_len > text_len) continue;

        uint32_t px_w = (uint32_t)fmaxf(2.0f, roundf(ir->rect[2] * scale));
        uint32_t px_h = (uint32_t)fmaxf(2.0f, roundf(ir->rect[3] * scale));
        const uint8_t *str = (ir->byte_len > 0u) ? (text_bytes + ir->byte_off) : (const uint8_t *)"";
        IconEntry *e = atlas_get_or_raster(ic, base_kind, ir->weight, ir->size_milli, scale,
                                           str, ir->byte_len, px_w, px_h);
        if (!e) continue;

        uint32_t clip_ix = 0xFFFFFFFFu;
        if (out_clips && cn + 1u < clip_cap / 2u) {
            blood_f32x4 disc = (ir->clip[2] > 0.0f && ir->clip[3] > 0.0f)
                                   ? sbw_rect_intersect(ir->rect, ir->clip)
                                   : ir->rect;
            clip_ix = cn;
            out_clips[cn * 2u] = disc;
            out_clips[cn * 2u + 1u] = ir->clip;
            cn++;
        }

        GlyphInst *g = &out_insts[in_n++];
        blood_f32x2 pos;
        pos[0] = roundf(ir->rect[0] * scale);
        pos[1] = roundf(ir->rect[1] * scale);
        g->pos = pos;
        if (base_kind == GUI2_ICON_SF_SYMBOL) {
            g->color = sbw_rgba8_to_p3_premul(ir->rgba);
        } else if (ir->rgba[3] > 0u && ir->rgba[3] < 255u) {
            // As on Metal, negative alpha scales a full-color icon without tinting it.
            g->color = sbw_f16x4(0.0f, 0.0f, 0.0f, -((float)ir->rgba[3] / 255.0f));
        } else {
            g->color = sbw_f16x4(0.0f, 0.0f, 0.0f, 0.0f);
        }
        if (base_kind == GUI2_ICON_THUMB) {
            g->size = sbw_f16x2(ir->rect[2] * scale, ir->rect[3] * scale);
        } else {
            g->size = sbw_f16x2((float)e->w, (float)e->h);
        }
        g->uv_pos = sbw_f16x2((float)e->u0 * inv_dim, (float)e->v0 * inv_dim);
        g->uv_size = sbw_f16x2((float)e->w * inv_dim, (float)e->h * inv_dim);
        g->clip_ix = clip_ix;
    }

    if (io_clip_count) *io_clip_count = cn;
    if (out_atlas_dirty) *out_atlas_dirty = ic->dirty.dirty;
    sbw_dirty_reset(&ic->dirty);
    return in_n - inst_start;
}

// ----------------------------------------------------------------------------
// libs/ui/win optional straight-alpha RGBA8 icon atlas provider (blood_win_icon_*)
// ----------------------------------------------------------------------------
typedef struct UiWinIconAtlas UiWinIconAtlas;
typedef struct UiWinIconTile {
    float u0, v0, u1, v1;
    bool  tintable;
} UiWinIconTile;

uint32_t blood_win_icon_provider_present(void) { return 1u; }

UiWinIconAtlas *blood_win_icon_atlas_create(void) {
    return (UiWinIconAtlas *)gui2_linux_icon_create();
}

void blood_win_icon_atlas_destroy(UiWinIconAtlas *a) {
    gui2_linux_icon_destroy((Gui2LinuxIcon *)a);
}

void blood_win_icon_atlas_set_async(UiWinIconAtlas *a, uint64_t host, bool enabled) {
    Gui2LinuxIcon *ic = (Gui2LinuxIcon *)a;
    if (!ic) return;
    bool want = enabled && (host != 0u);
    if (!want) {
        if (ic->async_enabled || ic->async_host != 0u) {
            ic->async_enabled = false;
            ic->async_host = 0u;
            if (ic->async) {
                AcquireSRWLockExclusive(&ic->async->lock);
                ic->async->host = 0u;
                ReleaseSRWLockExclusive(&ic->async->lock);
            }
        }
        return;
    }
    if (!ic->async) {
        ic->async = sbw_icon_async_create();
        if (!ic->async) {
            ic->async_enabled = false;
            return;
        }
    }
    if (ic->async_host != host) {
        AcquireSRWLockExclusive(&ic->async->lock);
        ic->async->host = host;
        ReleaseSRWLockExclusive(&ic->async->lock);
        ic->async_host = host;
    }
    ic->async_enabled = true;
}

void blood_win_icon_atlas_begin_frame(UiWinIconAtlas *a) {
    Gui2LinuxIcon *ic = (Gui2LinuxIcon *)a;
    if (!ic) return;
    sbw_icon_atlas_sync_theme(ic);
    if (ic->reset_pending) gui2_linux_icon_invalidate_all(ic);
    else if (ic->grow_pending) sbw_icon_atlas_grow(ic);
    if (ic->async) sbw_icon_async_drain(ic);
}

bool blood_win_icon_atlas_lookup(
    UiWinIconAtlas *a, uint8_t base_kind, uint8_t weight,
    const uint8_t *spec, uint32_t spec_len,
    uint32_t px_w, uint32_t px_h, uint16_t size_milli, float scale,
    UiWinIconTile *out
) {
    Gui2LinuxIcon *ic = (Gui2LinuxIcon *)a;
    if (!ic || !out || !spec || spec_len == 0u) return false;
    IconEntry *e = atlas_get_or_raster(ic, base_kind, weight, size_milli, scale, spec, spec_len, px_w, px_h);
    if (!e) return false;
    float inv = 1.0f / (float)ic->dim;
    out->u0 = (float)e->u0 * inv;
    out->v0 = (float)e->v0 * inv;
    out->u1 = (float)(e->u0 + e->w) * inv;
    out->v1 = (float)(e->v0 + e->h) * inv;
    out->tintable = (base_kind == GUI2_ICON_SF_SYMBOL);
    return true;
}

const uint8_t *blood_win_icon_atlas_take_dirty_rect(
    UiWinIconAtlas *a, bool force_all, uint32_t *out_dim,
    uint32_t *out_x, uint32_t *out_y, uint32_t *out_w, uint32_t *out_h,
    bool *out_full
) {
    Gui2LinuxIcon *ic = (Gui2LinuxIcon *)a;
    if (out_dim) *out_dim = 0u;
    if (!ic || !ic->atlas) {
        (void)sbw_dirty_take(NULL, 0u, false, out_x, out_y, out_w, out_h, out_full);
        return NULL;
    }
    if (!sbw_dirty_take(&ic->dirty, ic->dim, force_all, out_x, out_y, out_w, out_h, out_full)) {
        return NULL;
    }
    if (out_dim) *out_dim = ic->dim;
    return ic->atlas;
}

const uint8_t *blood_win_icon_atlas_take_dirty(UiWinIconAtlas *a, bool force_all, uint32_t *out_dim) {
    return blood_win_icon_atlas_take_dirty_rect(a, force_all, out_dim, NULL, NULL, NULL, NULL, NULL);
}

void blood_win_icon_atlas_evict(UiWinIconAtlas *a, const uint8_t *key, uint32_t key_len) {
    Gui2LinuxIcon *ic = (Gui2LinuxIcon *)a;
    if (!ic) return;
    if (!key || key_len == 0u) gui2_linux_icon_invalidate_all(ic);
    else gui2_linux_icon_evict_path(ic, key, key_len);
}
// ----------------------------------------------------------------------------
// Icon cache file resolution (Windows stand-in for the XDG .desktop icon lookup)
// ----------------------------------------------------------------------------

static bool sbw_icon_cache_dir(wchar_t *out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!out || cap < 32u) return false;
    PWSTR base = NULL;
    bool have = false;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_LocalAppData, KF_FLAG_CREATE, NULL, &base)) && base) {
        size_t n = wcslen(base);
        if (n + 32u < cap) {
            memcpy(out, base, (n + 1u) * sizeof(wchar_t));
            have = sbw_wcat(out, cap, L"\\Switchblade\\iconcache");
        }
        CoTaskMemFree(base);
    }
    if (!have) {
        wchar_t tmp[MAX_PATH];
        DWORD n = GetTempPathW(MAX_PATH, tmp);
        if (n == 0u || n >= MAX_PATH) return false;
        tmp[MAX_PATH - 1u] = 0;
        if (!sbw_wcat(out, cap, tmp)) return false;
        if (!sbw_wcat(out, cap, L"Switchblade-iconcache")) return false;
    }
    (void)SHCreateDirectoryExW(NULL, out, NULL);
    return true;
}

static void sbw_hex_file_name(wchar_t *dst, size_t cap, uint64_t h) {
    static const wchar_t digits[] = L"0123456789abcdef";
    if (cap < 21u) { if (cap) dst[0] = 0; return; }
    for (uint32_t i = 0; i < 16u; i++) {
        dst[i] = digits[(h >> (60u - 4u * i)) & 0xFu];
    }
    dst[16] = L'.';
    dst[17] = L'p';
    dst[18] = L'n';
    dst[19] = L'g';
    dst[20] = 0;
}

// Extracts (once) an icon for a shell spec and returns the cached PNG path.
static bool sbw_icon_cache_png(const char *utf8_spec, uint64_t len, const wchar_t *wide_spec,
                               wchar_t *out, size_t cap) {
    wchar_t dir[1024];
    if (!sbw_icon_cache_dir(dir, sizeof(dir) / sizeof(dir[0]))) return false;
    uint64_t mtime = 0u;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    memset(&fad, 0, sizeof(fad));
    if (GetFileAttributesExW(wide_spec, GetFileExInfoStandard, &fad)) {
        mtime = ((uint64_t)fad.ftLastWriteTime.dwHighDateTime << 32) | fad.ftLastWriteTime.dwLowDateTime;
        mtime ^= ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    }
    uint64_t h = sbw_fnv1a_path((const uint8_t *)utf8_spec, len);
    h = (h ^ mtime) * SBW_FNV_PRIME;
    if (sbw_spec_is_store_app_utf8((const uint8_t *)utf8_spec, (size_t)len)) {
        h = sbw_icon_key_with_theme(h, true, sbw_is_light_theme());
    }
    wchar_t name[24];
    sbw_hex_file_name(name, sizeof(name) / sizeof(name[0]), h);
    if (!sbw_wcat(dir, sizeof(dir) / sizeof(dir[0]), L"\\")) return false;
    if (!sbw_wcat(dir, sizeof(dir) / sizeof(dir[0]), name)) return false;
    if (wide_spec && wide_spec[0] && GetFileAttributesW(dir) != INVALID_FILE_ATTRIBUTES) {
        if (wcslen(dir) + 1u > cap) return false;
        memcpy(out, dir, (wcslen(dir) + 1u) * sizeof(wchar_t));
        return true;
    }
    char png_u8[2048];
    if (!sbw_wide_into_utf8(dir, (uint8_t *)png_u8, sizeof(png_u8))) return false;
    if (!switchblade_win_icon_extract_png((const uint8_t *)utf8_spec, len, 256u, 256u, true, png_u8)) {
        return false;
    }
    if (GetFileAttributesW(dir) == INVALID_FILE_ATTRIBUTES) return false;
    if (wcslen(dir) + 1u > cap) return false;
    memcpy(out, dir, (wcslen(dir) + 1u) * sizeof(wchar_t));
    return true;
}

bool gui2_linux_find_desktop_icon(const char *desktop_path, char *out, uint64_t out_sz) {
    if (!desktop_path || !out || out_sz < 8u) return false;
    size_t len = strlen(desktop_path);
    if (len == 0u || len > SBW_MAX_SPEC) return false;
    wchar_t *w = sbw_utf8_to_wide((const uint8_t *)desktop_path, (uint64_t)len);
    if (!w) return false;
    bool ok = false;
    if (GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES && sbw_wide_is_image(w)) {
        if ((uint64_t)len + 1u <= out_sz) {
            memcpy(out, desktop_path, len + 1u);
            ok = true;
        }
    } else {
        wchar_t png[1024];
        if (sbw_icon_cache_png(desktop_path, (uint64_t)len, w, png, sizeof(png) / sizeof(png[0]))) {
            ok = sbw_wide_into_utf8(png, (uint8_t *)out, out_sz);
        }
    }
    free(w);
    return ok;
}

// ----------------------------------------------------------------------------
// App branding icon path (switchblade_mac_app_icon_path)
// ----------------------------------------------------------------------------

static bool sbw_slug_ok(const uint8_t *slug, uint64_t len) {
    if (!slug || len == 0u || len > 64u) return false;
    for (uint64_t i = 0; i < len; i++) {
        uint8_t c = slug[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok) return false;
        if (c == '.' && i + 1u < len && slug[i + 1u] == '.') return false;
    }
    return true;
}

static bool sbw_known_icon_base(const wchar_t *s) {
    return _wcsicmp(s, L"vamp") == 0 || _wcsicmp(s, L"velvet") == 0 ||
           _wcsicmp(s, L"comb") == 0 || _wcsicmp(s, L"spork") == 0 ||
           _wcsicmp(s, L"bubble-wand") == 0 || _wcsicmp(s, L"tulip") == 0 ||
           _wcsicmp(s, L"titanium") == 0 || _wcsicmp(s, L"silver") == 0 ||
           _wcsicmp(s, L"stealth") == 0 || _wcsicmp(s, L"copper") == 0 ||
           _wcsicmp(s, L"amber") == 0;
}

static bool sbw_try_icon_in(const wchar_t *dir, const wchar_t *sub, const wchar_t *stem,
                            uint8_t *out, uint64_t out_cap) {
    wchar_t path[1024];
    path[0] = 0;
    if (!sbw_wcat(path, sizeof(path) / sizeof(path[0]), dir)) return false;
    if (!sbw_wcat(path, sizeof(path) / sizeof(path[0]), sub)) return false;
    if (!sbw_wcat(path, sizeof(path) / sizeof(path[0]), stem)) return false;
    if (!sbw_wcat(path, sizeof(path) / sizeof(path[0]), L".png")) return false;
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return false;
    return sbw_wide_into_utf8(path, out, out_cap);
}

static bool sbw_materialize_embedded_icon(const wchar_t *icons_dir, const wchar_t *stem,
                                          uint8_t *out, uint64_t out_cap) {
    if (!icons_dir || !icons_dir[0] || !stem || !stem[0]) return false;
    char ascii[96];
    size_t slen = wcslen(stem);
    if (slen == 0u || slen >= sizeof(ascii)) return false;
    for (size_t i = 0u; i < slen; i++) {
        if (stem[i] == 0 || stem[i] > 0x7f) return false;
        ascii[i] = (char)stem[i];
    }
    ascii[slen] = '\0';
    const SbwEmbeddedAppIcon *entry = sbw_lookup_embedded_app_icon(ascii);
    if (!entry || !entry->data || entry->len == 0u) return false;

    wchar_t path[1024];
    path[0] = 0;
    if (!sbw_wcat(path, sizeof(path) / sizeof(path[0]), icons_dir)) return false;
    if (!sbw_wcat(path, sizeof(path) / sizeof(path[0]), L"\\")) return false;
    if (!sbw_wcat(path, sizeof(path) / sizeof(path[0]), stem)) return false;
    if (!sbw_wcat(path, sizeof(path) / sizeof(path[0]), L".png")) return false;

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExW(path, GetFileExInfoStandard, &fad) &&
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        uint64_t sz = ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
        if (sz == (uint64_t)entry->len) {
            return sbw_wide_into_utf8(path, out, out_cap);
        }
    }

    (void)SHCreateDirectoryExW(NULL, icons_dir, NULL);
    wchar_t suffix[48];
    int sw = swprintf(suffix, sizeof(suffix) / sizeof(suffix[0]), L".%lu.%lu.tmp",
                      (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId());
    if (sw <= 0 || (size_t)sw >= sizeof(suffix) / sizeof(suffix[0])) return false;
    wchar_t tmp[1088];
    tmp[0] = 0;
    if (!sbw_wcat(tmp, sizeof(tmp) / sizeof(tmp[0]), path)) return false;
    if (!sbw_wcat(tmp, sizeof(tmp) / sizeof(tmp[0]), suffix)) return false;

    HANDLE hf = CreateFileW(tmp, GENERIC_WRITE, 0u, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    size_t off = 0u;
    while (off < entry->len) {
        DWORD chunk = (entry->len - off > 65536u) ? 65536u : (DWORD)(entry->len - off);
        DWORD wrote = 0u;
        if (!WriteFile(hf, entry->data + off, chunk, &wrote, NULL) || wrote == 0u) {
            ok = false;
            break;
        }
        off += (size_t)wrote;
    }
    CloseHandle(hf);
    if (!ok || !MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
        (void)DeleteFileW(tmp);
        return false;
    }
    return sbw_wide_into_utf8(path, out, out_cap);
}

#ifdef ICONS_WIN_TEST_HOOKS
bool sbw_test_materialize_embedded_icon(const wchar_t *icons_dir, const wchar_t *stem,
                                        uint8_t *out, uint64_t out_cap) {
    return sbw_materialize_embedded_icon(icons_dir, stem, out, out_cap);
}
bool sbw_test_is_light_theme(void) {
    return sbw_is_light_theme();
}
#endif

// Same bundle-ish search as find_bundled_icon_stem() in desktop_mac.m, adapted to Windows:
// <exe>\icons, <exe>\Resources\icons, up to five parent dirs' assets\icons, cwd\assets\icons,
// then %LOCALAPPDATA%\Switchblade\icons.
static bool sbw_find_bundled_icon(const wchar_t *stem, uint8_t *out, uint64_t out_cap) {
    static const wchar_t *subs[] = { L"\\icons\\", L"\\Resources\\icons\\" };
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (n > 0u && n < MAX_PATH) {
        wchar_t *slash = wcsrchr(exe, L'\\');
        if (slash) {
            *slash = 0;
            for (size_t i = 0; i < sizeof(subs) / sizeof(subs[0]); i++) {
                if (sbw_try_icon_in(exe, subs[i], stem, out, out_cap)) return true;
            }
            wchar_t walk[MAX_PATH];
            memcpy(walk, exe, (wcslen(exe) + 1u) * sizeof(wchar_t));
            for (int up = 0; up < 5; up++) {
                wchar_t *s = wcsrchr(walk, L'\\');
                if (!s) break;
                *s = 0;
                if (!walk[0]) break;
                if (sbw_try_icon_in(walk, L"\\assets\\icons\\", stem, out, out_cap)) return true;
            }
        }
    }
    wchar_t cwd[MAX_PATH];
    DWORD cn = GetCurrentDirectoryW(MAX_PATH, cwd);
    if (cn > 0u && cn < MAX_PATH && sbw_try_icon_in(cwd, L"\\assets\\icons\\", stem, out, out_cap)) {
        return true;
    }
    PWSTR appdata = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_LocalAppData, KF_FLAG_CREATE, NULL, &appdata)) && appdata) {
        wchar_t dir[1024];
        dir[0] = 0;
        bool ok = sbw_wcat(dir, sizeof(dir) / sizeof(dir[0]), appdata) &&
                  sbw_wcat(dir, sizeof(dir) / sizeof(dir[0]), L"\\Switchblade");
        CoTaskMemFree(appdata);
        if (ok) {
            wchar_t icons_dir[1024];
            icons_dir[0] = 0;
            if (sbw_wcat(icons_dir, sizeof(icons_dir) / sizeof(icons_dir[0]), dir) &&
                sbw_wcat(icons_dir, sizeof(icons_dir) / sizeof(icons_dir[0]), L"\\icons") &&
                sbw_materialize_embedded_icon(icons_dir, stem, out, out_cap)) {
                return true;
            }
            if (sbw_try_icon_in(dir, L"\\icons\\", stem, out, out_cap)) return true;
        }
    }
    return false;
}

uint64_t switchblade_mac_app_icon_path(const uint8_t *slug, uint64_t slug_len, uint8_t *out, uint64_t out_cap) {
    if (!out || out_cap < 2u || !sbw_slug_ok(slug, slug_len)) return 0u;
    wchar_t ws[80];
    if (MultiByteToWideChar(CP_UTF8, 0, (const char *)slug, (int)slug_len, ws, 79) != (int)slug_len) return 0u;
    ws[slug_len] = 0;

    wchar_t base_stem[80];
    bool blood = false;
    if (_wcsicmp(ws, L"blood") == 0) {
        wcscpy(base_stem, L"vamp");
        blood = true;
    } else if (wcslen(ws) > 6u && _wcsicmp(ws + wcslen(ws) - 6u, L"-blood") == 0) {
        size_t bl = wcslen(ws) - 6u;
        memcpy(base_stem, ws, bl * sizeof(wchar_t));
        base_stem[bl] = 0;
        blood = true;
    } else {
        wcscpy(base_stem, ws);
    }
    if (!sbw_known_icon_base(base_stem)) return 0u;

    wchar_t stem[96];
    if (blood) {
        wcscpy(stem, base_stem);
        wcscat(stem, L"-blood");
        if (sbw_find_bundled_icon(stem, out, out_cap)) return (uint64_t)strlen((const char *)out);
        if (_wcsicmp(base_stem, L"titanium") == 0 && sbw_find_bundled_icon(L"blood", out, out_cap)) {
            return (uint64_t)strlen((const char *)out);
        }
    }
    if (sbw_find_bundled_icon(base_stem, out, out_cap)) return (uint64_t)strlen((const char *)out);
    return 0u;
}
