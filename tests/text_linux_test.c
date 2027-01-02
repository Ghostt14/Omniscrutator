// Focused Linux regression tests for text_linux.c:
//   - #806: fallback-font HarfBuzz shaping for base+mark clusters, Thai, Devanagari,
//           decomposed Hangul Jamo, split clusters, RTL caret offsets, and built-in symbols.
//   - #807: Fontconfig FC_INDEX propagation for .ttc collections and variable-font named instances.
//
// Build and run (no display or network required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/text_linux_test.c libs/gui2/linux/text_linux.c libs/gui2/linux/text_linux_fallback.c \
//     $(pkg-config --cflags --libs freetype2 harfbuzz fontconfig cairo) -lm \
//     -o .build/text_linux_test && .build/text_linux_test
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include "text_linux_atlas.h"
#include "text_linux_cache.h"
#include "emoji_linux.h"
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int sb_text_fc_read_face_index(const FcPattern *pat);
bool sb_text_fc_find_for_cp(uint32_t cp, char *out, size_t out_sz, int *out_face_index);

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

typedef struct {
    float    x;
    float    dy; // pos.y - baseline_px
    uint16_t w, h;
    uint64_t hash;
} GlyphSig;

typedef struct {
    uint32_t count;
    uint64_t width_milli;
    GlyphSig g[64];
} RunSig;

static uint64_t fnv1a_rect(const uint8_t *atlas, uint32_t dim, uint32_t u0, uint32_t v0, uint32_t w, uint32_t h) {
    uint64_t hv = 14695981039346656037uLL;
    for (uint32_t r = 0; r < h; r++) {
        const uint8_t *row = atlas + (size_t)(v0 + r) * dim + u0;
        for (uint32_t c = 0; c < w; c++) {
            hv ^= row[c];
            hv *= 1099511628211uLL;
        }
    }
    return hv;
}

static RunSig shape_sig(Gui2LinuxText *t, const char *s, uint8_t face, float pt) {
    uint16_t sz = (uint16_t)lroundf(pt * 16.0f);
    uint32_t len = (uint32_t)strlen(s);
    float m[4] = { 0 };
    CHECK(gui2_linux_text_metrics(t, sz, face, 1.0f, m));
    const float box_h = 64.0f;
    float baseline = roundf((box_h + m[0] - m[1]) * 0.5f);

    TextRun tr;
    memset(&tr, 0, sizeof(tr));
    tr.rect = (blood_f32x4){ 0.0f, 0.0f, 400.0f, box_h };
    tr.byte_off = 0u;
    tr.byte_len = len;
    tr.size_milli = sz;
    tr.face = face;
    tr.rgba[0] = 255; tr.rgba[1] = 255; tr.rgba[2] = 255; tr.rgba[3] = 255;

    GlyphInst out[64];
    ClipRect clips[8];
    uint32_t cn = 0u;
    bool dirty = false;
    uint32_t n = gui2_linux_text_shape_runs(
        t, &tr, 1u, (const uint8_t *)s, len, false, 1.0f,
        out, 0u, 64u, clips, &cn, 8u, 0u, &dirty
    );
    uint32_t dim = sb_text_atlas_dim(t);
    const uint8_t *ap = gui2_linux_text_atlas_pixels(t);

    RunSig sig;
    memset(&sig, 0, sizeof(sig));
    sig.count = n;
    sig.width_milli = gui2_linux_text_measure_milli(t, (const uint8_t *)s, len, sz, face, 1.0f);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t w = (uint32_t)lroundf((float)out[i].size[0]);
        uint32_t h = (uint32_t)lroundf((float)out[i].size[1]);
        uint32_t u0 = (uint32_t)lroundf((float)out[i].uv_pos[0] * (float)dim);
        uint32_t v0 = (uint32_t)lroundf((float)out[i].uv_pos[1] * (float)dim);
        CHECK(ap != NULL && u0 + w <= dim && v0 + h <= dim);
        sig.g[i] = (GlyphSig){
            .x = out[i].pos[0],
            .dy = out[i].pos[1] - baseline,
            .w = (uint16_t)w,
            .h = (uint16_t)h,
            .hash = fnv1a_rect(ap, dim, u0, v0, w, h),
        };
    }
    return sig;
}

static bool sig_equal(const RunSig *a, const RunSig *b) {
    if (a->count != b->count || a->width_milli != b->width_milli) return false;
    for (uint32_t i = 0; i < a->count; i++) {
        if (fabsf(a->g[i].x - b->g[i].x) > 0.01f ||
            fabsf(a->g[i].dy - b->g[i].dy) > 0.01f ||
            a->g[i].w != b->g[i].w || a->g[i].h != b->g[i].h ||
            a->g[i].hash != b->g[i].hash) {
            return false;
        }
    }
    return true;
}

static uint16_t rd_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint8_t *read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 12 || sz > 64 * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

// Pack two standalone SFNT (.ttf/.otf) files into a minimal TTC v1.0 collection.
static bool write_ttc2(const char *out_path, const char *p0, const char *p1) {
    size_t n0 = 0, n1 = 0;
    uint8_t *b0 = read_file(p0, &n0);
    uint8_t *b1 = read_file(p1, &n1);
    if (!b0 || !b1) { free(b0); free(b1); return false; }
    uint32_t off0 = 20u;
    uint32_t pad0 = (uint32_t)((4u - (n0 & 3u)) & 3u);
    uint32_t off1 = off0 + (uint32_t)n0 + pad0;
    uint8_t *bufs[2] = { b0, b1 };
    size_t lens[2] = { n0, n1 };
    uint32_t offs[2] = { off0, off1 };
    for (int k = 0; k < 2; k++) {
        uint32_t tag = rd_be32(bufs[k]);
        if (tag != 0x00010000u && tag != 0x4F54544Fu && tag != 0x74727565u) {
            free(b0); free(b1); return false;
        }
        uint16_t nt = rd_be16(bufs[k] + 4);
        if (12u + (size_t)nt * 16u > lens[k]) { free(b0); free(b1); return false; }
        for (uint16_t r = 0; r < nt; r++) {
            uint8_t *rec = bufs[k] + 12u + (size_t)r * 16u;
            wr_be32(rec + 8, rd_be32(rec + 8) + offs[k]);
        }
    }
    uint8_t hdr[20] = { 't', 't', 'c', 'f', 0, 1, 0, 0, 0, 0, 0, 2 };
    wr_be32(hdr + 12, off0);
    wr_be32(hdr + 16, off1);
    uint8_t zeros[4] = { 0 };
    FILE *f = fopen(out_path, "wb");
    bool ok = f &&
              fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr) &&
              fwrite(b0, 1, n0, f) == n0 &&
              (pad0 == 0 || fwrite(zeros, 1, pad0, f) == pad0) &&
              fwrite(b1, 1, n1, f) == n1;
    if (f && fclose(f) != 0) ok = false;
    free(b0);
    free(b1);
    return ok;
}

static void write_and_use_fc(const char *conf_path, const char *font_dir, const char *cache_dir, const char *prefer_fam) {
    FILE *f = fopen(conf_path, "w");
    CHECK(f != NULL);
    fprintf(f,
        "<?xml version=\"1.0\"?>\n"
        "<!DOCTYPE fontconfig SYSTEM \"fonts.dtd\">\n"
        "<fontconfig>\n"
        "  <dir>%s</dir>\n"
        "  <cachedir>%s</cachedir>\n",
        font_dir, cache_dir);
    if (prefer_fam && prefer_fam[0]) {
        fprintf(f,
            "  <match target=\"pattern\">\n"
            "    <test name=\"family\"><string>sans-serif</string></test>\n"
            "    <edit name=\"family\" mode=\"prepend\" binding=\"strong\"><string>%s</string></edit>\n"
            "  </match>\n"
            "  <match target=\"pattern\">\n"
            "    <test name=\"family\"><string>Inter</string></test>\n"
            "    <edit name=\"family\" mode=\"prepend\" binding=\"strong\"><string>%s</string></edit>\n"
            "  </match>\n",
            prefer_fam, prefer_fam);
    }
    fprintf(f, "</fontconfig>\n");
    CHECK(fclose(f) == 0);

    FcConfig *cfg = FcConfigCreate();
    CHECK(cfg != NULL);
    CHECK(FcConfigParseAndLoad(cfg, (const FcChar8 *)conf_path, FcTrue));
    CHECK(FcConfigBuildFonts(cfg));
    CHECK(FcConfigSetCurrent(cfg));
}

static bool fc_match_file(const char *pat_str, char *path, size_t psz, int *out_idx, char *fam, size_t fsz) {
    FcPattern *pat = FcNameParse((const FcChar8 *)pat_str);
    if (!pat) return false;
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res = FcResultNoMatch;
    FcPattern *m = FcFontMatch(NULL, pat, &res);
    bool ok = false;
    if (m) {
        FcChar8 *file = NULL, *fm = NULL;
        if (FcPatternGetString(m, FC_FILE, 0, &file) == FcResultMatch && file) {
            snprintf(path, psz, "%s", (const char *)file);
            if (out_idx) *out_idx = sb_text_fc_read_face_index(m);
            if (fam && fsz) {
                fam[0] = 0;
                if (FcPatternGetString(m, FC_FAMILY, 0, &fm) == FcResultMatch && fm) {
                    snprintf(fam, fsz, "%s", (const char *)fm);
                }
            }
            ok = true;
        }
        FcPatternDestroy(m);
    }
    FcPatternDestroy(pat);
    return ok;
}

static bool has_sfnt_ext(const char *p) {
    const char *dot = strrchr(p, '.');
    return dot && (strcmp(dot, ".ttf") == 0 || strcmp(dot, ".otf") == 0);
}

static bool find_font_for_cps(const uint32_t *need, size_t n_need,
                              const uint32_t *avoid, size_t n_avoid,
                              char *out_path, size_t psz, char *out_fam, size_t fsz) {
    FcPattern *pat = FcPatternCreate();
    FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
    FcPatternAddBool(pat, FC_COLOR, FcFalse);
    FcObjectSet *os = FcObjectSetBuild(FC_FILE, FC_FAMILY, FC_INDEX, FC_CHARSET, FC_SLANT, FC_WEIGHT, (char *)0);
    FcFontSet *fs = FcFontList(NULL, pat, os);
    FcObjectSetDestroy(os);
    FcPatternDestroy(pat);
    if (!fs) return false;

    bool found = false;
    int best_score = 1000000;
    for (int i = 0; i < fs->nfont; i++) {
        FcPattern *p = fs->fonts[i];
        FcChar8 *file = NULL, *fam = NULL;
        FcCharSet *cs = NULL;
        int idx = 0, slant = 0, weight = 80;
        if (FcPatternGetString(p, FC_FILE, 0, &file) != FcResultMatch || !file) continue;
        if (FcPatternGetString(p, FC_FAMILY, 0, &fam) != FcResultMatch || !fam) continue;
        if (FcPatternGetCharSet(p, FC_CHARSET, 0, &cs) != FcResultMatch || !cs) continue;
        (void)FcPatternGetInteger(p, FC_INDEX, 0, &idx);
        (void)FcPatternGetInteger(p, FC_SLANT, 0, &slant);
        (void)FcPatternGetInteger(p, FC_WEIGHT, 0, &weight);
        if (idx != 0 || !has_sfnt_ext((const char *)file)) continue;
        bool ok = true;
        for (size_t k = 0; k < n_need; k++) {
            if (!FcCharSetHasChar(cs, need[k])) { ok = false; break; }
        }
        for (size_t k = 0; ok && k < n_avoid; k++) {
            if (FcCharSetHasChar(cs, avoid[k])) { ok = false; break; }
        }
        if (!ok) continue;
        int score = abs(weight - 80) + (slant != 0 ? 500 : 0);
        if (score < best_score) {
            best_score = score;
            snprintf(out_path, psz, "%s", (const char *)file);
            snprintf(out_fam, fsz, "%s", (const char *)fam);
            found = true;
        }
    }
    FcFontSetDestroy(fs);
    return found;
}

static void link_font(const char *src, const char *dir, const char *name) {
    char dst[1024];
    const char *ext = strrchr(src, '.');
    snprintf(dst, sizeof(dst), "%s/%s%s", dir, name, ext ? ext : ".ttf");
    unlink(dst);
    CHECK(symlink(src, dst) == 0);
}

static void test_fc_index_named_instance(void) {
    CHECK(sb_text_fc_read_face_index(NULL) == 0);
    FcPattern *p = FcPatternCreate();
    CHECK(p != NULL);
    CHECK(sb_text_fc_read_face_index(p) == 0);
    // Variable-font named instance (bits 16-30), e.g. Adwaita Sans Bold = 7 << 16 = 458752.
    FcPatternAddInteger(p, FC_INDEX, 458752);
    CHECK(sb_text_fc_read_face_index(p) == 458752);
    FcPatternDel(p, FC_INDEX);
    // Combined collection face index (bits 0-15) and named instance (bits 16-30).
    FcPatternAddInteger(p, FC_INDEX, (3 << 16) | 14);
    CHECK(sb_text_fc_read_face_index(p) == ((3 << 16) | 14));
    FcPatternDel(p, FC_INDEX);
    FcPatternAddInteger(p, FC_INDEX, -1);
    CHECK(sb_text_fc_read_face_index(p) == 0);
    FcPatternDestroy(p);
    printf("PASS test_fc_index_named_instance\n");
}

static void test_ttc_primary_weights(const char *root, const char *reg_path, const char *bold_path) {
    char sep_dir[512], ttc_dir[512], cache_dir[512], conf[512], ttc_path[600];
    snprintf(sep_dir, sizeof(sep_dir), "%s/sep", root);
    snprintf(ttc_dir, sizeof(ttc_dir), "%s/ttc", root);
    snprintf(cache_dir, sizeof(cache_dir), "%s/cache_ttc", root);
    snprintf(conf, sizeof(conf), "%s/ttc.conf", root);
    snprintf(ttc_path, sizeof(ttc_path), "%s/TestSans.ttc", ttc_dir);
    CHECK(mkdir(sep_dir, 0700) == 0 && mkdir(ttc_dir, 0700) == 0 && mkdir(cache_dir, 0700) == 0);

    link_font(reg_path, sep_dir, "reg");
    link_font(bold_path, sep_dir, "bold");
    CHECK(write_ttc2(ttc_path, reg_path, bold_path));

    write_and_use_fc(conf, sep_dir, cache_dir, NULL);
    Gui2LinuxText *ts = gui2_linux_text_create();
    CHECK(ts != NULL);
    RunSig sep_reg = shape_sig(ts, "Hamburg", 0u, 20.0f);
    RunSig sep_bold = shape_sig(ts, "Hamburg", 3u, 20.0f);
    gui2_linux_text_destroy(ts);
    CHECK(!sig_equal(&sep_reg, &sep_bold));

    write_and_use_fc(conf, ttc_dir, cache_dir, NULL);
    char mp[512];
    int ri = -1, bi = -1;
    CHECK(fc_match_file("Inter,sans-serif:weight=regular", mp, sizeof(mp), &ri, NULL, 0));
    CHECK(fc_match_file("Inter,sans-serif:weight=bold", mp, sizeof(mp), &bi, NULL, 0));
    CHECK(ri == 0 && bi == 1);

    Gui2LinuxText *tt = gui2_linux_text_create();
    CHECK(tt != NULL);
    RunSig ttc_reg = shape_sig(tt, "Hamburg", 0u, 20.0f);
    RunSig ttc_bold = shape_sig(tt, "Hamburg", 3u, 20.0f);
    gui2_linux_text_destroy(tt);

    CHECK(sig_equal(&ttc_reg, &sep_reg));
    CHECK(sig_equal(&ttc_bold, &sep_bold));
    CHECK(!sig_equal(&ttc_reg, &ttc_bold));
    printf("PASS test_ttc_primary_weights (reg=%llu bold=%llu)\n",
           (unsigned long long)ttc_reg.width_milli, (unsigned long long)ttc_bold.width_milli);
}

static void check_fallback_vs_control(
    const char *root, const char *tag,
    const char *pri_path, const char *pri_fam,
    const char *fb_path, const char *fb_fam,
    const char *cluster_str, const char *repeat_str,
    const char *word1, const char *word2,
    bool check_rtl_offsets
) {
    char fdir[512], cdir[512], conf[512];
    snprintf(fdir, sizeof(fdir), "%s/fb_%s", root, tag);
    snprintf(cdir, sizeof(cdir), "%s/cache_%s", root, tag);
    snprintf(conf, sizeof(conf), "%s/%s.conf", root, tag);
    CHECK(mkdir(fdir, 0700) == 0 && mkdir(cdir, 0700) == 0);
    link_font(pri_path, fdir, "pri");
    link_font(fb_path, fdir, "fb");

    // Control: fallback font is primary.
    write_and_use_fc(conf, fdir, cdir, fb_fam);
    Gui2LinuxText *tc = gui2_linux_text_create();
    CHECK(tc != NULL);
    RunSig ctl_cl = shape_sig(tc, cluster_str, 0u, 20.0f);
    RunSig ctl_w1 = word1 ? shape_sig(tc, word1, 0u, 20.0f) : (RunSig){ 0 };
    RunSig ctl_w2 = word2 ? shape_sig(tc, word2, 0u, 20.0f) : (RunSig){ 0 };
    float ctl_off[8] = { 0 };
    uint64_t rtl_bytes[4] = { 0 };
    uint64_t rtl_n = 0u;
    if (check_rtl_offsets && word1) {
        uint32_t wl = (uint32_t)strlen(word1);
        rtl_bytes[0] = 0u; rtl_bytes[1] = 2u; rtl_bytes[2] = wl;
        rtl_n = gui2_linux_text_field_offsets(tc, (const uint8_t *)word1, wl, 20u * 16u, 0u, 1.0f, rtl_bytes, 3u, ctl_off, 8u);
        CHECK(rtl_n == 3u);
    }
    gui2_linux_text_destroy(tc);

    // Under test: primary lacks the script and must re-shape via fallback font.
    write_and_use_fc(conf, fdir, cdir, pri_fam);
    Gui2LinuxText *tf = gui2_linux_text_create();
    CHECK(tf != NULL);
    RunSig fb_cl = shape_sig(tf, cluster_str, 0u, 20.0f);
    RunSig fb_rep = shape_sig(tf, repeat_str, 0u, 20.0f);
    CHECK(fb_cl.count > 0u);
    CHECK(!sig_equal(&fb_cl, &fb_rep));
    CHECK(sig_equal(&fb_cl, &ctl_cl));
    if (word1) {
        RunSig fb_w1 = shape_sig(tf, word1, 0u, 20.0f);
        CHECK(sig_equal(&fb_w1, &ctl_w1));
    }
    if (word2) {
        RunSig fb_w2 = shape_sig(tf, word2, 0u, 20.0f);
        CHECK(sig_equal(&fb_w2, &ctl_w2));
    }
    if (check_rtl_offsets && word1) {
        float fb_off[8] = { 0 };
        uint32_t wl = (uint32_t)strlen(word1);
        uint64_t n = gui2_linux_text_field_offsets(tf, (const uint8_t *)word1, wl, 20u * 16u, 0u, 1.0f, rtl_bytes, 3u, fb_off, 8u);
        CHECK(n == 3u);
        for (uint64_t k = 0; k < 3u; k++) CHECK(fabsf(fb_off[k] - ctl_off[k]) < 0.01f);
        CHECK(fb_off[0] > fb_off[1] && fb_off[1] > fb_off[2] && fb_off[2] == 0.0f);
    }
    gui2_linux_text_destroy(tf);
    printf("PASS test_fallback_%s (glyphs=%u w=%llu vs rep=%llu)\n",
           tag, fb_cl.count, (unsigned long long)fb_cl.width_milli, (unsigned long long)fb_rep.width_milli);
}

static void test_split_cluster_and_builtin(const char *root, const char *pri_path, const char *pri_fam,
                                           const char *fb_path, const char *no_cmd_path, const char *no_cmd_fam) {
    if (pri_path[0] && fb_path[0]) {
        char fdir[512], cdir[512], conf[512];
        snprintf(fdir, sizeof(fdir), "%s/split", root);
        snprintf(cdir, sizeof(cdir), "%s/cache_split", root);
        snprintf(conf, sizeof(conf), "%s/split.conf", root);
        CHECK(mkdir(fdir, 0700) == 0 && mkdir(cdir, 0700) == 0);
        link_font(pri_path, fdir, "pri");
        link_font(fb_path, fdir, "fb");
        write_and_use_fc(conf, fdir, cdir, pri_fam);
        Gui2LinuxText *t = gui2_linux_text_create();
        CHECK(t != NULL);
        // 'q' is in fb, U+0E35 (Thai vowel mark) is in neither: must not repeat 'q' as "qq".
        RunSig split = shape_sig(t, "q\xE0\xB8\xB5", 0u, 20.0f);
        RunSig qq = shape_sig(t, "qq", 0u, 20.0f);
        CHECK(!sig_equal(&split, &qq));
        gui2_linux_text_destroy(t);
        printf("PASS test_split_cluster_no_repeat\n");
    }
    if (no_cmd_path[0]) {
        char fdir[512], cdir[512], conf[512];
        snprintf(fdir, sizeof(fdir), "%s/builtin", root);
        snprintf(cdir, sizeof(cdir), "%s/cache_builtin", root);
        snprintf(conf, sizeof(conf), "%s/builtin.conf", root);
        CHECK(mkdir(fdir, 0700) == 0 && mkdir(cdir, 0700) == 0);
        link_font(no_cmd_path, fdir, "pri");
        write_and_use_fc(conf, fdir, cdir, no_cmd_fam);
        Gui2LinuxText *t = gui2_linux_text_create();
        CHECK(t != NULL);
        RunSig cmd = shape_sig(t, "\xE2\x8C\x98", 0u, 20.0f); // U+2318
        CHECK(cmd.count == 1u && cmd.width_milli > 0u && cmd.g[0].w > 0u && cmd.g[0].h > 0u);
        gui2_linux_text_destroy(t);
        printf("PASS test_builtin_symbol_fallback\n");
    }
}

// #1053 & #1054: scalable Cairo-FT glyph rendering (COLRv0/COLRv1 path), BGRA->R8 conversion,
// and inline color-emoji fallback when only a color emoji font covers an emoji codepoint.
static void test_emoji_helpers_and_inline_fallback(
    const char *root, const char *sans_path, const char *sans_fam, const char *emoji_path
) {
    // 1. BGRA -> R8 preserves transparency, bright/dark contrast, and a 25% floor for dark ink.
    const uint8_t bgra[4 * 4] = {
        0, 0, 0, 0,         // transparent
        0, 0, 0, 255,       // opaque black
        0, 220, 255, 255,   // opaque bright yellow (B=0, G=220, R=255)
        255, 255, 255, 255, // opaque white
    };
    uint8_t r8[4] = { 0 };
    sb_emoji_bgra_to_r8(bgra, 16, 4u, 1u, r8, 4u);
    CHECK(r8[0] == 0u);
    CHECK(r8[1] >= 60u && r8[1] <= 70u);
    CHECK(r8[2] > r8[1] + 100u);
    CHECK(r8[3] >= 250u);

    // 2. Scalable Cairo-FT path draws distinct non-empty ink without bitmap strikes (#1053).
    FT_Library ft = NULL;
    FT_Face face = NULL;
    CHECK(FT_Init_FreeType(&ft) == 0);
    CHECK(FT_New_Face(ft, sans_path, 0, &face) == 0);
    float sc = 0.0f;
    CHECK(sb_emoji_select_ft_size(face, 48.0f, &sc) && fabsf(sc - 1.0f) < 1e-4f);
    FT_UInt ga = FT_Get_Char_Index(face, 'A');
    FT_UInt gb = FT_Get_Char_Index(face, 'O');
    CHECK(ga != 0u && gb != 0u && ga != gb);
    cairo_font_face_t *cf = sb_emoji_cairo_face_from_file(sans_path, 0);
    CHECK(cf != NULL);
    uint64_t hashes[2] = { 0, 0 };
    FT_UInt gids[2] = { ga, gb };
    for (int i = 0; i < 2; i++) {
        cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 48, 48);
        cairo_t *cr = cairo_create(sf);
        CHECK(sb_emoji_draw_cairo_glyph(cf, cr, sf, gids[i], 48u, 48u, 0.90));
        cairo_surface_flush(sf);
        const uint8_t *d = cairo_image_surface_get_data(sf);
        int st = cairo_image_surface_get_stride(sf);
        hashes[i] = fnv1a_rect(d, (uint32_t)st, 0u, 0u, 48u * 4u, 48u);
        cairo_destroy(cr);
        cairo_surface_destroy(sf);
    }
    CHECK(hashes[0] != hashes[1]);
    {
        cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 32, 32);
        cairo_t *cr = cairo_create(sf);
        CHECK(!sb_emoji_draw_cairo_glyph(cf, cr, sf, 0u, 32u, 32u, 0.90));
        CHECK(!sb_emoji_draw_cairo_glyph(NULL, cr, sf, ga, 32u, 32u, 0.90));
        cairo_destroy(cr);
        cairo_surface_destroy(sf);
    }
    cairo_font_face_destroy(cf);
    FT_Done_Face(face);
    FT_Done_FreeType(ft);
    printf("PASS test_emoji_cairo_and_bgra_to_r8\n");

    // 3. Inline color-emoji fallback in an isolated Fontconfig with only sans + color emoji (#1054).
    if (emoji_path && emoji_path[0]) {
        char fdir[512], cdir[512], conf[512];
        snprintf(fdir, sizeof(fdir), "%s/emoji", root);
        snprintf(cdir, sizeof(cdir), "%s/cache_emoji", root);
        snprintf(conf, sizeof(conf), "%s/emoji.conf", root);
        CHECK(mkdir(fdir, 0700) == 0 && mkdir(cdir, 0700) == 0);
        link_font(sans_path, fdir, "sans");
        link_font(emoji_path, fdir, "emoji");
        write_and_use_fc(conf, fdir, cdir, sans_fam);

        char found[512] = { 0 };
        int fidx = -1;
        CHECK(sb_text_fc_find_for_cp(0x1F389u, found, sizeof(found), &fidx));
        CHECK(strstr(found, "emoji") != NULL);

        Gui2LinuxText *t = gui2_linux_text_create();
        CHECK(t != NULL);
        RunSig party = shape_sig(t, "\xF0\x9F\x8E\x89", 0u, 16.0f); // U+1F389
        RunSig pizza = shape_sig(t, "\xF0\x9F\x8D\x95", 0u, 16.0f); // U+1F355
        RunSig tofu  = shape_sig(t, "\xF4\x8F\xBF\xBD", 0u, 16.0f); // U+10FFFD (missing)
        CHECK(party.count == 1u && party.g[0].w >= 8u && party.g[0].w <= 32u && party.g[0].h >= 8u && party.g[0].h <= 32u);
        CHECK(pizza.count == 1u && pizza.g[0].w >= 8u && pizza.g[0].w <= 32u && pizza.g[0].h >= 8u && pizza.g[0].h <= 32u);
        CHECK(party.width_milli >= 10u * 16u && party.width_milli <= 32u * 16u);
        CHECK(party.g[0].hash != pizza.g[0].hash);
        if (tofu.count == 1u) {
            CHECK(party.g[0].hash != tofu.g[0].hash);
            CHECK(pizza.g[0].hash != tofu.g[0].hash);
        }
        RunSig phrase = shape_sig(t, "Party \xF0\x9F\x8E\x89 time", 0u, 16.0f);
        CHECK(phrase.count >= 10u && phrase.width_milli > party.width_milli && phrase.width_milli < 200u * 16u);
        // Symbols such as -> and command key still draw cleanly.
        RunSig arrow = shape_sig(t, "\xE2\x86\x92", 0u, 16.0f);
        RunSig cmd   = shape_sig(t, "\xE2\x8C\x98", 0u, 16.0f);
        CHECK(arrow.count == 1u && arrow.g[0].w > 0u && arrow.g[0].h > 0u);
        CHECK(cmd.count == 1u && cmd.g[0].w > 0u && cmd.g[0].h > 0u);
        gui2_linux_text_destroy(t);
        printf("PASS test_inline_color_emoji_fallback (party=%ux%u w=%llu)\n",
               party.g[0].w, party.g[0].h, (unsigned long long)party.width_milli);
    }
}

static void rm_tree(const char *root) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "rm -rf -- '%s'", root);
    (void)system(cmd);
}

static void test_width_cache_and_ellipsis(void) {
    CHECK(sizeof(SbTextWidthCache) < 256u * 1024u);
    SbTextWidthCache *c = (SbTextWidthCache *)calloc(1, sizeof(*c));
    CHECK(c != NULL);
    uint8_t buf[181];
    for (uint32_t i = 0; i < 180u; i++) buf[i] = (uint8_t)('a' + (i % 26u));
    buf[180] = 0;
    uint32_t h = 0u, mx = SB_TEXT_WIDTH_MAX_BYTES; float out = -1.0f;
    CHECK(!sb_text_width_lookup(c, 56u, 0u, buf, 0u, &h, &out));
    sb_text_width_store(c, 1u, 56u, 0u, buf, mx + 1u, 9.0f);
    CHECK(!sb_text_width_lookup(c, 56u, 0u, buf, mx + 1u, &h, &out) && !sb_text_width_lookup(c, 56u, 0u, buf, mx, &h, &out));
    sb_text_width_store(c, h, 56u, 0u, buf, mx, 42.5f);
    CHECK(sb_text_width_lookup(c, 56u, 0u, buf, mx, &h, &out) && out == 42.5f);
    CHECK(!sb_text_width_lookup(c, 57u, 0u, buf, mx, &h, &out) && !sb_text_width_lookup(c, 56u, 1u, buf, mx, &h, &out));
    // Forced hash collision and embedded NUL must never yield a false hit.
    sb_text_width_store(c, sb_text_width_hash(56u, 0u, (const uint8_t *)"bbbb", 4u), 56u, 0u, (const uint8_t *)"aaaa", 4u, 11.0f);
    CHECK(!sb_text_width_lookup(c, 56u, 0u, (const uint8_t *)"bbbb", 4u, &h, &out));
    const uint8_t n0[3] = { 'a', 0, 'b' }, n1[3] = { 'a', 0, 'c' };
    sb_text_width_store(c, sb_text_width_hash(56u, 0u, n0, 3u), 56u, 0u, n0, 3u, 7.0f);
    CHECK(!sb_text_width_lookup(c, 56u, 0u, n1, 3u, &h, &out));
    // 4-way collision, in-place update, and round-robin eviction on set 0.
    memset(c, 0, sizeof(*c));
    char keys[5][16]; uint32_t kh[5], kl[5], found = 0u;
    for (uint32_t i = 0; found < 5u && i < 100000u; i++) {
        uint32_t l = (uint32_t)snprintf(keys[found], sizeof(keys[found]), "k%u", i);
        uint32_t hv = sb_text_width_hash(56u, 0u, (const uint8_t *)keys[found], l);
        if ((hv & (SB_TEXT_WIDTH_CACHE_SETS - 1u)) == 0u) { kh[found] = hv; kl[found++] = l; }
    }
    CHECK(found == 5u);
    for (uint32_t i = 0; i < 4u; i++) sb_text_width_store(c, kh[i], 56u, 0u, (const uint8_t *)keys[i], kl[i], (float)(i + 1u));
    sb_text_width_store(c, kh[0], 56u, 0u, (const uint8_t *)keys[0], kl[0], 99.0f);
    for (uint32_t i = 0; i < 4u; i++)
        CHECK(sb_text_width_lookup(c, 56u, 0u, (const uint8_t *)keys[i], kl[i], NULL, &out) && out == (i ? (float)(i + 1u) : 99.0f));
    sb_text_width_store(c, kh[4], 56u, 0u, (const uint8_t *)keys[4], kl[4], 5.0f);
    CHECK(!sb_text_width_lookup(c, 56u, 0u, (const uint8_t *)keys[0], kl[0], NULL, &out));
    for (uint32_t i = 1; i < 5u; i++)
        CHECK(sb_text_width_lookup(c, 56u, 0u, (const uint8_t *)keys[i], kl[i], NULL, &out) && out == (float)(i + 1u));
    free(c);

    // End-to-end parity against cold (first-call) measurements across inputs, faces, sizes, and scales.
    Gui2LinuxText *tw = gui2_linux_text_create();
    CHECK(tw && gui2_linux_text_measure_milli(tw, NULL, 4u, 224u, 0u, 1.0f) == 0u &&
          gui2_linux_text_measure_milli(tw, buf, 0u, 224u, 0u, 1.0f) == 0u);
    const char *strs[] = { "Hello", "caf\xC3\xA9 \xE2\x80\x94 123", "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7",
                           "hi \xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 42", "\xE2\x8C\x98\xE2\x86\x92",
                           (const char *)buf, (const char *)buf, (const char *)buf };
    const uint32_t lens[] = { 5u, (uint32_t)strlen(strs[1]), (uint32_t)strlen(strs[2]),
                              (uint32_t)strlen(strs[3]), (uint32_t)strlen(strs[4]), 96u, 97u, 180u };
    const uint16_t szs[] = { 0u, 12u * 16u, 20u * 16u }; const uint8_t wts[] = { 0u, 3u, 4u, 6u, 7u, 240u };
    const float scs[] = { 0.1f, 1.0f, 1.001f, 1.5f, 2.0f, 0.0f, NAN };
    for (size_t si = 0; si < 7; si++) {
        Gui2LinuxText *tc = gui2_linux_text_create(); CHECK(tc != NULL);
        for (size_t i = 0; i < 8; i++)
            for (size_t zi = 0; zi < 3; zi++)
                for (size_t wi = 0; wi < 6; wi++) {
                    const uint8_t *p = (const uint8_t *)strs[i];
                    uint64_t ref = gui2_linux_text_measure_milli(tc, p, lens[i], szs[zi], wts[wi], scs[si]);
                    CHECK(gui2_linux_text_measure_milli(tw, p, lens[i], szs[zi], wts[wi], scs[si]) == ref);
                    CHECK(gui2_linux_text_measure_milli(tw, p, lens[i], szs[zi], wts[wi], scs[si]) == ref);
                }
        gui2_linux_text_destroy(tc);
    }
    uint64_t w12 = gui2_linux_text_measure_milli(tw, (const uint8_t *)"Hamburg", 7u, 12u * 16u, 0u, 1.0f);
    CHECK(w12 > 0u && gui2_linux_text_measure_milli(tw, (const uint8_t *)"Hamburg", 7u, 20u * 16u, 0u, 1.0f) > w12);
    CHECK(w12 == gui2_linux_text_measure_milli(tw, (const uint8_t *)"Hamburg", 7u, 12u * 16u, 240u, 0.0f));
    for (uint32_t i = 0; i < 2500u; i++) {
        char tmp[24]; int l = snprintf(tmp, sizeof(tmp), "evict-label-%u", i);
        CHECK(gui2_linux_text_measure_milli(tw, (const uint8_t *)tmp, (uint32_t)l, 12u * 16u, 0u, 1.0f) > 0u);
    }
    CHECK(gui2_linux_text_measure_milli(tw, (const uint8_t *)"Hamburg", 7u, 12u * 16u, 0u, 1.0f) == w12);
    // Ellipsis memoization: repeated and subsequent truncated runs match a fresh FontSlot.
    const char *longs[2] = { "The quick brown fox jumps over the lazy dog 1234567890",
                             "Another very long label that overflows the narrow box" };
    for (int li = 0; li < 2; li++) {
        Gui2LinuxText *tf = gui2_linux_text_create();
        TextRun tr = { .rect = { 0, 0, 80.0f, 32.0f }, .byte_len = (uint32_t)strlen(longs[li]),
                       .size_milli = 14u * 16u, .rgba = { 255, 255, 255, 255 } };
        GlyphInst ga[64], gb[64]; ClipRect ca[8], cb[8]; uint32_t na_c = 0, nb_c = 0;
        uint32_t na = gui2_linux_text_shape_runs(tw, &tr, 1u, (const uint8_t *)longs[li], tr.byte_len, false, 1.0f, ga, 0, 64, ca, &na_c, 8, 0, NULL);
        uint32_t nb = gui2_linux_text_shape_runs(tf, &tr, 1u, (const uint8_t *)longs[li], tr.byte_len, false, 1.0f, gb, 0, 64, cb, &nb_c, 8, 0, NULL);
        CHECK(na == nb && na > 1u && na < 30u);
        for (uint32_t g = 0; g < na; g++)
            CHECK(ga[g].pos[0] == gb[g].pos[0] && ga[g].pos[1] == gb[g].pos[1] && ga[g].size[0] == gb[g].size[0] && ga[g].size[1] == gb[g].size[1]);
        gui2_linux_text_destroy(tf);
    }
    gui2_linux_text_destroy(tw);
    printf("PASS test_width_cache_and_ellipsis\n");
}

#include "text_linux_bidi_test_cases.h"
#include "text_linux_faces_test.h"

int main(void) {
    FcInit();
    test_fc_index_named_instance();
    test_width_cache_and_ellipsis();
    test_bidi_and_rtl_truncation();

    // Discover fonts from the caller's Fontconfig before installing private configs.
    char reg_path[512] = { 0 }, bold_path[512] = { 0 };
    int reg_idx = -1, bold_idx = -1;
    bool have_pair = fc_match_file("DejaVu Sans:weight=regular", reg_path, sizeof(reg_path), &reg_idx, NULL, 0) &&
                     fc_match_file("DejaVu Sans:weight=bold", bold_path, sizeof(bold_path), &bold_idx, NULL, 0) &&
                     reg_idx == 0 && bold_idx == 0 && strcmp(reg_path, bold_path) != 0 &&
                     has_sfnt_ext(reg_path) && has_sfnt_ext(bold_path);
    if (!have_pair) {
        have_pair = fc_match_file("sans-serif:weight=regular", reg_path, sizeof(reg_path), &reg_idx, NULL, 0) &&
                    fc_match_file("sans-serif:weight=bold", bold_path, sizeof(bold_path), &bold_idx, NULL, 0) &&
                    reg_idx == 0 && bold_idx == 0 && strcmp(reg_path, bold_path) != 0 &&
                    has_sfnt_ext(reg_path) && has_sfnt_ext(bold_path);
    }

    const uint32_t latin_q_need[] = { 'q', 0x0301u };
    const uint32_t latin_q_avoid[] = { 'q', 0x0301u, 0x0E35u };
    const uint32_t thai_mark_avoid[] = { 0x0E35u };
    const uint32_t ar_need[] = { 0x0628u, 0x064Eu, 0x0645u, 0x0631u, 0x062Du, 0x0627u };
    const uint32_t ar_avoid[] = { 0x0628u, 0x064Eu };
    const uint32_t th_need[] = { 0x0E01u, 0x0E35u, 0x0E17u, 0x0E48u, 0x0E19u, 0x0E2Au, 0x0E27u, 0x0E31u, 0x0E14u };
    const uint32_t th_avoid[] = { 0x0E01u, 0x0E35u };
    const uint32_t hi_need[] = { 0x0939u, 0x093Fu, 0x0928u, 0x094Du, 0x0926u, 0x0940u, 0x092Eu, 0x0938u, 0x0924u, 0x0947u };
    const uint32_t hi_avoid[] = { 0x0939u, 0x093Fu };
    const uint32_t ko_need[] = { 0x1112u, 0x1161u, 0x11ABu };
    const uint32_t ko_avoid[] = { 0x1112u, 0x1161u, 0x11ABu, 0xD55Cu };
    const uint32_t ascii_need[] = { 'A', ' ' };
    const uint32_t cmd_avoid[] = { 0x2318u };

    char q_pri[512] = { 0 }, q_pri_f[256] = { 0 }, q_fb[512] = { 0 }, q_fb_f[256] = { 0 };
    char ar_pri[512] = { 0 }, ar_pri_f[256] = { 0 }, ar_fb[512] = { 0 }, ar_fb_f[256] = { 0 };
    char th_pri[512] = { 0 }, th_pri_f[256] = { 0 }, th_fb[512] = { 0 }, th_fb_f[256] = { 0 };
    char hi_pri[512] = { 0 }, hi_pri_f[256] = { 0 }, hi_fb[512] = { 0 }, hi_fb_f[256] = { 0 };
    char ko_pri[512] = { 0 }, ko_pri_f[256] = { 0 }, ko_fb[512] = { 0 }, ko_fb_f[256] = { 0 };
    char no_cmd[512] = { 0 }, no_cmd_f[256] = { 0 };

    bool have_q = find_font_for_cps(NULL, 0, latin_q_avoid, 3, q_pri, sizeof(q_pri), q_pri_f, sizeof(q_pri_f)) &&
                  find_font_for_cps(latin_q_need, 2, thai_mark_avoid, 1, q_fb, sizeof(q_fb), q_fb_f, sizeof(q_fb_f));
    bool have_ar = find_font_for_cps(ascii_need, 2, ar_avoid, 2, ar_pri, sizeof(ar_pri), ar_pri_f, sizeof(ar_pri_f)) &&
                   find_font_for_cps(ar_need, 6, NULL, 0, ar_fb, sizeof(ar_fb), ar_fb_f, sizeof(ar_fb_f));
    bool have_th = find_font_for_cps(ascii_need, 2, th_avoid, 2, th_pri, sizeof(th_pri), th_pri_f, sizeof(th_pri_f)) &&
                   find_font_for_cps(th_need, 9, NULL, 0, th_fb, sizeof(th_fb), th_fb_f, sizeof(th_fb_f));
    bool have_hi = find_font_for_cps(ascii_need, 2, hi_avoid, 2, hi_pri, sizeof(hi_pri), hi_pri_f, sizeof(hi_pri_f)) &&
                   find_font_for_cps(hi_need, 10, NULL, 0, hi_fb, sizeof(hi_fb), hi_fb_f, sizeof(hi_fb_f));
    bool have_ko = find_font_for_cps(ascii_need, 2, ko_avoid, 4, ko_pri, sizeof(ko_pri), ko_pri_f, sizeof(ko_pri_f)) &&
                   find_font_for_cps(ko_need, 3, NULL, 0, ko_fb, sizeof(ko_fb), ko_fb_f, sizeof(ko_fb_f));
    (void)find_font_for_cps(ascii_need, 2, cmd_avoid, 1, no_cmd, sizeof(no_cmd), no_cmd_f, sizeof(no_cmd_f));

    char emoji_path[512] = { 0 }, emoji_sans[512] = { 0 }, emoji_sans_f[256] = { 0 };
    const uint32_t emoji_avoid[] = { 0x1F389u, 0x1F355u };
    (void)find_font_for_cps(ascii_need, 2, emoji_avoid, 2, emoji_sans, sizeof(emoji_sans), emoji_sans_f, sizeof(emoji_sans_f));
    {
        FcPattern *ep = FcNameParse((const FcChar8 *)"Noto Color Emoji:color=true");
        if (ep) {
            FcConfigSubstitute(NULL, ep, FcMatchPattern);
            FcDefaultSubstitute(ep);
            FcResult er = FcResultNoMatch;
            FcPattern *em = FcFontMatch(NULL, ep, &er);
            if (em) {
                FcBool is_col = FcFalse;
                FcCharSet *ecs = NULL;
                FcChar8 *ef = NULL;
                if (FcPatternGetBool(em, FC_COLOR, 0, &is_col) == FcResultMatch && is_col &&
                    FcPatternGetCharSet(em, FC_CHARSET, 0, &ecs) == FcResultMatch && ecs &&
                    FcCharSetHasChar(ecs, 0x1F389u) && FcCharSetHasChar(ecs, 0x1F355u) &&
                    FcPatternGetString(em, FC_FILE, 0, &ef) == FcResultMatch && ef) {
                    snprintf(emoji_path, sizeof(emoji_path), "%s", (const char *)ef);
                }
                FcPatternDestroy(em);
            }
            FcPatternDestroy(ep);
        }
    }

    char root[] = "/tmp/sb-text-linux-test-XXXXXX";
    CHECK(mkdtemp(root) != NULL);

    CHECK(have_pair);
    test_shared_faces(root, reg_path, bold_path, emoji_path);
    test_ttc_primary_weights(root, reg_path, bold_path);
    int fb_ran = 0;
    if (have_q) {
        check_fallback_vs_control(root, "latin_mark", q_pri, q_pri_f, q_fb, q_fb_f,
                                  "q\xCC\x81", "qq", "q\xCC\x81q", NULL, false);
        fb_ran++;
    }
    if (have_ar) {
        check_fallback_vs_control(root, "arabic", ar_pri, ar_pri_f, ar_fb, ar_fb_f,
                                  "\xD8\xA8\xD9\x8E", "\xD8\xA8\xD8\xA8",
                                  "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7", NULL, true);
        fb_ran++;
    }
    if (have_th) {
        check_fallback_vs_control(root, "thai", th_pri, th_pri_f, th_fb, th_fb_f,
                                  "\xE0\xB8\x81\xE0\xB8\xB5", "\xE0\xB8\x81\xE0\xB8\x81",
                                  "\xE0\xB8\x97\xE0\xB8\xB5\xE0\xB9\x88\xE0\xB8\x99\xE0\xB8\xB5\xE0\xB9\x88",
                                  "\xE0\xB8\xAA\xE0\xB8\xA7\xE0\xB8\xB1\xE0\xB8\xAA\xE0\xB8\x94\xE0\xB8\xB5",
                                  false);
        fb_ran++;
    }
    if (have_hi) {
        check_fallback_vs_control(root, "devanagari", hi_pri, hi_pri_f, hi_fb, hi_fb_f,
                                  "\xE0\xA4\xB9\xE0\xA4\xBF", "\xE0\xA4\xB9\xE0\xA4\xB9",
                                  "\xE0\xA4\xB9\xE0\xA4\xBF\xE0\xA4\xA8\xE0\xA5\x8D\xE0\xA4\xA6\xE0\xA5\x80",
                                  "\xE0\xA4\xA8\xE0\xA4\xAE\xE0\xA4\xB8\xE0\xA5\x8D\xE0\xA4\xA4\xE0\xA5\x87",
                                  false);
        fb_ran++;
    }
    if (have_ko) {
        check_fallback_vs_control(root, "hangul_jamo", ko_pri, ko_pri_f, ko_fb, ko_fb_f,
                                  "\xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB",
                                  "\xE1\x84\x92\xE1\x84\x92\xE1\x84\x92",
                                  NULL, NULL, false);
        fb_ran++;
    }
    CHECK(fb_ran > 0);
    test_split_cluster_and_builtin(root, have_q ? q_pri : "", q_pri_f, have_q ? q_fb : "", no_cmd, no_cmd_f);
    test_emoji_helpers_and_inline_fallback(root, emoji_sans[0] ? emoji_sans : reg_path,
                                           emoji_sans_f[0] ? emoji_sans_f : "sans-serif",
                                           emoji_sans[0] ? emoji_path : "");

    rm_tree(root);
    printf("ALL PASS (%d fallback script checks)\n", fb_ran);
    return 0;
}
