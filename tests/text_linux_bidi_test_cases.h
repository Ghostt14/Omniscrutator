// Regression tests for #1375 (UAX #9 mixed bidirectional text shaping) and #1376 (RTL ellipsis
// truncation keeping the logical beginning on the right). Included by tests/text_linux_test.c.
#pragma once

typedef struct {
    float u, v;
    char  ch[8];
} BidiSeenGlyph;

static int bidi_cmp_glyph_x(const void *a, const void *b) {
    float ax = ((const GlyphInst *)a)->pos[0];
    float bx = ((const GlyphInst *)b)->pos[0];
    return (ax > bx) - (ax < bx);
}

static uint32_t bidi_draw(Gui2LinuxText *t, const char *s, float x, float w, GlyphInst *out, uint32_t cap) {
    TextRun r;
    memset(&r, 0, sizeof(r));
    r.rect = (blood_f32x4){ x, 0.0f, w, 20.0f };
    r.byte_len = (uint32_t)strlen(s);
    r.size_milli = 13u * 16u;
    memset(r.rgba, 255, 4);
    ClipRect clips[8];
    uint32_t cn = 0u;
    bool dirty = false;
    return gui2_linux_text_shape_runs(t, &r, 1u, (const uint8_t *)s, r.byte_len, false, 2.0f,
                                      out, 0u, cap, clips, &cn, 8u, 0u, &dirty);
}

static void bidi_visual_str(Gui2LinuxText *t, const char *s, float w, char *out, size_t out_cap) {
    static BidiSeenGlyph seen[4096];
    static GlyphInst g[512];
    int ns = 0;

    // Pre-rasterize each distinct non-space character (plus ellipsis) across all 4 subpixel bins.
    const char *ell = "\xE2\x80\xA6";
    for (int q = 0; q < 16; q++) {
        if (bidi_draw(t, ell, (float)q / 16.0f, 900.0f, g, 512u) == 1u && ns < 4096) {
            seen[ns].u = (float)g[0].uv_pos[0];
            seen[ns].v = (float)g[0].uv_pos[1];
            snprintf(seen[ns].ch, sizeof(seen[ns].ch), "%s", ell);
            ns++;
        }
    }
    for (const char *p = s; *p; ) {
        unsigned char b = (unsigned char)*p;
        int n = (b & 0x80u) == 0 ? 1 : (b & 0xE0u) == 0xC0u ? 2 : (b & 0xF0u) == 0xE0u ? 3 : 4;
        char c[8] = { 0 };
        memcpy(c, p, (size_t)n);
        p += n;
        if (c[0] == ' ') continue;
        for (int q = 0; q < 16; q++) {
            if (bidi_draw(t, c, (float)q / 16.0f, 900.0f, g, 512u) == 1u && ns < 4096) {
                seen[ns].u = (float)g[0].uv_pos[0];
                seen[ns].v = (float)g[0].uv_pos[1];
                memcpy(seen[ns].ch, c, sizeof(c));
                ns++;
            }
        }
    }

    uint32_t gn = bidi_draw(t, s, 0.0f, w, g, 512u);
    qsort(g, gn, sizeof(g[0]), bidi_cmp_glyph_x);
    size_t pos = 0u;
    out[0] = '\0';
    for (uint32_t k = 0u; k < gn; k++) {
        const char *m = "?";
        for (int j = 0; j < ns; j++) {
            if (seen[j].u == (float)g[k].uv_pos[0] && seen[j].v == (float)g[k].uv_pos[1]) {
                m = seen[j].ch;
                break;
            }
        }
        size_t ml = strlen(m);
        if (pos + ml + 1u >= out_cap) break;
        memcpy(out + pos, m, ml);
        pos += ml;
        out[pos] = '\0';
    }
}

static void test_bidi_and_rtl_truncation(void) {
    // Require a font covering the Hebrew test codepoints on the host; skip cleanly if absent.
    const uint32_t he_need[] = { 0x05E9u, 0x05DCu, 0x05D5u, 0x05DDu, 0x05DEu, 0x05E1u, 0x05DAu };
    char he_path[512] = { 0 }, he_fam[256] = { 0 };
    if (!find_font_for_cps(he_need, 7, NULL, 0, he_path, sizeof(he_path), he_fam, sizeof(he_fam))) {
        printf("SKIP test_bidi_and_rtl_truncation (no Hebrew font)\n");
        return;
    }
    Gui2LinuxText *t = gui2_linux_text_create();
    CHECK(t != NULL);
    char vis[512];

    // #1375: mixed Hebrew + digits + Latin in both RTL and LTR paragraphs.
    bidi_visual_str(t, "שלום 123", 900.0f, vis, sizeof(vis));
    CHECK(strcmp(vis, "123םולש") == 0);

    bidi_visual_str(t, "שלום Hello", 900.0f, vis, sizeof(vis));
    CHECK(strcmp(vis, "Helloםולש") == 0);

    bidi_visual_str(t, "שלום 123 Hello", 900.0f, vis, sizeof(vis));
    CHECK(strcmp(vis, "Hello123םולש") == 0);

    bidi_visual_str(t, "Hello שלום עולם", 900.0f, vis, sizeof(vis));
    CHECK(strcmp(vis, "Helloםלועםולש") == 0);

    bidi_visual_str(t, "מכתב לבנק", 900.0f, vis, sizeof(vis));
    CHECK(strcmp(vis, "קנבלבתכמ") == 0);

    // UAX #9 W4 (decimal separator inside EN) and N1 (two numbers in RTL paragraph).
    bidi_visual_str(t, "שלום 12.34", 900.0f, vis, sizeof(vis));
    CHECK(strcmp(vis, "12.34םולש") == 0);

    bidi_visual_str(t, "שלום 12 34", 900.0f, vis, sizeof(vis));
    CHECK(strcmp(vis, "3412םולש") == 0);

    // #1376: narrow RTL row keeps the logical beginning ("מסמך" -> "ךמסמ") on the right and
    // places the ellipsis on the left; LTR keeps the beginning on the left and ellipsis on right.
    bidi_visual_str(t, "מסמך חשוב מאוד לשנת הלימודים", 60.0f, vis, sizeof(vis));
    size_t vlen = strlen(vis);
    const char *ell = "\xE2\x80\xA6";
    const char *first_word_vis = "ךמסמ";
    CHECK(strncmp(vis, ell, 3u) == 0);
    CHECK(vlen >= 3u + strlen(first_word_vis));
    CHECK(strcmp(vis + vlen - strlen(first_word_vis), first_word_vis) == 0);

    bidi_visual_str(t, "an important document for school", 60.0f, vis, sizeof(vis));
    vlen = strlen(vis);
    CHECK(strncmp(vis, "an", 2u) == 0);
    CHECK(vlen >= 3u && strcmp(vis + vlen - 3u, ell) == 0);

    gui2_linux_text_destroy(t);
    printf("PASS test_bidi_and_rtl_truncation\n");
}
