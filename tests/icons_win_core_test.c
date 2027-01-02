// clang -std=c23 -O2 -Wall -Wextra -Werror tests/icons_win_core_test.c -o .build/icons_win_core_test
// Pure C23 tests for Windows icon-atlas dirty-rect tracking and LIFO queue deduplication.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../libs/switchblade_host/win/icons_win_core.h"
#include "../libs/switchblade_host/win/app_icons_embed_win.h"

static void test_dirty_rect_basic_and_union(void) {
    const uint32_t dim = 2048u;
    SbwDirtyRect d;
    sbw_dirty_reset(&d);

    uint32_t x = 9u, y = 9u, w = 9u, h = 9u;
    bool full = true;
    assert(!sbw_dirty_take(&d, dim, false, &x, &y, &w, &h, &full));
    assert(x == 0u && y == 0u && w == 0u && h == 0u && !full);

    // force_all returns the entire atlas even when clean.
    assert(sbw_dirty_take(&d, dim, true, &x, &y, &w, &h, &full));
    assert(x == 0u && y == 0u && w == dim && h == dim && full);
    assert(!d.dirty && !d.full);

    // Degenerate / out-of-bounds marks are ignored.
    sbw_dirty_mark_rect(&d, dim, 10u, 10u, 0u, 32u);
    sbw_dirty_mark_rect(&d, dim, 10u, 10u, 32u, 0u);
    sbw_dirty_mark_rect(&d, dim, dim, 0u, 16u, 16u);
    sbw_dirty_mark_rect(&d, dim, 0u, dim + 5u, 16u, 16u);
    assert(!d.dirty);

    // Single tile without gutter.
    sbw_dirty_mark_tile(&d, dim, 1u, 1u, 32u, 32u, false);
    assert(sbw_dirty_take(&d, dim, false, &x, &y, &w, &h, &full));
    assert(x == 1u && y == 1u && w == 32u && h == 32u && !full);
    assert(!sbw_dirty_take(&d, dim, false, &x, &y, &w, &h, &full));

    // Union of two tiles, second with a 1px tintable gutter ring.
    sbw_dirty_mark_tile(&d, dim, 100u, 50u, 24u, 24u, false);
    sbw_dirty_mark_tile(&d, dim, 10u, 80u, 16u, 16u, true);
    assert(sbw_dirty_take(&d, dim, false, &x, &y, &w, &h, &full));
    assert(x == 9u && y == 50u && w == (124u - 9u) && h == (97u - 50u) && !full);

    // Gutter and oversized rect clamp cleanly without uint32 overflow.
    sbw_dirty_mark_tile(&d, dim, 0u, 0u, 8u, 8u, true);
    assert(sbw_dirty_take(&d, dim, false, &x, &y, &w, &h, &full));
    assert(x == 0u && y == 0u && w == 9u && h == 9u && !full);

    sbw_dirty_mark_tile(&d, dim, 2040u, 2040u, UINT32_MAX, UINT32_MAX, true);
    assert(sbw_dirty_take(&d, dim, false, &x, &y, &w, &h, &full));
    assert(x == 2039u && y == 2039u && w == 9u && h == 9u && !full);

    // Covering the full atlas promotes to full = true; mark_full sticks across later marks.
    sbw_dirty_mark_rect(&d, dim, 0u, 0u, 1024u, 2048u);
    sbw_dirty_mark_rect(&d, dim, 1024u, 0u, 1024u, 2048u);
    assert(d.full);
    assert(sbw_dirty_take(&d, dim, false, &x, &y, &w, &h, &full));
    assert(x == 0u && y == 0u && w == dim && h == dim && full);

    sbw_dirty_mark_full(&d, dim);
    sbw_dirty_mark_tile(&d, dim, 5u, 5u, 16u, 16u, false);
    assert(sbw_dirty_take(&d, dim, false, &x, &y, &w, &h, &full));
    assert(x == 0u && y == 0u && w == dim && h == dim && full);
}

static SbwIconJob make_job(uint64_t key, uint64_t hash) {
    return (SbwIconJob){
        .key = key,
        .src_hash = hash,
        .gen = 1u,
        .px_w = 32u,
        .px_h = 32u,
        .scale = 1.0f,
    };
}

static void test_queue_lifo_dedup_and_promote(void) {
    SbwIconQueue q = { 0 };
    SbwIconJob ev = { 0 }, out = { 0 };
    bool did_ev = false;

    SbwIconJob j1 = make_job(1u, 10u);
    SbwIconJob j2 = make_job(2u, 20u);
    SbwIconJob j3 = make_job(3u, 30u);
    assert(sbw_icon_queue_push(&q, &j1, &ev, &did_ev) == SBW_ICON_PUSH_ADDED && !did_ev);
    assert(sbw_icon_queue_push(&q, &j2, &ev, &did_ev) == SBW_ICON_PUSH_ADDED && !did_ev);
    assert(sbw_icon_queue_push(&q, &j3, &ev, &did_ev) == SBW_ICON_PUSH_ADDED && !did_ev);

    // Re-requesting j1 promotes it to newest without growing the queue.
    assert(sbw_icon_queue_push(&q, &j1, &ev, &did_ev) == SBW_ICON_PUSH_DUP_PENDING && !did_ev);
    assert(q.count == 3u);

    // LIFO order is now j1, j3, j2.
    assert(sbw_icon_queue_pop_newest(&q, &out) && out.key == 1u);
    // While j1 is active, pushing/touching j1 deduplicates against active.
    assert(sbw_icon_queue_touch(&q, 1u));
    assert(sbw_icon_queue_push(&q, &j1, &ev, &did_ev) == SBW_ICON_PUSH_DUP_ACTIVE && !did_ev);
    assert(sbw_icon_queue_finish_active(&q, 1u));
    assert(!sbw_icon_queue_touch(&q, 1u));

    assert(sbw_icon_queue_pop_newest(&q, &out) && out.key == 3u);
    assert(sbw_icon_queue_finish_active(&q, 3u));
    assert(sbw_icon_queue_pop_newest(&q, &out) && out.key == 2u);
    assert(sbw_icon_queue_finish_active(&q, 2u));
    assert(!sbw_icon_queue_pop_newest(&q, &out));
}

static void test_queue_bounded_evicts_oldest_and_wraps(void) {
    SbwIconQueue q = { 0 };
    SbwIconJob ev = { 0 }, out = { 0 };
    bool did_ev = false;

    for (uint64_t k = 1u; k <= SBW_ICON_JOB_CAP; k++) {
        SbwIconJob j = make_job(k, k * 100u);
        assert(sbw_icon_queue_push(&q, &j, &ev, &did_ev) == SBW_ICON_PUSH_ADDED && !did_ev);
    }
    assert(q.count == SBW_ICON_JOB_CAP);

    // Push 5 more (simulating typing past stale prefixes): keys 1..5 are evicted oldest-first.
    for (uint64_t k = 1u; k <= 5u; k++) {
        SbwIconJob j = make_job(SBW_ICON_JOB_CAP + k, (SBW_ICON_JOB_CAP + k) * 100u);
        assert(sbw_icon_queue_push(&q, &j, &ev, &did_ev) == SBW_ICON_PUSH_ADDED && did_ev);
        assert(ev.key == k);
    }
    assert(q.count == SBW_ICON_JOB_CAP);

    // Promote the wrapped oldest key (6) to newest and verify it pops first.
    assert(sbw_icon_queue_touch(&q, 6u));
    assert(sbw_icon_queue_pop_newest(&q, &out) && out.key == 6u);
    assert(sbw_icon_queue_finish_active(&q, 6u));

    // Remaining pop in strict reverse order from CAP+5 down to 7.
    for (uint64_t k = SBW_ICON_JOB_CAP + 5u; k >= 7u; k--) {
        assert(sbw_icon_queue_pop_newest(&q, &out) && out.key == k);
        assert(sbw_icon_queue_finish_active(&q, k));
    }
    assert(q.count == 0u);
}

static void test_queue_evict_hash_and_failed_set(void) {
    SbwIconQueue q = { 0 };
    SbwIconJob ev = { 0 }, out = { 0 };
    bool did_ev = false;

    // Advance head so eviction exercises ring wrap-around.
    for (uint64_t k = 1u; k <= 10u; k++) {
        SbwIconJob j = make_job(k, k);
        assert(sbw_icon_queue_push(&q, &j, &ev, &did_ev) == SBW_ICON_PUSH_ADDED);
    }
    for (uint32_t i = 0u; i < 10u; i++) {
        assert(sbw_icon_queue_pop_oldest_raw(&q, &out));
    }

    SbwIconJob a = make_job(101u, 0xAAAu);
    SbwIconJob b = make_job(102u, 0xBBBu);
    SbwIconJob c = make_job(103u, 0xAAAu);
    SbwIconJob d = make_job(104u, 0xCCCu);
    SbwIconJob e = make_job(105u, 0xAAAu);
    assert(sbw_icon_queue_push(&q, &a, &ev, &did_ev) == SBW_ICON_PUSH_ADDED);
    assert(sbw_icon_queue_push(&q, &b, &ev, &did_ev) == SBW_ICON_PUSH_ADDED);
    assert(sbw_icon_queue_push(&q, &c, &ev, &did_ev) == SBW_ICON_PUSH_ADDED);
    assert(sbw_icon_queue_push(&q, &d, &ev, &did_ev) == SBW_ICON_PUSH_ADDED);
    assert(sbw_icon_queue_push(&q, &e, &ev, &did_ev) == SBW_ICON_PUSH_ADDED);

    // Pop e as active, then evict hash 0xAAA: a and c removed, e flagged evicted.
    assert(sbw_icon_queue_pop_newest(&q, &out) && out.key == 105u);
    SbwIconJob removed[SBW_ICON_JOB_CAP];
    uint32_t rn = sbw_icon_queue_evict_hash(&q, 0xAAAu, 0xAAAu, removed);
    assert(rn == 2u && removed[0].key == 101u && removed[1].key == 103u);
    assert(q.count == 2u);

    // Evicted active key can be re-queued immediately, and finishing the stale one returns false.
    assert(!sbw_icon_queue_touch(&q, 105u));
    assert(sbw_icon_queue_push(&q, &e, &ev, &did_ev) == SBW_ICON_PUSH_ADDED);
    assert(!sbw_icon_queue_finish_active(&q, 105u));

    assert(sbw_icon_queue_pop_newest(&q, &out) && out.key == 105u);
    assert(sbw_icon_queue_finish_active(&q, 105u));
    assert(sbw_icon_queue_pop_newest(&q, &out) && out.key == 104u);
    assert(sbw_icon_queue_finish_active(&q, 104u));
    assert(sbw_icon_queue_pop_newest(&q, &out) && out.key == 102u);
    assert(sbw_icon_queue_finish_active(&q, 102u));
    assert(q.count == 0u);

    // Failed set dedup, wrap-around, hash eviction, and clear.
    SbwIconFailedSet fs = { 0 };
    for (uint64_t k = 1u; k <= SBW_ICON_FAILED_CAP; k++) {
        sbw_icon_failed_add(&fs, k, k & 1u ? 0x11u : 0x22u);
    }
    sbw_icon_failed_add(&fs, 1u, 0x11u);
    assert(fs.count == SBW_ICON_FAILED_CAP && sbw_icon_failed_contains(&fs, 1u));
    sbw_icon_failed_add(&fs, 9999u, 0x33u);
    assert(!sbw_icon_failed_contains(&fs, 1u) && sbw_icon_failed_contains(&fs, 9999u));
    sbw_icon_failed_evict_hash(&fs, 0x22u, 0x33u);
    assert(!sbw_icon_failed_contains(&fs, 2u) && !sbw_icon_failed_contains(&fs, 9999u));
    assert(sbw_icon_failed_contains(&fs, 3u));
    sbw_icon_failed_clear(&fs);
    assert(fs.count == 0u && !sbw_icon_failed_contains(&fs, 3u));
}

static char drive_of(const char *s) {
    return sbw_path_local_drive_letter_utf8((const uint8_t *)s, strlen(s));
}

static void test_row_image_thumb_policy(void) {
    // Local drive path parsing (standard, forward-slash, extended-length).
    assert(drive_of("C:\\Users\\alex\\Pictures\\pfp.jpg") == 'C');
    assert(drive_of("d:/photos/cat.png") == 'D');
    assert(drive_of("\\\\?\\C:\\Users\\alex\\pfp.jpg") == 'C');
    assert(drive_of("\\\\?\\z:/long/path/pfp.webp") == 'Z');
    assert(drive_of("C:\\") == 'C');

    // Remote/UNC, device, scheme, relative, drive-relative, ADS, and degenerate paths.
    assert(sbw_path_local_drive_letter_utf8(NULL, 0u) == 0);
    assert(drive_of("") == 0);
    assert(drive_of("C:") == 0);
    assert(drive_of("C:pfp.jpg") == 0);
    assert(drive_of("1:\\pfp.jpg") == 0);
    assert(drive_of("assets/icons/vamp.png") == 0);
    assert(drive_of("\\\\server\\share\\pfp.jpg") == 0);
    assert(drive_of("//server/share/pfp.jpg") == 0);
    assert(drive_of("\\\\?\\UNC\\server\\share\\pfp.jpg") == 0);
    assert(drive_of("\\\\.\\pipe\\pfp.jpg") == 0);
    assert(drive_of("\\\\?\\C:") == 0);
    assert(drive_of("shell:AppsFolder\\Foo!App") == 0);
    assert(drive_of("https://example.com/pfp.jpg") == 0);
    assert(drive_of("C:\\photos\\pfp.jpg:Zone.Identifier") == 0);
    const uint8_t with_nul[] = { 'C', ':', '\\', 'a', 0u, '.', 'p', 'n', 'g' };
    assert(sbw_path_local_drive_letter_utf8(with_nul, sizeof(with_nul)) == 0);

    // Drive types: fixed, removable, ramdisk are local; unknown/no-root/remote/cdrom are not.
    assert(sbw_drive_type_is_local(SBW_DRIVE_FIXED));
    assert(sbw_drive_type_is_local(SBW_DRIVE_REMOVABLE));
    assert(sbw_drive_type_is_local(SBW_DRIVE_RAMDISK));
    assert(!sbw_drive_type_is_local(0u)); // DRIVE_UNKNOWN
    assert(!sbw_drive_type_is_local(1u)); // DRIVE_NO_ROOT_DIR
    assert(!sbw_drive_type_is_local(4u)); // DRIVE_REMOTE
    assert(!sbw_drive_type_is_local(5u)); // DRIVE_CDROM

    // Cloud-only / offline placeholder detection.
    const uint32_t normal = 0x80u; // FILE_ATTRIBUTE_NORMAL
    assert(!sbw_attrs_is_cloud_only(SBW_ATTR_INVALID));
    assert(!sbw_attrs_is_cloud_only(normal));
    assert(sbw_attrs_is_cloud_only(normal | SBW_ATTR_OFFLINE));
    assert(sbw_attrs_is_cloud_only(normal | SBW_ATTR_RECALL_ON_OPEN));
    assert(sbw_attrs_is_cloud_only(normal | SBW_ATTR_RECALL_ON_DATA_ACCESS));

    // Thumbnail policy decisions.
    assert(sbw_image_thumb_policy(false, normal, 4096u) == SBW_THUMB_SKIP);
    assert(sbw_image_thumb_policy(true, SBW_ATTR_INVALID, 4096u) == SBW_THUMB_SKIP);
    assert(sbw_image_thumb_policy(true, SBW_ATTR_DIRECTORY, 0u) == SBW_THUMB_SKIP);
    assert(sbw_image_thumb_policy(true, SBW_ATTR_DIRECTORY, 4096u) == SBW_THUMB_SKIP);
    assert(sbw_image_thumb_policy(true, normal | SBW_ATTR_OFFLINE, 4096u) == SBW_THUMB_SKIP);
    assert(sbw_image_thumb_policy(true, normal | SBW_ATTR_RECALL_ON_OPEN, 4096u) == SBW_THUMB_SKIP);
    assert(sbw_image_thumb_policy(true, normal | SBW_ATTR_RECALL_ON_DATA_ACCESS, 4096u) == SBW_THUMB_SKIP);
    assert(sbw_image_thumb_policy(true, normal, 0u) == SBW_THUMB_SKIP);
    assert(sbw_image_thumb_policy(true, normal, 1u) == SBW_THUMB_EXTRACT);
    assert(sbw_image_thumb_policy(true, normal, SBW_ROW_THUMB_MAX_BYTES) == SBW_THUMB_EXTRACT);
    assert(sbw_image_thumb_policy(true, normal, SBW_ROW_THUMB_MAX_BYTES + 1u) == SBW_THUMB_CACHE_ONLY);
    assert(sbw_image_thumb_policy(true, normal, UINT64_MAX) == SBW_THUMB_CACHE_ONLY);
}

static void test_embedded_app_icons(void) {
    static const char *const stems[] = {
        "vamp", "vamp-blood", "velvet", "velvet-blood",
        "comb", "spork", "bubble-wand", "tulip",
    };
    static const uint8_t png_sig[8] = { 0x89u, 'P', 'N', 'G', 0x0du, 0x0au, 0x1au, 0x0au };
    for (size_t i = 0u; i < sizeof(stems) / sizeof(stems[0]); i++) {
        const SbwEmbeddedAppIcon *ic = sbw_lookup_embedded_app_icon(stems[i]);
        assert(ic != NULL && ic->data != NULL && ic->len > 1024u);
        assert(memcmp(ic->data, png_sig, sizeof(png_sig)) == 0);
    }
    assert(sbw_lookup_embedded_app_icon("TULIP") == sbw_lookup_embedded_app_icon("tulip"));
    assert(sbw_lookup_embedded_app_icon("nonexistent") == NULL);
    assert(sbw_lookup_embedded_app_icon("") == NULL);
    assert(sbw_lookup_embedded_app_icon(NULL) == NULL);
}

static void test_failed_set_single_path_evict_multi_size(void) {
    // #1344: Evicting one path_hash clears every cached failure variant (size/kind) for that path
    // while keeping unrelated paths marked failed, including after ring wraparound.
    SbwIconFailedSet fs = {0};
    for (uint32_t i = 0u; i < SBW_ICON_FAILED_CAP + 8u; i++) {
        sbw_icon_failed_add(&fs, 1000u + i, 5000u + i);
    }
    const uint64_t target_hash = 0xCAFEu;
    const uint64_t other_hash = 0xBEEFu;
    sbw_icon_failed_add(&fs, 11u, target_hash);
    sbw_icon_failed_add(&fs, 12u, target_hash);
    sbw_icon_failed_add(&fs, 21u, other_hash);
    assert(sbw_icon_failed_contains(&fs, 11u));
    assert(sbw_icon_failed_contains(&fs, 12u));
    assert(sbw_icon_failed_contains(&fs, 21u));

    sbw_icon_failed_evict_hash(&fs, target_hash, target_hash);
    assert(!sbw_icon_failed_contains(&fs, 11u));
    assert(!sbw_icon_failed_contains(&fs, 12u));
    assert(sbw_icon_failed_contains(&fs, 21u));

    // A still-broken file can be recorded as failed again after eviction.
    sbw_icon_failed_add(&fs, 11u, target_hash);
    assert(sbw_icon_failed_contains(&fs, 11u));
    sbw_icon_failed_clear(&fs);
    assert(!sbw_icon_failed_contains(&fs, 11u));
    assert(!sbw_icon_failed_contains(&fs, 21u));
}

static void test_lnk_icon_action_policy(void) {
    // Non-local .lnk files are always blocked before and after shell.
    assert(sbw_lnk_icon_action(false, true, true, true, true, true) == SBW_LNK_ICON_SKIP_UNSAFE);
    assert(sbw_lnk_icon_action(false, false, false, false, false, false) == SBW_LNK_ICON_SKIP_UNSAFE);

    // Explicit non-local (UNC/device/ADS/mapped remote) icon locations are always blocked.
    assert(sbw_lnk_icon_action(true, true, false, true, true, true) == SBW_LNK_ICON_SKIP_UNSAFE);
    assert(sbw_lnk_icon_action(true, true, false, true, true, false) == SBW_LNK_ICON_SKIP_UNSAFE);
    assert(sbw_lnk_icon_action(true, true, false, false, false, true) == SBW_LNK_ICON_SKIP_UNSAFE);

    // Explicit local icon location runs before shell (even if target is remote or empty).
    assert(sbw_lnk_icon_action(true, true, true, true, true, true) == SBW_LNK_ICON_USE_EXPLICIT);
    assert(sbw_lnk_icon_action(true, true, true, true, false, true) == SBW_LNK_ICON_USE_EXPLICIT);
    assert(sbw_lnk_icon_action(true, true, true, false, false, true) == SBW_LNK_ICON_USE_EXPLICIT);

    // Shortcuts without an explicit icon location defer to shell first (Store/UWP/advertised/plain).
    assert(sbw_lnk_icon_action(true, false, false, false, false, true) == SBW_LNK_ICON_USE_SHELL);
    assert(sbw_lnk_icon_action(true, false, false, true, true, true) == SBW_LNK_ICON_USE_SHELL);

    // No explicit icon (or failed explicit icon re-check) with a remote target blocks shell.
    assert(sbw_lnk_icon_action(true, false, false, true, false, true) == SBW_LNK_ICON_SKIP_UNSAFE);

    // Post-shell fallback extracts from a safe local target only.
    assert(sbw_lnk_icon_action(true, false, false, true, true, false) == SBW_LNK_ICON_USE_TARGET);
    assert(sbw_lnk_icon_action(true, true, true, true, true, false) == SBW_LNK_ICON_USE_TARGET);
    assert(sbw_lnk_icon_action(true, false, false, true, false, false) == SBW_LNK_ICON_SKIP_UNSAFE);
    assert(sbw_lnk_icon_action(true, false, false, false, false, false) == SBW_LNK_ICON_USE_SHELL);

    // #1934: bare icon filename classifier and directory joiner.
    assert(sbw_is_bare_icon_name_wide(L"notepad.exe"));
    assert(sbw_is_bare_icon_name_wide(L"shell32.dll"));
    assert(sbw_is_bare_icon_name_wide(L"my app.ico"));
    assert(!sbw_is_bare_icon_name_wide(NULL));
    assert(!sbw_is_bare_icon_name_wide(L""));
    assert(!sbw_is_bare_icon_name_wide(L"."));
    assert(!sbw_is_bare_icon_name_wide(L".."));
    assert(!sbw_is_bare_icon_name_wide(L"relative\\icon.ico"));
    assert(!sbw_is_bare_icon_name_wide(L"relative/icon.ico"));
    assert(!sbw_is_bare_icon_name_wide(L"\\\\server\\share\\app.ico"));
    assert(!sbw_is_bare_icon_name_wide(L"C:notepad.exe"));
    assert(!sbw_is_bare_icon_name_wide(L"notepad.exe:stream"));
    assert(!sbw_is_bare_icon_name_wide(L"*.ico"));
    assert(!sbw_is_bare_icon_name_wide(L"bad\n.ico"));

    wchar_t joined[64];
    const wchar_t *qdir = L"\"C:\\Windows\\System32\\\"";
    assert(sbw_join_dir_file_wide(qdir, wcslen(qdir), L"shell32.dll", joined, 64u));
    assert(wcscmp(joined, L"C:\\Windows\\System32\\shell32.dll") == 0);
    assert(sbw_join_dir_file_wide(L"C:\\", 3u, L"notepad.exe", joined, 64u));
    assert(wcscmp(joined, L"C:\\notepad.exe") == 0);
    assert(!sbw_join_dir_file_wide(L"\"\"", 2u, L"notepad.exe", joined, 64u));
    assert(!sbw_join_dir_file_wide(L"C:\\Windows", 10u, L"a\\b.ico", joined, 64u));
    assert(!sbw_join_dir_file_wide(L"C:\\Windows\\System32", 19u, L"shell32.dll", joined, 16u));
}

static bool is_store_spec(const char *s) {
    return sbw_spec_is_store_app_utf8((const uint8_t *)s, strlen(s));
}

static void test_store_app_theme_key_policy(void) {
    assert(!sbw_spec_is_store_app_utf8(NULL, 0u));
    assert(!is_store_spec(""));
    assert(is_store_spec("shell:AppsFolder\\Microsoft.WindowsCalculator_8wekyb3d8bbwe!App"));
    assert(is_store_spec("SHELL:APPSFOLDER/Microsoft.WindowsStore_8wekyb3d8bbwe!App"));
    assert(is_store_spec("Microsoft.WindowsNotepad_8wekyb3d8bbwe!App"));
    assert(!is_store_spec("shell:AppsFolder"));
    assert(!is_store_spec("shell:RecycleBinFolder"));
    assert(!is_store_spec("C:\\Program Files\\App!1\\app.exe"));
    assert(!is_store_spec("https://example.com/a!b"));
    assert(!is_store_spec("ms-settings:display"));
    assert(!is_store_spec("notepad.exe"));
    const uint8_t nul_aumid[] = { 'A', 0u, '!', 'B' };
    assert(!sbw_spec_is_store_app_utf8(nul_aumid, sizeof(nul_aumid)));

    const uint64_t base = 0x123456789ABCDEF0uLL;
    assert(sbw_icon_key_with_theme(base, false, false) == base);
    assert(sbw_icon_key_with_theme(base, false, true) == base);
    assert(sbw_icon_key_with_theme(base, true, false) == base);
    assert(sbw_icon_key_with_theme(base, true, true) != base);
}

int main(void) {
    test_dirty_rect_basic_and_union();
    test_queue_lifo_dedup_and_promote();
    test_queue_bounded_evicts_oldest_and_wraps();
    test_queue_evict_hash_and_failed_set();
    test_failed_set_single_path_evict_multi_size();
    test_row_image_thumb_policy();
    test_lnk_icon_action_policy();
    test_store_app_theme_key_policy();
    test_embedded_app_icons();
    printf("icons_win_core_test: ok\n");
    return 0;
}
