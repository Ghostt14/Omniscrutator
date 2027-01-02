// Focused headless Windows test for icons_win.c, icons_win_dwrite.h, icons_win_art.h,
// switchblade_mark.h and switchblade_icons.h. Zero visible windows, zero registry writes.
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
#include <shobjidl.h>
#include <shlguid.h>
#include <objbase.h>
#include <wincodec.h>
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "../libs/switchblade_host/win/gui2_linux.h"
#include "../libs/switchblade_host/win/icons_win_dwrite.h"
#include "../libs/switchblade_host/win/icons_win_art.h"

// Minimal host stubs for icons_win.c's async thumbnail cache.
// Uploads and releases run on the calling (main) thread.
static uint64_t g_thumb_w = 0u, g_thumb_h = 0u, g_thumb_released = 0u;
static uint64_t g_thumb_released_ids[4] = { 0u, 0u, 0u, 0u };
static uint32_t g_thumb_releases = 0u;
uint64_t blood_ui_image(uint64_t host, uint64_t image, const uint8_t *rgba, uint64_t rgba_len, uint64_t w, uint64_t h) {
    (void)host; (void)rgba;
    assert(rgba_len == w * h * 4u);
    g_thumb_w = w;
    g_thumb_h = h;
    return image ? image : 1u;
}
uint64_t blood_ui_image_release(uint64_t host, uint64_t image) {
    (void)host;
    if (g_thumb_releases < 4u) g_thumb_released_ids[g_thumb_releases] = image;
    g_thumb_released = image;
    g_thumb_releases++;
    return 1u;
}
static volatile LONG g_posted_events = 0;
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    (void)host; (void)kind; (void)mods; (void)a; (void)b;
    InterlockedIncrement(&g_posted_events);
    return 1u;
}
float blood_ui_ui_scale(uint64_t host) { (void)host; return 1.0f; }
void *ui_win_hwnd_for_host(uint64_t host) { (void)host; return NULL; }

bool switchblade_win_icon_extract_rgba(const uint8_t *spec, uint64_t spec_len,
                                       uint32_t want_w, uint32_t want_h, bool icon_only,
                                       uint8_t **out_rgba, uint32_t *out_w, uint32_t *out_h);
void switchblade_win_icon_free(void *p);
void switchblade_win_icons_shutdown(void);
bool switchblade_win_icon_write_png(const char *path_utf8, const uint8_t *rgba, uint32_t w, uint32_t h);
bool sbw_test_url_icon_wide(const wchar_t *path, uint32_t want,
                            uint8_t **out, uint32_t *ow, uint32_t *oh, bool *out_unsafe);
bool sbw_test_lnk_icon_wide(const wchar_t *path, uint32_t want, bool explicit_only,
                            uint8_t **out, uint32_t *ow, uint32_t *oh,
                            bool *out_unsafe, bool *out_avoid_io);
bool sbw_test_decode_thumb(uint64_t kind, const uint8_t *spec, uint32_t spec_len,
                           uint16_t req_pw, uint16_t req_ph,
                           uint8_t **out_rgba, uint16_t *out_w, uint16_t *out_h);
void sbw_test_normalize_hbitmap_alpha(uint8_t *px, size_t n);
bool sbw_test_hbitmap_to_rgba(HBITMAP hbm, uint8_t **out, uint32_t *ow, uint32_t *oh);
uint32_t sbw_test_icon_source_dim(uint32_t dim);
void sbw_test_blit_app_icon(const uint8_t *src, uint32_t sw, uint32_t sh,
                            uint8_t *dst, uint32_t dw, uint32_t dh);
void sbw_test_thumb_mark_failed(uint64_t kind, uint32_t pw, uint32_t ph, uint32_t rad,
                                const uint8_t *path, uint64_t len);
bool sbw_test_thumb_is_failed(uint64_t kind, uint32_t pw, uint32_t ph, uint32_t rad,
                              const uint8_t *path, uint64_t len);
uint64_t switchblade_mac_evict_thumb(uint64_t host, const uint8_t *path, uint64_t path_len);
uint64_t switchblade_mac_resolve_thumb(uint64_t host, uint64_t kind, const uint8_t *spec, uint64_t spec_len,
                                       uint64_t w_pt_milli, uint64_t h_pt_milli, uint64_t radius_milli);
void switchblade_win_thumbs_release_previews(void);
uint64_t sbw_test_thumb_insert(uint64_t host, uint64_t n, uint16_t w, uint16_t h);
bool sbw_test_materialize_embedded_icon(const wchar_t *icons_dir, const wchar_t *stem,
                                        uint8_t *out, uint64_t out_cap);
void switchblade_win_icons_set_light_theme(bool light);
bool sbw_test_is_light_theme(void);

typedef struct UiWinIconAtlas UiWinIconAtlas;
typedef struct UiWinIconTile {
    float u0, v0, u1, v1;
    bool  tintable;
} UiWinIconTile;
UiWinIconAtlas *blood_win_icon_atlas_create(void);
void blood_win_icon_atlas_destroy(UiWinIconAtlas *a);
bool blood_win_icon_atlas_lookup(UiWinIconAtlas *a, uint8_t base_kind, uint8_t weight,
                                 const uint8_t *spec, uint32_t spec_len,
                                 uint32_t px_w, uint32_t px_h, uint16_t size_milli, float scale,
                                 UiWinIconTile *out);
void blood_win_icon_atlas_set_async(UiWinIconAtlas *a, uint64_t host, bool enabled);
void blood_win_icon_atlas_begin_frame(UiWinIconAtlas *a);
const uint8_t *blood_win_icon_atlas_take_dirty(UiWinIconAtlas *a, bool force_all, uint32_t *out_dim);
const uint8_t *blood_win_icon_atlas_take_dirty_rect(
    UiWinIconAtlas *a, bool force_all, uint32_t *out_dim,
    uint32_t *out_x, uint32_t *out_y, uint32_t *out_w, uint32_t *out_h,
    bool *out_full);

static uint64_t wait_for_thumb(uint64_t kind, const char *path, uint64_t w_pt, uint64_t h_pt) {
    for (int tries = 0; tries < 1000; tries++) {
        uint64_t h = switchblade_mac_resolve_thumb(7u, kind, (const uint8_t *)path, (uint64_t)strlen(path),
                                                   w_pt * 16u, h_pt * 16u, 160u);
        if (h != 0u) return h;
        Sleep(10u);
    }
    assert(!"timed out waiting for thumbnail");
    return 0u;
}

static void test_preview_budget(void) {
    wchar_t tmp[MAX_PATH];
    DWORD tn = GetTempPathW(MAX_PATH, tmp);
    assert(tn > 0u && tn < MAX_PATH - 48u);
    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%lssb-preview-%lu.png", tmp, (unsigned long)GetCurrentProcessId());
    char u8[MAX_PATH * 4];
    int un = WideCharToMultiByte(CP_UTF8, 0, path, -1, u8, (int)sizeof(u8), NULL, NULL);
    assert(un > 1);
    uint8_t *px = (uint8_t *)malloc(1600u * 800u * 4u);
    assert(px != NULL);
    memset(px, 0xFF, 1600u * 800u * 4u);
    assert(switchblade_win_icon_write_png(u8, px, 1600u, 800u));
    free(px);

    // A 420x220 pt stage draws at 400x200 pt; the hook decodes at 1x with a 9 pt radius.
    uint8_t *rgba = NULL;
    uint16_t tw = 0u, th = 0u;
    assert(sbw_test_decode_thumb(4u, (const uint8_t *)u8, (uint32_t)(un - 1), 420u, 220u, &rgba, &tw, &th));
    assert(rgba != NULL && tw == 400u && th == 200u);
    assert(rgba[3] == 0u && rgba[(12u * 400u + 12u) * 4u + 3u] == 255u);
    assert(rgba[(100u * 400u) * 4u + 3u] == 255u && rgba[(100u * 400u + 399u) * 4u + 3u] == 255u);
    switchblade_win_icon_free(rgba);

    // The handle keeps the logical size; a headless host sizes the preview texture for 2x,
    // while cards keep their own 1x device-pixel sizing (not preview-planned).
    uint64_t mini = wait_for_thumb(1u, u8, 20u, 20u);
    uint64_t card = wait_for_thumb(3u, u8, 160u, 100u);
    assert(((card >> 32) & 0xFFFFu) == 160u && ((card >> 48) & 0xFFFFu) == 100u);
    assert(g_thumb_w == 160u && g_thumb_h == 100u);
    uint64_t prev = wait_for_thumb(4u, u8, 420u, 220u);
    assert(((prev >> 32) & 0xFFFFu) == 1536u && ((prev >> 48) & 0xFFFFu) == 768u);
    assert(g_thumb_w == 800u && g_thumb_h == 400u);

    // Queue another card, then hide: cached card and preview are released, queued card is dropped,
    // mini stays cached, and subsequent requests decode again.
    assert(switchblade_mac_resolve_thumb(7u, 3u, (const uint8_t *)u8, (uint64_t)(un - 1), 120u * 16u, 80u * 16u, 160u) == 0u);
    g_thumb_releases = 0u;
    switchblade_win_thumbs_release_previews();
    uint64_t card_id = card & 0xFFFFFFFFu;
    uint64_t prev_id = prev & 0xFFFFFFFFu;
    assert(g_thumb_releases == 2u);
    assert((g_thumb_released_ids[0] == card_id && g_thumb_released_ids[1] == prev_id) ||
           (g_thumb_released_ids[0] == prev_id && g_thumb_released_ids[1] == card_id));
    assert(switchblade_mac_resolve_thumb(7u, 1u, (const uint8_t *)u8, (uint64_t)(un - 1), 320u, 320u, 160u) == mini);
    assert(switchblade_mac_resolve_thumb(7u, 3u, (const uint8_t *)u8, (uint64_t)(un - 1), 160u * 16u, 100u * 16u, 160u) == 0u);
    assert(switchblade_mac_resolve_thumb(7u, 4u, (const uint8_t *)u8, (uint64_t)(un - 1), 420u * 16u, 220u * 16u, 160u) == 0u);
    card = wait_for_thumb(3u, u8, 160u, 100u);
    assert(((card >> 32) & 0xFFFFu) == 160u && ((card >> 48) & 0xFFFFu) == 100u);
    prev = wait_for_thumb(4u, u8, 420u, 220u);
    assert(((prev >> 32) & 0xFFFFu) == 1536u && ((prev >> 48) & 0xFFFFu) == 768u);
    // The single FIFO worker has now passed the cancelled 120x80 card; it must still miss.
    assert(switchblade_mac_resolve_thumb(7u, 3u, (const uint8_t *)u8, (uint64_t)(un - 1), 120u * 16u, 80u * 16u, 160u) == 0u);
    (void)wait_for_thumb(3u, u8, 120u, 80u);
    (void)switchblade_mac_evict_thumb(7u, NULL, 0u);
    (void)DeleteFileW(path);

    // Three 9 MiB entries exceed the 24 MiB budget, so the oldest goes.
    const uint64_t nine = 1536u * 1536u * 4u;
    g_thumb_releases = 0u;
    assert(sbw_test_thumb_insert(7u, 1u, 1536u, 1536u) == nine);
    assert(sbw_test_thumb_insert(7u, 2u, 1536u, 1536u) == 2u * nine);
    assert(g_thumb_releases == 0u);
    assert(sbw_test_thumb_insert(7u, 3u, 1536u, 1536u) == 2u * nine);
    assert(g_thumb_releases == 1u && g_thumb_released == 1u);
    (void)switchblade_mac_evict_thumb(7u, NULL, 0u);
    printf("  preview sizing, hide release & byte budget ok\n");
}

static void write_solid_png_ico_256(const wchar_t *ico_path, const wchar_t *tmp_png_path,
                                    uint8_t r, uint8_t g, uint8_t b) {
    const uint32_t dim = 256u;
    size_t n = (size_t)dim * dim;
    uint8_t *px = (uint8_t *)malloc(n * 4u);
    assert(px != NULL);
    for (size_t i = 0u; i < n; i++) {
        px[i * 4u + 0u] = r;
        px[i * 4u + 1u] = g;
        px[i * 4u + 2u] = b;
        px[i * 4u + 3u] = 255u;
    }
    char png_u8[1024];
    int pn = WideCharToMultiByte(CP_UTF8, 0, tmp_png_path, -1, png_u8, (int)sizeof(png_u8), NULL, NULL);
    assert(pn > 1);
    assert(switchblade_win_icon_write_png(png_u8, px, dim, dim));
    free(px);

    HANDLE pfh = CreateFileW(tmp_png_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(pfh != INVALID_HANDLE_VALUE);
    LARGE_INTEGER fsz;
    assert(GetFileSizeEx(pfh, &fsz) && fsz.QuadPart > 0 && fsz.QuadPart < 4 * 1024 * 1024);
    uint32_t png_len = (uint32_t)fsz.QuadPart;
    uint8_t *png = (uint8_t *)malloc(png_len);
    assert(png != NULL);
    DWORD got = 0u;
    assert(ReadFile(pfh, png, png_len, &got, NULL) && got == png_len);
    CloseHandle(pfh);
    (void)DeleteFileW(tmp_png_path);

    // 6-byte ICONDIR + 16-byte ICONDIRENTRY (0x00 width/height encodes 256px).
    uint8_t hdr[22] = {
        0u, 0u, 1u, 0u, 1u, 0u,
        0u, 0u, 0u, 0u, 1u, 0u, 32u, 0u,
        (uint8_t)(png_len & 0xffu),
        (uint8_t)((png_len >> 8) & 0xffu),
        (uint8_t)((png_len >> 16) & 0xffu),
        (uint8_t)((png_len >> 24) & 0xffu),
        22u, 0u, 0u, 0u,
    };
    HANDLE ifh = CreateFileW(ico_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(ifh != INVALID_HANDLE_VALUE);
    DWORD wrote = 0u;
    assert(WriteFile(ifh, hdr, (DWORD)sizeof(hdr), &wrote, NULL) && wrote == (DWORD)sizeof(hdr));
    assert(WriteFile(ifh, png, png_len, &wrote, NULL) && wrote == png_len);
    CloseHandle(ifh);
    free(png);
}

static void write_test_lnk(const wchar_t *lnk_path, const wchar_t *target, const wchar_t *args,
                           const wchar_t *icon_loc, int icon_idx) {
    IShellLinkW *link = NULL;
    IPersistFile *pf = NULL;
    assert(SUCCEEDED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER,
                                      &IID_IShellLinkW, (void **)&link)) && link != NULL);
    assert(SUCCEEDED(IShellLinkW_SetPath(link, target)));
    if (args) assert(SUCCEEDED(IShellLinkW_SetArguments(link, args)));
    if (icon_loc) assert(SUCCEEDED(IShellLinkW_SetIconLocation(link, icon_loc, icon_idx)));
    assert(SUCCEEDED(IShellLinkW_QueryInterface(link, &IID_IPersistFile, (void **)&pf)) && pf != NULL);
    assert(SUCCEEDED(IPersistFile_Save(pf, lnk_path, TRUE)));
    IPersistFile_Release(pf);
    IShellLinkW_Release(link);
}

static size_t count_visible(const uint8_t *rgba, uint32_t w, uint32_t h) {
    size_t c = 0u;
    for (size_t i = 0u; i < (size_t)w * h; i++) {
        if (rgba[i * 4u + 3u] > 16u) c++;
    }
    return c;
}

static void check_extract(const char *spec, uint32_t sz, bool icon_only, bool required) {
    uint8_t *rgba = NULL;
    uint32_t w = 0u, h = 0u;
    bool ok = switchblade_win_icon_extract_rgba((const uint8_t *)spec, (uint64_t)strlen(spec),
                                                sz, sz, icon_only, &rgba, &w, &h);
    if (!ok && !required) {
        printf("  skip optional: %s\n", spec);
        return;
    }
    assert(ok && rgba && w == sz && h == sz);
    size_t vis = count_visible(rgba, w, h);
    assert(vis > 0u);
    printf("  extract ok: %-58s %ux%u visible=%zu\n", spec, w, h, vis);
    switchblade_win_icon_free(rgba);
}

// Encodes a 64x32 4-quadrant JPEG (TL=red, TR=green, BL=blue, BR=white) via WIC.
static void encode_quad_jpeg(uint8_t **out_buf, size_t *out_len) {
    enum { W = 64, H = 32 };
    uint8_t bgr[W * H * 3];
    for (uint32_t y = 0u; y < (uint32_t)H; y++) {
        for (uint32_t x = 0u; x < (uint32_t)W; x++) {
            uint8_t *p = bgr + ((size_t)y * (uint32_t)W + x) * 3u;
            if (y < 16u && x < 32u) { p[0] = 0u; p[1] = 0u; p[2] = 255u; }        // R
            else if (y < 16u)       { p[0] = 0u; p[1] = 255u; p[2] = 0u; }        // G
            else if (x < 32u)       { p[0] = 255u; p[1] = 0u; p[2] = 0u; }        // B
            else                    { p[0] = 255u; p[1] = 255u; p[2] = 255u; }    // W
        }
    }
    IWICImagingFactory *fac = NULL;
    IStream *st = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    assert(SUCCEEDED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                      &IID_IWICImagingFactory, (void **)&fac)) && fac != NULL);
    assert(SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &st)) && st != NULL);
    assert(SUCCEEDED(IWICImagingFactory_CreateEncoder(fac, &GUID_ContainerFormatJpeg, NULL, &enc)) && enc != NULL);
    assert(SUCCEEDED(IWICBitmapEncoder_Initialize(enc, st, WICBitmapEncoderNoCache)));
    assert(SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(enc, &frame, NULL)) && frame != NULL);
    assert(SUCCEEDED(IWICBitmapFrameEncode_Initialize(frame, NULL)));
    assert(SUCCEEDED(IWICBitmapFrameEncode_SetSize(frame, (UINT)W, (UINT)H)));
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    assert(SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(frame, &fmt)));
    assert(IsEqualGUID(&fmt, &GUID_WICPixelFormat24bppBGR));
    assert(SUCCEEDED(IWICBitmapFrameEncode_WritePixels(frame, (UINT)H, (UINT)(W * 3), (UINT)sizeof(bgr), bgr)));
    assert(SUCCEEDED(IWICBitmapFrameEncode_Commit(frame)));
    assert(SUCCEEDED(IWICBitmapEncoder_Commit(enc)));
    STATSTG stat;
    memset(&stat, 0, sizeof(stat));
    assert(SUCCEEDED(IStream_Stat(st, &stat, STATFLAG_NONAME)));
    assert(stat.cbSize.QuadPart >= 4u && stat.cbSize.QuadPart < (1u << 20));
    size_t len = (size_t)stat.cbSize.QuadPart;
    uint8_t *buf = (uint8_t *)malloc(len);
    assert(buf != NULL);
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    assert(SUCCEEDED(IStream_Seek(st, zero, STREAM_SEEK_SET, NULL)));
    ULONG got = 0u;
    assert(SUCCEEDED(IStream_Read(st, buf, (ULONG)len, &got)) && got == (ULONG)len);
    assert(buf[0] == 0xFFu && buf[1] == 0xD8u);
    IWICBitmapFrameEncode_Release(frame);
    IWICBitmapEncoder_Release(enc);
    IStream_Release(st);
    IWICImagingFactory_Release(fac);
    *out_buf = buf;
    *out_len = len;
}

static void write_jpeg_with_app1(const wchar_t *path, const uint8_t *jpg, size_t jpg_len,
                                 const uint8_t *payload, size_t payload_len) {
    assert(payload_len + 2u <= 0xFFFFu);
    size_t ins = 2u;
    if (jpg_len >= 6u && jpg[2] == 0xFFu && jpg[3] == 0xE0u) {
        size_t app0 = 2u + (((size_t)jpg[4] << 8) | (size_t)jpg[5]);
        if (2u + app0 <= jpg_len) ins = 2u + app0;
    }
    uint16_t seg_len = (uint16_t)(payload_len + 2u);
    uint8_t hdr[4] = { 0xFFu, 0xE1u, (uint8_t)(seg_len >> 8), (uint8_t)(seg_len & 0xFFu) };
    HANDLE hf = CreateFileW(path, GENERIC_WRITE, 0u, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(hf != INVALID_HANDLE_VALUE);
    DWORD wrote = 0u;
    assert(WriteFile(hf, jpg, (DWORD)ins, &wrote, NULL) && wrote == (DWORD)ins);
    assert(WriteFile(hf, hdr, (DWORD)sizeof(hdr), &wrote, NULL) && wrote == (DWORD)sizeof(hdr));
    assert(WriteFile(hf, payload, (DWORD)payload_len, &wrote, NULL) && wrote == (DWORD)payload_len);
    assert(WriteFile(hf, jpg + ins, (DWORD)(jpg_len - ins), &wrote, NULL) && wrote == (DWORD)(jpg_len - ins));
    CloseHandle(hf);
}

static void assert_quad_color(const uint8_t *rgba, uint32_t w, uint32_t x, uint32_t y, char want) {
    const uint8_t *p = rgba + ((size_t)y * w + x) * 4u;
    assert(p[3] == 255u);
    if (want == 'R') { assert(p[0] > 180u && p[1] < 60u && p[2] < 60u); }
    else if (want == 'G') { assert(p[1] > 180u && p[0] < 60u && p[2] < 60u); }
    else if (want == 'B') { assert(p[2] > 180u && p[0] < 60u && p[1] < 60u); }
    else { assert(p[0] > 200u && p[1] > 200u && p[2] > 200u); }
}

int main(void) {
    // 0. d2d1.dll must stay unloaded until color emoji rendering actually needs it.
    assert(GetModuleHandleW(L"d2d1.dll") == NULL);

    // 1. Every sbw_symbol_map entry must exist in Segoe Fluent Icons (no legacy 0xE0xx/0xE1xx).
    {
        HDC dc = CreateCompatibleDC(NULL);
        assert(dc != NULL);
        HFONT f = CreateFontW(-24, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                              DEFAULT_PITCH | FF_DONTCARE, L"Segoe Fluent Icons");
        assert(f != NULL);
        HGDIOBJ old = SelectObject(dc, f);
        WCHAR face[64] = { 0 };
        GetTextFaceW(dc, 64, face);
        bool have_fluent = _wcsicmp(face, L"Segoe Fluent Icons") == 0;
        size_t n = sizeof(sbw_symbol_map) / sizeof(sbw_symbol_map[0]);
        size_t missing = 0u;
        for (size_t i = 0u; i < n; i++) {
            uint32_t cp = sbw_symbol_map[i].cp;
            assert(cp >= 0xE700u && cp <= 0xF8FFu);
            if (have_fluent) {
                WCHAR ch = (WCHAR)cp;
                WORD gi = 0u;
                GetGlyphIndicesW(dc, &ch, 1, &gi, GGI_MARK_NONEXISTING_GLYPHS);
                if (gi == 0xFFFFu || gi == 0u) {
                    fprintf(stderr, "MISSING glyph in Segoe Fluent Icons: %s -> 0x%04X\n",
                            sbw_symbol_map[i].name, cp);
                    missing++;
                }
            }
        }
        SelectObject(dc, old);
        DeleteObject(f);
        DeleteDC(dc);
        assert(missing == 0u);
        assert(sbw_glyph_symbol_cp("cup.and.saucer.fill", 19u) == 0xEC32u);
        assert(sbw_glyph_symbol_cp("dollarsign.circle", 17u) == 0xE8C7u);
        assert(sbw_glyph_symbol_cp("arrow.up.forward.square", 23u) == 0xE8A7u);
        printf("  symbol map ok: %zu entries (fluent=%d)\n", n, have_fluent ? 1 : 0);
    }

    // 2. Vamp PNG downscaled via WIC must stay RED (no IWICBitmapScaler RGBA->BGRA swap!).
    {
        const char *vamp = "assets/icons/vamp.png";
        uint8_t *rgba = NULL;
        uint32_t w = 0u, h = 0u;
        assert(switchblade_win_icon_extract_rgba((const uint8_t *)vamp, (uint64_t)strlen(vamp),
                                                 64u, 64u, false, &rgba, &w, &h));
        // Sample the handle/blade region (~39%, 58%).
        const uint8_t *p = rgba + (37u * 64u + 25u) * 4u;
        printf("  vamp.png@64 (25,37) RGBA=(%u,%u,%u,%u)\n", p[0], p[1], p[2], p[3]);
        assert(p[0] > 180u && p[2] < 100u && p[3] > 200u);
        switchblade_win_icon_free(rgba);
    }

    // 3. Brand mark points top-right (handle bottom-left, blade top-right, NOT Y-flipped).
    {
        uint8_t buf[64 * 64 * 4];
        sbw_dw_clear_mask(buf, 64u, 64u);
        sbwart_draw_brand_mark(64u, 64u, buf);
        size_t tl = 0u, tr = 0u, bl = 0u, br = 0u;
        for (uint32_t y = 0u; y < 64u; y++) {
            for (uint32_t x = 0u; x < 64u; x++) {
                if (buf[(y * 64u + x) * 4u + 3u] <= 64u) continue;
                if (x < 24u && y < 24u) tl++;
                if (x >= 40u && y < 24u) tr++;
                if (x < 24u && y >= 40u) bl++;
                if (x >= 40u && y >= 40u) br++;
            }
        }
        printf("  brand mark quadrants: tl=%zu tr=%zu bl=%zu br=%zu\n", tl, tr, bl, br);
        assert(tr > 40u && bl > 40u && tl == 0u && br == 0u);
    }

    // 4. All 37 custom sb.* icons render non-empty white-RGB tintable masks.
    {
        static const char *names[37] = {
            "sb.audio", "sb.calculator", "sb.camera", "sb.chat", "sb.clipboard",
            "sb.color-picker", "sb.dark-mode", "sb.dictionary", "sb.dock-bar", "sb.download",
            "sb.emoji", "sb.files", "sb.keyboard", "sb.lock", "sb.media-next",
            "sb.media-play-pause", "sb.media-prev", "sb.mute", "sb.opencode", "sb.paste-deck",
            "sb.processes", "sb.quicklinks", "sb.quit", "sb.refresh", "sb.schedule",
            "sb.screen-ocr", "sb.scripts", "sb.secrets", "sb.settings", "sb.sleep",
            "sb.snippets", "sb.tabs", "sb.timers", "sb.uninstall", "sb.weather",
            "sb.widgets", "sb.windows",
        };
        uint8_t buf[32 * 32 * 4];
        for (size_t i = 0u; i < 37u; i++) {
            assert(switchblade_draw_custom_icon(names[i], buf, 32u, 32u));
            assert(count_visible(buf, 32u, 32u) > 20u);
            for (size_t k = 0u; k < 32u * 32u; k++) {
                assert(buf[k * 4u + 0u] == 255u && buf[k * 4u + 1u] == 255u && buf[k * 4u + 2u] == 255u);
            }
        }
        assert(!switchblade_draw_custom_icon("sb.nonexistent", buf, 32u, 32u));
        printf("  custom sb.* icons ok: 37/37\n");
    }

    // 5. Vector weather and window-tiling symbols are non-empty and distinct.
    {
        uint8_t a[32 * 32 * 4], b[32 * 32 * 4], c[32 * 32 * 4];
        assert(sbwart_draw_vector_symbol("cloud.sun.fill", 14u, 32u, 32u, a));
        assert(sbwart_draw_vector_symbol("cloud.rain.fill", 15u, 32u, 32u, b));
        assert(sbwart_draw_vector_symbol("cloud.heavyrain.fill", 20u, 32u, 32u, c));
        assert(memcmp(a, b, sizeof(a)) != 0 && memcmp(b, c, sizeof(b)) != 0);
        assert(sbwart_draw_vector_symbol("rectangle.lefthalf.inset.filled", 31u, 32u, 32u, a));
        assert(sbwart_draw_vector_symbol("rectangle.righthalf.inset.filled", 32u, 32u, 32u, b));
        assert(memcmp(a, b, sizeof(a)) != 0);
        assert(sbwart_draw_vector_symbol("arrow.triangle.branch", 21u, 32u, 32u, a));
        assert(count_visible(a, 32u, 32u) > 20u);
    }

    // 6. Real Windows apps, extensions, native yellow folder, and ms-settings:*.
    check_extract("C:\\Windows\\explorer.exe", 48u, true, true);
    check_extract("shell:AppsFolder\\Microsoft.WindowsCalculator_8wekyb3d8bbwe!App", 48u, true, false);
    check_extract("pdf", 48u, true, true);
    check_extract(".pdf", 48u, true, true);
    check_extract(".txt", 48u, true, true);
    check_extract("data", 48u, true, true);
    check_extract("ms-settings:display", 48u, true, true);
    {
        uint8_t *rgba = NULL;
        uint32_t w = 0u, h = 0u;
        assert(switchblade_win_icon_extract_rgba((const uint8_t *)"folder", 6u, 48u, 48u, true, &rgba, &w, &h));
        uint64_t sr = 0u, sb = 0u;
        for (size_t i = 0u; i < 48u * 48u; i++) {
            if (rgba[i * 4u + 3u] > 128u) { sr += rgba[i * 4u + 0u]; sb += rgba[i * 4u + 2u]; }
        }
        printf("  folder color sum: R=%llu B=%llu\n", (unsigned long long)sr, (unsigned long long)sb);
        assert(sr > sb); // Windows 11 yellow Fluent folder, not macOS blue.
        switchblade_win_icon_free(rgba);
    }

    // 7. Fallback letter badge has generous padding (not clipped against edges).
    {
        uint8_t *rgba = NULL;
        uint32_t w = 0u, h = 0u;
        const char *spec = "/System/Applications/TextEdit.app";
        assert(switchblade_win_icon_extract_rgba((const uint8_t *)spec, (uint64_t)strlen(spec),
                                                 64u, 64u, true, &rgba, &w, &h));
        // No pure-white glyph pixel in the top/bottom 12% margin (rows 3..7, 56..60, inside tile).
        for (uint32_t y = 3u; y <= 7u; y++) {
            const uint8_t *p = rgba + (y * 64u + 32u) * 4u;
            assert(!(p[0] > 240u && p[1] > 240u && p[2] > 240u));
        }
        switchblade_win_icon_free(rgba);
    }

    // 8. Atlas starts at 1024x1024 (grows to 2048x2048 on demand) and path cache keys are
    //    case-insensitive & separator-normalized.
    {
        UiWinIconAtlas *a = blood_win_icon_atlas_create();
        assert(a != NULL);
        UiWinIconTile t1 = { 0 }, t2 = { 0 }, ts = { 0 };
        const char *p1 = "C:\\Windows\\explorer.exe";
        const char *p2 = "c:/windows/EXPLORER.EXE";
        assert(blood_win_icon_atlas_lookup(a, GUI2_ICON_FILE_PATH, 0, (const uint8_t *)p1, (uint32_t)strlen(p1), 32, 32, 0, 1.0f, &t1));
        assert(blood_win_icon_atlas_lookup(a, GUI2_ICON_FILE_PATH, 0, (const uint8_t *)p2, (uint32_t)strlen(p2), 32, 32, 0, 1.0f, &t2));
        assert(t1.u0 == t2.u0 && t1.v0 == t2.v0 && !t1.tintable);
        assert(blood_win_icon_atlas_lookup(a, GUI2_ICON_SF_SYMBOL, 2, (const uint8_t *)"airpodspro", 10u, 24, 24, 0, 1.0f, &ts));
        assert(ts.tintable);
        uint32_t dim = 0u;
        const uint8_t *px = blood_win_icon_atlas_take_dirty(a, false, &dim);
        assert(px != NULL && dim == 1024u);
        // Check 1px gutter ring of tintable symbol is (255,255,255,0).
        uint32_t sx = (uint32_t)(ts.u0 * (float)dim + 0.5f);
        uint32_t sy = (uint32_t)(ts.v0 * (float)dim + 0.5f);
        const uint8_t *g = px + ((size_t)(sy - 1u) * dim + sx) * 4u;
        assert(g[0] == 255u && g[1] == 255u && g[2] == 255u && g[3] == 0u);

        // Subsequent single-tile insert reports only its tight dirty rect (plus 1px gutter when tintable).
        uint32_t dx = 0u, dy = 0u, dw = 0u, dh = 0u;
        bool full = true;
        assert(blood_win_icon_atlas_take_dirty_rect(a, false, &dim, &dx, &dy, &dw, &dh, &full) == NULL);
        UiWinIconTile ts2 = { 0 };
        assert(blood_win_icon_atlas_lookup(a, GUI2_ICON_SF_SYMBOL, 2, (const uint8_t *)"gear", 4u, 20, 20, 0, 1.0f, &ts2));
        assert(blood_win_icon_atlas_take_dirty_rect(a, false, &dim, &dx, &dy, &dw, &dh, &full) != NULL);
        assert(!full && dim == 1024u && dw == 22u && dh == 22u);

        // Filling past 1024x1024 grows the atlas to 2048x2048 on the next begin_frame and
        // preserves existing cached tile pixel coordinates and gutter rings.
        {
            UiWinIconAtlas *ga = blood_win_icon_atlas_create();
            assert(ga != NULL);
            UiWinIconTile first = { 0 };
            assert(blood_win_icon_atlas_lookup(ga, GUI2_ICON_SF_SYMBOL, 2, (const uint8_t *)"gear", 4u, 24, 24, 0, 1.0f, &first));
            uint32_t gdim = 0u;
            assert(blood_win_icon_atlas_take_dirty(ga, false, &gdim) != NULL && gdim == 1024u);
            uint32_t fx = (uint32_t)(first.u0 * (float)gdim + 0.5f);
            uint32_t fy = (uint32_t)(first.v0 * (float)gdim + 0.5f);
            bool overflowed = false;
            for (uint32_t k = 0u; k < 20u; k++) {
                UiWinIconTile big = { 0 };
                uint16_t sm = (uint16_t)(1000u + k);
                if (!blood_win_icon_atlas_lookup(ga, GUI2_ICON_SF_SYMBOL, 2, (const uint8_t *)"gear", 4u, 256, 256, sm, 1.0f, &big)) {
                    overflowed = true;
                    break;
                }
            }
            assert(overflowed);
            blood_win_icon_atlas_begin_frame(ga);
            uint32_t gdx = 0u, gdy = 0u, gdw = 0u, gdh = 0u;
            bool gfull = false;
            const uint8_t *gpx = blood_win_icon_atlas_take_dirty_rect(ga, false, &gdim, &gdx, &gdy, &gdw, &gdh, &gfull);
            assert(gpx != NULL && gfull && gdim == 2048u && gdw == 2048u && gdh == 2048u);
            UiWinIconTile first_after = { 0 };
            assert(blood_win_icon_atlas_lookup(ga, GUI2_ICON_SF_SYMBOL, 2, (const uint8_t *)"gear", 4u, 24, 24, 0, 1.0f, &first_after));
            assert((uint32_t)(first_after.u0 * (float)gdim + 0.5f) == fx);
            assert((uint32_t)(first_after.v0 * (float)gdim + 0.5f) == fy);
            const uint8_t *gg = gpx + ((size_t)(fy - 1u) * gdim + fx) * 4u;
            assert(gg[0] == 255u && gg[1] == 255u && gg[2] == 255u && gg[3] == 0u);
            blood_win_icon_atlas_destroy(ga);
        }

        // Async mode returns miss immediately for uncached file icons, wakes host, and drains on begin_frame.
        InterlockedExchange(&g_posted_events, 0);
        blood_win_icon_atlas_set_async(a, 1u, true);
        UiWinIconTile ta = { 0 };
        const char *pa = "C:\\Windows\\System32\\notepad.exe";
        assert(!blood_win_icon_atlas_lookup(a, GUI2_ICON_FILE_PATH, 0, (const uint8_t *)pa, (uint32_t)strlen(pa), 32, 32, 0, 1.0f, &ta));
        for (int tries = 0; tries < 500 && InterlockedCompareExchange(&g_posted_events, 0, 0) == 0; tries++) {
            Sleep(10u);
        }
        assert(InterlockedCompareExchange(&g_posted_events, 0, 0) > 0);
        blood_win_icon_atlas_begin_frame(a);
        assert(blood_win_icon_atlas_lookup(a, GUI2_ICON_FILE_PATH, 0, (const uint8_t *)pa, (uint32_t)strlen(pa), 32, 32, 0, 1.0f, &ta));
        assert(blood_win_icon_atlas_take_dirty_rect(a, false, &dim, &dx, &dy, &dw, &dh, &full) != NULL);
        assert(!full && dw == 32u && dh == 32u);
        blood_win_icon_atlas_destroy(a);
    }

    // 9. NULL out-param guard & zero-init on switchblade_win_icon_extract_rgba.
    {
        uint8_t *rgba = (uint8_t *)(uintptr_t)0x1;
        uint32_t w = 99u, h = 99u;
        assert(!switchblade_win_icon_extract_rgba((const uint8_t *)"folder", 6u, 16u, 16u, true, NULL, &w, &h));
        assert(!switchblade_win_icon_extract_rgba((const uint8_t *)"folder", 6u, 16u, 16u, true, &rgba, NULL, &h));
        assert(!switchblade_win_icon_extract_rgba((const uint8_t *)"folder", 6u, 16u, 16u, true, &rgba, &w, NULL));
        assert(!switchblade_win_icon_extract_rgba(NULL, 0u, 16u, 16u, true, &rgba, &w, &h));
        assert(rgba == NULL && w == 0u && h == 0u);
    }

    // 10. .url IconFile= rejects UNC, device, ADS, and relative paths without network access.
    {
        wchar_t tmp[MAX_PATH];
        DWORD tn = GetTempPathW(MAX_PATH, tmp);
        assert(tn > 0u && tn < MAX_PATH);
        wchar_t url_path[MAX_PATH];
        swprintf(url_path, MAX_PATH, L"%lssb-icons-test-%lu.url", tmp, (unsigned long)GetCurrentProcessId());
        static const char *bad_icons[] = {
            "\\\\192.0.2.1\\share\\x.ico",
            "//192.0.2.1/share/x.ico",
            "\\\\?\\UNC\\192.0.2.1\\share\\x.ico",
            "\\\\.\\pipe\\sb-nonexistent.ico",
            "C:\\Windows\\explorer.exe:stream",
            "relative\\icon.ico",
        };
        for (size_t i = 0u; i < sizeof(bad_icons) / sizeof(bad_icons[0]); i++) {
            char body[256];
            int bn = snprintf(body, sizeof(body),
                              "[InternetShortcut]\r\nURL=https://example.com\r\nIconFile=%s\r\nIconIndex=0\r\n",
                              bad_icons[i]);
            assert(bn > 0 && (size_t)bn < sizeof(body));
            HANDLE fh = CreateFileW(url_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            assert(fh != INVALID_HANDLE_VALUE);
            DWORD wrote = 0u;
            assert(WriteFile(fh, body, (DWORD)bn, &wrote, NULL) && wrote == (DWORD)bn);
            CloseHandle(fh);
            // Flush INI cache for this path before reading.
            (void)WritePrivateProfileStringW(NULL, NULL, NULL, url_path);

            uint8_t *rgba = NULL;
            uint32_t w = 0u, h = 0u;
            bool unsafe = false;
            ULONGLONG t0 = GetTickCount64();
            bool ok = sbw_test_url_icon_wide(url_path, 32u, &rgba, &w, &h, &unsafe);
            ULONGLONG dt = GetTickCount64() - t0;
            assert(!ok && rgba == NULL && unsafe);
            assert(dt < 1000u);
        }
        // Valid local drive-letter IconFile= (including env expansion) still succeeds.
        {
            static const char good[] =
                "[InternetShortcut]\r\nURL=https://example.com\r\nIconFile=%SystemRoot%\\explorer.exe\r\nIconIndex=0\r\n";
            HANDLE fh = CreateFileW(url_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            assert(fh != INVALID_HANDLE_VALUE);
            DWORD wrote = 0u;
            assert(WriteFile(fh, good, (DWORD)(sizeof(good) - 1u), &wrote, NULL));
            CloseHandle(fh);
            (void)WritePrivateProfileStringW(NULL, NULL, NULL, url_path);
            uint8_t *rgba = NULL;
            uint32_t w = 0u, h = 0u;
            bool unsafe = false;
            assert(sbw_test_url_icon_wide(url_path, 32u, &rgba, &w, &h, &unsafe));
            assert(!unsafe && rgba != NULL && w > 0u && h > 0u);
            switchblade_win_icon_free(rgba);
        }
        DeleteFileW(url_path);
        printf("  .url IconFile= safety ok\n");
    }

    // Missing image/GIF thumbnails must return false instead of falling back to a shell file-type icon.
    {
        const char *missing_gif = "C:\\nonexistent-switchblade-test\\demo-missing.gif";
        uint8_t *rgba = NULL;
        uint16_t tw = 0u, th = 0u;
        assert(!sbw_test_decode_thumb(3u /* THUMB_CARD */, (const uint8_t *)missing_gif,
                                      (uint32_t)strlen(missing_gif), 160u, 100u, &rgba, &tw, &th));
        assert(rgba == NULL);
        assert(!sbw_test_decode_thumb(4u /* THUMB_PREVIEW */, (const uint8_t *)missing_gif,
                                      (uint32_t)strlen(missing_gif), 320u, 240u, &rgba, &tw, &th));
        assert(rgba == NULL);
        const char *vamp = "assets/icons/vamp.png";
        assert(sbw_test_decode_thumb(3u /* THUMB_CARD */, (const uint8_t *)vamp,
                                     (uint32_t)strlen(vamp), 64u, 64u, &rgba, &tw, &th));
        assert(rgba != NULL && tw == 64u && th == 64u);
        switchblade_win_icon_free(rgba);

        // Existing but undecodable .png must also return false instead of the generic Photos icon.
        wchar_t tmp[MAX_PATH];
        DWORD tn = GetTempPathW(MAX_PATH, tmp);
        assert(tn > 0u && tn < MAX_PATH);
        wchar_t bad_png[MAX_PATH];
        swprintf(bad_png, MAX_PATH, L"%lssb-icons-bad-%lu.png", tmp, (unsigned long)GetCurrentProcessId());
        HANDLE fh = CreateFileW(bad_png, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        assert(fh != INVALID_HANDLE_VALUE);
        static const char junk[] = "not a real png image";
        DWORD wrote = 0u;
        assert(WriteFile(fh, junk, (DWORD)(sizeof(junk) - 1u), &wrote, NULL));
        CloseHandle(fh);
        char bad_u8[1024];
        int bn = WideCharToMultiByte(CP_UTF8, 0, bad_png, -1, bad_u8, (int)sizeof(bad_u8), NULL, NULL);
        assert(bn > 1);
        rgba = NULL;
        assert(!sbw_test_decode_thumb(3u /* THUMB_CARD */, (const uint8_t *)bad_u8,
                                      (uint32_t)(bn - 1), 160u, 100u, &rgba, &tw, &th));
        assert(rgba == NULL);
        assert(!sbw_test_decode_thumb(4u /* THUMB_PREVIEW */, (const uint8_t *)bad_u8,
                                      (uint32_t)(bn - 1), 320u, 240u, &rgba, &tw, &th));
        assert(rgba == NULL);
        DeleteFileW(bad_png);
        printf("  missing/undecodable image thumb returns false ok\n");
    }

    // 11. Control Panel .cpl applets extract their embedded PE icon (not the generic .cpl icon).
    {
        const char *mmsys = "C:\\Windows\\System32\\mmsys.cpl";
        const char *appwiz = "C:\\Windows\\System32\\appwiz.cpl";
        uint8_t *mm = NULL, *aw = NULL, *gen = NULL;
        uint32_t mw = 0u, mh = 0u, aw_w = 0u, aw_h = 0u, gw = 0u, gh = 0u;
        assert(switchblade_win_icon_extract_rgba((const uint8_t *)mmsys, (uint64_t)strlen(mmsys),
                                                 48u, 48u, true, &mm, &mw, &mh));
        assert(switchblade_win_icon_extract_rgba((const uint8_t *)appwiz, (uint64_t)strlen(appwiz),
                                                 48u, 48u, true, &aw, &aw_w, &aw_h));
        assert(switchblade_win_icon_extract_rgba((const uint8_t *)".cpl", 4u,
                                                 48u, 48u, true, &gen, &gw, &gh));
        assert(mw == 48u && mh == 48u && count_visible(mm, mw, mh) > 0u);
        assert(aw_w == 48u && aw_h == 48u && count_visible(aw, aw_w, aw_h) > 0u);
        assert(memcmp(mm, gen, 48u * 48u * 4u) != 0);
        assert(memcmp(aw, gen, 48u * 48u * 4u) != 0);
        assert(memcmp(mm, aw, 48u * 48u * 4u) != 0);
        switchblade_win_icon_free(mm);
        switchblade_win_icon_free(aw);
        switchblade_win_icon_free(gen);
        printf("  .cpl embedded icons ok (mmsys.cpl, appwiz.cpl distinct from generic)\n");
    }

    // 12. HBITMAP alpha normalization: straight alpha stays untouched, premultiplied is
    // unpremultiplied, a == 0 RGB is cleared (without triggering straight-alpha detection),
    // and all-zero alpha becomes opaque RGB.
    {
        // Straight alpha (r > a on pixel 0): whole bitmap stays untouched except a == 0 RGB.
        uint8_t straight[4 * 4] = {
            101u,  50u,   0u, 100u,
             40u,  20u,  10u, 100u,
            255u,   0u, 255u,   0u,
             12u,  34u,  56u, 255u,
        };
        const uint8_t straight_want[4 * 4] = {
            101u,  50u,   0u, 100u,
             40u,  20u,  10u, 100u,
              0u,   0u,   0u,   0u,
             12u,  34u,  56u, 255u,
        };
        sbw_test_normalize_hbitmap_alpha(straight, 4u);
        assert(memcmp(straight, straight_want, sizeof(straight)) == 0);

        // Straight alpha triggered by green or blue channel above alpha.
        uint8_t straight_g[4] = { 10u, 200u, 10u, 80u };
        uint8_t straight_b[4] = { 10u, 10u, 200u, 80u };
        sbw_test_normalize_hbitmap_alpha(straight_g, 1u);
        sbw_test_normalize_hbitmap_alpha(straight_b, 1u);
        assert(straight_g[0] == 10u && straight_g[1] == 200u && straight_g[2] == 10u && straight_g[3] == 80u);
        assert(straight_b[0] == 10u && straight_b[1] == 10u && straight_b[2] == 200u && straight_b[3] == 80u);

        // Premultiplied alpha (including r == g == b == a and stale RGB at a == 0).
        uint8_t premul[4 * 4] = {
             64u,  32u,   0u, 128u,
            100u, 100u, 100u, 100u,
            200u, 100u,  50u,   0u,
             12u,  34u,  56u, 255u,
        };
        const uint8_t premul_want[4 * 4] = {
            128u,  64u,   0u, 128u,
            255u, 255u, 255u, 100u,
              0u,   0u,   0u,   0u,
             12u,  34u,  56u, 255u,
        };
        sbw_test_normalize_hbitmap_alpha(premul, 4u);
        assert(memcmp(premul, premul_want, sizeof(premul)) == 0);

        // All-zero alpha (24-bit opaque RGB in a 32bpp DIB) keeps RGB and sets alpha = 255.
        uint8_t opaque[2 * 4] = { 10u, 20u, 30u, 0u, 200u, 150u, 100u, 0u };
        sbw_test_normalize_hbitmap_alpha(opaque, 2u);
        assert(opaque[0] == 10u && opaque[1] == 20u && opaque[2] == 30u && opaque[3] == 255u);
        assert(opaque[4] == 200u && opaque[5] == 150u && opaque[6] == 100u && opaque[7] == 255u);

        // End-to-end 32bpp top-down DIBSection BGRA -> RGBA preserves straight alpha.
        BITMAPINFO bmi;
        memset(&bmi, 0, sizeof(bmi));
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = 2;
        bmi.bmiHeader.biHeight = -1;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void *bits = NULL;
        HDC dc = CreateCompatibleDC(NULL);
        assert(dc != NULL);
        HBITMAP hbm = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0u);
        assert(hbm != NULL && bits != NULL);
        const uint8_t bgra[8] = { 10u, 200u, 50u, 100u, 255u, 0u, 255u, 0u };
        memcpy(bits, bgra, sizeof(bgra));
        uint8_t *rgba = NULL;
        uint32_t w = 0u, h = 0u;
        assert(sbw_test_hbitmap_to_rgba(hbm, &rgba, &w, &h));
        assert(rgba != NULL && w == 2u && h == 1u);
        const uint8_t want_rgba[8] = { 50u, 200u, 10u, 100u, 0u, 0u, 0u, 0u };
        assert(memcmp(rgba, want_rgba, sizeof(want_rgba)) == 0);
        switchblade_win_icon_free(rgba);
        DeleteObject(hbm);

        // #1573: Multi-row top-down (biHeight < 0) and bottom-up (biHeight > 0) 32bpp DIBSections
        // must both decode top-down without flipping. GetObjectW always reports positive
        // dsBmih.biHeight (KB186586), so a 1-row DIB cannot catch an inverted top-down DIB.
        const uint8_t topdown_bgra[2 * 3 * 4] = {
            10u, 20u, 200u, 100u,  0u, 0u, 255u, 255u,     // row 0 (top): straight-alpha & opaque red
            0u, 255u, 0u, 255u,    30u, 40u, 50u, 0u,      // row 1 (mid): green & transparent
            255u, 0u, 0u, 255u,    255u, 255u, 255u, 255u, // row 2 (bot): blue & white
        };
        const uint8_t bottomup_bgra[2 * 3 * 4] = {
            255u, 0u, 0u, 255u,    255u, 255u, 255u, 255u, // mem row 0 (bot)
            0u, 255u, 0u, 255u,    30u, 40u, 50u, 0u,      // mem row 1 (mid)
            10u, 20u, 200u, 100u,  0u, 0u, 255u, 255u,     // mem row 2 (top)
        };
        const uint8_t want_2x3[2 * 3 * 4] = {
            200u, 20u, 10u, 100u,  255u, 0u, 0u, 255u,
            0u, 255u, 0u, 255u,    0u, 0u, 0u, 0u,
            0u, 0u, 255u, 255u,    255u, 255u, 255u, 255u,
        };
        const LONG heights[2] = { -3, 3 };
        const uint8_t *srcs[2] = { topdown_bgra, bottomup_bgra };
        for (int ci = 0; ci < 2; ci++) {
            bmi.bmiHeader.biWidth = 2;
            bmi.bmiHeader.biHeight = heights[ci];
            void *dbits = NULL;
            HBITMAP dhbm = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &dbits, NULL, 0u);
            assert(dhbm != NULL && dbits != NULL);
            memcpy(dbits, srcs[ci], sizeof(want_2x3));
            uint8_t *drgba = NULL;
            uint32_t dw = 0u, dh = 0u;
            assert(sbw_test_hbitmap_to_rgba(dhbm, &drgba, &dw, &dh));
            assert(drgba != NULL && dw == 2u && dh == 3u);
            assert(memcmp(drgba, want_2x3, sizeof(want_2x3)) == 0);
            switchblade_win_icon_free(drgba);
            DeleteObject(dhbm);
        }
        DeleteDC(dc);
        printf("  hbitmap alpha normalization & top-down/bottom-up row order ok\n");
    }

    // 13. Icon source size avoids double downscale, and 256->30 SBW_FIT_APP_ICON area-filters
    // without bleeding RGB from transparent pixels.
    {
        assert(sbw_test_icon_source_dim(0u) == 256u);
        assert(sbw_test_icon_source_dim(16u) == 256u);
        assert(sbw_test_icon_source_dim(30u) == 256u);
        assert(sbw_test_icon_source_dim(255u) == 256u);
        assert(sbw_test_icon_source_dim(256u) == 256u);
        assert(sbw_test_icon_source_dim(300u) == 300u);
        assert(sbw_test_icon_source_dim(512u) == 512u);

        const uint32_t sw = 256u, sh = 256u, dw = 30u, dh = 30u;
        uint8_t *src = (uint8_t *)malloc((size_t)sw * sh * 4u);
        assert(src != NULL);
        // Full-bleed solid orange square with a 2px transparent border holding bright green RGB.
        for (uint32_t y = 0u; y < sh; y++) {
            for (uint32_t x = 0u; x < sw; x++) {
                uint8_t *p = src + ((size_t)y * sw + x) * 4u;
                if (x < 2u || y < 2u || x + 2u >= sw || y + 2u >= sh) {
                    p[0] = 0u; p[1] = 255u; p[2] = 0u; p[3] = 0u;
                } else {
                    p[0] = 240u; p[1] = 80u; p[2] = 20u; p[3] = 255u;
                }
            }
        }
        uint8_t dst[30 * 30 * 4];
        memset(dst, 0, sizeof(dst));
        sbw_test_blit_app_icon(src, sw, sh, dst, dw, dh);
        free(src);
        // Optical inset (~25 px inside 30 px) leaves the outermost row/column transparent.
        for (uint32_t i = 0u; i < dw; i++) {
            assert(dst[i * 4u + 3u] == 0u);
            assert(dst[((dh - 1u) * dw + i) * 4u + 3u] == 0u);
            assert(dst[(i * dw) * 4u + 3u] == 0u);
            assert(dst[(i * dw + (dw - 1u)) * 4u + 3u] == 0u);
        }
        // Every visible pixel (including semi-transparent edge pixels) keeps exact (240, 80, 20).
        size_t semi = 0u, full = 0u;
        for (size_t i = 0u; i < (size_t)dw * dh; i++) {
            const uint8_t *p = dst + i * 4u;
            if (p[3] == 0u) continue;
            assert(p[0] == 240u && p[1] == 80u && p[2] == 20u);
            if (p[3] < 255u) semi++;
            else full++;
        }
        assert(semi > 0u && full > 400u);
        printf("  icon source dim & 256->30 area blit ok (full=%zu semi=%zu)\n", full, semi);
    }

    // 14. Embedded app icon PNGs materialize on demand (for single-exe in-app updates),
    // replace truncated stale files, and decode cleanly via WIC.
    {
        wchar_t tmp_base[MAX_PATH];
        DWORD tn = GetTempPathW(MAX_PATH, tmp_base);
        assert(tn > 0u && tn < MAX_PATH);
        wchar_t dir[MAX_PATH + 64];
        int dw = swprintf(dir, sizeof(dir) / sizeof(dir[0]), L"%lssb-embed-icons-%lu",
                          tmp_base, (unsigned long)GetCurrentProcessId());
        assert(dw > 0 && (size_t)dw < sizeof(dir) / sizeof(dir[0]));
        static const wchar_t *const stems[] = {
            L"vamp", L"vamp-blood", L"velvet", L"velvet-blood",
            L"comb", L"spork", L"bubble-wand", L"tulip",
        };
        uint8_t out[1024];
        assert(!sbw_test_materialize_embedded_icon(dir, L"nonexistent", out, sizeof(out)));
        for (size_t i = 0u; i < sizeof(stems) / sizeof(stems[0]); i++) {
            out[0] = 0u;
            assert(sbw_test_materialize_embedded_icon(dir, stems[i], out, sizeof(out)));
            uint8_t *rgba = NULL;
            uint32_t w = 0u, h = 0u;
            assert(switchblade_win_icon_extract_rgba(out, (uint64_t)strlen((const char *)out),
                                                     64u, 64u, false, &rgba, &w, &h));
            assert(w == 64u && h == 64u && count_visible(rgba, w, h) > 0u);
            switchblade_win_icon_free(rgba);
        }
        // Truncate tulip.png and confirm materialization restores a valid PNG.
        wchar_t tulip[MAX_PATH + 96];
        int tw = swprintf(tulip, sizeof(tulip) / sizeof(tulip[0]), L"%ls\\tulip.png", dir);
        assert(tw > 0);
        HANDLE hf = CreateFileW(tulip, GENERIC_WRITE, 0u, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        assert(hf != INVALID_HANDLE_VALUE);
        DWORD wrote = 0u;
        assert(WriteFile(hf, "bad", 3u, &wrote, NULL) && wrote == 3u);
        CloseHandle(hf);
        assert(sbw_test_materialize_embedded_icon(dir, L"tulip", out, sizeof(out)));
        WIN32_FILE_ATTRIBUTE_DATA fad;
        assert(GetFileAttributesExW(tulip, GetFileExInfoStandard, &fad));
        assert(fad.nFileSizeLow > 1024u);
        for (size_t i = 0u; i < sizeof(stems) / sizeof(stems[0]); i++) {
            wchar_t p[MAX_PATH + 96];
            (void)swprintf(p, sizeof(p) / sizeof(p[0]), L"%ls\\%ls.png", dir, stems[i]);
            (void)DeleteFileW(p);
        }
        (void)RemoveDirectoryW(dir);
        printf("  embedded app icons materialize ok: 8/8\n");
    }

    // 15. #1344: Per-path thumbnail eviction forgets prior failures for that path only.
    {
        const char *pa = "C:\\synthetic\\shot.bmp";
        const char *pa_alt = "c:/SYNTHETIC/SHOT.BMP";
        const char *pb = "C:\\synthetic\\other.bmp";
        sbw_test_thumb_mark_failed(3u, 120u, 80u, 128u, (const uint8_t *)pa, strlen(pa));
        sbw_test_thumb_mark_failed(1u, 64u, 64u, 0u, (const uint8_t *)pa, strlen(pa));
        sbw_test_thumb_mark_failed(3u, 120u, 80u, 128u, (const uint8_t *)pb, strlen(pb));
        assert(sbw_test_thumb_is_failed(3u, 120u, 80u, 128u, (const uint8_t *)pa, strlen(pa)));
        assert(sbw_test_thumb_is_failed(1u, 64u, 64u, 0u, (const uint8_t *)pa, strlen(pa)));
        assert(sbw_test_thumb_is_failed(3u, 120u, 80u, 128u, (const uint8_t *)pb, strlen(pb)));

        (void)switchblade_mac_evict_thumb(1u, (const uint8_t *)pa_alt, strlen(pa_alt));
        assert(!sbw_test_thumb_is_failed(3u, 120u, 80u, 128u, (const uint8_t *)pa, strlen(pa)));
        assert(!sbw_test_thumb_is_failed(1u, 64u, 64u, 0u, (const uint8_t *)pa, strlen(pa)));
        assert(sbw_test_thumb_is_failed(3u, 120u, 80u, 128u, (const uint8_t *)pb, strlen(pb)));

        (void)switchblade_mac_evict_thumb(1u, NULL, 0u);
        assert(!sbw_test_thumb_is_failed(3u, 120u, 80u, 128u, (const uint8_t *)pb, strlen(pb)));
        printf("  failed thumbnail per-path eviction ok\n");
    }

    // 16. #1539: .lnk shortcuts prefer explicit local .ico (including 256x256 PNG-compressed),
    // keep distinct atlas keys for two profiles sharing one target exe, defer to shell when no
    // explicit icon location is set, and block UNC/device/ADS/relative icon locations.
    {
        HRESULT com_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
        assert(SUCCEEDED(com_hr) || com_hr == RPC_E_CHANGED_MODE);

        wchar_t tmp[MAX_PATH];
        DWORD tn = GetTempPathW(MAX_PATH, tmp);
        assert(tn > 0u && tn < MAX_PATH);
        unsigned long pid = (unsigned long)GetCurrentProcessId();
        wchar_t tmp_png[MAX_PATH + 64], ico_a[MAX_PATH + 64], ico_b[MAX_PATH + 64];
        wchar_t lnk_a[MAX_PATH + 64], lnk_b[MAX_PATH + 64], lnk_misc[MAX_PATH + 64];
        assert(swprintf(tmp_png, MAX_PATH + 64, L"%lssb-lnk-tmp-%lu.png", tmp, pid) > 0);
        assert(swprintf(ico_a, MAX_PATH + 64, L"%lssb-lnk-a-%lu.ico", tmp, pid) > 0);
        assert(swprintf(ico_b, MAX_PATH + 64, L"%lssb-lnk-b-%lu.ico", tmp, pid) > 0);
        assert(swprintf(lnk_a, MAX_PATH + 64, L"%lssb-lnk-a-%lu.lnk", tmp, pid) > 0);
        assert(swprintf(lnk_b, MAX_PATH + 64, L"%lssb-lnk-b-%lu.lnk", tmp, pid) > 0);
        assert(swprintf(lnk_misc, MAX_PATH + 64, L"%lssb-lnk-misc-%lu.lnk", tmp, pid) > 0);

        write_solid_png_ico_256(ico_a, tmp_png, 220u, 30u, 30u);
        write_solid_png_ico_256(ico_b, tmp_png, 20u, 70u, 230u);

        const wchar_t *shared_exe = L"C:\\Windows\\explorer.exe";
        write_test_lnk(lnk_a, shared_exe, L"--profile-directory=\"Profile 1\"", ico_a, 0);
        write_test_lnk(lnk_b, shared_exe, L"--profile-directory=\"Profile 2\"", ico_b, 0);

        // Full 256x256 PNG-compressed .ico frame is extracted directly.
        {
            uint8_t *raw = NULL;
            uint32_t rw = 0u, rh = 0u;
            bool unsafe = false, avoid_io = false;
            assert(sbw_test_lnk_icon_wide(lnk_a, 256u, true, &raw, &rw, &rh, &unsafe, &avoid_io));
            assert(!unsafe && !avoid_io && raw != NULL && rw == 256u && rh == 256u);
            switchblade_win_icon_free(raw);
        }

        char u8_a[1024], u8_b[1024], u8_misc[1024];
        int na = WideCharToMultiByte(CP_UTF8, 0, lnk_a, -1, u8_a, (int)sizeof(u8_a), NULL, NULL);
        int nb = WideCharToMultiByte(CP_UTF8, 0, lnk_b, -1, u8_b, (int)sizeof(u8_b), NULL, NULL);
        int nm = WideCharToMultiByte(CP_UTF8, 0, lnk_misc, -1, u8_misc, (int)sizeof(u8_misc), NULL, NULL);
        assert(na > 1 && nb > 1 && nm > 1);
        // Match file-search path_join_child mixed separator ("C:\...\Temp/name.lnk").
        char *last_sep = strrchr(u8_a, '\\');
        if (last_sep) *last_sep = '/';

        uint8_t *pa = NULL, *pb = NULL, *pgen = NULL;
        uint32_t aw = 0u, ah = 0u, bw = 0u, bh = 0u, gw = 0u, gh = 0u;
        assert(switchblade_win_icon_extract_rgba((const uint8_t *)u8_a, (uint64_t)(na - 1),
                                                 48u, 48u, true, &pa, &aw, &ah));
        assert(switchblade_win_icon_extract_rgba((const uint8_t *)u8_b, (uint64_t)(nb - 1),
                                                 48u, 48u, true, &pb, &bw, &bh));
        assert(switchblade_win_icon_extract_rgba((const uint8_t *)"lnk", 3u,
                                                 48u, 48u, true, &pgen, &gw, &gh));
        assert(aw == 48u && ah == 48u && bw == 48u && bh == 48u && gw == 48u && gh == 48u);
        const uint8_t *ca = pa + (24u * 48u + 24u) * 4u;
        const uint8_t *cb = pb + (24u * 48u + 24u) * 4u;
        assert(ca[0] > 180u && ca[1] < 60u && ca[2] < 60u && ca[3] > 200u);
        assert(cb[2] > 180u && cb[0] < 60u && cb[1] < 100u && cb[3] > 200u);
        assert(memcmp(pa, pb, 48u * 48u * 4u) != 0);
        assert(memcmp(pa, pgen, 48u * 48u * 4u) != 0);
        assert(memcmp(pb, pgen, 48u * 48u * 4u) != 0);
        switchblade_win_icon_free(pa);
        switchblade_win_icon_free(pb);
        switchblade_win_icon_free(pgen);

        // Distinct atlas cache entries even though both shortcuts target the same exe.
        UiWinIconAtlas *atlas = blood_win_icon_atlas_create();
        assert(atlas != NULL);
        UiWinIconTile ta = {0}, tb = {0};
        assert(blood_win_icon_atlas_lookup(atlas, GUI2_ICON_FILE_PATH, 0,
                                           (const uint8_t *)u8_a, (uint32_t)(na - 1),
                                           32u, 32u, 0, 1.0f, &ta));
        assert(blood_win_icon_atlas_lookup(atlas, GUI2_ICON_FILE_PATH, 0,
                                           (const uint8_t *)u8_b, (uint32_t)(nb - 1),
                                           32u, 32u, 0, 1.0f, &tb));
        assert(ta.u0 != tb.u0 || ta.v0 != tb.v0);
        blood_win_icon_atlas_destroy(atlas);

        // Environment-variable icon location expands and succeeds.
        {
            write_test_lnk(lnk_misc, shared_exe, NULL, L"%SystemRoot%\\explorer.exe", 0);
            uint8_t *rgba = NULL;
            uint32_t w = 0u, h = 0u;
            bool unsafe = false, avoid_io = false;
            assert(sbw_test_lnk_icon_wide(lnk_misc, 32u, true, &rgba, &w, &h, &unsafe, &avoid_io));
            assert(!unsafe && !avoid_io && rgba != NULL && w > 0u && h > 0u);
            switchblade_win_icon_free(rgba);
        }

        // #1934: bare icon filenames (e.g. "shell32.dll", "notepad.exe") resolve locally.
        static const wchar_t *const bare_locs[] = { L"shell32.dll", L"notepad.exe", L"explorer.exe" };
        for (size_t i = 0u; i < sizeof(bare_locs) / sizeof(bare_locs[0]); i++) {
            write_test_lnk(lnk_misc, shared_exe, NULL, bare_locs[i], 0);
            uint8_t *rgba = NULL;
            uint32_t w = 0u, h = 0u;
            bool unsafe = false, avoid_io = false;
            assert(sbw_test_lnk_icon_wide(lnk_misc, 32u, true, &rgba, &w, &h, &unsafe, &avoid_io));
            assert(!unsafe && !avoid_io && rgba != NULL && w > 0u && h > 0u);
            switchblade_win_icon_free(rgba);
        }

        // Shortcut without an explicit icon location defers to shell first and still extracts.
        {
            write_test_lnk(lnk_misc, shared_exe, NULL, NULL, 0);
            uint8_t *rgba = NULL;
            uint32_t w = 0u, h = 0u;
            bool unsafe = false, avoid_io = false;
            assert(!sbw_test_lnk_icon_wide(lnk_misc, 32u, true, &rgba, &w, &h, &unsafe, &avoid_io));
            assert(!unsafe && !avoid_io && rgba == NULL);
            assert(switchblade_win_icon_extract_rgba((const uint8_t *)u8_misc, (uint64_t)(nm - 1),
                                                     32u, 32u, true, &rgba, &w, &h));
            assert(rgba != NULL && count_visible(rgba, w, h) > 0u);
            switchblade_win_icon_free(rgba);
        }

        // Unsafe GetIconLocation paths are rejected without network access.
        static const wchar_t *const bad_locs[] = {
            L"\\\\192.0.2.1\\share\\x.ico",
            L"//192.0.2.1/share/x.ico",
            L"\\\\?\\UNC\\192.0.2.1\\share\\x.ico",
            L"\\\\.\\pipe\\sb-nonexistent.ico",
            L"C:\\Windows\\explorer.exe:stream",
            L"relative\\icon.ico",
        };
        for (size_t i = 0u; i < sizeof(bad_locs) / sizeof(bad_locs[0]); i++) {
            write_test_lnk(lnk_misc, shared_exe, NULL, bad_locs[i], 0);
            uint8_t *rgba = NULL;
            uint32_t w = 0u, h = 0u;
            bool unsafe = false, avoid_io = false;
            ULONGLONG t0 = GetTickCount64();
            bool ok = sbw_test_lnk_icon_wide(lnk_misc, 32u, true, &rgba, &w, &h, &unsafe, &avoid_io);
            ULONGLONG dt = GetTickCount64() - t0;
            assert(!ok && rgba == NULL && unsafe && !avoid_io);
            assert(dt < 1000u);
        }

        // A UNC .lnk path itself is rejected without touching the network.
        {
            uint8_t *rgba = NULL;
            uint32_t w = 0u, h = 0u;
            bool unsafe = false, avoid_io = false;
            ULONGLONG t0 = GetTickCount64();
            bool ok = sbw_test_lnk_icon_wide(L"\\\\192.0.2.1\\share\\profile.lnk", 32u, true,
                                             &rgba, &w, &h, &unsafe, &avoid_io);
            ULONGLONG dt = GetTickCount64() - t0;
            assert(!ok && rgba == NULL && unsafe && avoid_io);
            assert(dt < 1000u);
        }

        (void)DeleteFileW(lnk_a);
        (void)DeleteFileW(lnk_b);
        (void)DeleteFileW(lnk_misc);
        (void)DeleteFileW(ico_a);
        (void)DeleteFileW(ico_b);
        if (SUCCEEDED(com_hr)) CoUninitialize();
        printf("  .lnk custom profile .ico & safety ok\n");
    }

    // 17. #1573: JPEG EXIF orientation (1, 3, 6, 8) and XMP-only tiff:Orientation (3)
    // decode upright through the file-search row thumbnail path (icon_only = true).
    {
        HRESULT com_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
        wchar_t tmp_dir[MAX_PATH];
        DWORD tn = GetTempPathW(MAX_PATH, tmp_dir);
        assert(tn > 0u && tn < MAX_PATH - 48u);
        uint8_t *jpg = NULL;
        size_t jpg_len = 0u;
        encode_quad_jpeg(&jpg, &jpg_len);

        struct { uint8_t orient; uint32_t ww; uint32_t wh; char tl, tr, bl, br; } cases[] = {
            { 1u, 64u, 32u, 'R', 'G', 'B', 'W' },
            { 3u, 64u, 32u, 'W', 'B', 'G', 'R' },
            { 6u, 32u, 64u, 'B', 'R', 'W', 'G' },
            { 8u, 32u, 64u, 'G', 'W', 'R', 'B' },
        };
        for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); i++) {
            uint8_t exif[32] = {
                'E', 'x', 'i', 'f', 0x00, 0x00,
                'I', 'I', 0x2A, 0x00, 0x08, 0x00, 0x00, 0x00,
                0x01, 0x00,
                0x12, 0x01, 0x03, 0x00, 0x01, 0x00, 0x00, 0x00,
                cases[i].orient, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00,
            };
            wchar_t path[MAX_PATH];
            swprintf(path, MAX_PATH, L"%lssb_exif_%lu_%u.jpg",
                     tmp_dir, (unsigned long)GetCurrentProcessId(), (unsigned)cases[i].orient);
            write_jpeg_with_app1(path, jpg, jpg_len, exif, sizeof(exif));
            char u8[MAX_PATH * 4];
            int un = WideCharToMultiByte(CP_UTF8, 0u, path, -1, u8, (int)sizeof(u8), NULL, NULL);
            assert(un > 1);
            uint8_t *rgba = NULL;
            uint32_t w = 0u, h = 0u;
            assert(switchblade_win_icon_extract_rgba((const uint8_t *)u8, (uint64_t)(un - 1),
                                                     0u, 0u, true, &rgba, &w, &h));
            assert(rgba != NULL && w == cases[i].ww && h == cases[i].wh);
            assert_quad_color(rgba, w, w / 4u, h / 4u, cases[i].tl);
            assert_quad_color(rgba, w, (w * 3u) / 4u, h / 4u, cases[i].tr);
            assert_quad_color(rgba, w, w / 4u, (h * 3u) / 4u, cases[i].bl);
            assert_quad_color(rgba, w, (w * 3u) / 4u, (h * 3u) / 4u, cases[i].br);
            switchblade_win_icon_free(rgba);

            // Previews size from the upright image: a 68x68 pt stage fits the long edge to 48 px.
            uint16_t pw = 0u, ph = 0u;
            rgba = NULL;
            assert(sbw_test_decode_thumb(4u /* THUMB_PREVIEW */, (const uint8_t *)u8, (uint32_t)(un - 1),
                                         68u, 68u, &rgba, &pw, &ph));
            assert(rgba != NULL && pw == cases[i].ww * 3u / 4u && ph == cases[i].wh * 3u / 4u);
            assert_quad_color(rgba, pw, pw / 4u, ph / 4u, cases[i].tl);
            assert_quad_color(rgba, pw, (pw * 3u) / 4u, (ph * 3u) / 4u, cases[i].br);
            switchblade_win_icon_free(rgba);

            if (cases[i].orient == 1u) {
                IShellItemImageFactory *sif = NULL;
                if (SUCCEEDED(SHCreateItemFromParsingName(path, NULL, &IID_IShellItemImageFactory, (void **)&sif)) && sif) {
                    SIZE sz = { 64, 64 };
                    HBITMAP hbm = NULL;
                    if (SUCCEEDED(IShellItemImageFactory_GetImage(
                            sif, sz, SIIGBF_THUMBNAILONLY | SIIGBF_RESIZETOFIT, &hbm)) && hbm) {
                        uint8_t *srgba = NULL;
                        uint32_t sw = 0u, sh = 0u;
                        assert(sbw_test_hbitmap_to_rgba(hbm, &srgba, &sw, &sh));
                        assert(srgba != NULL && sw >= 8u && sh >= 8u);
                        assert_quad_color(srgba, sw, sw / 4u, sh / 4u, 'R');
                        assert_quad_color(srgba, sw, (sw * 3u) / 4u, sh / 4u, 'G');
                        assert_quad_color(srgba, sw, sw / 4u, (sh * 3u) / 4u, 'B');
                        assert_quad_color(srgba, sw, (sw * 3u) / 4u, (sh * 3u) / 4u, 'W');
                        switchblade_win_icon_free(srgba);
                        DeleteObject(hbm);
                    }
                    IShellItemImageFactory_Release(sif);
                }
            }
            (void)DeleteFileW(path);
        }

        // XMP-only tiff:Orientation="3" (no EXIF IFD0 tag 274) via System.Photo.Orientation.
        {
            static const char xmp_ns[] = "http://ns.adobe.com/xap/1.0/";
            static const char xmp_xml[] =
                "<?xpacket begin=\"\" id=\"W5M0MpCehiHzreSzNTczkc9d\"?>"
                "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">"
                "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
                "<rdf:Description rdf:about=\"\" xmlns:tiff=\"http://ns.adobe.com/tiff/1.0/\" tiff:Orientation=\"3\"/>"
                "</rdf:RDF></x:xmpmeta><?xpacket end=\"w\"?>";
            uint8_t xmp[sizeof(xmp_ns) + sizeof(xmp_xml) - 1u];
            memcpy(xmp, xmp_ns, sizeof(xmp_ns));
            memcpy(xmp + sizeof(xmp_ns), xmp_xml, sizeof(xmp_xml) - 1u);
            wchar_t path[MAX_PATH];
            swprintf(path, MAX_PATH, L"%lssb_xmp_%lu_3.jpg",
                     tmp_dir, (unsigned long)GetCurrentProcessId());
            write_jpeg_with_app1(path, jpg, jpg_len, xmp, sizeof(xmp));
            char u8[MAX_PATH * 4];
            int un = WideCharToMultiByte(CP_UTF8, 0u, path, -1, u8, (int)sizeof(u8), NULL, NULL);
            assert(un > 1);
            uint8_t *rgba = NULL;
            uint32_t w = 0u, h = 0u;
            assert(switchblade_win_icon_extract_rgba((const uint8_t *)u8, (uint64_t)(un - 1),
                                                     0u, 0u, true, &rgba, &w, &h));
            assert(rgba != NULL && w == 64u && h == 32u);
            assert_quad_color(rgba, w, w / 4u, h / 4u, 'W');
            assert_quad_color(rgba, w, (w * 3u) / 4u, h / 4u, 'B');
            assert_quad_color(rgba, w, w / 4u, (h * 3u) / 4u, 'G');
            assert_quad_color(rgba, w, (w * 3u) / 4u, (h * 3u) / 4u, 'R');
            switchblade_win_icon_free(rgba);
            (void)DeleteFileW(path);
        }

        free(jpg);
        if (SUCCEEDED(com_hr)) CoUninitialize();
        printf("  JPEG EXIF & XMP orientation ok\n");
    }

    // Effective panel appearance overrides Windows AppsUseLightTheme and invalidates the atlas on flip (#1778).
    {
        switchblade_win_icons_set_light_theme(false);
        assert(!sbw_test_is_light_theme());
        UiWinIconAtlas *ta = blood_win_icon_atlas_create();
        assert(ta != NULL);
        uint32_t dim = 0u, dx = 0u, dy = 0u, dw = 0u, dh = 0u;
        bool full = false;
        assert(blood_win_icon_atlas_take_dirty_rect(ta, false, &dim, &dx, &dy, &dw, &dh, &full) != NULL);

        // Repeating the same appearance is a no-op (no atlas invalidation).
        switchblade_win_icons_set_light_theme(false);
        blood_win_icon_atlas_begin_frame(ta);
        assert(blood_win_icon_atlas_take_dirty_rect(ta, false, &dim, &dx, &dy, &dw, &dh, &full) == NULL);

        // Flipping Dark -> Light overrides the theme and marks the atlas fully dirty on begin_frame.
        switchblade_win_icons_set_light_theme(true);
        assert(sbw_test_is_light_theme());
        blood_win_icon_atlas_begin_frame(ta);
        assert(blood_win_icon_atlas_take_dirty_rect(ta, false, &dim, &dx, &dy, &dw, &dh, &full) != NULL);
        assert(full);

        // Flipping Light -> Dark invalidates again.
        switchblade_win_icons_set_light_theme(false);
        assert(!sbw_test_is_light_theme());
        blood_win_icon_atlas_begin_frame(ta);
        assert(blood_win_icon_atlas_take_dirty_rect(ta, false, &dim, &dx, &dy, &dw, &dh, &full) != NULL);
        assert(full);
        blood_win_icon_atlas_destroy(ta);
    }

    test_preview_budget();

    switchblade_win_icons_shutdown();
    printf("icons_win_test: ok\n");
    return 0;
}
