// UAX #9 bidirectional run splitter for Linux HarfBuzz shaping (included by text_linux_shape.h).
// Implements P2/P3, W1-W7, N1-N2, I1-I2, and L1-L2, mirroring libs/ui/field_offsets.blood so
// rendered glyph order matches caret placement on mixed LTR/RTL lines without new link deps.
#pragma once

enum {
    SB_BIDI_L   = 0,
    SB_BIDI_R   = 1,
    SB_BIDI_AL  = 2,
    SB_BIDI_EN  = 3,
    SB_BIDI_AN  = 4,
    SB_BIDI_ES  = 5,
    SB_BIDI_ET  = 6,
    SB_BIDI_CS  = 7,
    SB_BIDI_NSM = 8,
    SB_BIDI_WS  = 9,
    SB_BIDI_ON  = 10,
    SB_BIDI_BN  = 11,
};

#define SB_BIDI_STACK_CPS  256u
#define SB_BIDI_STACK_RUNS 64u

typedef struct {
    uint32_t lo;
    uint32_t hi;
    uint8_t  level;
} SbBidiRun;

static inline uint8_t sb_bidi_class(uint32_t cp) {
    if (cp < 0x80u) {
        if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) return SB_BIDI_L;
        if (cp >= '0' && cp <= '9') return SB_BIDI_EN;
        if (cp == 0x20u || cp == 0x09u || cp == 0x0Cu) return SB_BIDI_WS;
        if (cp == '+' || cp == '-') return SB_BIDI_ES;
        if (cp == '#' || cp == '$' || cp == '%') return SB_BIDI_ET;
        if (cp == ',' || cp == '.' || cp == '/' || cp == ':') return SB_BIDI_CS;
        if (cp <= 0x08u || (cp >= 0x0Eu && cp <= 0x1Bu) || cp == 0x7Fu) return SB_BIDI_BN;
        return SB_BIDI_ON;
    }
    if (cp <= 0x00FFu) {
        if (cp == 0x00A0u) return SB_BIDI_CS;
        if (cp == 0x00ADu || cp <= 0x0084u || (cp >= 0x0086u && cp <= 0x009Fu)) return SB_BIDI_BN;
        if ((cp >= 0x00A2u && cp <= 0x00A5u) || cp == 0x00B0u || cp == 0x00B1u) return SB_BIDI_ET;
        if (cp == 0x00B2u || cp == 0x00B3u || cp == 0x00B9u) return SB_BIDI_EN;
        if (cp == 0x00AAu || cp == 0x00B5u || cp == 0x00BAu ||
            (cp >= 0x00C0u && cp != 0x00D7u && cp != 0x00F7u)) return SB_BIDI_L;
        return SB_BIDI_ON;
    }
    if (cp >= 0x0300u && cp <= 0x036Fu) return SB_BIDI_NSM;
    if (cp >= 0x0590u && cp <= 0x05FFu) {
        if ((cp >= 0x0591u && cp <= 0x05BDu) || cp == 0x05BFu || cp == 0x05C1u || cp == 0x05C2u ||
            cp == 0x05C4u || cp == 0x05C5u || cp == 0x05C7u) return SB_BIDI_NSM;
        return SB_BIDI_R;
    }
    if (cp >= 0x0600u && cp <= 0x06FFu) {
        if (cp <= 0x0605u || (cp >= 0x0660u && cp <= 0x0669u) ||
            cp == 0x066Bu || cp == 0x066Cu || cp == 0x06DDu) return SB_BIDI_AN;
        if (cp >= 0x06F0u && cp <= 0x06F9u) return SB_BIDI_EN;
        if (cp == 0x0609u || cp == 0x060Au || cp == 0x066Au) return SB_BIDI_ET;
        if (cp == 0x060Cu) return SB_BIDI_CS;
        if ((cp >= 0x0610u && cp <= 0x061Au) || (cp >= 0x064Bu && cp <= 0x065Fu) || cp == 0x0670u ||
            (cp >= 0x06D6u && cp <= 0x06DCu) || (cp >= 0x06DFu && cp <= 0x06E4u) ||
            cp == 0x06E7u || cp == 0x06E8u || (cp >= 0x06EAu && cp <= 0x06EDu)) return SB_BIDI_NSM;
        if (cp == 0x0606u || cp == 0x0607u || cp == 0x060Eu || cp == 0x060Fu ||
            cp == 0x06DEu || cp == 0x06E9u) return SB_BIDI_ON;
        return SB_BIDI_AL;
    }
    if (cp >= 0x0700u && cp <= 0x08FFu) {
        if (cp == 0x0711u || (cp >= 0x0730u && cp <= 0x074Au) ||
            (cp >= 0x07A6u && cp <= 0x07B0u) || (cp >= 0x07EBu && cp <= 0x07F3u) ||
            cp == 0x07FDu || (cp >= 0x0816u && cp <= 0x0819u) || (cp >= 0x081Bu && cp <= 0x0823u) ||
            (cp >= 0x0825u && cp <= 0x0827u) || (cp >= 0x0829u && cp <= 0x082Du) ||
            (cp >= 0x0859u && cp <= 0x085Bu) || (cp >= 0x0898u && cp <= 0x089Fu) ||
            (cp >= 0x08CAu && cp <= 0x08E1u) || cp >= 0x08E3u) return SB_BIDI_NSM;
        if (cp >= 0x07F6u && cp <= 0x07F9u) return SB_BIDI_ON;
        if (cp == 0x0890u || cp == 0x0891u || cp == 0x08E2u) return SB_BIDI_AN;
        if (cp <= 0x07BFu || cp >= 0x0860u) return SB_BIDI_AL;
        return SB_BIDI_R;
    }
    if (cp >= 0x2000u && cp <= 0x20CFu) {
        if (cp <= 0x200Au || cp == 0x2028u || cp == 0x205Fu) return SB_BIDI_WS;
        if (cp == 0x200Bu || cp == 0x200Cu || cp == 0x200Du || cp == 0x2060u) return SB_BIDI_BN;
        if (cp == 0x200Eu || cp == 0x202Au || cp == 0x202Du || cp == 0x2066u) return SB_BIDI_L;
        if (cp == 0x200Fu || cp == 0x202Bu || cp == 0x202Eu || cp == 0x2067u) return SB_BIDI_R;
        if (cp == 0x202Fu || cp == 0x2044u) return SB_BIDI_CS;
        if (cp == 0x2030u || cp == 0x2031u || (cp >= 0x20A0u && cp <= 0x20CFu)) return SB_BIDI_ET;
        if (cp == 0x207Au || cp == 0x207Bu || cp == 0x208Au || cp == 0x208Bu) return SB_BIDI_ES;
        if (cp == 0x2070u || (cp >= 0x2074u && cp <= 0x2079u) || (cp >= 0x2080u && cp <= 0x2089u)) {
            return SB_BIDI_EN;
        }
        return SB_BIDI_ON;
    }
    if (cp == 0x2212u) return SB_BIDI_ES;
    if (cp == 0x3000u) return SB_BIDI_WS;
    if (cp >= 0x20D0u && cp <= 0x20FFu) return SB_BIDI_NSM;
    if (cp >= 0xFB1Du && cp <= 0xFDFFu) {
        if (cp == 0xFB1Eu) return SB_BIDI_NSM;
        if (cp == 0xFB29u) return SB_BIDI_ES;
        if (cp == 0xFD3Eu || cp == 0xFD3Fu || (cp >= 0xFBC0u && cp <= 0xFBC2u)) return SB_BIDI_ON;
        if (cp <= 0xFB4Fu) return SB_BIDI_R;
        return SB_BIDI_AL;
    }
    if (cp >= 0xFE70u && cp <= 0xFEFEu) return SB_BIDI_AL;
    if (cp == 0xFEFFu) return SB_BIDI_BN;
    if (cp >= 0xFE00u && cp <= 0xFE0Fu) return SB_BIDI_NSM;
    if ((cp >= 0x10800u && cp <= 0x10FFFu) || (cp >= 0x1E800u && cp <= 0x1EFFFu)) {
        return (cp >= 0x1EE00u && cp <= 0x1EEFFu) ? SB_BIDI_AL : SB_BIDI_R;
    }
    if ((cp >= 0x2100u && cp <= 0x2BFFu) || (cp >= 0x3001u && cp <= 0x303Fu) ||
        (cp >= 0xFE10u && cp <= 0xFE6Fu) || (cp >= 0xFF01u && cp <= 0xFF0Fu) ||
        (cp >= 0xFF1Au && cp <= 0xFF20u) || (cp >= 0xFF3Bu && cp <= 0xFF40u) ||
        (cp >= 0xFF5Bu && cp <= 0xFF65u) || cp == 0xFFFDu ||
        (cp >= 0x1F000u && cp <= 0x1FAFFu)) {
        return SB_BIDI_ON;
    }
    return SB_BIDI_L;
}

static inline bool sb_bidi_is_neutral(uint8_t c) {
    return c == SB_BIDI_WS || c == SB_BIDI_ON || c == SB_BIDI_BN;
}

// Resolves `utf8[0..len)` into visual-order (left-to-right) directional runs.
// Returns 0 for pure-LTR text (no R/AL/AN scalar) so callers stay on the single-pass fast path.
// When non-zero, `*out_runs` points to `stack_runs` or a heap buffer stored in `*out_heap`
// (caller frees `*out_heap`), and `*out_base` is 0 (LTR) or 1 (RTL).
static uint32_t sb_bidi_visual_runs(
    const uint8_t *utf8, uint32_t len,
    SbBidiRun *stack_runs, SbBidiRun **out_runs, SbBidiRun **out_heap, uint8_t *out_base
) {
    *out_runs = NULL;
    *out_heap = NULL;
    *out_base = 0u;
    if (!utf8 || len == 0u) return 0u;

    // Fast ASCII/LTR check and P2/P3 first-strong scan.
    bool has_rtl = false;
    uint8_t first_strong = 0u;
    uint32_t n = 0u;
    for (uint32_t p = 0u; p < len; ) {
        uint8_t b0 = utf8[p];
        if (b0 < 0x80u) {
            if (first_strong == 0u && ((b0 >= 'A' && b0 <= 'Z') || (b0 >= 'a' && b0 <= 'z'))) {
                first_strong = 1u;
            }
            p++;
            n++;
            continue;
        }
        uint32_t cp = sb_utf8_next(utf8, len, &p);
        uint8_t c = sb_bidi_class(cp);
        if (c == SB_BIDI_R || c == SB_BIDI_AL) {
            has_rtl = true;
            if (first_strong == 0u) first_strong = 2u;
        } else if (c == SB_BIDI_AN) {
            has_rtl = true;
        } else if (c == SB_BIDI_L && first_strong == 0u) {
            first_strong = 1u;
        }
        n++;
    }
    if (!has_rtl || n == 0u) return 0u;

    uint8_t base = (first_strong == 2u) ? 1u : 0u;
    uint8_t sor = base ? SB_BIDI_R : SB_BIDI_L;
    uint8_t eor = sor;
    *out_base = base;

    uint32_t s_offs[SB_BIDI_STACK_CPS + 1u];
    uint8_t  s_orig[SB_BIDI_STACK_CPS];
    uint8_t  s_cls[SB_BIDI_STACK_CPS];
    uint8_t  s_lvl[SB_BIDI_STACK_CPS];
    uint32_t *offs = s_offs;
    uint8_t  *orig = s_orig, *cls = s_cls, *lvl = s_lvl;
    void     *work = NULL;
    if (n > SB_BIDI_STACK_CPS) {
        size_t off_bytes = (size_t)(n + 1u) * sizeof(uint32_t);
        size_t total = off_bytes + (size_t)n * 3u;
        work = malloc(total);
        if (!work) return 0u;
        offs = (uint32_t *)work;
        orig = (uint8_t *)work + off_bytes;
        cls  = orig + n;
        lvl  = cls + n;
    }

    uint32_t idx = 0u;
    for (uint32_t p = 0u; p < len && idx < n; idx++) {
        offs[idx] = p;
        uint8_t c = sb_bidi_class(sb_utf8_next(utf8, len, &p));
        orig[idx] = c;
        cls[idx] = c;
    }
    offs[n] = len;

    // W1: NSM adopts the preceding non-BN class (or sor).
    uint8_t prev = sor;
    for (uint32_t i = 0u; i < n; i++) {
        if (cls[i] == SB_BIDI_NSM) cls[i] = prev;
        else if (cls[i] != SB_BIDI_BN) prev = cls[i];
    }
    // W2: EN after AL becomes AN.
    uint8_t last_strong = sor;
    for (uint32_t i = 0u; i < n; i++) {
        uint8_t c = cls[i];
        if (c == SB_BIDI_L || c == SB_BIDI_R || c == SB_BIDI_AL) last_strong = c;
        else if (c == SB_BIDI_EN && last_strong == SB_BIDI_AL) cls[i] = SB_BIDI_AN;
    }
    // W3: AL becomes R.
    for (uint32_t i = 0u; i < n; i++) {
        if (cls[i] == SB_BIDI_AL) cls[i] = SB_BIDI_R;
    }
    // W4: single ES between ENs -> EN; single CS between two ENs or two ANs -> that type.
    prev = sor;
    for (uint32_t i = 0u; i < n; i++) {
        uint8_t c = cls[i];
        if (c == SB_BIDI_BN) continue;
        if (c == SB_BIDI_ES || c == SB_BIDI_CS) {
            uint32_t j = i + 1u;
            while (j < n && cls[j] == SB_BIDI_BN) j++;
            uint8_t next_t = (j < n) ? cls[j] : eor;
            if (prev == SB_BIDI_EN && next_t == SB_BIDI_EN) cls[i] = SB_BIDI_EN;
            else if (c == SB_BIDI_CS && prev == SB_BIDI_AN && next_t == SB_BIDI_AN) cls[i] = SB_BIDI_AN;
        }
        prev = cls[i];
    }
    // W5: ET run (ignoring BN) adjacent to EN becomes EN.
    prev = sor;
    for (uint32_t i = 0u; i < n; ) {
        if (cls[i] == SB_BIDI_BN) { i++; continue; }
        if (cls[i] == SB_BIDI_ET) {
            uint32_t j = i + 1u;
            while (j < n && (cls[j] == SB_BIDI_ET || cls[j] == SB_BIDI_BN)) j++;
            uint8_t next_t = (j < n) ? cls[j] : eor;
            if (prev == SB_BIDI_EN || next_t == SB_BIDI_EN) {
                for (uint32_t k = i; k < j; k++) {
                    if (cls[k] == SB_BIDI_ET) cls[k] = SB_BIDI_EN;
                }
                prev = SB_BIDI_EN;
            } else {
                prev = SB_BIDI_ET;
            }
            i = j;
        } else {
            prev = cls[i++];
        }
    }
    // W6: remaining ES/ET/CS become ON.
    for (uint32_t i = 0u; i < n; i++) {
        if (cls[i] == SB_BIDI_ES || cls[i] == SB_BIDI_ET || cls[i] == SB_BIDI_CS) cls[i] = SB_BIDI_ON;
    }
    // W7: EN after strong L (or sor L) becomes L.
    last_strong = sor;
    for (uint32_t i = 0u; i < n; i++) {
        uint8_t c = cls[i];
        if (c == SB_BIDI_L || c == SB_BIDI_R) last_strong = c;
        else if (c == SB_BIDI_EN && last_strong == SB_BIDI_L) cls[i] = SB_BIDI_L;
    }
    // N1/N2: neutral runs take matching neighbor direction (EN/AN count as R), else sor.
    uint8_t left_side = sor;
    for (uint32_t i = 0u; i < n; ) {
        if (!sb_bidi_is_neutral(cls[i])) {
            left_side = (cls[i] == SB_BIDI_L) ? SB_BIDI_L : SB_BIDI_R;
            i++;
        } else {
            uint32_t j = i + 1u;
            while (j < n && sb_bidi_is_neutral(cls[j])) j++;
            uint8_t right_side = (j < n) ? ((cls[j] == SB_BIDI_L) ? SB_BIDI_L : SB_BIDI_R) : eor;
            uint8_t resolved = (left_side == right_side) ? left_side : sor;
            for (uint32_t k = i; k < j; k++) cls[k] = resolved;
            i = j;
        }
    }
    // I1/I2: implicit embedding levels.
    uint8_t max_lvl = base;
    for (uint32_t i = 0u; i < n; i++) {
        uint8_t lv = base;
        if (base == 0u) {
            if (cls[i] == SB_BIDI_R) lv = 1u;
            else if (cls[i] == SB_BIDI_EN || cls[i] == SB_BIDI_AN) lv = 2u;
        } else if (cls[i] == SB_BIDI_L || cls[i] == SB_BIDI_EN || cls[i] == SB_BIDI_AN) {
            lv = 2u;
        }
        lvl[i] = lv;
        if (lv > max_lvl) max_lvl = lv;
    }
    // L1: trailing whitespace and boundary neutrals reset to paragraph level.
    for (uint32_t t = n; t > 0u && (orig[t - 1u] == SB_BIDI_WS || orig[t - 1u] == SB_BIDI_BN); t--) {
        lvl[t - 1u] = base;
    }

    uint32_t nruns = 0u;
    for (uint32_t i = 0u; i < n; ) {
        uint32_t j = i + 1u;
        while (j < n && lvl[j] == lvl[i]) j++;
        nruns++;
        i = j;
    }
    SbBidiRun *runs = stack_runs;
    if (nruns > SB_BIDI_STACK_RUNS) {
        runs = (SbBidiRun *)malloc((size_t)nruns * sizeof(SbBidiRun));
        if (!runs) { free(work); return 0u; }
        *out_heap = runs;
    }
    uint32_t ri = 0u;
    for (uint32_t i = 0u; i < n; ) {
        uint32_t j = i + 1u;
        while (j < n && lvl[j] == lvl[i]) j++;
        runs[ri++] = (SbBidiRun){ .lo = offs[i], .hi = offs[j], .level = lvl[i] };
        i = j;
    }
    free(work);

    // L2: from highest level down to 1, reverse every maximal contiguous sequence at or above it.
    for (uint8_t lv = max_lvl; lv >= 1u; lv--) {
        for (uint32_t a0 = 0u; a0 < nruns; ) {
            if (runs[a0].level < lv) { a0++; continue; }
            uint32_t b0 = a0 + 1u;
            while (b0 < nruns && runs[b0].level >= lv) b0++;
            for (uint32_t a = a0, b = b0 - 1u; a < b; a++, b--) {
                SbBidiRun tmp = runs[a];
                runs[a] = runs[b];
                runs[b] = tmp;
            }
            a0 = b0;
        }
    }
    *out_runs = runs;
    return nruns;
}
