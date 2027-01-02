// Focused Windows test for the native file Quick Look preview:
//   clang -std=c23 -Wall -Wextra -Werror -DWIN32_LEAN_AND_MEAN -DNOMINMAX -DUNICODE -D_UNICODE
//     -Ilibs/switchblade_host/mac -Ilibs/switchblade_host/win tests/preview_win_test.c
//     libs/switchblade_host/win/preview_win.c -o .build/preview_win_test.exe
//     -lole32 -lwindowscodecs -luuid -lgdi32 -luser32 -ldwmapi -lshell32 -ladvapi32
// It uses only synthetic files under .build\preview-test, renders offscreen PNGs (no window),
// and proves unsafe paths and headless Quick Look never create a preview.
#include <windows.h>
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "../libs/switchblade_host/win/preview_core.h"

uint64_t switchblade_win_preview_render_offscreen(const uint8_t *path, uint64_t path_len,
                                                  const uint8_t *out_png, uint64_t out_len,
                                                  uint64_t width, uint64_t height);
uint64_t switchblade_win_preview_render_offscreen_dpi(const uint8_t *path, uint64_t path_len,
                                                      const uint8_t *out_png, uint64_t out_len,
                                                      uint64_t width, uint64_t height,
                                                      uint64_t dpi_in);
uint64_t switchblade_mac_quicklook(uint64_t host, const uint8_t *path, uint64_t path_len);
uint64_t switchblade_win_preview_visible(void);
void switchblade_win_preview_close(void);
bool sbp_test_read_text_cp(const wchar_t *path, bool allow_ansi, UINT ansi_cp,
                           wchar_t **out, bool *truncated, bool *binary);

static void join_path(wchar_t *out, size_t cap, const wchar_t *a, const wchar_t *b) {
    swprintf(out, cap, L"%ls\\%ls", a, b);
}

static bool write_all(const wchar_t *path, const void *data, DWORD len) {
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    BOOL ok = WriteFile(h, data, len, &wrote, NULL);
    CloseHandle(h);
    return ok && wrote == len;
}

static bool file_has_png_prefix(const wchar_t *path, DWORD *size_out) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    bool size_ok = GetFileSizeEx(h, &size) != 0;
    uint8_t sig[8];
    DWORD got = 0;
    bool read_ok = ReadFile(h, sig, sizeof(sig), &got, NULL) != 0;
    CloseHandle(h);
    if (size_out) *size_out = size_ok ? (DWORD)size.QuadPart : 0;
    return size_ok && read_ok && got == sizeof(sig) && size.QuadPart > 1000
        && sig[0] == 0x89u && sig[1] == 'P' && sig[2] == 'N' && sig[3] == 'G';
}

static void utf8_of(const wchar_t *w, uint8_t *out, size_t cap, uint64_t *len_out) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, (char *)out, (int)cap, NULL, NULL);
    assert(n > 1);
    *len_out = (uint64_t)(n - 1);
}

int main(void) {
    // ---- Pure policy: formats, local path safety and friendly labels ----
    assert(sbp_kind_for(L"C:\\demo\\Holiday.PNG") == SBP_KIND_IMAGE);
    assert(sbp_kind_for(L"C:\\demo\\notes.md") == SBP_KIND_TEXT);
    assert(sbp_kind_for(L"C:\\demo\\main.blood") == SBP_KIND_TEXT);
    assert(sbp_kind_for(L"C:\\demo\\README") == SBP_KIND_TEXT);
    assert(sbp_kind_for(L"C:\\demo\\bundle.zip") == SBP_KIND_ARCHIVE);
    assert(sbp_kind_for(L"C:\\demo\\track.FLAC") == SBP_KIND_MEDIA);
    assert(sbp_kind_for(L"C:\\demo\\manual.pdf") == SBP_KIND_PDF);
    assert(sbp_kind_for(L"C:\\demo\\memo.docx") == SBP_KIND_DOCUMENT);
    assert(sbp_kind_for(L"C:\\demo\\tool.exe") == SBP_KIND_EXECUTABLE);
    assert(sbp_kind_for(L"C:\\demo\\strange.zzz") == SBP_KIND_OTHER);
    assert(sbp_path_safe(L"C:\\demo\\notes.txt"));
    assert(sbp_path_safe(L"D:/demo/image.png"));
    assert(!sbp_path_safe(L"notes.txt"));
    assert(!sbp_path_safe(L"C:notes.txt"));
    assert(!sbp_path_safe(L"\\\\.\\C:\\secret.txt"));
    assert(!sbp_path_safe(L"\\\\server\\share\\secret.txt"));
    assert(!sbp_path_safe(L"C:\\demo\\file.txt:stream"));
    assert(!sbp_path_safe(L"C:\\demo\\..\\secret.txt"));
    assert(!sbp_path_safe(L"C:\\demo\\bad\tname.txt"));
    assert(wcscmp(sbp_kind_label(SBP_KIND_EXECUTABLE), L"Executable") == 0);

    // ---- Synthetic workspace: only .build\preview-test ----
    wchar_t cwd[MAX_PATH];
    assert(GetCurrentDirectoryW(MAX_PATH, cwd) != 0);
    wchar_t root[MAX_PATH];
    join_path(root, MAX_PATH, cwd, L".build");
    wchar_t dir[MAX_PATH];
    join_path(dir, MAX_PATH, root, L"preview-test");
    (void)CreateDirectoryW(root, NULL);
    (void)CreateDirectoryW(dir, NULL);
    assert(GetFileAttributesW(dir) != INVALID_FILE_ATTRIBUTES);

    wchar_t text_path[MAX_PATH];
    join_path(text_path, MAX_PATH, dir, L"preview-note.txt");
    static const char note[] = "Switchblade preview self-test\r\nLine two: synthetic only.\r\n";
    assert(write_all(text_path, note, (DWORD)(sizeof(note) - 1u)));

    // 2x2 24bpp BMP, bottom-up rows padded to 4 bytes.
    wchar_t bmp_path[MAX_PATH];
    join_path(bmp_path, MAX_PATH, dir, L"preview-check.bmp");
    uint8_t bmp[70];
    memset(bmp, 0, sizeof(bmp));
    bmp[0] = 'B'; bmp[1] = 'M';
    *(uint32_t *)(bmp + 2) = 70u;
    *(uint32_t *)(bmp + 10) = 54u;
    *(uint32_t *)(bmp + 14) = 40u;
    *(int32_t *)(bmp + 18) = 2;
    *(int32_t *)(bmp + 22) = 2;
    *(uint16_t *)(bmp + 26) = 1u;
    *(uint16_t *)(bmp + 28) = 24u;
    *(uint32_t *)(bmp + 34) = 16u;
    bmp[54] = 0x00; bmp[55] = 0x00; bmp[56] = 0xFF; // bottom-left red
    bmp[57] = 0x00; bmp[58] = 0xFF; bmp[59] = 0x00; // bottom-right green
    bmp[62] = 0xFF; bmp[63] = 0x00; bmp[64] = 0x00; // top-left blue
    bmp[65] = 0xFF; bmp[66] = 0xFF; bmp[67] = 0xFF; // top-right white
    assert(write_all(bmp_path, bmp, (DWORD)sizeof(bmp)));

    wchar_t exe_path[MAX_PATH];
    join_path(exe_path, MAX_PATH, dir, L"preview-not-executed.exe");
    static const char fake_exe[] = "MZ synthetic metadata only\0";
    assert(write_all(exe_path, fake_exe, (DWORD)(sizeof(fake_exe) - 1u)));

    // ---- Offscreen renders: text, image, folder and executable metadata ----
    uint8_t text_u8[1024]; uint64_t text_len = 0; utf8_of(text_path, text_u8, sizeof(text_u8), &text_len);
    uint8_t bmp_u8[1024]; uint64_t bmp_len = 0; utf8_of(bmp_path, bmp_u8, sizeof(bmp_u8), &bmp_len);
    uint8_t exe_u8[1024]; uint64_t exe_len = 0; utf8_of(exe_path, exe_u8, sizeof(exe_u8), &exe_len);
    uint8_t dir_u8[1024]; uint64_t dir_len = 0; utf8_of(dir, dir_u8, sizeof(dir_u8), &dir_len);

    wchar_t text_png[MAX_PATH]; join_path(text_png, MAX_PATH, dir, L"render-text.png");
    wchar_t image_png[MAX_PATH]; join_path(image_png, MAX_PATH, dir, L"render-image.png");
    wchar_t folder_png[MAX_PATH]; join_path(folder_png, MAX_PATH, dir, L"render-folder.png");
    wchar_t exe_png[MAX_PATH]; join_path(exe_png, MAX_PATH, dir, L"render-exe.png");
    uint8_t text_out[1024]; uint64_t text_out_len = 0; utf8_of(text_png, text_out, sizeof(text_out), &text_out_len);
    uint8_t image_out[1024]; uint64_t image_out_len = 0; utf8_of(image_png, image_out, sizeof(image_out), &image_out_len);
    uint8_t folder_out[1024]; uint64_t folder_out_len = 0; utf8_of(folder_png, folder_out, sizeof(folder_out), &folder_out_len);
    uint8_t exe_out[1024]; uint64_t exe_out_len = 0; utf8_of(exe_png, exe_out, sizeof(exe_out), &exe_out_len);

    assert(switchblade_win_preview_render_offscreen(text_u8, text_len, text_out, text_out_len, 900, 680) == 1);
    assert(switchblade_win_preview_render_offscreen(bmp_u8, bmp_len, image_out, image_out_len, 900, 680) == 1);
    assert(switchblade_win_preview_render_offscreen(dir_u8, dir_len, folder_out, folder_out_len, 900, 680) == 1);
    assert(switchblade_win_preview_render_offscreen(exe_u8, exe_len, exe_out, exe_out_len, 900, 680) == 1);
    DWORD text_size = 0, image_size = 0, folder_size = 0, exe_size = 0;
    assert(file_has_png_prefix(text_png, &text_size));
    assert(file_has_png_prefix(image_png, &image_size));
    assert(file_has_png_prefix(folder_png, &folder_size));
    assert(file_has_png_prefix(exe_png, &exe_size));
    printf("preview png bytes: text=%lu image=%lu folder=%lu exe=%lu\n",
           (unsigned long)text_size, (unsigned long)image_size,
           (unsigned long)folder_size, (unsigned long)exe_size);

    // ---- HiDPI header descenders (100%, 125%, 150%, 175%, 200% DPI) ----
    {
        wchar_t zeta_path[MAX_PATH];
        join_path(zeta_path, MAX_PATH, dir, L"zeta-image-gypsy.png");
        assert(CopyFileW(image_png, zeta_path, FALSE));
        uint8_t zeta_u8[1024]; uint64_t zeta_len = 0; utf8_of(zeta_path, zeta_u8, sizeof(zeta_u8), &zeta_len);
        static const uint64_t dpis[5] = { 96u, 120u, 144u, 168u, 192u };
        for (size_t i = 0u; i < 5u; i++) {
            wchar_t out_name[64];
            swprintf(out_name, 64u, L"render-zeta-%llu.png", (unsigned long long)dpis[i]);
            wchar_t out_path[MAX_PATH];
            join_path(out_path, MAX_PATH, dir, out_name);
            uint8_t out_u8[1024]; uint64_t out_len = 0; utf8_of(out_path, out_u8, sizeof(out_u8), &out_len);
            uint64_t rw = (uint64_t)MulDiv(760, (int)dpis[i], 96);
            uint64_t rh = (uint64_t)MulDiv(520, (int)dpis[i], 96);
            assert(switchblade_win_preview_render_offscreen_dpi(zeta_u8, zeta_len, out_u8, out_len, rw, rh, dpis[i]) == 1);
            DWORD sz = 0;
            assert(file_has_png_prefix(out_path, &sz));
        }
    }

    // ---- UTF-8 tail trimming, BOM-only, and 256 KB boundary truncation ----
    {
        const uint8_t ascii[] = "hello";
        assert(sbp_utf8_trim_incomplete_tail(ascii, 5u) == 5u);
        const uint8_t full2[] = { 'a', 0xC3u, 0xA9u }; // "aé"
        assert(sbp_utf8_trim_incomplete_tail(full2, 3u) == 3u);
        assert(sbp_utf8_trim_incomplete_tail(full2, 2u) == 1u);
        const uint8_t full3[] = { 'a', 0xE2u, 0x80u, 0x94u }; // "a—"
        assert(sbp_utf8_trim_incomplete_tail(full3, 4u) == 4u);
        assert(sbp_utf8_trim_incomplete_tail(full3, 3u) == 1u);
        assert(sbp_utf8_trim_incomplete_tail(full3, 2u) == 1u);
        const uint8_t full4[] = { 'a', 0xF0u, 0x9Fu, 0x94u, 0xA5u }; // "a🔥"
        assert(sbp_utf8_trim_incomplete_tail(full4, 5u) == 5u);
        assert(sbp_utf8_trim_incomplete_tail(full4, 4u) == 1u);
        assert(sbp_utf8_trim_incomplete_tail(full4, 3u) == 1u);
        assert(sbp_utf8_trim_incomplete_tail(full4, 2u) == 1u);
    }

    wchar_t bom_path[MAX_PATH];
    join_path(bom_path, MAX_PATH, dir, L"preview-bom-only.txt");
    static const uint8_t bom_only[3] = { 0xEFu, 0xBBu, 0xBFu };
    assert(write_all(bom_path, bom_only, 3u));
    uint8_t bom_u8[1024]; uint64_t bom_len = 0; utf8_of(bom_path, bom_u8, sizeof(bom_u8), &bom_len);
    wchar_t bom_png[MAX_PATH]; join_path(bom_png, MAX_PATH, dir, L"render-bom.png");
    uint8_t bom_out[1024]; uint64_t bom_out_len = 0; utf8_of(bom_png, bom_out, sizeof(bom_out), &bom_out_len);
    assert(switchblade_win_preview_render_offscreen(bom_u8, bom_len, bom_out, bom_out_len, 900, 680) == 1);
    DWORD bom_size = 0;
    assert(file_has_png_prefix(bom_png, &bom_size));

    // 256 KB + 4 bytes with a 4-byte UTF-8 character straddling byte 262144.
    {
        const size_t cap = 256u * 1024u;
        uint8_t *big = (uint8_t *)malloc(cap + 16u);
        assert(big != NULL);
        memset(big, 'x', cap + 16u);
        for (size_t i = 79u; i < cap - 4u; i += 80u) big[i] = '\n';
        big[cap - 2u] = 0xF0u;
        big[cap - 1u] = 0x9Fu;
        big[cap + 0u] = 0x94u;
        big[cap + 1u] = 0xA5u;
        wchar_t big_path[MAX_PATH];
        join_path(big_path, MAX_PATH, dir, L"preview-utf8-split.txt");
        assert(write_all(big_path, big, (DWORD)(cap + 16u)));
        free(big);
        uint8_t big_u8[1024]; uint64_t big_len = 0; utf8_of(big_path, big_u8, sizeof(big_u8), &big_len);
        wchar_t big_png[MAX_PATH]; join_path(big_png, MAX_PATH, dir, L"render-utf8-split.png");
        uint8_t big_out[1024]; uint64_t big_out_len = 0; utf8_of(big_png, big_out, sizeof(big_out), &big_out_len);
        assert(switchblade_win_preview_render_offscreen(big_u8, big_len, big_out, big_out_len, 900, 680) == 1);
        DWORD big_size = 0;
        assert(file_has_png_prefix(big_png, &big_size));
    }

    // Multi-frame .ico (1x1 + 2x2) renders cleanly without error.
    {
        uint8_t ico[6 + 16 * 2 + (40 + 4 + 4) + (40 + 16 + 8)];
        memset(ico, 0, sizeof(ico));
        ico[2] = 1; ico[4] = 2; // type=ICO, count=2
        uint32_t off0 = 6u + 32u, sz0 = 40u + 4u + 4u;
        uint32_t off1 = off0 + sz0, sz1 = 40u + 16u + 8u;
        ico[6 + 0] = 1; ico[6 + 1] = 1; ico[6 + 4] = 1; ico[6 + 6] = 32;
        memcpy(ico + 6 + 8, &sz0, 4); memcpy(ico + 6 + 12, &off0, 4);
        ico[22 + 0] = 2; ico[22 + 1] = 2; ico[22 + 4] = 1; ico[22 + 6] = 32;
        memcpy(ico + 22 + 8, &sz1, 4); memcpy(ico + 22 + 12, &off1, 4);
        uint32_t hdr = 40u; int32_t w0 = 1, h0 = 2, w1 = 2, h1 = 4; uint16_t pl = 1, bpp = 32;
        memcpy(ico + off0, &hdr, 4); memcpy(ico + off0 + 4, &w0, 4); memcpy(ico + off0 + 8, &h0, 4);
        memcpy(ico + off0 + 12, &pl, 2); memcpy(ico + off0 + 14, &bpp, 2);
        ico[off0 + 40 + 0] = 0xFF; ico[off0 + 40 + 3] = 0xFF;
        memcpy(ico + off1, &hdr, 4); memcpy(ico + off1 + 4, &w1, 4); memcpy(ico + off1 + 8, &h1, 4);
        memcpy(ico + off1 + 12, &pl, 2); memcpy(ico + off1 + 14, &bpp, 2);
        for (int i = 0; i < 4; i++) { ico[off1 + 40 + i * 4 + 2] = 0xFF; ico[off1 + 40 + i * 4 + 3] = 0xFF; }
        wchar_t ico_path[MAX_PATH];
        join_path(ico_path, MAX_PATH, dir, L"preview-multi.ico");
        assert(write_all(ico_path, ico, (DWORD)sizeof(ico)));
        uint8_t ico_u8[1024]; uint64_t ico_len = 0; utf8_of(ico_path, ico_u8, sizeof(ico_u8), &ico_len);
        wchar_t ico_png[MAX_PATH]; join_path(ico_png, MAX_PATH, dir, L"render-ico.png");
        uint8_t ico_out[1024]; uint64_t ico_out_len = 0; utf8_of(ico_png, ico_out, sizeof(ico_out), &ico_out_len);
        assert(switchblade_win_preview_render_offscreen(ico_u8, ico_len, ico_out, ico_out_len, 900, 680) == 1);
        DWORD ico_size = 0;
        assert(file_has_png_prefix(ico_png, &ico_size));
    }

    // ---- Non-UTF-8 ANSI text fallback (Windows-1252) vs binary and BOM-corrupt files ----
    {
        static const char utf8_txt[] = "Caf\xc3\xa9 Zo\xc3\xab, 12 Main St\r\nTotal: 40\r\n";
        static const char ansi_txt[] = "Caf\xe9 Zo\xeb, 12 Main St\r\nTotal: 40\r\n";
        static const uint8_t bad_bom[] = { 0xEFu, 0xBBu, 0xBFu, 'C', 'a', 'f', 0xE9u };
        static const uint8_t bin_nul[] = { 'C', 'a', 'f', 0xE9u, 0x00u, 'x' };
        static const uint8_t bin_ctrl[] = { 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 14u, 15u, 16u, 17u };
        const wchar_t *want = L"Caf\u00e9 Zo\u00eb, 12 Main St\nTotal: 40\n";

        wchar_t p_utf8[MAX_PATH], p_ansi[MAX_PATH], p_bom[MAX_PATH], p_nul[MAX_PATH], p_ctrl[MAX_PATH];
        join_path(p_utf8, MAX_PATH, dir, L"invoice-utf8.txt");
        join_path(p_ansi, MAX_PATH, dir, L"invoice-ansi.txt");
        join_path(p_bom, MAX_PATH, dir, L"bad-bom.txt");
        join_path(p_nul, MAX_PATH, dir, L"binary-nul.txt");
        join_path(p_ctrl, MAX_PATH, dir, L"binary-ctrl.txt");
        assert(write_all(p_utf8, utf8_txt, (DWORD)(sizeof(utf8_txt) - 1u)));
        assert(write_all(p_ansi, ansi_txt, (DWORD)(sizeof(ansi_txt) - 1u)));
        assert(write_all(p_bom, bad_bom, (DWORD)sizeof(bad_bom)));
        assert(write_all(p_nul, bin_nul, (DWORD)sizeof(bin_nul)));
        assert(write_all(p_ctrl, bin_ctrl, (DWORD)sizeof(bin_ctrl)));

        wchar_t *out = NULL;
        bool trunc = false, bin = false;
        assert(sbp_test_read_text_cp(p_utf8, true, 1252u, &out, &trunc, &bin));
        assert(!bin && !trunc && out && wcscmp(out, want) == 0);
        free(out);

        out = NULL; trunc = false; bin = false;
        assert(sbp_test_read_text_cp(p_ansi, true, 1252u, &out, &trunc, &bin));
        assert(!bin && !trunc && out && wcscmp(out, want) == 0);
        free(out);

        // Unknown-extension files (allow_ansi=false), UTF-8 ACP, invalid UTF-8 BOM, and binary
        // files remain classified as binary.
        out = NULL; trunc = false; bin = false;
        assert(sbp_test_read_text_cp(p_ansi, false, 1252u, &out, &trunc, &bin));
        assert(bin && out == NULL);

        out = NULL; trunc = false; bin = false;
        assert(sbp_test_read_text_cp(p_ansi, true, CP_UTF8, &out, &trunc, &bin));
        assert(bin && out == NULL);

        out = NULL; trunc = false; bin = false;
        assert(sbp_test_read_text_cp(p_bom, true, 1252u, &out, &trunc, &bin));
        assert(bin && out == NULL);

        out = NULL; trunc = false; bin = false;
        assert(sbp_test_read_text_cp(p_nul, true, 1252u, &out, &trunc, &bin));
        assert(bin && out == NULL);

        out = NULL; trunc = false; bin = false;
        assert(sbp_test_read_text_cp(p_ctrl, true, 1252u, &out, &trunc, &bin));
        assert(bin && out == NULL);
    }

    // Unsafe paths are rejected before any file is opened.
    wchar_t unsafe[MAX_PATH];
    join_path(unsafe, MAX_PATH, dir, L"..\\preview-note.txt");
    uint8_t unsafe_u8[1024]; uint64_t unsafe_len = 0; utf8_of(unsafe, unsafe_u8, sizeof(unsafe_u8), &unsafe_len);
    assert(switchblade_win_preview_render_offscreen(unsafe_u8, unsafe_len, text_out, text_out_len, 900, 680) == 0);

    // Headless Quick Look must not create or show a window, and the synthetic file is never run.
    SetEnvironmentVariableW(L"SWITCHBLADE_HEADLESS", L"1");
    assert(switchblade_mac_quicklook(0, text_u8, text_len) == 0);
    assert(switchblade_win_preview_visible() == 0);
    switchblade_win_preview_close();
    SetEnvironmentVariableW(L"SWITCHBLADE_HEADLESS", NULL);

    // #1405: Suppress WM_DPICHANGED suggested rect during programmatic cross-DPI placement.
    assert(sbp_should_apply_dpi_rect(false, true));
    assert(!sbp_should_apply_dpi_rect(true, true));
    assert(!sbp_should_apply_dpi_rect(false, false));
    assert(!sbp_should_apply_dpi_rect(true, false));

    printf("preview_win_test: ok\n");
    return 0;
}
