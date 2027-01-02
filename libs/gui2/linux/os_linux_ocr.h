// Tesseract installed-language selection for Linux Screen OCR and clipboard image OCR.
// Included by os_linux_scripts_tools.c (and unit tests).
#pragma once

#include "os_linux_internal.h"

#define OS_LIN_OCR_MAX_LANGS 8u
#define OS_LIN_OCR_LANG_CAP  32u
#define OS_LIN_OCR_SPEC_CAP  (OS_LIN_OCR_MAX_LANGS * OS_LIN_OCR_LANG_CAP + 8u)

static inline const char *os_lin_ocr_locale_lang(const char *loc) {
    if (!loc || !loc[0]) return NULL;
    if (strcmp(loc, "C") == 0 || strncmp(loc, "C.", 2) == 0 || strcmp(loc, "POSIX") == 0) {
        return NULL;
    }
    if (strncmp(loc, "zh_TW", 5) == 0 || strncmp(loc, "zh_HK", 5) == 0 ||
        strncmp(loc, "zh_MO", 5) == 0) {
        return "chi_tra";
    }
    if (strncmp(loc, "zh", 2) == 0 && (loc[2] == '\0' || loc[2] == '_' || loc[2] == '.' || loc[2] == '-')) {
        return "chi_sim";
    }
    static const struct { char iso2[3]; const char *tess; } kMap[] = {
        { "ar", "ara" }, { "cs", "ces" }, { "da", "dan" }, { "de", "deu" },
        { "el", "ell" }, { "en", "eng" }, { "es", "spa" }, { "fi", "fin" },
        { "fr", "fra" }, { "he", "heb" }, { "hi", "hin" }, { "hu", "hun" },
        { "id", "ind" }, { "it", "ita" }, { "ja", "jpn" }, { "ko", "kor" },
        { "nb", "nor" }, { "nl", "nld" }, { "nn", "nor" }, { "no", "nor" },
        { "pl", "pol" }, { "pt", "por" }, { "ro", "ron" }, { "ru", "rus" },
        { "sv", "swe" }, { "th", "tha" }, { "tr", "tur" }, { "uk", "ukr" },
        { "vi", "vie" },
    };
    if (loc[0] < 'a' || loc[0] > 'z' || loc[1] < 'a' || loc[1] > 'z') return NULL;
    if (loc[2] != '\0' && loc[2] != '_' && loc[2] != '.' && loc[2] != '-' && loc[2] != '@') {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(kMap) / sizeof(kMap[0]); i++) {
        if (loc[0] == kMap[i].iso2[0] && loc[1] == kMap[i].iso2[1]) return kMap[i].tess;
    }
    return NULL;
}

static inline bool os_lin_ocr_valid_lang(const char *s, size_t n) {
    if (n < 2u || n >= OS_LIN_OCR_LANG_CAP) return false;
    if (s[0] < 'a' || s[0] > 'z') return false;
    for (size_t i = 1u; i < n; i++) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    // Skip orientation/script detection, equation, serial-number, and vertical-only models.
    if ((n == 3u && (memcmp(s, "osd", 3) == 0 || memcmp(s, "equ", 3) == 0)) ||
        (n == 4u && memcmp(s, "snum", 4) == 0)) {
        return false;
    }
    if (n > 5u && memcmp(s + n - 5u, "_vert", 5) == 0) return false;
    return true;
}

static inline bool os_lin_ocr_spec_has(const char *spec, const char *lang) {
    size_t llen = strlen(lang);
    const char *p = spec;
    while (*p) {
        const char *plus = strchr(p, '+');
        size_t n = plus ? (size_t)(plus - p) : strlen(p);
        if (n == llen && memcmp(p, lang, n) == 0) return true;
        if (!plus) break;
        p = plus + 1;
    }
    return false;
}

static inline bool os_lin_ocr_spec_add(char *out, size_t cap, size_t *io_len, size_t *io_cnt, const char *lang) {
    if (*io_cnt >= OS_LIN_OCR_MAX_LANGS || os_lin_ocr_spec_has(out, lang)) return false;
    size_t llen = strlen(lang);
    size_t need = (*io_len > 0u ? 1u : 0u) + llen;
    if (*io_len + need + 1u > cap) return false;
    if (*io_len > 0u) out[(*io_len)++] = '+';
    memcpy(out + *io_len, lang, llen);
    *io_len += llen;
    out[*io_len] = '\0';
    (*io_cnt)++;
    return true;
}

// Parses `tesseract --list-langs` output into a `+`-joined `-l` argument, prioritizing the
// user's locale language and `eng`, capped at OS_LIN_OCR_MAX_LANGS so hosts with every
// language pack installed stay within the OCR timeout. Returns false when none are found.
static inline bool os_lin_ocr_build_lang_spec(const char *listing, const char *locale, char *out, size_t cap) {
    if (!out || cap == 0u) return false;
    out[0] = '\0';
    if (!listing || !listing[0]) return false;

    const char *pref = os_lin_ocr_locale_lang(locale);
    bool have_pref = false, have_eng = false;
    char others[OS_LIN_OCR_MAX_LANGS][OS_LIN_OCR_LANG_CAP];
    size_t other_cnt = 0u;

    const char *p = listing;
    while (*p) {
        const char *nl = strchr(p, '\n');
        const char *end = nl ? nl : (p + strlen(p));
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r')) p++;
        while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) end--;
        size_t n = (size_t)(end - p);
        if (os_lin_ocr_valid_lang(p, n)) {
            if (pref && strlen(pref) == n && memcmp(p, pref, n) == 0) {
                have_pref = true;
            } else if (n == 3u && memcmp(p, "eng", 3) == 0) {
                have_eng = true;
            } else if (other_cnt < OS_LIN_OCR_MAX_LANGS) {
                bool dup = false;
                for (size_t i = 0; i < other_cnt; i++) {
                    if (strlen(others[i]) == n && memcmp(others[i], p, n) == 0) { dup = true; break; }
                }
                if (!dup) {
                    memcpy(others[other_cnt], p, n);
                    others[other_cnt][n] = '\0';
                    other_cnt++;
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }

    size_t len = 0u, cnt = 0u;
    if (have_pref) (void)os_lin_ocr_spec_add(out, cap, &len, &cnt, pref);
    if (have_eng)  (void)os_lin_ocr_spec_add(out, cap, &len, &cnt, "eng");
    for (size_t i = 0; i < other_cnt && cnt < OS_LIN_OCR_MAX_LANGS; i++) {
        (void)os_lin_ocr_spec_add(out, cap, &len, &cnt, others[i]);
    }
    return cnt > 0u;
}

static inline bool os_lin_ocr_detect_langs(char *out, size_t cap) {
    if (!out || cap == 0u) return false;
    out[0] = '\0';
    char *argv[] = { (char *)"tesseract", (char *)"--list-langs", NULL };
    Gui2LinuxChildOpts opts = { .timeout_ms = 2000, .merge_stderr = true, .drain_to_eof = true };
    char buf[4096] = { 0 };
    int code = 127;
    size_t n = gui2_linux_run_child(argv, &opts, buf, sizeof(buf), &code);
    if (code != 0 || n == 0u) return false;
    const char *loc = getenv("LC_ALL");
    if (!loc || !loc[0]) loc = getenv("LC_MESSAGES");
    if (!loc || !loc[0]) loc = getenv("LANG");
    return os_lin_ocr_build_lang_spec(buf, loc, out, cap);
}
