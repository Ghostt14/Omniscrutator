// libs: windowsapp.lib (WinRT) windowscodecs.lib (WIC) ole32.lib (COM)
//
// Local image OCR for the Windows DesktopHost (libs/switchblade_host/win/ocr_win.c).
//
// Windows.Media.Ocr is WinRT-only and the C++/WinRT projection is not available to this C build,
// so this slice drives the same engine through the raw WinRT C ABI from the installed SDK:
//   WIC decode -> BGRA SoftwareBitmap -> OcrEngine.RecognizeAsync -> UTF-8 TSV record.
// It mirrors libs/switchblade_host/mac/sys_media_mac.m: a serial worker and a bounded FIFO of
// "<path>\t<text>" records, drained by switchblade_mac_ocr_drain and announced with
// SWITCHBLADE_MENU_CLIP_OCR_READY. A missing or undecodable image still yields "<path>\t" so Blood
// marks the clip's OCR complete, exactly like the macOS implementation.
//
// Screen OCR uses the same recognizer on a user-selected rectangle in memory.
//
// Text crosses the ABI as UTF-8 and is converted to UTF-16/HSTRING at the WinRT boundary.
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
#include <dwmapi.h>
#include <objbase.h>
#include <wincodec.h>
#include <roapi.h>
#include <asyncinfo.h>
#include <windows.foundation.h>
#include <windows.globalization.h>
#include <windows.graphics.imaging.h>
#include <windows.media.ocr.h>
#include <windows.storage.streams.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "switchblade_abi.h"
#include "ocr_win_core.h"

// OcrEngine.MaxImageDimension is queried at runtime; this conservative fallback is used only when
// the query fails. Larger images are downscaled with WIC before recognition.
#define OCR_DEFAULT_MAX_DIM      2600u
#define OCR_MAX_SOURCE_DIM       16384u
#define OCR_MAX_SOURCE_PIXELS    (64u * 1024u * 1024u)
#define OCR_TEXT_MAX             4096u
#define OCR_FIFO_CAP             256u
#define OCR_WAIT_MS              30000u
#define OCR_MAX_PATH_BYTES       (8192u - OCR_TEXT_MAX - 1u) // HostDrainOp.Ocr record minus tab and text

// WinRT C headers only declare parameterized IIDs; define the ones this file activates or queries.
// (The literal GUIDs are the MIDL_INTERFACE values in windows.media.ocr.h and friends.)
static const GUID k_iid_ocr_engine_statics = {
    0x5bffa85a, 0x3384, 0x3540, { 0x99, 0x40, 0x69, 0x91, 0x20, 0xd4, 0x28, 0xa8 }
};
static const GUID k_iid_software_bitmap_statics = {
    0xdf0385db, 0x672f, 0x4a9d, { 0x80, 0x6e, 0xc2, 0x44, 0x2f, 0x34, 0x3e, 0x86 }
};
static const GUID k_iid_buffer_factory = {
    0x71af914d, 0xc10f, 0x484b, { 0xbc, 0x50, 0x14, 0xbc, 0x62, 0x3b, 0x3a, 0x27 }
};
static const GUID k_iid_buffer_byte_access = {
    0x905a0fef, 0xbc53, 0x11df, { 0x8c, 0x49, 0x00, 0x1e, 0x4f, 0xc6, 0x86, 0xda }
};
static const GUID k_iid_async_info = {
    0x00000036, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 }
};

// Notify the panel when an image finishes, including empty results.
extern uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);

// IBufferByteAccess is C++-only in robuffer.h; its ABI is one IUnknown slot plus Buffer().
typedef struct OcrBufferByteAccess OcrBufferByteAccess;
typedef struct OcrBufferByteAccessVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(OcrBufferByteAccess *This, REFIID riid, void **ppvObject);
    ULONG (STDMETHODCALLTYPE *AddRef)(OcrBufferByteAccess *This);
    ULONG (STDMETHODCALLTYPE *Release)(OcrBufferByteAccess *This);
    HRESULT (STDMETHODCALLTYPE *Buffer)(OcrBufferByteAccess *This, BYTE **value);
} OcrBufferByteAccessVtbl;
struct OcrBufferByteAccess {
    const OcrBufferByteAccessVtbl *lpVtbl;
};

// ---------------------------------------------------------------------------
// UTF-8 helpers
// ---------------------------------------------------------------------------
static size_t ocr_utf8_floor(const uint8_t *bytes, size_t len, size_t max_len) {
    if (!bytes || len == 0u || max_len == 0u) return 0u;
    if (max_len >= len) return len;
    size_t n = max_len;
    while (n > 0u && (bytes[n] & 0xC0u) == 0x80u) n--;
    return n;
}

static char *ocr_hstring_to_utf8(HSTRING h, size_t *out_len) {
    if (out_len) *out_len = 0u;
    if (!h) return NULL;
    UINT32 wlen = 0u;
    const wchar_t *w = WindowsGetStringRawBuffer(h, &wlen);
    if (!w || wlen == 0u || wlen > 0x7FFFFFFFu) return NULL;
    int need = WideCharToMultiByte(CP_UTF8, 0, w, (int)wlen, NULL, 0, NULL, NULL);
    if (need <= 0) return NULL;
    char *raw = (char *)malloc((size_t)need + 1u);
    if (!raw) return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, w, (int)wlen, raw, need, NULL, NULL) != need) {
        free(raw);
        return NULL;
    }
    raw[need] = '\0';
    if (out_len) *out_len = (size_t)need;
    return raw;
}

// Sanitizes an OCR HSTRING into UTF-8 (single-line TSV field when keep_lines is false, or
// newline-joined lines for Screen OCR when keep_lines is true).
static void ocr_text_from_hstring(HSTRING h, char *dst, size_t cap, bool keep_lines) {
    if (!dst || cap < 2u) return;
    dst[0] = '\0';
    size_t rlen = 0u;
    char *raw = ocr_hstring_to_utf8(h, &rlen);
    if (!raw) return;
    (void)sb_ocr_clean_utf8(raw, rlen, dst, cap, keep_lines);
    free(raw);
}

// Reads OcrResult.Lines and joins non-empty sanitized lines with '\n' so Screen OCR preserves
// line breaks (OcrResult.Text joins lines with spaces on Windows).
static bool ocr_text_from_lines(__x_ABI_CWindows_CMedia_COcr_CIOcrResult *result,
                                char *dst, size_t cap) {
    if (!result || !dst || cap < 2u) return false;
    dst[0] = '\0';
    __FIVectorView_1_Windows__CMedia__COcr__COcrLine *lines = NULL;
    if (FAILED(result->lpVtbl->get_Lines(result, &lines)) || !lines) return false;
    UINT32 count = 0u;
    if (FAILED(lines->lpVtbl->get_Size(lines, &count))) {
        lines->lpVtbl->Release(lines);
        return false;
    }
    size_t len = 0u;
    bool ok = true;
    for (UINT32 i = 0u; i < count; i++) {
        __x_ABI_CWindows_CMedia_COcr_CIOcrLine *line = NULL;
        if (FAILED(lines->lpVtbl->GetAt(lines, i, &line)) || !line) {
            ok = false;
            break;
        }
        HSTRING lh = NULL;
        bool del_lh = false;
        HRESULT lhr = line->lpVtbl->get_Text(line, &lh);
        if (sb_ocr_consume_text_result((int32_t)lhr, lh != NULL, &del_lh)) {
            size_t rlen = 0u;
            char *raw = ocr_hstring_to_utf8(lh, &rlen);
            if (raw) {
                sb_ocr_append_line_utf8(dst, cap, &len, raw, rlen);
                free(raw);
            }
            if (del_lh) WindowsDeleteString(lh);
        } else {
            ok = false;
        }
        line->lpVtbl->Release(line);
        if (!ok || len + 1u >= cap) break;
    }
    lines->lpVtbl->Release(lines);
    if (!ok) dst[0] = '\0';
    return ok;
}

static wchar_t *ocr_wide_path(const uint8_t *path, uint64_t len) {
    if (!path || len == 0u || len > OCR_MAX_PATH_BYTES) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)path, (int)len, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *out = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!out) return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)path, (int)len, out, need) != need) {
        free(out);
        return NULL;
    }
    out[need] = 0;
    return out;
}

// ---------------------------------------------------------------------------
// Bounded FIFO of UTF-8 records (drop oldest on overflow; floor on drain)
// ---------------------------------------------------------------------------
static SRWLOCK g_ocr_fifo_lock = SRWLOCK_INIT;
static char *g_ocr_fifo[OCR_FIFO_CAP];
static size_t g_ocr_fifo_head = 0u;
static size_t g_ocr_fifo_count = 0u;

static void ocr_fifo_push(char *rec) {
    if (!rec) return;
    AcquireSRWLockExclusive(&g_ocr_fifo_lock);
    if (g_ocr_fifo_count == OCR_FIFO_CAP) {
        free(g_ocr_fifo[g_ocr_fifo_head]);
        g_ocr_fifo[g_ocr_fifo_head] = NULL;
        g_ocr_fifo_head = (g_ocr_fifo_head + 1u) % OCR_FIFO_CAP;
        g_ocr_fifo_count--;
    }
    size_t tail = (g_ocr_fifo_head + g_ocr_fifo_count) % OCR_FIFO_CAP;
    g_ocr_fifo[tail] = rec;
    g_ocr_fifo_count++;
    ReleaseSRWLockExclusive(&g_ocr_fifo_lock);
}

static uint64_t ocr_fifo_drain(uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0u) return 0u;
    char *rec = NULL;
    AcquireSRWLockExclusive(&g_ocr_fifo_lock);
    if (g_ocr_fifo_count > 0u) {
        rec = g_ocr_fifo[g_ocr_fifo_head];
        g_ocr_fifo[g_ocr_fifo_head] = NULL;
        g_ocr_fifo_head = (g_ocr_fifo_head + 1u) % OCR_FIFO_CAP;
        g_ocr_fifo_count--;
    }
    ReleaseSRWLockExclusive(&g_ocr_fifo_lock);
    if (!rec) return 0u;
    size_t n = ocr_utf8_floor((const uint8_t *)rec, strlen(rec), (size_t)cap);
    if (n > 0u) memcpy(buf, rec, n);
    free(rec);
    return (uint64_t)n;
}

// ---------------------------------------------------------------------------
// WinRT activation and OCR pipeline
// ---------------------------------------------------------------------------
static void *ocr_activate(const wchar_t *runtime_class, const GUID *iid) {
    if (!runtime_class || !iid) return NULL;
    HSTRING cls = NULL;
    if (FAILED(WindowsCreateString(runtime_class, (UINT32)wcslen(runtime_class), &cls))) return NULL;
    void *factory = NULL;
    HRESULT hr = RoGetActivationFactory(cls, iid, &factory);
    WindowsDeleteString(cls);
    return SUCCEEDED(hr) ? factory : NULL;
}

static __x_ABI_CWindows_CMedia_COcr_CIOcrEngine *ocr_engine_open(uint32_t *max_dim) {
    if (max_dim) *max_dim = OCR_DEFAULT_MAX_DIM;
    __x_ABI_CWindows_CMedia_COcr_CIOcrEngineStatics *statics =
        (__x_ABI_CWindows_CMedia_COcr_CIOcrEngineStatics *)ocr_activate(
            RuntimeClass_Windows_Media_Ocr_OcrEngine, &k_iid_ocr_engine_statics);
    if (!statics) return NULL;
    if (max_dim) {
        UINT32 dim = 0u;
        if (SUCCEEDED(statics->lpVtbl->get_MaxImageDimension(statics, &dim)) &&
            dim > 0u && dim <= OCR_MAX_SOURCE_DIM) {
            *max_dim = (uint32_t)dim;
        }
    }
    __x_ABI_CWindows_CMedia_COcr_CIOcrEngine *engine = NULL;
    (void)statics->lpVtbl->TryCreateFromUserProfileLanguages(statics, &engine);
    if (!engine) {
        // Fall back to the first installed OCR language when the user profile has none.
        __FIVectorView_1_Windows__CGlobalization__CLanguage *langs = NULL;
        if (SUCCEEDED(statics->lpVtbl->get_AvailableRecognizerLanguages(statics, &langs)) && langs) {
            UINT32 count = 0u;
            if (SUCCEEDED(langs->lpVtbl->get_Size(langs, &count))) {
                for (UINT32 i = 0u; i < count && !engine; i++) {
                    __x_ABI_CWindows_CGlobalization_CILanguage *lang = NULL;
                    if (SUCCEEDED(langs->lpVtbl->GetAt(langs, i, &lang)) && lang) {
                        __x_ABI_CWindows_CMedia_COcr_CIOcrEngine *fallback = NULL;
                        (void)statics->lpVtbl->TryCreateFromLanguage(statics, lang, &fallback);
                        engine = fallback;
                        lang->lpVtbl->Release(lang);
                    }
                }
            }
            langs->lpVtbl->Release(langs);
        }
    }
    statics->lpVtbl->Release(statics);
    return engine;
}

typedef struct {
    IWICImagingFactory *factory;
} OcrWic;

// The OCR worker calls RoInitialize(RO_INIT_MULTITHREADED) first, which also initializes COM for the
// thread; WIC is apartment-agnostic, so only the factory is created here.
static bool ocr_wic_open(OcrWic *w) {
    if (!w) return false;
    memset(w, 0, sizeof(*w));
    HRESULT hr = CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                  &IID_IWICImagingFactory, (void **)&w->factory);
    if (FAILED(hr) || !w->factory) {
        w->factory = NULL;
        return false;
    }
    return true;
}

static void ocr_wic_close(OcrWic *w) {
    if (!w) return;
    if (w->factory) {
        w->factory->lpVtbl->Release(w->factory);
        w->factory = NULL;
    }
}

// Decodes path through WIC to opaque BGRA8, downscaling to the OCR engine's maximum dimension and
// compositing transparency over white so screenshots with alpha stay readable.
static uint8_t *ocr_decode_bgra(const wchar_t *path, uint32_t max_dim,
                                uint32_t *out_w, uint32_t *out_h) {
    if (!path || !out_w || !out_h) return NULL;
    *out_w = 0u;
    *out_h = 0u;
    OcrWic wic;
    if (!ocr_wic_open(&wic)) return NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICBitmapScaler *scaler = NULL;
    IWICFormatConverter *converter = NULL;
    uint8_t *pixels = NULL;
    UINT w = 0u;
    UINT h = 0u;

    if (FAILED(wic.factory->lpVtbl->CreateDecoderFromFilename(
            wic.factory, path, NULL, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) || !decoder) {
        goto cleanup;
    }
    if (FAILED(decoder->lpVtbl->GetFrame(decoder, 0u, &frame)) || !frame) goto cleanup;
    if (FAILED(frame->lpVtbl->GetSize(frame, &w, &h)) || w == 0u || h == 0u ||
        w > OCR_MAX_SOURCE_DIM || h > OCR_MAX_SOURCE_DIM) goto cleanup;
    if ((uint64_t)w * (uint64_t)h > (uint64_t)OCR_MAX_SOURCE_PIXELS) goto cleanup;

    IWICBitmapSource *source = (IWICBitmapSource *)(void *)frame;
    if (max_dim > 0u && (w > max_dim || h > max_dim)) {
        uint32_t longest = w > h ? (uint32_t)w : (uint32_t)h;
        UINT sw = (UINT)sb_ocr_scaled_dim((uint32_t)w, longest, max_dim);
        UINT sh = (UINT)sb_ocr_scaled_dim((uint32_t)h, longest, max_dim);
        if (sw == 0u || sh == 0u) goto cleanup;
        if (FAILED(wic.factory->lpVtbl->CreateBitmapScaler(wic.factory, &scaler)) || !scaler) goto cleanup;
        if (FAILED(scaler->lpVtbl->Initialize(scaler, (IWICBitmapSource *)(void *)frame,
                                                sw, sh, WICBitmapInterpolationModeFant))) goto cleanup;
        source = (IWICBitmapSource *)(void *)scaler;
        w = sw;
        h = sh;
    }

    if (FAILED(wic.factory->lpVtbl->CreateFormatConverter(wic.factory, &converter)) || !converter) goto cleanup;
    if (FAILED(converter->lpVtbl->Initialize(converter, source, &GUID_WICPixelFormat32bppPBGRA,
                                             WICBitmapDitherTypeNone, NULL, 0.0,
                                             WICBitmapPaletteTypeCustom))) goto cleanup;
    size_t stride = (size_t)w * 4u;
    if (stride == 0u || (size_t)h > SIZE_MAX / stride) goto cleanup;
    uint64_t n = (uint64_t)stride * (uint64_t)h;
    if (n == 0u || n > (uint64_t)OCR_MAX_SOURCE_PIXELS * 4u) goto cleanup;
    pixels = (uint8_t *)malloc((size_t)n);
    if (!pixels) goto cleanup;
    if (FAILED(converter->lpVtbl->CopyPixels(converter, NULL, (UINT)stride, (UINT)n, pixels))) {
        free(pixels);
        pixels = NULL;
        goto cleanup;
    }
    // Premultiplied BGRA over white, then force opacity for the SoftwareBitmap.
    for (size_t i = 0u; i + 3u < (size_t)n; i += 4u) {
        unsigned a = pixels[i + 3u];
        unsigned b = (unsigned)pixels[i] + (255u - a);
        unsigned g = (unsigned)pixels[i + 1u] + (255u - a);
        unsigned r = (unsigned)pixels[i + 2u] + (255u - a);
        pixels[i] = (uint8_t)(b > 255u ? 255u : b);
        pixels[i + 1u] = (uint8_t)(g > 255u ? 255u : g);
        pixels[i + 2u] = (uint8_t)(r > 255u ? 255u : r);
        pixels[i + 3u] = 255u;
    }
    *out_w = (uint32_t)w;
    *out_h = (uint32_t)h;

cleanup:
    if (converter) converter->lpVtbl->Release(converter);
    if (scaler) scaler->lpVtbl->Release(scaler);
    if (frame) frame->lpVtbl->Release(frame);
    if (decoder) decoder->lpVtbl->Release(decoder);
    ocr_wic_close(&wic);
    return pixels;
}

static __x_ABI_CWindows_CGraphics_CImaging_CISoftwareBitmap *ocr_software_bitmap(
    const uint8_t *pixels, uint32_t w, uint32_t h) {
    if (!pixels || w == 0u || h == 0u) return NULL;
    uint64_t n64 = (uint64_t)w * (uint64_t)h * 4u;
    if (n64 == 0u || n64 > UINT32_MAX) return NULL;
    __x_ABI_CWindows_CGraphics_CImaging_CISoftwareBitmapStatics *statics =
        (__x_ABI_CWindows_CGraphics_CImaging_CISoftwareBitmapStatics *)ocr_activate(
            RuntimeClass_Windows_Graphics_Imaging_SoftwareBitmap, &k_iid_software_bitmap_statics);
    if (!statics) return NULL;
    __x_ABI_CWindows_CStorage_CStreams_CIBufferFactory *factory =
        (__x_ABI_CWindows_CStorage_CStreams_CIBufferFactory *)ocr_activate(
            RuntimeClass_Windows_Storage_Streams_Buffer, &k_iid_buffer_factory);
    if (!factory) {
        statics->lpVtbl->Release(statics);
        return NULL;
    }
    __x_ABI_CWindows_CStorage_CStreams_CIBuffer *buffer = NULL;
    __x_ABI_CWindows_CGraphics_CImaging_CISoftwareBitmap *bitmap = NULL;
    OcrBufferByteAccess *access = NULL;
    if (SUCCEEDED(factory->lpVtbl->Create(factory, (UINT32)n64, &buffer)) && buffer) {
        BYTE *dst = NULL;
        if (SUCCEEDED(buffer->lpVtbl->put_Length(buffer, (UINT32)n64)) &&
            SUCCEEDED(buffer->lpVtbl->QueryInterface(buffer, &k_iid_buffer_byte_access, (void **)&access)) &&
            access) {
            if (SUCCEEDED(access->lpVtbl->Buffer(access, &dst)) && dst) {
                memcpy(dst, pixels, (size_t)n64);
                (void)statics->lpVtbl->CreateCopyFromBuffer(
                    statics, buffer, BitmapPixelFormat_Bgra8, (INT32)w, (INT32)h, &bitmap);
            }
        }
    }
    if (access) access->lpVtbl->Release(access);
    if (buffer) buffer->lpVtbl->Release(buffer);
    factory->lpVtbl->Release(factory);
    statics->lpVtbl->Release(statics);
    return bitmap;
}

// Waits on IAsyncInfo without a completion delegate; the worker thread is dedicated to OCR.
static HRESULT ocr_wait_operation(__FIAsyncOperation_1_Windows__CMedia__COcr__COcrResult *op,
                                  __x_ABI_CWindows_CMedia_COcr_CIOcrResult **out) {
    if (!op || !out) return E_POINTER;
    *out = NULL;
    IAsyncInfo *info = NULL;
    HRESULT hr = op->lpVtbl->QueryInterface(op, &k_iid_async_info, (void **)&info);
    if (FAILED(hr) || !info) return FAILED(hr) ? hr : E_NOINTERFACE;
    ULONGLONG deadline = GetTickCount64() + (ULONGLONG)OCR_WAIT_MS;
    for (;;) {
        AsyncStatus status = Started;
        hr = info->lpVtbl->get_Status(info, &status);
        if (FAILED(hr) || status != Started) break;
        if (GetTickCount64() >= deadline) {
            (void)info->lpVtbl->Cancel(info);
            hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            break;
        }
        Sleep(5u);
    }
    info->lpVtbl->Release(info);
    if (FAILED(hr)) return hr;
    return op->lpVtbl->GetResults(op, out);
}

static bool ocr_pixels(__x_ABI_CWindows_CMedia_COcr_CIOcrEngine *engine, const uint8_t *pixels,
                       uint32_t w, uint32_t h, char *text, size_t cap, bool keep_lines) {
    bool ok = false;
    text[0] = 0;
    __x_ABI_CWindows_CGraphics_CImaging_CISoftwareBitmap *bitmap = ocr_software_bitmap(pixels, w, h);
    if (bitmap) {
        __FIAsyncOperation_1_Windows__CMedia__COcr__COcrResult *op = NULL;
        HRESULT hr = engine->lpVtbl->RecognizeAsync(engine, bitmap, &op);
        if (SUCCEEDED(hr) && op) {
            __x_ABI_CWindows_CMedia_COcr_CIOcrResult *result = NULL;
            hr = ocr_wait_operation(op, &result);
            if (SUCCEEDED(hr) && result) {
                if (keep_lines) ok = ocr_text_from_lines(result, text, cap);
                if (!ok) {
                    HSTRING raw = NULL;
                    bool delete_raw = false;
                    HRESULT text_hr = result->lpVtbl->get_Text(result, &raw);
                    if (sb_ocr_consume_text_result((int32_t)text_hr, raw != NULL, &delete_raw)) {
                        ocr_text_from_hstring(raw, text, cap, keep_lines);
                        ok = true;
                        if (delete_raw) WindowsDeleteString(raw);
                    }
                }
                result->lpVtbl->Release(result);
            }
            op->lpVtbl->Release(op);
        }
        bitmap->lpVtbl->Release(bitmap);
    }
    return ok;
}

static void ocr_recognize(const wchar_t *path, char *text, size_t cap) {
    if (!path || !text || cap == 0u) return;
    text[0] = '\0';
    uint32_t max_dim = OCR_DEFAULT_MAX_DIM;
    __x_ABI_CWindows_CMedia_COcr_CIOcrEngine *engine = ocr_engine_open(&max_dim);
    if (!engine) return;
    uint32_t w = 0u;
    uint32_t h = 0u;
    uint8_t *pixels = ocr_decode_bgra(path, max_dim, &w, &h);
    if (pixels) {
        (void)ocr_pixels(engine, pixels, w, h, text, cap, false);
        free(pixels);
    }
    engine->lpVtbl->Release(engine);
}

// ---------------------------------------------------------------------------
// Serial OCR worker
// ---------------------------------------------------------------------------
typedef struct OcrJob {
    struct OcrJob *next;
    uint64_t host;
    wchar_t *path;
    char *path_utf8;
} OcrJob;

static SRWLOCK g_ocr_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_ocr_cv = CONDITION_VARIABLE_INIT;
static OcrJob *g_ocr_head = NULL;
static OcrJob *g_ocr_tail = NULL;
static size_t g_ocr_pending;
static bool g_ocr_worker_started = false;

static void ocr_job_free(OcrJob *job) {
    if (!job) return;
    free(job->path);
    free(job->path_utf8);
    free(job);
}

static void ocr_notify(uint64_t host) {
    if (host != 0u) {
        (void)blood_ui_post_event(host, SWITCHBLADE_EV_MENU, 0u,
                                  (int64_t)SWITCHBLADE_MENU_CLIP_OCR_READY, 0);
    }
}

static DWORD WINAPI ocr_worker_thread(LPVOID param) {
    (void)param;
    bool ro_ready = SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED));
    for (;;) {
        AcquireSRWLockExclusive(&g_ocr_lock);
        while (!g_ocr_head) {
            (void)SleepConditionVariableSRW(&g_ocr_cv, &g_ocr_lock, INFINITE, 0u);
        }
        OcrJob *job = g_ocr_head;
        g_ocr_head = job->next;
        g_ocr_pending--;
        if (!g_ocr_head) g_ocr_tail = NULL;
        ReleaseSRWLockExclusive(&g_ocr_lock);

        char text[OCR_TEXT_MAX + 1u];
        text[0] = '\0';
        if (ro_ready) ocr_recognize(job->path, text, sizeof(text));

        size_t plen = strlen(job->path_utf8);
        size_t tlen = strlen(text);
        char *rec = (char *)malloc(plen + 1u + tlen + 1u);
        if (rec) {
            memcpy(rec, job->path_utf8, plen);
            rec[plen] = '\t';
            memcpy(rec + plen + 1u, text, tlen);
            rec[plen + 1u + tlen] = '\0';
            ocr_fifo_push(rec);
        }
        ocr_notify(job->host);
        ocr_job_free(job);
    }
    return 0u;
}

uint64_t switchblade_mac_ocr_image(uint64_t host, const uint8_t *path, uint64_t path_len) {
    if (host == 0u || !path || path_len == 0u || path_len > OCR_MAX_PATH_BYTES) return 0u;
    // Results are keyed by the complete path. Never rewrite or truncate it.
    for (size_t i = 0; i < path_len; ++i) if (path[i] < 0x20u) return 0u;
    wchar_t *wpath = ocr_wide_path(path, path_len);
    if (!wpath) return 0u;
    OcrJob *job = (OcrJob *)calloc(1u, sizeof(OcrJob));
    char *raw = (char *)malloc((size_t)path_len + 1u);
    if (!job || !raw) {
        free(wpath);
        free(raw);
        free(job);
        return 0u;
    }
    memcpy(raw, path, (size_t)path_len);
    raw[path_len] = '\0';
    job->host = host;
    job->path = wpath;
    job->path_utf8 = raw;

    AcquireSRWLockExclusive(&g_ocr_lock);
    if (g_ocr_pending >= OCR_FIFO_CAP) {
        ReleaseSRWLockExclusive(&g_ocr_lock);
        ocr_job_free(job);
        return 0u;
    }
    if (!g_ocr_worker_started) {
        HANDLE thread = CreateThread(NULL, 0u, ocr_worker_thread, NULL, 0u, NULL);
        if (!thread) {
            ReleaseSRWLockExclusive(&g_ocr_lock);
            ocr_job_free(job);
            return 0u;
        }
        CloseHandle(thread);
        g_ocr_worker_started = true;
    }
    if (g_ocr_tail) g_ocr_tail->next = job;
    else g_ocr_head = job;
    g_ocr_tail = job;
    g_ocr_pending++;
    WakeConditionVariable(&g_ocr_cv);
    ReleaseSRWLockExclusive(&g_ocr_lock);
    return 1u;
}

uint64_t switchblade_mac_ocr_drain(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    return ocr_fifo_drain(buf, cap);
}

// Pick a rectangle in physical virtual-desktop coordinates. Only read the selected rectangle,
// after the user releases the mouse and the overlay is gone. Nothing is written to disk.
typedef struct {
    POINT start, end;
    BOOL dragging, accepted, done;
} ScreenPick;

static RECT screen_bounds(const ScreenPick *p) {
    RECT r = {
        p->start.x < p->end.x ? p->start.x : p->end.x,
        p->start.y < p->end.y ? p->start.y : p->end.y,
        p->start.x > p->end.x ? p->start.x : p->end.x,
        p->start.y > p->end.y ? p->start.y : p->end.y
    };
    return r;
}

static LRESULT CALLBACK screen_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    ScreenPick *p = (ScreenPick *)GetWindowLongPtrW(w, GWLP_USERDATA);
    if (msg == WM_NCCREATE) {
        p = ((CREATESTRUCTW *)lp)->lpCreateParams;
        SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)p);
    }
    if (!p) return DefWindowProcW(w, msg, wp, lp);
    switch (msg) {
        case WM_LBUTTONDOWN:
            if (!GetCursorPos(&p->start)) { p->done = TRUE; return 0; }
            p->dragging = TRUE;
            p->end = p->start;
            SetCapture(w);
            if (GetCapture() != w) p->done = TRUE;
            return 0;
        case WM_MOUSEMOVE:
        case WM_LBUTTONUP:
            if (p->dragging && GetCursorPos(&p->end)) {
                if (msg == WM_LBUTTONUP && GetCapture() == w) {
                    p->accepted = TRUE;
                    p->done = TRUE;
                } else {
                    InvalidateRect(w, NULL, FALSE);
                }
            }
            return 0;
        case WM_KEYDOWN:
            if (wp != VK_ESCAPE) break;
            p->done = TRUE;
            return 0;
        case WM_ACTIVATEAPP:
            if (wp) break;
            p->done = TRUE;
            return 0;
        case WM_CAPTURECHANGED:
        case WM_CANCELMODE:
        case WM_RBUTTONDOWN:
        case WM_DISPLAYCHANGE:
        case WM_CLOSE:
        case WM_TIMER:
            p->done = TRUE;
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(w, &ps);
            FillRect(dc, &ps.rcPaint, GetStockObject(BLACK_BRUSH));
            if (p->dragging) {
                RECT r = screen_bounds(p);
                MapWindowPoints(NULL, w, (POINT *)&r, 2);
                FillRect(dc, &r, GetStockObject(WHITE_BRUSH));
            }
            EndPaint(w, &ps);
            return 0;
        }
    }
    return DefWindowProcW(w, msg, wp, lp);
}

static bool screen_pick(RECT *out) {
    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSW cls = { .lpfnWndProc = screen_proc, .hInstance = inst,
        .hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32515)), .lpszClassName = L"Switchblade.ScreenOCR" };
    if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    ScreenPick p = {0};
    HWND w = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        cls.lpszClassName, L"Switchblade - Select text (Esc to cancel)", WS_POPUP,
        GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
        GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN),
        NULL, NULL, inst, &p);
    if (!w) return false;
    if (SetLayeredWindowAttributes(w, RGB(255,255,255), 84, LWA_COLORKEY | LWA_ALPHA) &&
        SetTimer(w, 1, 120000, NULL)) {
        ShowWindow(w, SW_SHOW);
        (void)SetWindowPos(w, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        if (SetForegroundWindow(w) || GetForegroundWindow() == w) (void)SetFocus(w);
        MSG msg;
        while (!p.done && GetMessageW(&msg, NULL, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (GetCapture() == w) ReleaseCapture();
    DestroyWindow(w);
    *out = screen_bounds(&p);
    return p.accepted && out->right - out->left >= 3 && out->bottom - out->top >= 3;
}

static uint8_t *screen_bgra(HDC src, RECT r, uint32_t max_dim, uint32_t *w, uint32_t *h) {
    int width = r.right - r.left, height = r.bottom - r.top;
    if (!src || width < 3 || height < 3 || !max_dim) return NULL;
    if (max_dim > OCR_MAX_SOURCE_DIM) max_dim = OCR_MAX_SOURCE_DIM;
    SbOcrCapturePlan plan = {0};
    if (!sb_ocr_plan_capture_size((uint32_t)width, (uint32_t)height, max_dim, &plan)) return NULL;
    size_t count = (size_t)plan.out_w * (size_t)plan.out_h;
    if (!count || count > OCR_MAX_SOURCE_PIXELS) return NULL;
    HDC dc = CreateCompatibleDC(src);
    if (!dc) return NULL;
    BITMAPINFO info = { .bmiHeader = { .biSize = sizeof(BITMAPINFOHEADER), .biWidth = (LONG)plan.scaled_w,
        .biHeight = -(LONG)plan.scaled_h, .biPlanes = 1, .biBitCount = 32, .biCompression = BI_RGB } };
    void *bits = NULL;
    uint8_t *pixels = NULL;
    HBITMAP image = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, NULL, 0);
    if (image && bits) {
        HGDIOBJ old = SelectObject(dc, image);
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, NULL);
        if (old && StretchBlt(dc, 0, 0, (int)plan.scaled_w, (int)plan.scaled_h,
                              src, r.left, r.top, width, height, SRCCOPY | CAPTUREBLT)) {
            GdiFlush();
            pixels = (uint8_t *)malloc(count * 4u);
            if (pixels) {
                sb_ocr_pad_bgra((const uint8_t *)bits, &plan, pixels);
                *w = plan.out_w;
                *h = plan.out_h;
            }
        }
        if (old) SelectObject(dc, old);
    }
    if (image) DeleteObject(image);
    DeleteDC(dc);
    return pixels;
}

static SRWLOCK screen_lock = SRWLOCK_INIT;
static LONG screen_busy;
static char screen_record[65536];

static DWORD WINAPI screen_worker(void *arg) {
    uint64_t host = (uintptr_t)arg;
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    RECT r;
    char record[sizeof(screen_record)] = "CANCEL";
    if (screen_pick(&r)) {
        memcpy(record, "ERROR", sizeof("ERROR"));
        DwmFlush();
        if (SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED))) {
            uint32_t max_dim = OCR_DEFAULT_MAX_DIM, w = 0u, h = 0u;
            __x_ABI_CWindows_CMedia_COcr_CIOcrEngine *engine = ocr_engine_open(&max_dim);
            if (engine) {
                HDC src = GetDC(NULL);
                uint8_t *pixels = screen_bgra(src, r, max_dim, &w, &h);
                if (src) ReleaseDC(NULL, src);
                if (pixels) {
                    bool ok = ocr_pixels(engine, pixels, w, h, record + 3, sizeof(record) - 3, true);
                    sb_ocr_finish_record(record, sizeof(record), ok);
                    free(pixels);
                }
                engine->lpVtbl->Release(engine);
            }
            RoUninitialize();
        }
    }
    AcquireSRWLockExclusive(&screen_lock);
    memcpy(screen_record, record, strlen(record) + 1);
    ReleaseSRWLockExclusive(&screen_lock);
    if (!blood_ui_post_event(host, SWITCHBLADE_EV_MENU, 0, SWITCHBLADE_MENU_SCREEN_OCR_READY, 0)) {
        AcquireSRWLockExclusive(&screen_lock);
        SecureZeroMemory(screen_record, sizeof(screen_record));
        InterlockedExchange(&screen_busy, 0);
        ReleaseSRWLockExclusive(&screen_lock);
    }
    return 0;
}

uint64_t switchblade_mac_screen_ocr(uint64_t host) {
    if (!host || InterlockedCompareExchange(&screen_busy, 1, 0)) return 0;
    HANDLE th = CreateThread(NULL, 0, screen_worker, (void *)(uintptr_t)host, 0, NULL);
    if (!th) {
        InterlockedExchange(&screen_busy, 0);
        return 0;
    }
    CloseHandle(th);
    return 1;
}

uint64_t switchblade_mac_screen_ocr_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (!host || !buf || !cap) return 0;
    AcquireSRWLockExclusive(&screen_lock);
    size_t len = strlen(screen_record);
    if (len) {
        if (len > cap) len = ocr_utf8_floor((const uint8_t *)screen_record, len, (size_t)cap);
        if (len) memcpy(buf, screen_record, len);
        SecureZeroMemory(screen_record, sizeof(screen_record));
        InterlockedExchange(&screen_busy, 0);
    }
    ReleaseSRWLockExclusive(&screen_lock);
    return len;
}
