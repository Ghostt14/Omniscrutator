// Tests for shared FreeType faces (text_linux_faces.h): pool bookkeeping, per-slot size and
// transform isolation, and end-to-end parity of interleaved sizes against isolated contexts.
// Included by tests/text_linux_test.c.
#pragma once

#include "text_linux_faces.h"

static uint32_t faces_live(const SharedFacePool *pool) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < SB_SHARED_FACES; i++) n += pool->faces[i].refs > 0u;
    return n;
}

static uint32_t faces_hb_live(const SharedFace *sf) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < SB_SHARED_HB_FONTS; i++) n += sf->hb[i].font != NULL;
    return n;
}

static uint64_t faces_shape_hash(hb_font_t *font, const char *s) {
    hb_buffer_t *b = hb_buffer_create();
    hb_buffer_add_utf8(b, s, -1, 0u, -1);
    hb_buffer_guess_segment_properties(b);
    hb_shape(font, b, NULL, 0u);
    unsigned int n = 0u;
    const hb_glyph_info_t *info = hb_buffer_get_glyph_infos(b, &n);
    const hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(b, &n);
    uint64_t h = 14695981039346656037uLL;
    for (unsigned int i = 0u; i < n; i++) {
        const int32_t v[5] = { (int32_t)info[i].codepoint, pos[i].x_advance, pos[i].y_advance, pos[i].x_offset, pos[i].y_offset };
        h = (h ^ fnv1a_rect((const uint8_t *)v, sizeof(v), 0u, 0u, sizeof(v), 1u)) * 1099511628211uLL;
    }
    hb_buffer_destroy(b);
    return h;
}

static uint64_t faces_glyph_hash(FT_Face face, FT_UInt gid) {
    CHECK(FT_Load_Glyph(face, gid, FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT) == 0);
    CHECK(FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) == 0);
    const FT_Bitmap *bm = &face->glyph->bitmap;
    uint64_t h = bm->buffer && bm->pitch > 0 ? fnv1a_rect(bm->buffer, (uint32_t)bm->pitch, 0u, 0u, bm->width, bm->rows) : 0u;
    return h ^ ((uint64_t)(uint32_t)face->glyph->bitmap_left << 32) ^ (uint64_t)(uint32_t)face->glyph->bitmap_top;
}

// Interleave more sizes than the hb-ft font cache holds and compare each with a private face.
static void check_faces_parity(FT_Library ft, const char *path, const char *text, uint32_t cp) {
    enum { N = SB_SHARED_HB_FONTS + 2 };
    static SharedFacePool pool;
    SharedFaceSlot slots[N];
    FT_Face ref[N];
    hb_font_t *ref_hb[N];
    FT_Matrix shear = { 0x10000, 0x3666, 0, 0x10000 };
    for (int i = 0; i < N; i++) {
        float px = 10.0f + 3.25f * (float)i, sc = 0.0f, ref_sc = 0.0f;
        CHECK(sb_text_slot_open(&pool, ft, path, 0, px, &slots[i], &sc));
        CHECK(FT_New_Face(ft, path, 0, &ref[i]) == 0);
        (void)sb_emoji_select_ft_size(ref[i], px, &ref_sc);
        ref_hb[i] = hb_ft_font_create_referenced(ref[i]);
        if (FT_HAS_COLOR(ref[i])) hb_ft_font_set_load_flags(ref_hb[i], FT_LOAD_COLOR);
        CHECK(slots[i].shared == slots[0].shared && sc == ref_sc);
        CHECK(slots[i].shared->ft_face->size == slots[i].ft_size);
        CHECK(memcmp(&slots[i].ft_size->metrics, &ref[i]->size->metrics, sizeof(FT_Size_Metrics)) == 0);
    }
    SharedFace *sf = slots[0].shared;
    CHECK(sf->refs == (uint32_t)N && faces_live(&pool) == 1u && faces_hb_live(sf) == 0u);
    bool color = FT_HAS_COLOR(sf->ft_face) != 0;
    FT_UInt gid = FT_Get_Char_Index(sf->ft_face, cp);
    CHECK(gid != 0u);
    for (int round = 0; round < 3; round++) {
        for (int k = 0; k < N; k++) {
            int i = (k * 5 + round) % N;
            hb_font_t *hb = sb_text_shape_font(&slots[i]);
            int sx = 0, sy = 0, rx = 0, ry = 0;
            hb_font_get_scale(hb, &sx, &sy);
            hb_font_get_scale(ref_hb[i], &rx, &ry);
            CHECK(sx == rx && sy == ry);
            CHECK(hb_ft_font_get_load_flags(hb) == hb_ft_font_get_load_flags(ref_hb[i]));
            CHECK(faces_shape_hash(hb, text) == faces_shape_hash(ref_hb[i], text));
            CHECK(sb_text_shape_font(&slots[i]) == hb);
            if (color) continue;
            sb_text_activate_slot(&slots[i]);
            CHECK(faces_glyph_hash(sf->ft_face, gid) == faces_glyph_hash(ref[i], gid));
            uint32_t sub = (uint32_t)(i + round) & 3u;
            bool sheared = (i & 1) != 0;
            FT_Vector delta = { (FT_Pos)(sub * 16u), 0 };
            sb_text_slot_set_transform(&slots[i], sub, sheared);
            FT_Set_Transform(ref[i], sheared ? &shear : NULL, &delta);
            CHECK(faces_glyph_hash(sf->ft_face, gid) == faces_glyph_hash(ref[i], gid));
        }
    }
    CHECK(faces_hb_live(sf) >= 1u && faces_hb_live(sf) <= SB_SHARED_HB_FONTS);
    if (FT_IS_SCALABLE(sf->ft_face)) CHECK(faces_hb_live(sf) == SB_SHARED_HB_FONTS);
    CHECK(!sf->cairo_face || (color && FT_IS_SCALABLE(sf->ft_face)));

    // Freeing the active size parks the face on its base size; the others keep working.
    sb_text_activate_slot(&slots[0]);
    sb_text_slot_release(&slots[0]);
    sb_text_slot_release(&slots[0]);
    CHECK(sf->refs == (uint32_t)N - 1u && sf->active_size == NULL && sf->ft_face->size == sf->base_size);
    for (int i = 1; i < N; i++) {
        CHECK(faces_shape_hash(sb_text_shape_font(&slots[i]), text) == faces_shape_hash(ref_hb[i], text));
        sb_text_slot_release(&slots[i]);
    }
    CHECK(faces_live(&pool) == 0u && sf->ft_face == NULL && sf->path == NULL);
    for (int i = 0; i < N; i++) {
        hb_font_destroy(ref_hb[i]);
        FT_Done_Face(ref[i]);
    }
}

static void test_shared_faces_pool(const char *root, const char *reg_path, const char *bold_path, const char *emoji_path) {
    static SharedFacePool pool;
    FT_Library ft = NULL;
    CHECK(FT_Init_FreeType(&ft) == 0);
    SharedFaceSlot a, b;
    float sc = 0.0f;
    CHECK(!sb_text_slot_open(&pool, ft, "/nonexistent/sb-font.ttf", 0, 12.0f, &a, &sc) && !a.shared);
    CHECK(!sb_text_slot_open(&pool, ft, "", 0, 12.0f, &a, &sc) && faces_live(&pool) == 0u);

    // Same file and size: one face and one hb-ft font. A negative index opens face 0.
    CHECK(sb_text_slot_open(&pool, ft, reg_path, 0, 14.0f, &a, &sc));
    CHECK(sb_text_slot_open(&pool, ft, reg_path, -1, 14.0f, &b, &sc));
    CHECK(a.shared == b.shared && a.ft_size != b.ft_size && a.shared->refs == 2u);
    CHECK(sb_text_shape_font(&a) == sb_text_shape_font(&b) && faces_hb_live(a.shared) == 1u);
    sb_text_slot_release(&a);
    sb_text_slot_release(&b);
    CHECK(faces_live(&pool) == 0u);

    // Faces of one collection stay separate.
    char ttc[600];
    snprintf(ttc, sizeof(ttc), "%s/faces.ttc", root);
    CHECK(write_ttc2(ttc, reg_path, bold_path));
    CHECK(sb_text_slot_open(&pool, ft, ttc, 0, 14.0f, &a, &sc));
    CHECK(sb_text_slot_open(&pool, ft, ttc, 1, 14.0f, &b, &sc));
    CHECK(a.shared != b.shared && b.shared->ft_face->face_index == 1 && faces_live(&pool) == 2u);
    sb_text_slot_release(&a);
    sb_text_slot_release(&b);

    // A full pool still shares live faces, refuses new ones, and reuses freed entries.
    SharedFace *held[SB_SHARED_FACES];
    char link[600];
    for (uint32_t i = 0u; i < SB_SHARED_FACES; i++) {
        snprintf(link, sizeof(link), "%s/face%u.ttf", root, i);
        CHECK(symlink(reg_path, link) == 0);
        held[i] = sb_shared_face_acquire(&pool, ft, link, 0);
        CHECK(held[i] != NULL);
    }
    CHECK(sb_shared_face_acquire(&pool, ft, reg_path, 0) == NULL);
    SharedFace *again = sb_shared_face_acquire(&pool, ft, link, 0);
    CHECK(again == held[SB_SHARED_FACES - 1u]);
    sb_shared_face_release(again);
    sb_shared_face_release(held[3]);
    held[3] = sb_shared_face_acquire(&pool, ft, reg_path, 0);
    CHECK(held[3] != NULL && faces_live(&pool) == SB_SHARED_FACES);
    for (uint32_t i = 0u; i < SB_SHARED_FACES; i++) sb_shared_face_release(held[i]);
    CHECK(faces_live(&pool) == 0u);

    check_faces_parity(ft, reg_path, "AVAWAY To fi q\xCC\x81 x\xCC\x88\xCC\xA3 \xD8\xA8\xD9\x8E", 'g');
    if (emoji_path && emoji_path[0]) check_faces_parity(ft, emoji_path, "\xF0\x9F\x8E\x89\xF0\x9F\x8D\x95", 0x1F389u);
    FT_Done_FreeType(ft);
    printf("PASS test_shared_faces_pool\n");
}

typedef struct {
    float   pt;
    uint8_t face;
} FacesCase;

// Everything one (size, face) produces, in a fixed order.
static uint64_t faces_case_hash(Gui2LinuxText *t, FacesCase c) {
    static const char *const strs[] = {
        "Hamburg 1111 12:45",
        "q\xCC\x81 x\xCC\x88 caf\xC3\xA9",
        "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD9\x8B\xD8\xA7",
        "hi \xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D 42 \xE0\xB8\x97\xE0\xB8\xB5\xE0\xB9\x88",
        "\xE2\x8C\x98K \xF0\x9F\x8E\x89 z\xF4\x8F\xBF\xBD\xCC\x81",
    };
    uint16_t sz = (uint16_t)lroundf(c.pt * 16.0f);
    float m[4] = { 0 };
    CHECK(gui2_linux_text_metrics(t, sz, c.face, 1.0f, m));
    uint64_t h = fnv1a_rect((const uint8_t *)m, sizeof(m), 0u, 0u, sizeof(m), 1u);
    for (size_t i = 0; i < sizeof(strs) / sizeof(strs[0]); i++) {
        uint64_t w = gui2_linux_text_measure_milli(t, (const uint8_t *)strs[i], (uint32_t)strlen(strs[i]), sz, c.face, 1.0f);
        RunSig sig = shape_sig(t, strs[i], c.face, c.pt);
        h = (h ^ w) * 1099511628211uLL;
        h = (h ^ fnv1a_rect((const uint8_t *)&sig, sizeof(sig), 0u, 0u, sizeof(sig), 1u)) * 1099511628211uLL;
    }
    // Below 0.25 dynamic fallbacks open at a larger size than the primary, possibly on its face.
    const char *split = "z\xF4\x8F\xBF\xBD\xCC\x81 q\xE0\xB8\xB5 \xE0\xB8\x97\xE0\xB8\xB5";
    uint64_t low = gui2_linux_text_measure_milli(t, (const uint8_t *)split, (uint32_t)strlen(split), (uint16_t)(sz * 4u), c.face, 0.2f);
    h = (h ^ low) * 1099511628211uLL;
    const char *lng = "A label far too long for this narrow box";
    TextRun tr;
    memset(&tr, 0, sizeof(tr));
    tr.rect = (blood_f32x4){ 0.0f, 0.0f, 70.0f, 32.0f };
    tr.byte_len = (uint32_t)strlen(lng);
    tr.size_milli = sz;
    tr.face = c.face;
    tr.align = 2u;
    memset(tr.rgba, 255, 4);
    GlyphInst out[64];
    ClipRect clips[8];
    uint32_t cn = 0u;
    uint32_t n = gui2_linux_text_shape_runs(t, &tr, 1u, (const uint8_t *)lng, tr.byte_len, false, 1.0f,
                                            out, 0u, 64u, clips, &cn, 8u, 0u, NULL);
    for (uint32_t i = 0u; i < n; i++) {
        float v[4] = { out[i].pos[0], out[i].pos[1], (float)out[i].size[0], (float)out[i].size[1] };
        h = (h ^ fnv1a_rect((const uint8_t *)v, sizeof(v), 0u, 0u, sizeof(v), 1u)) * 1099511628211uLL;
    }
    return h;
}

// Open more than the 96 FontSlots text_linux.c keeps, evicting every earlier one.
static void faces_evict_all(Gui2LinuxText *t) {
    for (uint32_t i = 0u; i < 120u; i++) {
        float m[4];
        CHECK(gui2_linux_text_metrics(t, (uint16_t)(400u + i * 4u), (i & 1u) ? 3u : 0u, 1.0f, m));
    }
}

static void check_faces_end_to_end(void) {
    enum { N = 8 };
    const FacesCase cases[N] = {
        { 12.0f, 0u }, { 18.5f, 7u }, { 12.0f, 7u }, { 14.0f, 6u },
        { 18.5f, 0u }, { 11.5f, 13u }, { 22.0f, 5u }, { 14.0f, 11u },
    };
    uint64_t ref[N], ref_again[N];
    for (int i = 0; i < N; i++) {
        Gui2LinuxText *solo = gui2_linux_text_create();
        CHECK(solo != NULL);
        ref[i] = faces_case_hash(solo, cases[i]);
        faces_evict_all(solo);
        ref_again[i] = faces_case_hash(solo, cases[i]);
        gui2_linux_text_destroy(solo);
    }
    CHECK(ref[0] != ref[4]);
    Gui2LinuxText *t = gui2_linux_text_create();
    CHECK(t != NULL);
    for (int i = N - 1; i >= 0; i--) CHECK(faces_case_hash(t, cases[i]) == ref[i]);
    faces_evict_all(t);
    for (int i = 0; i < N; i++) CHECK(faces_case_hash(t, cases[i]) == ref_again[i]);
    gui2_linux_text_destroy(t);
}

static void test_shared_faces(const char *root, const char *reg_path, const char *bold_path, const char *emoji_path) {
    test_shared_faces_pool(root, reg_path, bold_path, emoji_path);
    check_faces_end_to_end();
    // One upright file for every weight, so italic slots shear the face regular slots draw from.
    char fdir[512], cdir[512], conf[512];
    snprintf(fdir, sizeof(fdir), "%s/faces", root);
    snprintf(cdir, sizeof(cdir), "%s/cache_faces", root);
    snprintf(conf, sizeof(conf), "%s/faces.conf", root);
    CHECK(mkdir(fdir, 0700) == 0 && mkdir(cdir, 0700) == 0);
    link_font(reg_path, fdir, "only");
    write_and_use_fc(conf, fdir, cdir, NULL);
    check_faces_end_to_end();
    printf("PASS test_shared_faces_end_to_end\n");
}
