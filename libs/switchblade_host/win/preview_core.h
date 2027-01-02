// Pure file-preview policy shared by the Windows native preview window and its C test:
// local-path safety, extension families and friendly labels. No file is opened or executed here.
#ifndef SWITCHBLADE_PREVIEW_CORE_H
#define SWITCHBLADE_PREVIEW_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

typedef enum {
    SBP_KIND_IMAGE = 0,
    SBP_KIND_TEXT,
    SBP_KIND_ARCHIVE,
    SBP_KIND_MEDIA,
    SBP_KIND_PDF,
    SBP_KIND_DOCUMENT,
    SBP_KIND_EXECUTABLE,
    SBP_KIND_OTHER,
} SbPreviewKind;

static inline wchar_t sbp_ascii_lower(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? (wchar_t)(c + (L'a' - L'A')) : c;
}

static inline const wchar_t *sbp_basename(const wchar_t *path) {
    const wchar_t *base = path;
    if (!path) return L"";
    for (const wchar_t *p = path; *p; p++) {
        if (*p == L'\\' || *p == L'/') base = p + 1;
    }
    return base;
}

static inline bool sbp_ext_eq(const wchar_t *ext, const wchar_t *want) {
    if (!ext || !want) return false;
    while (*ext && *want) {
        if (sbp_ascii_lower(*ext) != *want) return false;
        ext++;
        want++;
    }
    return *ext == 0 && *want == 0;
}

// Local, absolute drive path with no device prefix, alternate data stream, control characters
// or dot components. Mirrors src/file_preview.blood before the wide path is opened.
static inline bool sbp_path_safe(const wchar_t *path) {
    if (!path || path[0] == 0) return false;
    size_t n = wcslen(path);
    if (n < 3u || n > 32767u) return false;
    wchar_t drive = path[0];
    bool letter = (drive >= L'a' && drive <= L'z') || (drive >= L'A' && drive <= L'Z');
    if (!letter || path[1] != L':') return false;
    if (path[2] != L'\\' && path[2] != L'/') return false;
    for (size_t i = 0; i < n; i++) {
        wchar_t c = path[i];
        if (c < 0x20 || c == 0x7f) return false;
        if (c == L':' && i != 1u) return false;
    }
    size_t start = 3u;
    for (size_t i = 3u; i <= n; i++) {
        bool end = i == n || path[i] == L'\\' || path[i] == L'/';
        if (!end) continue;
        size_t len = i - start;
        if (len == 0u && i < n) return false;
        if (len == 1u && path[start] == L'.') return false;
        if (len == 2u && path[start] == L'.' && path[start + 1u] == L'.') return false;
        start = i + 1u;
    }
    return true;
}

static inline SbPreviewKind sbp_kind_for(const wchar_t *path) {
    const wchar_t *base = sbp_basename(path);
    const wchar_t *dot = NULL;
    for (const wchar_t *p = base; *p; p++) {
        if (*p == L'.') dot = p;
    }
    if (!dot || dot == base || dot[1] == 0) return SBP_KIND_TEXT;
    const wchar_t *ext = dot + 1;
    if (sbp_ext_eq(ext, L"png") || sbp_ext_eq(ext, L"jpg") || sbp_ext_eq(ext, L"jpeg")
        || sbp_ext_eq(ext, L"jpe") || sbp_ext_eq(ext, L"jfif") || sbp_ext_eq(ext, L"gif")
        || sbp_ext_eq(ext, L"bmp") || sbp_ext_eq(ext, L"dib") || sbp_ext_eq(ext, L"ico")
        || sbp_ext_eq(ext, L"tif") || sbp_ext_eq(ext, L"tiff") || sbp_ext_eq(ext, L"webp")
        || sbp_ext_eq(ext, L"heic") || sbp_ext_eq(ext, L"heif") || sbp_ext_eq(ext, L"avif")
        || sbp_ext_eq(ext, L"wdp") || sbp_ext_eq(ext, L"hdp") || sbp_ext_eq(ext, L"jxr")) {
        return SBP_KIND_IMAGE;
    }
    if (sbp_ext_eq(ext, L"txt") || sbp_ext_eq(ext, L"text") || sbp_ext_eq(ext, L"md")
        || sbp_ext_eq(ext, L"markdown") || sbp_ext_eq(ext, L"mdx") || sbp_ext_eq(ext, L"json")
        || sbp_ext_eq(ext, L"jsonc") || sbp_ext_eq(ext, L"json5") || sbp_ext_eq(ext, L"csv")
        || sbp_ext_eq(ext, L"tsv") || sbp_ext_eq(ext, L"log") || sbp_ext_eq(ext, L"xml")
        || sbp_ext_eq(ext, L"yml") || sbp_ext_eq(ext, L"yaml") || sbp_ext_eq(ext, L"toml")
        || sbp_ext_eq(ext, L"ini") || sbp_ext_eq(ext, L"cfg") || sbp_ext_eq(ext, L"conf")
        || sbp_ext_eq(ext, L"config") || sbp_ext_eq(ext, L"env") || sbp_ext_eq(ext, L"properties")
        || sbp_ext_eq(ext, L"sh") || sbp_ext_eq(ext, L"bash") || sbp_ext_eq(ext, L"zsh")
        || sbp_ext_eq(ext, L"fish") || sbp_ext_eq(ext, L"ps1") || sbp_ext_eq(ext, L"psm1")
        || sbp_ext_eq(ext, L"psd1") || sbp_ext_eq(ext, L"bat") || sbp_ext_eq(ext, L"cmd")
        || sbp_ext_eq(ext, L"py") || sbp_ext_eq(ext, L"pyw") || sbp_ext_eq(ext, L"rb")
        || sbp_ext_eq(ext, L"js") || sbp_ext_eq(ext, L"mjs") || sbp_ext_eq(ext, L"cjs")
        || sbp_ext_eq(ext, L"ts") || sbp_ext_eq(ext, L"mts") || sbp_ext_eq(ext, L"cts")
        || sbp_ext_eq(ext, L"tsx") || sbp_ext_eq(ext, L"jsx") || sbp_ext_eq(ext, L"c")
        || sbp_ext_eq(ext, L"h") || sbp_ext_eq(ext, L"cc") || sbp_ext_eq(ext, L"cpp")
        || sbp_ext_eq(ext, L"cxx") || sbp_ext_eq(ext, L"hpp") || sbp_ext_eq(ext, L"hxx")
        || sbp_ext_eq(ext, L"hh") || sbp_ext_eq(ext, L"cs") || sbp_ext_eq(ext, L"java")
        || sbp_ext_eq(ext, L"kt") || sbp_ext_eq(ext, L"kts") || sbp_ext_eq(ext, L"go")
        || sbp_ext_eq(ext, L"rs") || sbp_ext_eq(ext, L"swift") || sbp_ext_eq(ext, L"php")
        || sbp_ext_eq(ext, L"sql") || sbp_ext_eq(ext, L"lua") || sbp_ext_eq(ext, L"r")
        || sbp_ext_eq(ext, L"pl") || sbp_ext_eq(ext, L"pm") || sbp_ext_eq(ext, L"dart")
        || sbp_ext_eq(ext, L"vue") || sbp_ext_eq(ext, L"svelte") || sbp_ext_eq(ext, L"html")
        || sbp_ext_eq(ext, L"htm") || sbp_ext_eq(ext, L"css") || sbp_ext_eq(ext, L"scss")
        || sbp_ext_eq(ext, L"sass") || sbp_ext_eq(ext, L"less") || sbp_ext_eq(ext, L"blood")
        || sbp_ext_eq(ext, L"zig") || sbp_ext_eq(ext, L"scala") || sbp_ext_eq(ext, L"clj")
        || sbp_ext_eq(ext, L"cljs") || sbp_ext_eq(ext, L"cljc") || sbp_ext_eq(ext, L"ex")
        || sbp_ext_eq(ext, L"exs") || sbp_ext_eq(ext, L"erl") || sbp_ext_eq(ext, L"hrl")
        || sbp_ext_eq(ext, L"fs") || sbp_ext_eq(ext, L"fsx") || sbp_ext_eq(ext, L"vb")
        || sbp_ext_eq(ext, L"asm") || sbp_ext_eq(ext, L"s") || sbp_ext_eq(ext, L"m")
        || sbp_ext_eq(ext, L"mm") || sbp_ext_eq(ext, L"sol") || sbp_ext_eq(ext, L"nim")
        || sbp_ext_eq(ext, L"v") || sbp_ext_eq(ext, L"sv") || sbp_ext_eq(ext, L"vhd")
        || sbp_ext_eq(ext, L"vhdl") || sbp_ext_eq(ext, L"tex")
        || sbp_ext_eq(ext, L"bib") || sbp_ext_eq(ext, L"rst") || sbp_ext_eq(ext, L"adoc")
        || sbp_ext_eq(ext, L"diff") || sbp_ext_eq(ext, L"patch") || sbp_ext_eq(ext, L"cmake")
        || sbp_ext_eq(ext, L"mk") || sbp_ext_eq(ext, L"gradle") || sbp_ext_eq(ext, L"lock")
        || sbp_ext_eq(ext, L"desktop") || sbp_ext_eq(ext, L"service") || sbp_ext_eq(ext, L"srv")
        || sbp_ext_eq(ext, L"reg") || sbp_ext_eq(ext, L"url") || sbp_ext_eq(ext, L"webloc")
        || sbp_ext_eq(ext, L"terminal") || sbp_ext_eq(ext, L"gitignore")
        || sbp_ext_eq(ext, L"gitattributes") || sbp_ext_eq(ext, L"editorconfig")) {
        return SBP_KIND_TEXT;
    }
    if (sbp_ext_eq(ext, L"zip") || sbp_ext_eq(ext, L"7z") || sbp_ext_eq(ext, L"rar")
        || sbp_ext_eq(ext, L"tar") || sbp_ext_eq(ext, L"gz") || sbp_ext_eq(ext, L"tgz")
        || sbp_ext_eq(ext, L"bz2") || sbp_ext_eq(ext, L"tbz2") || sbp_ext_eq(ext, L"xz")
        || sbp_ext_eq(ext, L"txz") || sbp_ext_eq(ext, L"zst") || sbp_ext_eq(ext, L"zstd")
        || sbp_ext_eq(ext, L"lz4") || sbp_ext_eq(ext, L"lz") || sbp_ext_eq(ext, L"lzh")
        || sbp_ext_eq(ext, L"iso") || sbp_ext_eq(ext, L"cab") || sbp_ext_eq(ext, L"jar")
        || sbp_ext_eq(ext, L"war") || sbp_ext_eq(ext, L"ear") || sbp_ext_eq(ext, L"apk")
        || sbp_ext_eq(ext, L"ipa") || sbp_ext_eq(ext, L"msix") || sbp_ext_eq(ext, L"appx")
        || sbp_ext_eq(ext, L"deb") || sbp_ext_eq(ext, L"rpm") || sbp_ext_eq(ext, L"pkg")
        || sbp_ext_eq(ext, L"dmg") || sbp_ext_eq(ext, L"img")) {
        return SBP_KIND_ARCHIVE;
    }
    if (sbp_ext_eq(ext, L"mp3") || sbp_ext_eq(ext, L"wav") || sbp_ext_eq(ext, L"flac")
        || sbp_ext_eq(ext, L"m4a") || sbp_ext_eq(ext, L"aac") || sbp_ext_eq(ext, L"ogg")
        || sbp_ext_eq(ext, L"oga") || sbp_ext_eq(ext, L"opus") || sbp_ext_eq(ext, L"wma")
        || sbp_ext_eq(ext, L"aiff") || sbp_ext_eq(ext, L"aif") || sbp_ext_eq(ext, L"alac")
        || sbp_ext_eq(ext, L"mp4") || sbp_ext_eq(ext, L"m4v") || sbp_ext_eq(ext, L"mkv")
        || sbp_ext_eq(ext, L"webm") || sbp_ext_eq(ext, L"mov") || sbp_ext_eq(ext, L"avi")
        || sbp_ext_eq(ext, L"wmv") || sbp_ext_eq(ext, L"flv") || sbp_ext_eq(ext, L"mpg")
        || sbp_ext_eq(ext, L"mpeg") || sbp_ext_eq(ext, L"mpe") || sbp_ext_eq(ext, L"3gp")
        || sbp_ext_eq(ext, L"3g2") || sbp_ext_eq(ext, L"ogv") || sbp_ext_eq(ext, L"mid")
        || sbp_ext_eq(ext, L"midi")) {
        return SBP_KIND_MEDIA;
    }
    if (sbp_ext_eq(ext, L"pdf") || sbp_ext_eq(ext, L"ps") || sbp_ext_eq(ext, L"eps")) {
        return SBP_KIND_PDF;
    }
    if (sbp_ext_eq(ext, L"doc") || sbp_ext_eq(ext, L"docx") || sbp_ext_eq(ext, L"xls")
        || sbp_ext_eq(ext, L"xlsx") || sbp_ext_eq(ext, L"xlt") || sbp_ext_eq(ext, L"xltx")
        || sbp_ext_eq(ext, L"ppt") || sbp_ext_eq(ext, L"pptx") || sbp_ext_eq(ext, L"pps")
        || sbp_ext_eq(ext, L"ppsx") || sbp_ext_eq(ext, L"odt") || sbp_ext_eq(ext, L"ods")
        || sbp_ext_eq(ext, L"odp") || sbp_ext_eq(ext, L"rtf") || sbp_ext_eq(ext, L"pages")
        || sbp_ext_eq(ext, L"numbers") || sbp_ext_eq(ext, L"key") || sbp_ext_eq(ext, L"epub")
        || sbp_ext_eq(ext, L"mobi") || sbp_ext_eq(ext, L"azw") || sbp_ext_eq(ext, L"azw3")
        || sbp_ext_eq(ext, L"fb2") || sbp_ext_eq(ext, L"djvu")) {
        return SBP_KIND_DOCUMENT;
    }
    if (sbp_ext_eq(ext, L"exe") || sbp_ext_eq(ext, L"com") || sbp_ext_eq(ext, L"scr")
        || sbp_ext_eq(ext, L"dll") || sbp_ext_eq(ext, L"sys") || sbp_ext_eq(ext, L"drv")
        || sbp_ext_eq(ext, L"ocx") || sbp_ext_eq(ext, L"cpl") || sbp_ext_eq(ext, L"msi")
        || sbp_ext_eq(ext, L"msp") || sbp_ext_eq(ext, L"msc") || sbp_ext_eq(ext, L"lnk")) {
        return SBP_KIND_EXECUTABLE;
    }
    return SBP_KIND_OTHER;
}

static inline const wchar_t *sbp_kind_label(SbPreviewKind kind) {
    switch (kind) {
        case SBP_KIND_IMAGE: return L"Image";
        case SBP_KIND_TEXT: return L"Text";
        case SBP_KIND_ARCHIVE: return L"Archive";
        case SBP_KIND_MEDIA: return L"Media";
        case SBP_KIND_PDF: return L"PDF document";
        case SBP_KIND_DOCUMENT: return L"Document";
        case SBP_KIND_EXECUTABLE: return L"Executable";
        case SBP_KIND_OTHER: return L"File";
    }
    return L"File";
}

// Trims a trailing incomplete UTF-8 multi-byte sequence after a byte-capped read so strict
// MB_ERR_INVALID_CHARS decoding does not misclassify a truncated UTF-8 file as binary.
static inline size_t sbp_utf8_trim_incomplete_tail(const uint8_t *buf, size_t len) {
    if (!buf || len == 0u) return 0u;
    size_t i = len;
    size_t cont = 0u;
    while (i > 0u && cont < 3u && (buf[i - 1u] & 0xC0u) == 0x80u) {
        i--;
        cont++;
    }
    if (i == 0u) return len;
    uint8_t lead = buf[i - 1u];
    size_t need = 0u;
    if ((lead & 0xE0u) == 0xC0u) need = 2u;
    else if ((lead & 0xF0u) == 0xE0u) need = 3u;
    else if ((lead & 0xF8u) == 0xF0u) need = 4u;
    else return len;
    size_t have = 1u + cont;
    return have < need ? (i - 1u) : len;
}

// Returns true when WM_DPICHANGED should apply Windows's suggested bounds. Programmatic placement
// already scales bounds for the target monitor's DPI, so it suppresses the suggested rect to avoid
// double-scaling across monitors with different scaling.
static inline bool sbp_should_apply_dpi_rect(bool suppress_suggested, bool has_rect) {
    return !suppress_suggested && has_rect;
}

#endif
