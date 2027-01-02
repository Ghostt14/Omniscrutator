// Windows glyph rasterization for the Switchblade icon atlas.
//
// DirectWrite/Direct2D are used through a deliberately small C-compatible slice of their COM
// interfaces (the Windows SDK's dwrite.h/d2d1.h are C++-only), so icons_win.c stays C23.
// Monochrome Segoe Fluent Icons / Segoe MDL2 Assets glyphs become white tintable alpha masks;
// Segoe UI Emoji sequences become straight-alpha RGBA with their native color.
#pragma once
#ifndef SWITCHBLADE_WIN_ICON_DWRITE_H
#define SWITCHBLADE_WIN_ICON_DWRITE_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <wincodec.h>
#include <dxgiformat.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define SBW_DW_MAX_PX       512u
#define SBW_DW_SS           2u
#define SBW_DW_MAX_UTF16    4096u

#define SBW_DW_FACTORY_SHARED       0u
#define SBW_D2D_FACTORY_MULTI       1u
#define SBW_D2D_RT_DEFAULT          0u
#define SBW_D2D_USAGE_NONE          0u
#define SBW_D2D_FEATURE_DEFAULT     0u
#define SBW_D2D_ALPHA_PREMUL        1u
#define SBW_D2D_TEXT_AA_GRAYSCALE   1u
#define SBW_D2D_DRAW_COLOR_FONT     4u
#define SBW_DW_WEIGHT_NORMAL        400u
#define SBW_DW_WEIGHT_MEDIUM        500u
#define SBW_DW_WEIGHT_SEMIBOLD      600u
#define SBW_DW_STYLE_NORMAL         0u
#define SBW_DW_STRETCH_NORMAL       5u
#define SBW_DW_TEXT_ALIGN_CENTER    2u
#define SBW_DW_PARA_ALIGN_CENTER    2u
#define SBW_DW_WRAP_NO              1u

typedef struct {
    void **vtbl;
} SbwDwObject;

typedef struct {
    float r, g, b, a;
} SbwD2DColorF;

typedef struct {
    float x, y;
} SbwD2DPointF;

typedef struct {
    float opacity;
    float transform[6];
} SbwD2DBrushProps;

// Layout-compatible with D2D1_RENDER_TARGET_PROPERTIES (all members are 32-bit).
typedef struct {
    UINT32 type;
    UINT32 format;
    UINT32 alpha_mode;
    float dpi_x;
    float dpi_y;
    UINT32 usage;
    UINT32 min_level;
} SbwD2DRenderProps;

typedef ULONG (STDMETHODCALLTYPE *SbwDwReleaseFn)(void *);
typedef HRESULT (STDMETHODCALLTYPE *SbwDwGetSystemFontsFn)(void *, void **, BOOL);
typedef HRESULT (STDMETHODCALLTYPE *SbwDwFindFamilyFn)(void *, const WCHAR *, UINT32 *, BOOL *);
typedef HRESULT (STDMETHODCALLTYPE *SbwDwGetFamilyFn)(void *, UINT32, void **);
typedef HRESULT (STDMETHODCALLTYPE *SbwDwGetFirstFontFn)(void *, UINT32, UINT32, UINT32, void **);
typedef HRESULT (STDMETHODCALLTYPE *SbwDwHasCharFn)(void *, UINT32, BOOL *);
typedef HRESULT (STDMETHODCALLTYPE *SbwDwCreateTextFormatFn)(void *, const WCHAR *, void *, UINT32, UINT32, UINT32, float, const WCHAR *, void **);
typedef HRESULT (STDMETHODCALLTYPE *SbwDwCreateTextLayoutFn)(void *, const WCHAR *, UINT32, void *, float, float, void **);
typedef HRESULT (STDMETHODCALLTYPE *SbwDwSetIntFn)(void *, UINT32);
typedef HRESULT (STDMETHODCALLTYPE *SbwDwCreateWicTargetFn)(void *, IWICBitmap *, const SbwD2DRenderProps *, void **);
typedef HRESULT (STDMETHODCALLTYPE *SbwDwCreateBrushFn)(void *, const SbwD2DColorF *, const void *, void **);
typedef void (STDMETHODCALLTYPE *SbwDwSetTextAaFn)(void *, UINT32);
typedef void (STDMETHODCALLTYPE *SbwDwBeginDrawFn)(void *);
typedef void (STDMETHODCALLTYPE *SbwDwClearFn)(void *, const SbwD2DColorF *);
typedef void (STDMETHODCALLTYPE *SbwDwDrawLayoutFn)(void *, SbwD2DPointF, void *, void *, UINT32);
typedef HRESULT (STDMETHODCALLTYPE *SbwDwEndDrawFn)(void *, UINT64 *, UINT64 *);

__declspec(dllimport) HRESULT WINAPI DWriteCreateFactory(UINT32 type, const IID *iid, IUnknown **factory);
typedef HRESULT (WINAPI *SbwD2D1CreateFactoryFn)(UINT32 type, const IID *iid, const void *options, void **factory);

static const IID sbw_iid_dwrite_factory = {
    0xb859ee5a, 0xd838, 0x4b5b, { 0xa2, 0xe8, 0x1a, 0xdc, 0x7d, 0x93, 0xdb, 0x48 }
};
static const IID sbw_iid_d2d1_factory = {
    0x06152247, 0x6f50, 0x465a, { 0x92, 0x45, 0x11, 0x8b, 0xfd, 0x3b, 0x60, 0x07 }
};

#define SBW_DW_VT(o) (*(void ***)(o))
#define SBW_DW_CALL(o, ix, type, ...) (((type)SBW_DW_VT(o)[(ix)])((void *)(o), __VA_ARGS__))
static inline void sbw_dw_rel(void *o) {
    if (o) ((SbwDwReleaseFn)SBW_DW_VT(o)[2])(o);
}

typedef struct {
    bool tried;
    bool ok;
    void *dwrite;
    void *d2d;
    void *fonts;
    bool has_fluent;
    bool has_mdl2;
    bool has_emoji;
    bool has_ui;
} SbwDwState;

static SbwDwState g_sbw_dw;
static INIT_ONCE g_sbw_dw_once = INIT_ONCE_STATIC_INIT;
static INIT_ONCE g_sbw_d2d_once = INIT_ONCE_STATIC_INIT;

static inline bool sbw_dw_family_index(SbwDwState *st, const WCHAR *name, UINT32 *ix) {
    if (!st->fonts || !name) return false;
    BOOL exists = FALSE;
    UINT32 index = 0u;
    HRESULT hr = SBW_DW_CALL(st->fonts, 5, SbwDwFindFamilyFn, name, &index, &exists);
    if (FAILED(hr) || !exists) return false;
    *ix = index;
    return true;
}

static inline bool sbw_dw_family_has(SbwDwState *st, const WCHAR *name, UINT32 cp) {
    UINT32 ix = 0u;
    if (!sbw_dw_family_index(st, name, &ix)) return false;
    void *family = NULL;
    if (FAILED(SBW_DW_CALL(st->fonts, 4, SbwDwGetFamilyFn, ix, &family)) || !family) return false;
    void *font = NULL;
    HRESULT hr = SBW_DW_CALL(family, 7, SbwDwGetFirstFontFn,
                             SBW_DW_WEIGHT_NORMAL, SBW_DW_STRETCH_NORMAL, SBW_DW_STYLE_NORMAL, &font);
    sbw_dw_rel(family);
    if (FAILED(hr) || !font) return false;
    BOOL exists = FALSE;
    HRESULT hc = SBW_DW_CALL(font, 12, SbwDwHasCharFn, cp, &exists);
    sbw_dw_rel(font);
    return SUCCEEDED(hc) && exists;
}

static inline BOOL CALLBACK sbw_dw_init_once(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    SbwDwState *st = &g_sbw_dw;
    st->tried = true;
    if (FAILED(DWriteCreateFactory(SBW_DW_FACTORY_SHARED, &sbw_iid_dwrite_factory,
                                   (IUnknown **)&st->dwrite)) || !st->dwrite) {
        return TRUE;
    }
    if (FAILED(SBW_DW_CALL(st->dwrite, 3, SbwDwGetSystemFontsFn, &st->fonts, FALSE)) || !st->fonts) {
        sbw_dw_rel(st->dwrite);
        st->dwrite = NULL;
        return TRUE;
    }
    UINT32 family_ix = 0u;
    st->has_fluent = sbw_dw_family_index(st, L"Segoe Fluent Icons", &family_ix);
    st->has_mdl2 = sbw_dw_family_index(st, L"Segoe MDL2 Assets", &family_ix);
    st->has_emoji = sbw_dw_family_index(st, L"Segoe UI Emoji", &family_ix);
    st->has_ui = sbw_dw_family_index(st, L"Segoe UI", &family_ix);
    st->ok = true;
    return TRUE;
}

static inline SbwDwState *sbw_dw_state(void) {
    InitOnceExecuteOnce(&g_sbw_dw_once, sbw_dw_init_once, NULL, NULL);
    return &g_sbw_dw;
}

// Load d2d1.dll only when color emoji rendering actually needs CreateWicBitmapRenderTarget;
// GDI symbol and text-mask icons never touch Direct2D (or its WARP software rasterizer).
static inline BOOL CALLBACK sbw_d2d_init_once(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    HMODULE mod = LoadLibraryExW(L"d2d1.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) return TRUE;
    SbwD2D1CreateFactoryFn create_fn =
        (SbwD2D1CreateFactoryFn)(void *)GetProcAddress(mod, "D2D1CreateFactory");
    void *factory = NULL;
    if (!create_fn ||
        FAILED(create_fn(SBW_D2D_FACTORY_MULTI, &sbw_iid_d2d1_factory, NULL, &factory)) ||
        !factory) {
        FreeLibrary(mod);
        return TRUE;
    }
    g_sbw_dw.d2d = factory;
    return TRUE;
}

static inline void *sbw_d2d_factory(void) {
    InitOnceExecuteOnce(&g_sbw_d2d_once, sbw_d2d_init_once, NULL, NULL);
    return g_sbw_dw.d2d;
}

static inline bool sbw_dw_pick_icon_family(uint32_t cp, WCHAR *out, size_t cap) {
    SbwDwState *st = sbw_dw_state();
    if (!st->ok || cap < 2u) return false;
    static const WCHAR *names[] = { L"Segoe Fluent Icons", L"Segoe MDL2 Assets", L"Segoe UI Symbol" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if ((i == 0u && !st->has_fluent) || (i == 1u && !st->has_mdl2)) continue;
        if (sbw_dw_family_has(st, names[i], cp)) {
            size_t n = wcslen(names[i]);
            if (n + 1u > cap) return false;
            memcpy(out, names[i], (n + 1u) * sizeof(WCHAR));
            return true;
        }
    }
    return false;
}

static inline bool sbw_dw_pick_text_family(WCHAR *out, size_t cap) {
    SbwDwState *st = sbw_dw_state();
    if (!st->ok || cap < 2u) return false;
    const WCHAR *name = st->has_ui ? L"Segoe UI" : L"Arial";
    size_t n = wcslen(name);
    if (n + 1u > cap) return false;
    memcpy(out, name, (n + 1u) * sizeof(WCHAR));
    return true;
}

static inline WCHAR *sbw_dw_utf16(const uint8_t *s, uint32_t len, uint32_t *out_len) {
    if (!s || len == 0u || len > 65536u || memchr(s, 0, (size_t)len) != NULL) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)s, (int)len, NULL, 0);
    if (need <= 0) need = MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)len, NULL, 0);
    if (need <= 0 || (uint32_t)need > SBW_DW_MAX_UTF16) return NULL;
    WCHAR *w = (WCHAR *)malloc(((size_t)need + 1u) * sizeof(WCHAR));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)len, w, need) != need) {
        free(w);
        return NULL;
    }
    w[need] = 0;
    *out_len = (uint32_t)need;
    return w;
}

static inline void sbw_dw_sample(const uint8_t *data, UINT stride, UINT w, UINT h,
                                 double sx, double sy, bool color, uint8_t out[4]) {
    if (sx < 0.0) sx = 0.0;
    if (sy < 0.0) sy = 0.0;
    if (sx > (double)(w - 1u)) sx = (double)(w - 1u);
    if (sy > (double)(h - 1u)) sy = (double)(h - 1u);
    UINT x0 = (UINT)floor(sx), y0 = (UINT)floor(sy);
    UINT x1 = x0 + 1u < w ? x0 + 1u : x0;
    UINT y1 = y0 + 1u < h ? y0 + 1u : y0;
    double fx = sx - (double)x0, fy = sy - (double)y0;
    const uint8_t *p00 = data + (size_t)y0 * stride + (size_t)x0 * 4u;
    const uint8_t *p10 = data + (size_t)y0 * stride + (size_t)x1 * 4u;
    const uint8_t *p01 = data + (size_t)y1 * stride + (size_t)x0 * 4u;
    const uint8_t *p11 = data + (size_t)y1 * stride + (size_t)x1 * 4u;
    double w00 = (1.0 - fx) * (1.0 - fy), w10 = fx * (1.0 - fy);
    double w01 = (1.0 - fx) * fy, w11 = fx * fy;
    if (!color) {
        double a = (double)p00[3] * w00 + (double)p10[3] * w10 +
                   (double)p01[3] * w01 + (double)p11[3] * w11;
        out[0] = out[1] = out[2] = 255u;
        out[3] = (uint8_t)(a < 0.0 ? 0.0 : (a > 255.0 ? 255.0 : a));
        return;
    }
    double b = (double)p00[0] * w00 + (double)p10[0] * w10 + (double)p01[0] * w01 + (double)p11[0] * w11;
    double g = (double)p00[1] * w00 + (double)p10[1] * w10 + (double)p01[1] * w01 + (double)p11[1] * w11;
    double r = (double)p00[2] * w00 + (double)p10[2] * w10 + (double)p01[2] * w01 + (double)p11[2] * w11;
    double a = (double)p00[3] * w00 + (double)p10[3] * w10 + (double)p01[3] * w01 + (double)p11[3] * w11;
    if (a <= 0.25) {
        out[0] = out[1] = out[2] = out[3] = 0u;
        return;
    }
    double inv = 255.0 / a;
    double rr = r * inv, gg = g * inv, bb = b * inv;
    out[0] = (uint8_t)(rr < 0.0 ? 0.0 : (rr > 255.0 ? 255.0 : rr));
    out[1] = (uint8_t)(gg < 0.0 ? 0.0 : (gg > 255.0 ? 255.0 : gg));
    out[2] = (uint8_t)(bb < 0.0 ? 0.0 : (bb > 255.0 ? 255.0 : bb));
    out[3] = (uint8_t)(a > 255.0 ? 255.0 : a);
}

static inline void sbw_dw_clear_mask(uint8_t *rgba, uint32_t pw, uint32_t ph) {
    size_t n = (size_t)pw * (size_t)ph;
    for (size_t i = 0u; i < n; i++) {
        rgba[i * 4u + 0u] = 255u;
        rgba[i * 4u + 1u] = 255u;
        rgba[i * 4u + 2u] = 255u;
        rgba[i * 4u + 3u] = 0u;
    }
}

static inline bool sbw_dw_render_utf16(const WCHAR *text, uint32_t tlen, const WCHAR *family,
                                       uint32_t weight, bool color, float font_scale,
                                       uint32_t pw, uint32_t ph, uint8_t *out_rgba) {
    SbwDwState *st = sbw_dw_state();
    if (!st->ok || !text || tlen == 0u || !family || !out_rgba) return false;
    void *d2d = sbw_d2d_factory();
    if (!d2d) return false;
    if (pw < 2u || ph < 2u || pw > SBW_DW_MAX_PX || ph > SBW_DW_MAX_PX) return false;
    uint32_t w = pw * SBW_DW_SS, h = ph * SBW_DW_SS;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    bool uninit = (hr == S_OK || hr == S_FALSE);
    IWICImagingFactory *wic = NULL;
    IWICBitmap *bmp = NULL;
    void *rt = NULL, *brush = NULL, *fmt = NULL, *layout = NULL;
    bool ok = false;
    if (color) memset(out_rgba, 0, (size_t)pw * ph * 4u);
    else sbw_dw_clear_mask(out_rgba, pw, ph);
    if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IWICImagingFactory, (void **)&wic)) || !wic) {
        goto done;
    }
    if (FAILED(IWICImagingFactory_CreateBitmap(wic, w, h, &GUID_WICPixelFormat32bppPBGRA,
                                               WICBitmapCacheOnLoad, &bmp)) || !bmp) {
        goto done;
    }
    SbwD2DRenderProps props;
    memset(&props, 0, sizeof(props));
    props.type = SBW_D2D_RT_DEFAULT;
    props.format = (UINT32)DXGI_FORMAT_B8G8R8A8_UNORM;
    props.alpha_mode = SBW_D2D_ALPHA_PREMUL;
    props.dpi_x = 96.0f;
    props.dpi_y = 96.0f;
    props.usage = SBW_D2D_USAGE_NONE;
    props.min_level = SBW_D2D_FEATURE_DEFAULT;
    if (FAILED(SBW_DW_CALL(d2d, 13, SbwDwCreateWicTargetFn, bmp, &props, &rt)) || !rt) goto done;
    SBW_DW_CALL(rt, 34, SbwDwSetTextAaFn, SBW_D2D_TEXT_AA_GRAYSCALE);
    SBW_DW_CALL(rt, 48, SbwDwBeginDrawFn);
    SbwD2DColorF clear = { 0.0f, 0.0f, 0.0f, 0.0f };
    SBW_DW_CALL(rt, 47, SbwDwClearFn, &clear);
    SbwD2DColorF white = { 1.0f, 1.0f, 1.0f, 1.0f };
    SbwD2DBrushProps bprops;
    memset(&bprops, 0, sizeof(bprops));
    bprops.opacity = 1.0f;
    bprops.transform[0] = 1.0f;
    bprops.transform[3] = 1.0f;
    if (FAILED(SBW_DW_CALL(rt, 8, SbwDwCreateBrushFn, &white, &bprops, &brush)) || !brush) goto end_draw;
    float em = (float)((double)(pw < ph ? pw : ph) * (double)font_scale * (double)SBW_DW_SS);
    UINT32 dw_weight = weight >= 2u ? SBW_DW_WEIGHT_SEMIBOLD : (weight == 1u ? SBW_DW_WEIGHT_MEDIUM : SBW_DW_WEIGHT_NORMAL);
    if (FAILED(SBW_DW_CALL(st->dwrite, 15, SbwDwCreateTextFormatFn,
                           family, NULL, dw_weight, SBW_DW_STYLE_NORMAL, SBW_DW_STRETCH_NORMAL,
                           em, L"en-us", &fmt)) || !fmt) {
        goto end_draw;
    }
    SBW_DW_CALL(fmt, 3, SbwDwSetIntFn, SBW_DW_TEXT_ALIGN_CENTER);
    SBW_DW_CALL(fmt, 4, SbwDwSetIntFn, SBW_DW_PARA_ALIGN_CENTER);
    SBW_DW_CALL(fmt, 5, SbwDwSetIntFn, SBW_DW_WRAP_NO);
    if (FAILED(SBW_DW_CALL(st->dwrite, 18, SbwDwCreateTextLayoutFn,
                           text, tlen, fmt, (float)w, (float)h, &layout)) || !layout) {
        goto end_draw;
    }
    SbwD2DPointF origin = { 0.0f, 0.0f };
    SBW_DW_CALL(rt, 28, SbwDwDrawLayoutFn, origin, layout, brush,
                color ? SBW_D2D_DRAW_COLOR_FONT : 0u);
end_draw:
    {
        UINT64 tag1 = 0u, tag2 = 0u;
        if (FAILED(SBW_DW_CALL(rt, 49, SbwDwEndDrawFn, &tag1, &tag2))) goto done;
    }
    {
        WICRect rc = { 0, 0, (INT)w, (INT)h };
        IWICBitmapLock *lock = NULL;
        if (FAILED(IWICBitmap_Lock(bmp, &rc, WICBitmapLockRead, &lock)) || !lock) goto done;
        UINT cb = 0u, stride = 0u;
        BYTE *data = NULL;
        if (SUCCEEDED(IWICBitmapLock_GetStride(lock, &stride)) &&
            SUCCEEDED(IWICBitmapLock_GetDataPointer(lock, &cb, &data)) && data && stride >= w * 4u) {
            UINT minx = w, miny = h, maxx = 0u, maxy = 0u;
            bool any = false;
            for (UINT y = 0; y < h; y++) {
                const uint8_t *row = data + (size_t)y * stride;
                for (UINT x = 0; x < w; x++) {
                    if (row[(size_t)x * 4u + 3u] > 6u) {
                        if (x < minx) minx = x;
                        if (x > maxx) maxx = x;
                        if (y < miny) miny = y;
                        if (y > maxy) maxy = y;
                        any = true;
                    }
                }
            }
            if (any) {
                double bw = (double)(maxx - minx + 1u);
                double bh = (double)(maxy - miny + 1u);
                double fit = 0.90;
                double sc = fmin(fit * (double)pw / bw, fit * (double)ph / bh);
                double dw = bw * sc, dh = bh * sc;
                double ox = ((double)pw - dw) * 0.5;
                double oy = ((double)ph - dh) * 0.5;
                int ix0 = (int)floor(ox), iy0 = (int)floor(oy);
                int ix1 = (int)ceil(ox + dw), iy1 = (int)ceil(oy + dh);
                if (ix0 < 0) ix0 = 0;
                if (iy0 < 0) iy0 = 0;
                if (ix1 > (int)pw) ix1 = (int)pw;
                if (iy1 > (int)ph) iy1 = (int)ph;
                for (int y = iy0; y < iy1; y++) {
                    for (int x = ix0; x < ix1; x++) {
                        double sx = (double)minx + (((double)x + 0.5 - ox) / sc) - 0.5;
                        double sy = (double)miny + (((double)y + 0.5 - oy) / sc) - 0.5;
                        uint8_t px[4];
                        sbw_dw_sample(data, stride, w, h, sx, sy, color, px);
                        uint8_t *d = out_rgba + ((size_t)y * pw + (size_t)x) * 4u;
                        d[0] = px[0];
                        d[1] = px[1];
                        d[2] = px[2];
                        d[3] = px[3];
                    }
                }
                ok = true;
            }
        }
        IWICBitmapLock_Release(lock);
    }
done:
    sbw_dw_rel(layout);
    sbw_dw_rel(fmt);
    sbw_dw_rel(brush);
    sbw_dw_rel(rt);
    if (bmp) IWICBitmap_Release(bmp);
    if (wic) IWICImagingFactory_Release(wic);
    if (uninit) CoUninitialize();
    return ok;
}

static inline uint8_t sbw_u8_sample(const uint8_t *src, uint32_t w, uint32_t h,
                                  double sx, double sy) {
    if (sx < 0.0) sx = 0.0;
    if (sy < 0.0) sy = 0.0;
    if (sx > (double)(w - 1u)) sx = (double)(w - 1u);
    if (sy > (double)(h - 1u)) sy = (double)(h - 1u);
    uint32_t x0 = (uint32_t)floor(sx), y0 = (uint32_t)floor(sy);
    uint32_t x1 = x0 + 1u < w ? x0 + 1u : x0;
    uint32_t y1 = y0 + 1u < h ? y0 + 1u : y0;
    double fx = sx - (double)x0, fy = sy - (double)y0;
    double v00 = (double)src[(size_t)y0 * w + x0];
    double v10 = (double)src[(size_t)y0 * w + x1];
    double v01 = (double)src[(size_t)y1 * w + x0];
    double v11 = (double)src[(size_t)y1 * w + x1];
    double v = v00 * (1.0 - fx) * (1.0 - fy) + v10 * fx * (1.0 - fy) +
               v01 * (1.0 - fx) * fy + v11 * fx * fy;
    return (uint8_t)(v < 0.0 ? 0.0 : (v > 255.0 ? 255.0 : v));
}

// GDI gives crisp grayscale coverage for icon fonts and UI text; D2D/DWrite stay responsible for
// color emoji, whose embedded palette GDI cannot render.
static inline bool sbw_gdi_render_mask_ex(const WCHAR *text, uint32_t tlen, const WCHAR *family,
                                          uint32_t weight, double font_scale, double fit,
                                          bool allow_upscale,
                                          uint32_t pw, uint32_t ph, uint8_t *out_rgba) {
    if (!text || tlen == 0u || !family || !out_rgba) return false;
    if (pw < 2u || ph < 2u || pw > SBW_DW_MAX_PX || ph > SBW_DW_MAX_PX) return false;
    uint32_t w = pw * SBW_DW_SS, h = ph * SBW_DW_SS;
    sbw_dw_clear_mask(out_rgba, pw, ph);
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = (LONG)w;
    bmi.bmiHeader.biHeight = -(LONG)h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    HDC dc = CreateCompatibleDC(NULL);
    if (!dc) return false;
    HBITMAP bmp = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        DeleteDC(dc);
        return false;
    }
    HGDIOBJ old_bmp = SelectObject(dc, bmp);
    memset(bits, 0, (size_t)w * h * 4u);
    int em = (int)floor((double)(pw < ph ? pw : ph) * font_scale * (double)SBW_DW_SS);
    if (em < 8) em = 8;
    // Segoe Fluent Icons and Segoe MDL2 Assets are single-weight fonts; asking GDI for
    // medium/semibold triggers faux-bold smearing.
    bool single_weight = _wcsicmp(family, L"Segoe Fluent Icons") == 0 ||
                         _wcsicmp(family, L"Segoe MDL2 Assets") == 0;
    int fw = single_weight ? FW_NORMAL
                           : (weight >= 2u ? FW_SEMIBOLD : (weight == 1u ? FW_MEDIUM : FW_NORMAL));
    HFONT font = CreateFontW(-em, 0, 0, 0, fw, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                             DEFAULT_PITCH | FF_DONTCARE, family);
    if (!font) {
        SelectObject(dc, old_bmp);
        DeleteObject(bmp);
        DeleteDC(dc);
        return false;
    }
    HGDIOBJ old_font = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    RECT rc = { 0, 0, (LONG)w, (LONG)h };
    DrawTextW(dc, text, (int)tlen, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, old_font);
    DeleteObject(font);
    SelectObject(dc, old_bmp);
    GdiFlush();

    uint8_t *mask = (uint8_t *)malloc((size_t)w * h);
    if (!mask) {
        DeleteObject(bmp);
        DeleteDC(dc);
        return false;
    }
    const uint8_t *px = (const uint8_t *)bits;
    uint32_t minx = w, miny = h, maxx = 0u, maxy = 0u;
    bool any = false;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = px + (size_t)y * w * 4u;
        for (uint32_t x = 0; x < w; x++) {
            uint8_t b = row[(size_t)x * 4u + 0u];
            uint8_t g = row[(size_t)x * 4u + 1u];
            uint8_t r = row[(size_t)x * 4u + 2u];
            uint8_t a = b > g ? (b > r ? b : r) : (g > r ? g : r);
            mask[(size_t)y * w + x] = a;
            if (a > 2u) {
                if (x < minx) minx = x;
                if (x > maxx) maxx = x;
                if (y < miny) miny = y;
                if (y > maxy) maxy = y;
                any = true;
            }
        }
    }
    DeleteObject(bmp);
    DeleteDC(dc);
    if (!any) {
        free(mask);
        return false;
    }
    double bw = (double)(maxx - minx + 1u);
    double bh = (double)(maxy - miny + 1u);
    double sc = fmin(fit * (double)pw / bw, fit * (double)ph / bh);
    if (!allow_upscale) {
        // Keep font-designed optical proportions for compact glyphs (minus, chevron, dot).
        double native_sc = 1.0 / (double)SBW_DW_SS;
        if (sc > native_sc) sc = native_sc;
    }
    double dw = bw * sc, dh = bh * sc;
    double ox = ((double)pw - dw) * 0.5;
    double oy = ((double)ph - dh) * 0.5;
    int ix0 = (int)floor(ox), iy0 = (int)floor(oy);
    int ix1 = (int)ceil(ox + dw), iy1 = (int)ceil(oy + dh);
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > (int)pw) ix1 = (int)pw;
    if (iy1 > (int)ph) iy1 = (int)ph;
    for (int y = iy0; y < iy1; y++) {
        for (int x = ix0; x < ix1; x++) {
            double sx = (double)minx + (((double)x + 0.5 - ox) / sc) - 0.5;
            double sy = (double)miny + (((double)y + 0.5 - oy) / sc) - 0.5;
            uint8_t a = sbw_u8_sample(mask, w, h, sx, sy);
            uint8_t *d = out_rgba + ((size_t)y * pw + (size_t)x) * 4u;
            d[0] = d[1] = d[2] = 255u;
            d[3] = a;
        }
    }
    free(mask);
    return true;
}

static inline bool sbw_gdi_render_mask_scaled(const WCHAR *text, uint32_t tlen, const WCHAR *family,
                                              uint32_t weight, double font_scale,
                                              uint32_t pw, uint32_t ph, uint8_t *out_rgba) {
    return sbw_gdi_render_mask_ex(text, tlen, family, weight, font_scale, 0.90, false, pw, ph, out_rgba);
}

static inline bool sbw_gdi_render_mask(const WCHAR *text, uint32_t tlen, const WCHAR *family,
                                       uint32_t weight, uint32_t pw, uint32_t ph,
                                       uint8_t *out_rgba) {
    return sbw_gdi_render_mask_ex(text, tlen, family, weight, 0.86, 0.90, false, pw, ph, out_rgba);
}

static inline bool sbw_dw_render_codepoint_fit(uint32_t cp, uint32_t weight, double font_scale, double fit,
                                               uint32_t pw, uint32_t ph, uint8_t *out_rgba) {
    WCHAR family[64];
    if (cp == 0u || !sbw_dw_pick_icon_family(cp, family, sizeof(family) / sizeof(family[0]))) return false;
    if (cp > 0xFFFFu) {
        uint32_t v = cp - 0x10000u;
        WCHAR text[3] = { (WCHAR)(0xD800u + (v >> 10)), (WCHAR)(0xDC00u + (v & 0x3FFu)), 0 };
        return sbw_gdi_render_mask_ex(text, 2u, family, weight, font_scale, fit, false, pw, ph, out_rgba);
    }
    WCHAR text[2] = { (WCHAR)cp, 0 };
    return sbw_gdi_render_mask_ex(text, 1u, family, weight, font_scale, fit, false, pw, ph, out_rgba);
}

static inline bool sbw_dw_render_codepoint(uint32_t cp, uint32_t weight, bool color,
                                          uint32_t pw, uint32_t ph, uint8_t *out_rgba) {
    (void)color;
    return sbw_dw_render_codepoint_fit(cp, weight, 0.86, 0.90, pw, ph, out_rgba);
}

// Country flags are regional-indicator pairs, and England/Scotland/Wales are tag sequences. Segoe UI
// Emoji ships no flag glyph, so DirectWrite draws nothing (countries) or only the base flag (tags).
// Windows' own picker shows the two-letter code; do the same with a real Segoe UI face, which always
// has A-Z, instead of the generic face placeholder.
static inline bool sbw_dw_flag_code(const WCHAR *w, uint32_t n, WCHAR out[4]) {
    if (!w || n < 2u) return false;
    if (n == 4u && w[0] == 0xD83Cu && w[2] == 0xD83Cu &&
        w[1] >= 0xDDE6u && w[1] <= 0xDDFFu && w[3] >= 0xDDE6u && w[3] <= 0xDDFFu) {
        out[0] = (WCHAR)(L'A' + (w[1] - 0xDDE6u));
        out[1] = (WCHAR)(L'A' + (w[3] - 0xDDE6u));
        out[2] = 0;
        return true;
    }
    if (n >= 6u && w[0] == 0xD83Cu && w[1] == 0xDFF4u) {
        WCHAR tags[5];
        uint32_t t = 0u;
        // U+E0061..U+E007F are above the BMP: each tag letter is a DB40 DC61..DC7A surrogate pair.
        for (uint32_t i = 2u; i + 1u < n && t < 5u; i += 2u) {
            if (w[i] != 0xDB40u) break;
            if (w[i + 1u] >= 0xDC61u && w[i + 1u] <= 0xDC7Au) tags[t++] = (WCHAR)(L'a' + (w[i + 1u] - 0xDC61u));
            else if (w[i + 1u] == 0xDC7Fu) break;
        }
        if (t == 5u) {
            if (memcmp(tags, L"gbeng", 5u * sizeof(WCHAR)) == 0) { memcpy(out, L"ENG", 4u * sizeof(WCHAR)); return true; }
            if (memcmp(tags, L"gbsct", 5u * sizeof(WCHAR)) == 0) { memcpy(out, L"SCO", 4u * sizeof(WCHAR)); return true; }
            if (memcmp(tags, L"gbwls", 5u * sizeof(WCHAR)) == 0) { memcpy(out, L"WAL", 4u * sizeof(WCHAR)); return true; }
        }
    }
    return false;
}

static inline bool sbw_dw_render_flag_pill(const WCHAR *code, uint32_t pw, uint32_t ph, uint8_t *out_rgba) {
    uint32_t clen = (uint32_t)wcslen(code);
    if (clen == 0u || pw < 4u || ph < 4u) return false;
    uint8_t *mask = (uint8_t *)calloc((size_t)pw * ph, 4u);
    if (!mask) return false;
    double fs = clen >= 3u ? 0.36 : 0.48;
    double fit = clen >= 3u ? 0.72 : 0.68;
    bool ok = sbw_gdi_render_mask_ex(code, clen, L"Segoe UI", 2u, fs, fit, false, pw, ph, mask);
    if (!ok) { free(mask); return false; }
    memset(out_rgba, 0, (size_t)pw * ph * 4u);
    // Contrast-safe rounded slate pill so US/JP/ENG stay crisp in both Light and Dark mode.
    double w = (double)pw, h = (double)ph;
    double px0 = w * 0.06, px1 = w * 0.94;
    double py0 = h * 0.18, py1 = h * 0.82;
    double bw = px1 - px0, bh = py1 - py0;
    double rad = fmin(bw, bh) * 0.28;
    double hw = bw * 0.5, hh = bh * 0.5;
    double border_w = fmax(1.0, fmin(w, h) * 0.045);
    for (uint32_t y = 0u; y < ph; y++) {
        double qy = fabs((double)y + 0.5 - (py0 + hh)) - (hh - rad);
        double ay = qy > 0.0 ? qy : 0.0;
        for (uint32_t x = 0u; x < pw; x++) {
            double qx = fabs((double)x + 0.5 - (px0 + hw)) - (hw - rad);
            double ax = qx > 0.0 ? qx : 0.0;
            double d = sqrt(ax * ax + ay * ay) + fmin(fmax(qx, qy), 0.0) - rad;
            double cov = 0.5 - d;
            if (cov <= 0.0) continue;
            if (cov > 1.0) cov = 1.0;
            double r = 56.0, g = 62.0, b = 74.0;
            double rim = border_w * 0.5 + 0.5 - fabs(d + border_w * 0.5);
            if (rim > 0.0) {
                if (rim > 1.0) rim = 1.0;
                double ra = 0.24 * rim;
                r = r * (1.0 - ra) + 255.0 * ra;
                g = g * (1.0 - ra) + 255.0 * ra;
                b = b * (1.0 - ra) + 255.0 * ra;
            }
            double ta = (double)mask[((size_t)y * pw + x) * 4u + 3u] / 255.0;
            if (ta > 0.0) {
                r = r * (1.0 - ta) + 248.0 * ta;
                g = g * (1.0 - ta) + 250.0 * ta;
                b = b * (1.0 - ta) + 252.0 * ta;
            }
            uint8_t *dst = out_rgba + ((size_t)y * pw + x) * 4u;
            dst[0] = (uint8_t)floor(r + 0.5);
            dst[1] = (uint8_t)floor(g + 0.5);
            dst[2] = (uint8_t)floor(b + 0.5);
            dst[3] = (uint8_t)floor(cov * 255.0 + 0.5);
        }
    }
    free(mask);
    return true;
}

static inline bool sbw_dw_render_emoji(const uint8_t *utf8, uint32_t len,
                                      uint32_t pw, uint32_t ph, uint8_t *out_rgba) {
    SbwDwState *st = sbw_dw_state();
    if (!st->ok) return false;
    const WCHAR *family = st->has_emoji ? L"Segoe UI Emoji" : L"Segoe UI Symbol";
    uint32_t n = 0u;
    WCHAR *w = sbw_dw_utf16(utf8, len, &n);
    if (!w) return false;
    WCHAR code[4] = { 0, 0, 0, 0 };
    bool flag = sbw_dw_flag_code(w, n, code);
    bool ok = flag && sbw_dw_render_flag_pill(code, pw, ph, out_rgba);
    if (!ok) ok = sbw_dw_render_utf16(w, n, family, 0u, true, 0.88f, pw, ph, out_rgba);
    free(w);
    return ok;
}

static inline bool sbw_dw_render_text_fit(const uint8_t *utf8, uint32_t len, bool bold,
                                          double font_scale, double fit,
                                          uint32_t pw, uint32_t ph, uint8_t *out_rgba) {
    WCHAR family[64];
    if (!sbw_dw_pick_text_family(family, sizeof(family) / sizeof(family[0]))) return false;
    uint32_t n = 0u;
    WCHAR *w = sbw_dw_utf16(utf8, len, &n);
    if (!w) return false;
    bool ok = sbw_gdi_render_mask_ex(w, n, family, bold ? 2u : 1u, font_scale, fit, true, pw, ph, out_rgba);
    free(w);
    return ok;
}

static inline bool sbw_dw_render_text(const uint8_t *utf8, uint32_t len, bool bold,
                                      uint32_t pw, uint32_t ph, uint8_t *out_rgba) {
    return sbw_dw_render_text_fit(utf8, len, bold, 0.78, 0.54, pw, ph, out_rgba);
}

// SF Symbol -> Segoe Fluent Icons / Segoe MDL2 Assets codepoint. Names are matched exactly;
// the table intentionally covers the whole Switchblade UI vocabulary, with nearby synonyms.
typedef struct {
    const char *name;
    uint32_t cp;
} SbwSymbolMap;

static const SbwSymbolMap sbw_symbol_map[] = {
    { "accessibility", 0xE776u },
    { "airplayaudio", 0xE767u },
    { "airpods", 0xF4C0u },
    { "airpodsmax", 0xE7F6u },
    { "airpodspro", 0xF4C0u },
    { "app.badge", 0xE8A9u },
    { "app.badge.checkmark", 0xE930u },
    { "archivebox", 0xE7B8u },
    { "arrow.2.squarepath", 0xE8ABu },
    { "arrow.clockwise", 0xE72Cu },
    { "arrow.clockwise.circle", 0xE72Cu },
    { "arrow.clockwise.circle.fill", 0xE72Cu },
    { "arrow.counterclockwise", 0xE777u },
    { "arrow.counterclockwise.circle", 0xE777u },
    { "arrow.counterclockwise.circle.fill", 0xE777u },
    { "arrow.down", 0xE74Bu },
    { "arrow.down.circle", 0xE896u },
    { "arrow.down.circle.fill", 0xE896u },
    { "arrow.down.doc", 0xE896u },
    { "arrow.down.square", 0xE74Bu },
    { "arrow.down.to.line", 0xE896u },
    { "arrow.left", 0xE72Bu },
    { "arrow.left.and.right", 0xE8ABu },
    { "arrow.left.arrow.right", 0xE8ABu },
    { "arrow.left.square", 0xE72Bu },
    { "arrow.left.to.line", 0xE892u },
    { "arrow.right", 0xE72Au },
    { "arrow.right.circle.fill", 0xE761u },
    { "arrow.right.square", 0xE72Au },
    { "arrow.right.to.line", 0xE893u },
    { "arrow.triangle.2.circlepath", 0xE895u },
    { "arrow.triangle.branch", 0xF003u },
    { "arrow.turn.down.right", 0xE751u },
    { "arrow.up", 0xE74Au },
    { "arrow.up.and.down", 0xE8CBu },
    { "arrow.up.and.down.circle", 0xE8CBu },
    { "arrow.up.and.down.text.horizontal", 0xE8CBu },
    { "arrow.up.arrow.down", 0xE8CBu },
    { "arrow.up.circle", 0xE898u },
    { "arrow.up.circle.fill", 0xE898u },
    { "arrow.up.doc.on.clipboard", 0xE77Fu },
    { "arrow.up.forward", 0xE8ADu },
    { "arrow.up.forward.app", 0xE8A7u },
    { "arrow.up.forward.square", 0xE8A7u },
    { "arrow.up.left.and.arrow.down.right", 0xE740u },
    { "arrow.up.left.and.arrow.down.right.circle", 0xE740u },
    { "arrow.up.right", 0xE8ADu },
    { "arrow.up.right.square", 0xE8A7u },
    { "arrow.up.square", 0xE74Au },
    { "arrow.up.to.line", 0xE898u },
    { "arrow.uturn.backward", 0xE7A7u },
    { "aspectratio", 0xE799u },
    { "backward", 0xEB9Eu },
    { "backward.end.fill", 0xE892u },
    { "backward.fill", 0xEB9Eu },
    { "battery.100", 0xEBA0u },
    { "beats.earphones", 0xF4C0u },
    { "beats.fit.pro", 0xF4C0u },
    { "beats.headphones", 0xE7F6u },
    { "beats.powerbeatspro", 0xF4C0u },
    { "beats.studiobuds", 0xF4C0u },
    { "bell.badge", 0xEA8Fu },
    { "bell.badge.fill", 0xEA8Fu },
    { "bell.slash.fill", 0xE7EDu },
    { "bluetooth", 0xE702u },
    { "bolt", 0xE945u },
    { "bolt.fill", 0xE945u },
    { "bolt.slash", 0xE945u },
    { "bolt.slash.fill", 0xE945u },
    { "book", 0xE82Du },
    { "book.closed", 0xE8F1u },
    { "book.closed.fill", 0xE8F1u },
    { "bookmark", 0xE728u },
    { "bookmark.fill", 0xE728u },
    { "bubble.left", 0xE90Au },
    { "bubble.left.and.text.bubble.right", 0xE8F2u },
    { "bubble.left.fill", 0xE90Au },
    { "cable.connector", 0xE88Eu },
    { "calculator", 0xE8EFu },
    { "calendar", 0xE787u },
    { "calendar.badge.exclamationmark", 0xE787u },
    { "calendar.badge.plus", 0xE787u },
    { "calendar.circle", 0xE787u },
    { "camera", 0xE722u },
    { "camera.fill", 0xE722u },
    { "camera.viewfinder", 0xE722u },
    { "capslock", 0xE752u },
    { "character.bubble", 0xE8BDu },
    { "character.cursor.ibeam", 0xE933u },
    { "chart.line.uptrend.xyaxis", 0xEAFCu },
    { "chart.pie", 0xEB05u },
    { "chart.pie.fill", 0xEB05u },
    { "checklist", 0xE9D5u },
    { "checkmark", 0xE73Eu },
    { "checkmark.circle", 0xE930u },
    { "checkmark.circle.fill", 0xEC61u },
    { "checkmark.seal.fill", 0xEC61u },
    { "checkmark.shield", 0xEA18u },
    { "checkmark.shield.fill", 0xEA18u },
    { "checkmark.square", 0xE73Au },
    { "checkmark.square.fill", 0xE73Au },
    { "chevron.down", 0xE70Du },
    { "chevron.left", 0xE76Bu },
    { "chevron.left.forwardslash.chevron.right", 0xE943u },
    { "chevron.right", 0xE76Cu },
    { "chevron.up", 0xE70Eu },
    { "circle.fill", 0xE915u },
    { "circle.lefthalf.filled", 0xE7A1u },
    { "clipboard", 0xE77Fu },
    { "clock", 0xE823u },
    { "clock.arrow.circlepath", 0xE81Cu },
    { "clock.badge.checkmark", 0xE930u },
    { "clock.badge.exclamationmark", 0xE823u },
    { "clock.fill", 0xE823u },
    { "cloud", 0xE753u },
    { "cloud.bolt.rain.fill", 0xE753u },
    { "cloud.drizzle.fill", 0xE753u },
    { "cloud.fill", 0xE753u },
    { "cloud.fog.fill", 0xE753u },
    { "cloud.heavyrain.fill", 0xE753u },
    { "cloud.moon.fill", 0xE708u },
    { "cloud.rain.fill", 0xE753u },
    { "cloud.sleet.fill", 0xE753u },
    { "cloud.snow.fill", 0xE753u },
    { "cloud.sun", 0xE706u },
    { "cloud.sun.fill", 0xE706u },
    { "command", 0xE765u },
    { "command.square", 0xE765u },
    { "computermouse.fill", 0xE962u },
    { "cpu", 0xE950u },
    { "cpu.fill", 0xE950u },
    { "cup.and.saucer", 0xEC32u },
    { "cup.and.saucer.fill", 0xEC32u },
    { "curlybraces", 0xE943u },
    { "delete.left", 0xE750u },
    { "desktopcomputer", 0xE7F4u },
    { "display", 0xE7F4u },
    { "doc", 0xE7C3u },
    { "doc.on.clipboard", 0xE77Fu },
    { "doc.on.clipboard.fill", 0xE77Fu },
    { "doc.on.doc", 0xE8C8u },
    { "doc.plaintext", 0xE8A5u },
    { "doc.text", 0xE8A5u },
    { "doc.text.magnifyingglass", 0xE721u },
    { "dock.rectangle", 0xE90Eu },
    { "dollarsign.circle", 0xE8C7u },
    { "dot.radiowaves.left.and.right", 0xE702u },
    { "drop", 0xEB42u },
    { "drop.fill", 0xEB42u },
    { "earpods", 0xF4C0u },
    { "eject.fill", 0xF847u },
    { "envelope", 0xE715u },
    { "envelope.fill", 0xE715u },
    { "equal", 0xE94Eu },
    { "equal.square.fill", 0xE94Eu },
    { "exclamationmark.circle.fill", 0xE783u },
    { "exclamationmark.magnifyingglass", 0xE721u },
    { "exclamationmark.triangle", 0xE7BAu },
    { "exclamationmark.triangle.fill", 0xE7BAu },
    { "externaldrive.badge.checkmark", 0xEDA2u },
    { "eye", 0xE890u },
    { "eye.fill", 0xE890u },
    { "eye.slash", 0xED1Au },
    { "eye.slash.circle", 0xED1Au },
    { "eye.slash.fill", 0xED1Au },
    { "eyedropper.halffull", 0xEF3Cu },
    { "face.smiling", 0xE76Eu },
    { "face.smiling.inverse", 0xE76Eu },
    { "folder", 0xE8B7u },
    { "folder.badge.gearshape", 0xE8F4u },
    { "folder.badge.plus", 0xE8F4u },
    { "folder.fill", 0xE8D5u },
    { "forward", 0xEB9Du },
    { "forward.end.fill", 0xE893u },
    { "forward.fill", 0xEB9Du },
    { "gamecontroller.fill", 0xE7FCu },
    { "gauge.with.dots.needle.33percent", 0xEC49u },
    { "gear", 0xE713u },
    { "gearshape", 0xE713u },
    { "gearshape.fill", 0xE713u },
    { "gift", 0xF133u },
    { "gift.fill", 0xF133u },
    { "globe", 0xE774u },
    { "hand.point.up.left.fill", 0xE8B0u },
    { "hand.raised", 0xE8B0u },
    { "hand.raised.fill", 0xE8B0u },
    { "hand.raised.slash", 0xE733u },
    { "hand.tap", 0xE8B0u },
    { "hand.wave.fill", 0xE8E1u },
    { "headphones", 0xE7F6u },
    { "heart", 0xEB51u },
    { "heart.fill", 0xEB52u },
    { "hourglass", 0xEA3Fu },
    { "house", 0xE80Fu },
    { "info.circle", 0xE946u },
    { "internaldrive", 0xEDA2u },
    { "internaldrive.fill", 0xEDA2u },
    { "key", 0xE8D7u },
    { "key.fill", 0xE8D7u },
    { "keyboard", 0xE765u },
    { "keyboard.badge.eye", 0xE765u },
    { "ladybug", 0xEBE8u },
    { "link", 0xE71Bu },
    { "link.badge.plus", 0xE71Bu },
    { "list.bullet", 0xE8FDu },
    { "list.bullet.clipboard", 0xE77Fu },
    { "list.bullet.rectangle", 0xE8FDu },
    { "location", 0xE81Du },
    { "location.fill", 0xE81Du },
    { "lock", 0xE72Eu },
    { "lock.fill", 0xE72Eu },
    { "lock.shield", 0xEA18u },
    { "lock.shield.fill", 0xEA18u },
    { "macwindow", 0xE7F4u },
    { "macwindow.on.rectangle", 0xE97Cu },
    { "magnifyingglass", 0xE721u },
    { "map", 0xE707u },
    { "mappin", 0xE707u },
    { "menubar.arrow.up.rectangle", 0xE90Eu },
    { "menubar.rectangle", 0xE90Eu },
    { "message", 0xE8BDu },
    { "message.fill", 0xE8BDu },
    { "mic", 0xE720u },
    { "mic.fill", 0xE720u },
    { "mic.slash", 0xEC54u },
    { "mic.slash.fill", 0xEC54u },
    { "minus", 0xE738u },
    { "minus.circle", 0xECC9u },
    { "minus.rectangle", 0xE738u },
    { "moon.fill", 0xE708u },
    { "moon.stars.fill", 0xE708u },
    { "moon.zzz.fill", 0xE708u },
    { "music.note", 0xE8D6u },
    { "network", 0xE774u },
    { "newspaper", 0xF000u },
    { "number", 0xE8EFu },
    { "number.square", 0xE8EFu },
    { "paintbrush.fill", 0xE771u },
    { "paintpalette", 0xE790u },
    { "paintpalette.fill", 0xE790u },
    { "pause.fill", 0xE769u },
    { "pencil", 0xE70Fu },
    { "person.2.crop.square.stack.fill", 0xE716u },
    { "person.2.fill", 0xE716u },
    { "person.2.wave.2", 0xE716u },
    { "person.crop.circle", 0xE77Bu },
    { "person.crop.circle.fill", 0xEA8Cu },
    { "person.fill", 0xEA8Cu },
    { "phone", 0xE717u },
    { "phone.fill", 0xE717u },
    { "photo", 0xE8B9u },
    { "photo.fill", 0xE8B9u },
    { "photo.on.rectangle", 0xEB9Fu },
    { "pin", 0xE718u },
    { "pin.fill", 0xE718u },
    { "pin.slash", 0xE77Au },
    { "play.circle", 0xE786u },
    { "play.circle.fill", 0xE786u },
    { "play.fill", 0xE768u },
    { "play.rectangle", 0xE786u },
    { "play.rectangle.on.rectangle", 0xE714u },
    { "playpause.fill", 0xE768u },
    { "plus", 0xE710u },
    { "plus.bubble", 0xE90Au },
    { "plus.circle", 0xE710u },
    { "plus.circle.fill", 0xE710u },
    { "plus.rectangle", 0xE710u },
    { "plus.square", 0xE710u },
    { "plus.square.on.square", 0xE710u },
    { "power", 0xE7E8u },
    { "power.circle.fill", 0xE7E8u },
    { "printer.fill", 0xE749u },
    { "puzzlepiece.extension", 0xEA86u },
    { "puzzlepiece.extension.fill", 0xEA86u },
    { "qrcode.viewfinder", 0xED14u },
    { "questionmark.bubble", 0xE897u },
    { "quicklinks.add", 0xE710u },
    { "quicklinks.list", 0xE8FDu },
    { "quicklinks.remove", 0xE738u },
    { "quote.bubble", 0xE8BDu },
    { "record.circle", 0xE7C8u },
    { "rectangle.3.group", 0xE80Au },
    { "rectangle.bottomhalf.inset.filled", 0xE90Eu },
    { "rectangle.bottomthird.inset.filled", 0xE90Eu },
    { "rectangle.center.inset.filled", 0xE746u },
    { "rectangle.center.inset.filled.badge.plus", 0xE746u },
    { "rectangle.dashed", 0xE746u },
    { "rectangle.dashed.badge.record", 0xE7C8u },
    { "rectangle.expand.vertical", 0xE746u },
    { "rectangle.inset.bottomleft.filled", 0xE90Cu },
    { "rectangle.inset.bottomright.filled", 0xE90Du },
    { "rectangle.inset.filled", 0xE746u },
    { "rectangle.inset.topleft.filled", 0xE90Cu },
    { "rectangle.inset.topright.filled", 0xE90Du },
    { "rectangle.leadingthird.inset.filled", 0xE90Cu },
    { "rectangle.lefthalf.inset.filled", 0xE90Cu },
    { "rectangle.on.rectangle", 0xE97Cu },
    { "rectangle.portrait.and.arrow.right", 0xF3B1u },
    { "rectangle.righthalf.inset.filled", 0xE90Du },
    { "rectangle.split.2x1", 0xE90Cu },
    { "rectangle.split.3x1", 0xE90Cu },
    { "rectangle.stack", 0xE97Cu },
    { "rectangle.stack.badge.minus", 0xE97Cu },
    { "rectangle.tophalf.inset.filled", 0xE90Eu },
    { "rectangle.trailingthird.inset.filled", 0xE90Du },
    { "repeat", 0xE8EEu },
    { "return", 0xE751u },
    { "safari", 0xE774u },
    { "scissors", 0xE8C6u },
    { "server.rack", 0xE83Bu },
    { "shift", 0xE752u },
    { "shippingbox", 0xE7B8u },
    { "signature", 0xE929u },
    { "slider.horizontal.3", 0xE9E9u },
    { "snippets.add", 0xE710u },
    { "snippets.list", 0xE8FDu },
    { "snippets.remove", 0xE738u },
    { "speaker.minus", 0xE993u },
    { "speaker.minus.fill", 0xE993u },
    { "speaker.plus", 0xE995u },
    { "speaker.plus.fill", 0xE995u },
    { "speaker.slash", 0xE74Fu },
    { "speaker.slash.fill", 0xE74Fu },
    { "speaker.wave.1.fill", 0xE993u },
    { "speaker.wave.2", 0xE994u },
    { "speaker.wave.2.fill", 0xE994u },
    { "speaker.wave.3.fill", 0xE995u },
    { "square.and.arrow.down", 0xE896u },
    { "square.and.pencil", 0xE70Fu },
    { "square.grid.2x2", 0xE8A9u },
    { "square.grid.2x2.fill", 0xE8A9u },
    { "square.on.square", 0xE97Cu },
    { "square.stack.3d.up", 0xE8C8u },
    { "square.stack.3d.up.fill", 0xE8C8u },
    { "star", 0xE734u },
    { "star.fill", 0xE735u },
    { "stop.circle", 0xE71Au },
    { "stop.circle.fill", 0xE71Au },
    { "sun.max", 0xE706u },
    { "sun.max.fill", 0xE706u },
    { "tag", 0xE8ECu },
    { "terminal", 0xE756u },
    { "terminal.fill", 0xE756u },
    { "text.alignleft", 0xE8E4u },
    { "text.badge.xmark", 0xE894u },
    { "text.cursor", 0xE933u },
    { "text.insert", 0xE933u },
    { "text.line.first.and.arrowtriangle.forward", 0xE8FDu },
    { "text.quote", 0xE8BDu },
    { "text.viewfinder", 0xE773u },
    { "textformat", 0xE8ACu },
    { "textformat.size", 0xE8E9u },
    { "textformat.size.larger", 0xE8E8u },
    { "textformat.size.smaller", 0xE8E7u },
    { "thermometer.medium", 0xE9CAu },
    { "timer", 0xE916u },
    { "touchid", 0xE928u },
    { "trash", 0xE74Du },
    { "trash.fill", 0xE74Du },
    { "trash.slash", 0xE74Du },
    { "tray.full", 0xE7B8u },
    { "video", 0xE714u },
    { "video.fill", 0xE714u },
    { "video.slash", 0xE8CDu },
    { "video.slash.fill", 0xE8CDu },
    { "viewfinder", 0xE773u },
    { "wand.and.stars", 0xE794u },
    { "waveform", 0xE93Eu },
    { "waveform.circle", 0xE93Eu },
    { "wifi", 0xE701u },
    { "wrench.and.screwdriver", 0xE90Fu },
    { "xmark", 0xE711u },
    { "xmark.bin", 0xE74Du },
    { "xmark.circle", 0xEA39u },
    { "xmark.circle.fill", 0xEA39u },
    { "xmark.square", 0xE711u },
};

static inline uint32_t sbw_glyph_symbol_cp(const char *name, uint32_t len) {
    if (!name || len == 0u || len > 128u) return 0u;
    for (size_t i = 0; i < sizeof(sbw_symbol_map) / sizeof(sbw_symbol_map[0]); i++) {
        const char *n = sbw_symbol_map[i].name;
        size_t nl = strlen(n);
        if (nl == (size_t)len && memcmp(n, name, nl) == 0) return sbw_symbol_map[i].cp;
    }
    return 0u;
}

static inline bool sbw_glyph_symbol(const char *name, uint32_t len, uint32_t weight,
                                    uint32_t pw, uint32_t ph, uint8_t *out_rgba) {
    uint32_t cp = sbw_glyph_symbol_cp(name, len);
    if (cp == 0u) return false;
    return sbw_dw_render_codepoint(cp, weight, false, pw, ph, out_rgba);
}

#endif // SWITCHBLADE_WIN_ICON_DWRITE_H
