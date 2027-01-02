// Exercise the actual desktop host geometry without creating a window.
#include "panel_placement_store_mac.h"
#include <assert.h>

static void write_raw_file(const char *path, const char *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    assert(fd >= 0);
    if (len > 0) assert(write(fd, data, len) == (ssize_t)len);
    assert(close(fd) == 0);
}

static void restore_env(const char *name, const char *val) {
    if (val) setenv(name, val, 1);
    else unsetenv(name);
}

static void test_persistence_and_relaunch(void) {
    char dir_tmpl[] = "/tmp/sb_panel_place_XXXXXX";
    char *tmp_dir = mkdtemp(dir_tmpl);
    assert(tmp_dir != NULL);

    char share_dir[PATH_MAX];
    char store_path[PATH_MAX];
    snprintf(share_dir, sizeof(share_dir), "%s/share", tmp_dir);
    snprintf(store_path, sizeof(store_path), "%s/panel-placement.tsv", share_dir);

    NSSize full = NSMakeSize(750, 460);
    NSSize compact = NSMakeSize(750, 56);
    NSRect sf = NSMakeRect(0, 0, 1440, 900);
    NSRect vf = sf;

    // #2020: compact 750x56 bar snapped to center (720, 450) on 1440x900 (no insets).
    NSRect centered_bar = NSMakeRect(345, 422, 750, 56);
    assert(NSMidX(centered_bar) == 720.0 && NSMidY(centered_bar) == 450.0);
    SBPanelSavedPlacement cap = panel_placement_capture(
        centered_bar, vf, true, (uint8_t)SBPanelSnapYHalf, 56.0
    );
    assert(cap.valid && cap.snap_x && cap.snap_y == SBPanelSnapYHalf);
    assert(panel_placement_store_save(store_path, &cap));

    // Verify 0700 parent directory and 0600 file permissions.
    struct stat st;
    assert(stat(share_dir, &st) == 0 && (st.st_mode & 0777) == 0700);
    assert(stat(store_path, &st) == 0 && (st.st_mode & 0777) == 0600);

    // Simulated relaunch before first visible frame:
    // 1. attach_panel runs at initial 750x460 (hidden) -> top edge is 478 (not 680).
    NSRect automatic = NSZeroRect;
    SBPanelSavedPlacement saved = { 0 };
    bool loaded = false;
    NSRect f = panel_placement_store_apply(
        sf, vf, full, 1.0, NSZeroRect, &automatic, &saved, &loaded, store_path
    );
    assert(loaded && saved.valid);
    assert(NSEqualRects(f, NSMakeRect(345, 18, 750, 460)));
    assert(NSMaxY(f) == 478.0);

    // 2. set_panel_height(56) keeps the top edge pinned at 478 -> center (720, 450).
    f = NSMakeRect(f.origin.x, NSMaxY(f) - compact.height, compact.width, compact.height);
    assert(NSEqualRects(f, centered_bar));

    // 3. on_set_visible(1) runs before the first visible frame, keeping (720, 450).
    f = panel_placement_store_apply(
        sf, vf, compact, 1.0, f, &automatic, &saved, &loaded, store_path
    );
    assert(NSEqualRects(f, centered_bar));
    assert(NSMidX(f) == 720.0 && NSMidY(f) == 450.0);

    // 4. Expanding results keeps the search bar's top edge fixed at 478.
    NSRect expanded = panel_placement_store_apply(
        sf, vf, full, 1.0, f, &automatic, &saved, &loaded, store_path
    );
    assert(NSEqualRects(expanded, NSMakeRect(345, 18, 750, 460)));
    assert(NSMaxY(expanded) == NSMaxY(f));

    // 5. Non-100% UI scale applied before first show re-resolves snapped axes even if
    //    an intermediate resize moved current.origin.x: exact center when expanded fits,
    //    and clamped to reserve the scaled 575 pt expanded height on 1440x900.
    NSRect tall = NSMakeRect(0, 0, 1920, 1200);
    NSRect scaled_tall = panel_placement_store_apply(
        tall, tall, compact, 1.25, NSMakeRect(10, 600, 938, 70), &automatic, &saved, &loaded, store_path
    );
    assert(NSEqualRects(scaled_tall, NSMakeRect(491, 565, 938, 70)));
    assert(NSMidX(scaled_tall) == 960.0 && NSMidY(scaled_tall) == 600.0);
    NSRect scaled = panel_placement_store_apply(
        sf, vf, compact, 1.25, NSMakeRect(10, 600, 938, 70), &automatic, &saved, &loaded, store_path
    );
    assert(NSEqualRects(scaled, NSMakeRect(251, 505, 938, 70)));
    assert(NSMidX(scaled) == 720.0);

    // 6. Full-display center with 60 pt left Dock and 40 pt top inset (#1974).
    NSRect inset_vf = NSMakeRect(60, 0, 1380, 860);
    NSRect inset_f = panel_placement_resolve_saved(sf, inset_vf, compact, 1.0, &saved, &automatic);
    assert(NSEqualRects(inset_f, NSMakeRect(345, 422, 750, 56)));
    assert(NSMidX(inset_f) == 720.0 && NSMidY(inset_f) == 450.0);

    // 7. Upper-third snap resolves relative to visibleFrame; single-axis snap keeps custom X.
    SBPanelSavedPlacement third = panel_placement_capture(
        NSMakeRect(180, 545, 750, 56), inset_vf, false, (uint8_t)SBPanelSnapYThird, 56.0
    );
    assert(third.valid && panel_placement_store_save(store_path, &third));
    SBPanelSavedPlacement third_loaded = { 0 };
    assert(panel_placement_store_load(store_path, &third_loaded));
    NSRect third_f = panel_placement_resolve_saved(sf, inset_vf, compact, 1.0, &third_loaded, &automatic);
    assert(NSEqualRects(third_f, NSMakeRect(180, 545, 750, 56)));

    // 8. Snapped X + unsnapped Y resolves X to full-display center and keeps top inset.
    SBPanelSavedPlacement x_only = panel_placement_capture(
        NSMakeRect(345, 684, 750, 56), inset_vf, true, (uint8_t)SBPanelSnapYNone, 56.0
    );
    NSRect x_only_f = panel_placement_resolve_saved(sf, inset_vf, compact, 1.0, &x_only, &automatic);
    assert(NSEqualRects(x_only_f, NSMakeRect(345, 684, 750, 56)));

    // 9. Unsnapped custom position survives relaunch and keeps top edge on expand.
    SBPanelSavedPlacement custom = panel_placement_capture(
        NSMakeRect(100, 500, 750, 56), vf, false, (uint8_t)SBPanelSnapYNone, 56.0
    );
    assert(panel_placement_store_save(store_path, &custom));
    automatic = NSZeroRect;
    saved = (SBPanelSavedPlacement){ 0 };
    loaded = false;
    NSRect custom_c = panel_placement_store_apply(
        sf, vf, compact, 1.0, NSZeroRect, &automatic, &saved, &loaded, store_path
    );
    assert(NSEqualRects(custom_c, NSMakeRect(100, 500, 750, 56)));
    NSRect custom_e = panel_placement_store_apply(
        sf, vf, full, 1.0, custom_c, &automatic, &saved, &loaded, store_path
    );
    assert(NSEqualRects(custom_e, NSMakeRect(100, 96, 750, 460)));

    // 10. Display resize / unplug clamping.
    NSRect ext_vf = NSMakeRect(-1920, -180, 1920, 1080); // maxY = 900
    SBPanelSavedPlacement ext_custom = panel_placement_capture(
        NSMakeRect(-820, 344, 750, 56), ext_vf, false, (uint8_t)SBPanelSnapYNone, 56.0
    ); // offset_x = 1100, top_inset = 500
    NSRect small = NSMakeRect(0, 0, 1280, 800);
    NSRect clamped = panel_placement_resolve_saved(small, small, compact, 1.0, &ext_custom, &automatic);
    assert(NSEqualRects(clamped, NSMakeRect(530, 404, 750, 56)));
    NSRect clamped_full = panel_placement_resolve_saved(small, small, full, 1.0, &ext_custom, &automatic);
    assert(NSEqualRects(clamped_full, NSMakeRect(530, 0, 750, 460)));

    // Snapped center on unplugged 1920x1080 re-centers on remaining 1440x900.
    SBPanelSavedPlacement ext_center = panel_placement_capture(
        NSMakeRect(-1335, 332, 750, 56), ext_vf, true, (uint8_t)SBPanelSnapYHalf, 56.0
    );
    NSRect recentered = panel_placement_resolve_saved(sf, vf, compact, 1.0, &ext_center, &automatic);
    assert(NSEqualRects(recentered, centered_bar));

    // Short display: snapped-half tall panel must not slide above visibleFrame maxY.
    NSRect short_sf = NSMakeRect(0, 0, 1280, 600);
    NSRect short_vf = NSMakeRect(0, 0, 1280, 500);
    SBPanelSavedPlacement tall_half = {
        .valid = true, .snap_x = true, .snap_y = SBPanelSnapYHalf,
        .offset_x = 0, .top_inset = 0, .anchor_h = 460,
    };
    NSRect short_f = panel_placement_resolve_saved(short_sf, short_vf, full, 1.0, &tall_half, &automatic);
    assert(NSMaxY(short_f) == 500.0 && NSMinY(short_f) == 40.0);

    // Oversized panel at 1.5x keeps the search bar reachable; negative offsets clamp to work.
    NSRect tiny = NSMakeRect(20, 42, 800, 500);
    NSRect over = panel_placement_resolve_saved(tiny, tiny, compact, 1.5, &ext_custom, &automatic);
    assert(NSEqualRects(over, NSMakeRect(20, 458, 1125, 84)));
    SBPanelSavedPlacement neg = {
        .valid = true, .snap_x = false, .snap_y = SBPanelSnapYNone,
        .offset_x = -200, .top_inset = -50, .anchor_h = 56,
    };
    NSRect neg_f = panel_placement_resolve_saved(sf, vf, compact, 1.0, &neg, &automatic);
    assert(NSEqualRects(neg_f, NSMakeRect(0, 844, 750, 56)));

    // 11. Reset clears saved placement and survives a relaunch.
    assert(panel_placement_store_save(store_path, &cap));
    panel_placement_store_reset(&automatic, &saved, &loaded, store_path);
    assert(!saved.valid && loaded && NSIsEmptyRect(automatic));
    assert(access(store_path, F_OK) != 0);
    NSRect after_reset = panel_placement_store_apply(
        sf, vf, compact, 1.0, centered_bar, &automatic, &saved, &loaded, store_path
    );
    assert(NSEqualRects(after_reset, NSMakeRect(345, 668, 750, 56)));
    assert(NSMidX(after_reset) == 720.0 && NSMidY(after_reset) == 696.0);

    automatic = NSZeroRect;
    saved = (SBPanelSavedPlacement){ 0 };
    loaded = false;
    NSRect relaunch_reset = panel_placement_store_apply(
        sf, vf, compact, 1.0, NSZeroRect, &automatic, &saved, &loaded, store_path
    );
    assert(NSEqualRects(relaunch_reset, NSMakeRect(345, 668, 750, 56)));

    // 12. Corrupt, NaN, Inf, out-of-range, oversized, and symlink payloads are rejected.
    const char *bad[] = {
        "",
        "\n",
        "v2\t1\t2\t345\t422\t56\n",
        "v1\t1\t2\t345\t422\n",
        "v1\t1\t2\t345\t422\t56\textra\n",
        "v1\t1\t2\t345\t422\t56\n\n",
        "v1\t2\t2\t345\t422\t56\n",
        "v1\t-1\t0\t345\t422\t56\n",
        "v1\t1\t3\t345\t422\t56\n",
        "v1\t1\t2\tnan\t422\t56\n",
        "v1\t1\t2\t345\tNaN\t56\n",
        "v1\t1\t2\tinf\t422\t56\n",
        "v1\t1\t2\t345\t-inf\t56\n",
        "v1\t1\t2\t0x1p2\t422\t56\n",
        "v1\t1\t2\t1e2\t422\t56\n",
        "v1\t1\t2\t 345\t422\t56\n",
        "v1\t1\t2\t345\t422\t56 \n",
        "v1\t1\t2\t40000\t422\t56\n",
        "v1\t1\t2\t-40000\t422\t56\n",
        "v1\t1\t2\t345\t40000\t56\n",
        "v1\t1\t2\t345\t422\t0\n",
        "v1\t1\t2\t345\t422\t-56\n",
        "v1\t1\t2\t345\t422\t15\n",
        "v1\t1\t2\t345\t422\t5000\n",
        "v1\t1\t2\t.\t422\t56\n",
        "v1\t1\t2\t1.2.3\t422\t56\n",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        SBPanelSavedPlacement out = cap;
        assert(!panel_placement_store_decode(bad[i], strlen(bad[i]), &out));
        assert(!out.valid);
    }
    const char nul_payload[] = "v1\t1\t2\t345\0\t422\t56\n";
    SBPanelSavedPlacement out = cap;
    assert(!panel_placement_store_decode(nul_payload, sizeof(nul_payload) - 1, &out));
    assert(!out.valid);

    // Corrupt file on disk falls back to default placement.
    write_raw_file(store_path, "v1\t1\t2\tnan\t422\t56\n", strlen("v1\t1\t2\tnan\t422\t56\n"));
    automatic = NSZeroRect;
    saved = (SBPanelSavedPlacement){ 0 };
    loaded = false;
    NSRect corrupt_f = panel_placement_store_apply(
        sf, vf, compact, 1.0, NSZeroRect, &automatic, &saved, &loaded, store_path
    );
    assert(!saved.valid && NSEqualRects(corrupt_f, NSMakeRect(345, 668, 750, 56)));

    // Oversized file is rejected.
    char huge[300];
    memset(huge, '0', sizeof(huge));
    write_raw_file(store_path, huge, sizeof(huge));
    assert(!panel_placement_store_load(store_path, &out));

    // Symlink is rejected via O_NOFOLLOW.
    char target_path[PATH_MAX];
    char link_path[PATH_MAX];
    snprintf(target_path, sizeof(target_path), "%s/real.tsv", share_dir);
    snprintf(link_path, sizeof(link_path), "%s/link.tsv", share_dir);
    assert(panel_placement_store_save(target_path, &cap));
    assert(symlink(target_path, link_path) == 0);
    assert(!panel_placement_store_load(link_path, &out));

    // Save rejects NaN/Inf/invalid structs and empty path.
    SBPanelSavedPlacement nan_p = cap;
    nan_p.offset_x = NAN;
    assert(!panel_placement_store_save(store_path, &nan_p));
    SBPanelSavedPlacement inf_p = cap;
    inf_p.top_inset = INFINITY;
    assert(!panel_placement_store_save(store_path, &inf_p));
    SBPanelSavedPlacement inv_p = cap;
    inv_p.valid = false;
    assert(!panel_placement_store_save(store_path, &inv_p));
    assert(!panel_placement_store_save("", &cap));
    assert(!panel_placement_store_load("", &out));
    assert(!panel_placement_store_clear(""));

    // 13. Path resolution isolates SWITCHBLADE_HOME and disables demo/headless.
    const char *old_home_env = getenv("SWITCHBLADE_HOME");
    const char *old_demo_env = getenv("SWITCHBLADE_DEMO");
    const char *old_hl_env = getenv("SWITCHBLADE_HEADLESS");
    char *saved_home = old_home_env ? strdup(old_home_env) : NULL;
    char *saved_demo = old_demo_env ? strdup(old_demo_env) : NULL;
    char *saved_hl = old_hl_env ? strdup(old_hl_env) : NULL;

    char resolved[PATH_MAX];
    setenv("SWITCHBLADE_HOME", tmp_dir, 1);
    unsetenv("SWITCHBLADE_DEMO");
    unsetenv("SWITCHBLADE_HEADLESS");
    assert(panel_placement_store_resolve_path(resolved, sizeof(resolved), false));
    assert(strcmp(resolved, store_path) == 0);

    assert(!panel_placement_store_resolve_path(resolved, sizeof(resolved), true));
    assert(resolved[0] == '\0');

    setenv("SWITCHBLADE_DEMO", "1", 1);
    assert(!panel_placement_store_resolve_path(resolved, sizeof(resolved), false));
    assert(resolved[0] == '\0');

    setenv("SWITCHBLADE_DEMO", "0", 1);
    setenv("SWITCHBLADE_HEADLESS", "1", 1);
    assert(!panel_placement_store_resolve_path(resolved, sizeof(resolved), false));
    assert(resolved[0] == '\0');

    setenv("SWITCHBLADE_HEADLESS", "0", 1);
    assert(panel_placement_store_resolve_path(resolved, sizeof(resolved), false));
    assert(strcmp(resolved, store_path) == 0);

    assert(panel_placement_store_is_isolated_arg(@"--demo"));
    assert(panel_placement_store_is_isolated_arg(@"--headless"));
    assert(panel_placement_store_is_isolated_arg(@"--headless-daemon"));
    assert(panel_placement_store_is_isolated_arg(@"--headless-render"));
    assert(panel_placement_store_is_isolated_arg(@"--motion-trace"));
    assert(!panel_placement_store_is_isolated_arg(@"--start-hidden"));

    restore_env("SWITCHBLADE_HOME", saved_home);
    restore_env("SWITCHBLADE_DEMO", saved_demo);
    restore_env("SWITCHBLADE_HEADLESS", saved_hl);
    free(saved_home);
    free(saved_demo);
    free(saved_hl);

    unlink(link_path);
    unlink(target_path);
    unlink(store_path);
    rmdir(share_dir);
    rmdir(tmp_dir);
}
int main(void) {
    NSSize full = NSMakeSize(750, 460);
    NSSize compact = NSMakeSize(750, 56);
    NSRect work = NSMakeRect(0, 0, 1280, 800);
    NSRect automatic = NSZeroRect;
    NSRect frame = panel_placement(work, full, 1, NSZeroRect, &automatic);
    assert(NSEqualRects(frame, NSMakeRect(265, 204, 750, 460))); // 136 above, 204 below
    frame = panel_placement(work, compact, 1, frame, &automatic);
    assert(NSEqualRects(frame, NSMakeRect(265, 608, 750, 56)));

    // Expanding in place keeps the search bar fixed. A changed work area must
    // still re-center it on the next summon, not mistake the resize for a drag.
    frame = NSMakeRect(265, 204, 750, 460);
    work = NSMakeRect(0, 0, 1440, 900);
    frame = panel_placement(work, full, 1, frame, &automatic);
    assert(NSEqualRects(frame, NSMakeRect(345, 264, 750, 460)));
    frame = panel_placement(work, full, 1, frame, &automatic);
    assert(NSEqualRects(frame, NSMakeRect(345, 264, 750, 460)));

    // Deliberate origins survive content changes and clamp at the work-area edges.
    frame = panel_placement(work, full, 1, NSMakeRect(100, 500, 750, 56), &automatic);
    assert(NSEqualRects(frame, NSMakeRect(100, 96, 750, 460)));
    frame = panel_placement(work, compact, 1, NSMakeRect(750, 0, 750, 460), &automatic);
    assert(NSEqualRects(frame, NSMakeRect(690, 404, 750, 56)));

    // The next display is left of and below the main display. Scale the panel
    // in points, not backing pixels. Both heights share a top edge of 620.
    work = NSMakeRect(-1440, -150, 1440, 900);
    frame = panel_placement(work, full, 1.25, frame, &automatic);
    assert(NSEqualRects(frame, NSMakeRect(-1189, 45, 938, 575)));
    frame = panel_placement(work, compact, 1.25, frame, &automatic);
    assert(NSEqualRects(frame, NSMakeRect(-1189, 550, 938, 70)));

    work = NSMakeRect(20, 42, 1920, 1440);
    frame = panel_placement(work, full, 1, frame, &automatic);
    assert(NSEqualRects(frame, NSMakeRect(605, 705, 750, 460))); // capped at 317 above
    work = NSMakeRect(20, 42, 800, 500);
    frame = panel_placement(work, full, 1, frame, &automatic);
    assert(NSEqualRects(frame, NSMakeRect(45, 66, 750, 460)));
    frame = panel_placement(work, compact, 1.5, frame, &automatic);
    assert(NSEqualRects(frame, NSMakeRect(20, 458, 1125, 84))); // oversized: keep search reachable

    // Resetting clears a dragged origin immediately and restores the default anchor
    // across subsequent resizes and summons, while still allowing a later drag.
    work = NSMakeRect(0, 0, 1440, 900);
    panel_placement_reset(&automatic);
    frame = panel_placement(work, full, 1, NSZeroRect, &automatic);
    assert(NSEqualRects(frame, NSMakeRect(345, 264, 750, 460)));
    NSRect dragged = NSMakeRect(120, 180, 750, 460);
    frame = panel_placement(work, full, 1, dragged, &automatic);
    assert(NSEqualRects(frame, dragged));
    panel_placement_reset(&automatic);
    assert(NSIsEmptyRect(automatic));
    frame = panel_placement(work, full, 1, dragged, &automatic);
    assert(NSEqualRects(frame, NSMakeRect(345, 264, 750, 460)));
    frame = panel_placement(work, compact, 1, frame, &automatic);
    assert(NSEqualRects(frame, NSMakeRect(345, 668, 750, 56)));
    // Resetting while compact keeps the shared top edge (724) and forgets the drag.
    NSRect dragged_compact = NSMakeRect(60, 520, 750, 56);
    frame = panel_placement(work, compact, 1, dragged_compact, &automatic);
    assert(NSEqualRects(frame, dragged_compact));
    panel_placement_reset(&automatic);
    frame = panel_placement(work, compact, 1, dragged_compact, &automatic);
    assert(NSEqualRects(frame, NSMakeRect(345, 668, 750, 56)));

    // Pointer-to-screen matching (#851): unflipped AppKit screen coordinates place the
    // top row at y == NSMaxY(frame), which must belong to that display rather than falling
    // back to the focused display or spilling onto a display stacked above it.
    NSRect main_a = NSMakeRect(0, 0, 1440, 900);
    NSRect side_b = NSMakeRect(1440, -180, 1920, 1080); // tops aligned at y = 900
    assert(panel_screen_contains_mouse(NSMakePoint(1500, 900), side_b));
    assert(!panel_screen_contains_mouse(NSMakePoint(1500, 900), main_a));
    assert(panel_screen_contains_mouse(NSMakePoint(1500, 899), side_b));
    assert(panel_screen_contains_mouse(NSMakePoint(1500, -179), side_b));
    assert(!panel_screen_contains_mouse(NSMakePoint(1500, -180), side_b));
    assert(panel_screen_contains_mouse(NSMakePoint(1440, 900), side_b));
    assert(!panel_screen_contains_mouse(NSMakePoint(1440, 900), main_a));
    assert(panel_screen_contains_mouse(NSMakePoint(0, 900), main_a));
    assert(!panel_screen_contains_mouse(NSMakePoint(3360, 900), side_b));

    NSRect above_b = NSMakeRect(0, 900, 1920, 1080); // stacked above main_a
    assert(panel_screen_contains_mouse(NSMakePoint(100, 1980), above_b));
    assert(!panel_screen_contains_mouse(NSMakePoint(100, 1980), main_a));
    assert(panel_screen_contains_mouse(NSMakePoint(100, 900), main_a));
    assert(!panel_screen_contains_mouse(NSMakePoint(100, 900), above_b));
    assert(panel_screen_contains_mouse(NSMakePoint(100, 1), main_a));

    test_persistence_and_relaunch();
    return 0;
}
