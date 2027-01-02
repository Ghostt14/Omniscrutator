// Unit tests for the Linux zwp_text_input_v3 protocol descriptors, atomic IME state
// machine, UTF-8/oversized guards, and LinuxShell inbox/FIFO 1:1 pairing (no display required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/ime_linux_test.c \
//     $(pkg-config --cflags --libs wayland-client xcb) -lpthread -lm \
//     -o .build/ime_linux_test && .build/ime_linux_test
#define _GNU_SOURCE
#include "shell_linux_internal.h"
#define SB_SH_IME_WAYLAND_PROTO
#define SB_SH_IME_WAYLAND_SHELL
#include "shell_linux_ime.h"
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void check_msg(const struct wl_message *m, const char *name, const char *sig) {
    assert(strcmp(m->name, name) == 0);
    assert(strcmp(m->signature, sig) == 0);
    assert(m->types != NULL);
}

static bool valid_utf8(const uint8_t *p, size_t n) {
    return ui_utf8_clamp(p, n, n) == n;
}

static void test_protocol_descriptors(void) {
    assert(strcmp(sb_zwp_text_input_manager_v3_interface.name, "zwp_text_input_manager_v3") == 0);
    assert(sb_zwp_text_input_manager_v3_interface.version == 1);
    assert(sb_zwp_text_input_manager_v3_interface.method_count == 2);
    assert(sb_zwp_text_input_manager_v3_interface.event_count == 0);
    check_msg(&sb_zwp_text_input_manager_v3_interface.methods[SB_ZWP_TI_MGR_V3_DESTROY], "destroy", "");
    check_msg(&sb_zwp_text_input_manager_v3_interface.methods[SB_ZWP_TI_MGR_V3_GET_TEXT_INPUT],
              "get_text_input", "no");
    assert(sb_zwp_text_input_manager_v3_interface.methods[1].types[0] == &sb_zwp_text_input_v3_interface);
    assert(sb_zwp_text_input_manager_v3_interface.methods[1].types[1] == &wl_seat_interface);

    assert(strcmp(sb_zwp_text_input_v3_interface.name, "zwp_text_input_v3") == 0);
    assert(sb_zwp_text_input_v3_interface.version == 1);
    assert(sb_zwp_text_input_v3_interface.method_count == 8);
    assert(sb_zwp_text_input_v3_interface.event_count == 6);
    check_msg(&sb_zwp_text_input_v3_interface.methods[SB_ZWP_TI_V3_DESTROY], "destroy", "");
    check_msg(&sb_zwp_text_input_v3_interface.methods[SB_ZWP_TI_V3_ENABLE], "enable", "");
    check_msg(&sb_zwp_text_input_v3_interface.methods[SB_ZWP_TI_V3_DISABLE], "disable", "");
    check_msg(&sb_zwp_text_input_v3_interface.methods[SB_ZWP_TI_V3_SET_SURROUNDING_TEXT], "set_surrounding_text", "sii");
    check_msg(&sb_zwp_text_input_v3_interface.methods[SB_ZWP_TI_V3_SET_TEXT_CHANGE_CAUSE], "set_text_change_cause", "u");
    check_msg(&sb_zwp_text_input_v3_interface.methods[SB_ZWP_TI_V3_SET_CONTENT_TYPE], "set_content_type", "uu");
    check_msg(&sb_zwp_text_input_v3_interface.methods[SB_ZWP_TI_V3_SET_CURSOR_RECTANGLE], "set_cursor_rectangle", "iiii");
    check_msg(&sb_zwp_text_input_v3_interface.methods[SB_ZWP_TI_V3_COMMIT], "commit", "");

    check_msg(&sb_zwp_text_input_v3_interface.events[0], "enter", "o");
    assert(sb_zwp_text_input_v3_interface.events[0].types[0] == &wl_surface_interface);
    check_msg(&sb_zwp_text_input_v3_interface.events[1], "leave", "o");
    assert(sb_zwp_text_input_v3_interface.events[1].types[0] == &wl_surface_interface);
    check_msg(&sb_zwp_text_input_v3_interface.events[2], "preedit_string", "?sii");
    check_msg(&sb_zwp_text_input_v3_interface.events[3], "commit_string", "?s");
    check_msg(&sb_zwp_text_input_v3_interface.events[4], "delete_surrounding_text", "uu");
    check_msg(&sb_zwp_text_input_v3_interface.events[5], "done", "u");

    assert(SB_ZWP_TI_V3_CONTENT_HINT_NONE == 0u);
    assert(SB_ZWP_TI_V3_CONTENT_PURPOSE_NORMAL == 0u);
}

static void test_enter_leave_and_cursor_sync(void) {
    SbImeState st = { 0 };

    // Before enter, sync is a no-op and does not bump commit_serial.
    SbImeSyncAction act = sb_ime_plan_sync(&st, 1.0f);
    assert(!act.send_commit && !act.send_enable && !act.send_disable && !act.send_rect);
    assert(st.commit_serial == 0u);

    // Enter enables by default at the search input rect (19, 16, 2, 24).
    sb_ime_on_enter(&st);
    act = sb_ime_plan_sync(&st, 1.0f);
    assert(act.send_enable && act.send_rect && act.send_commit && !act.send_disable);
    assert(act.rect.x == 19 && act.rect.y == 16 && act.rect.w == 2 && act.rect.h == 24);
    assert(st.enabled && st.commit_serial == 1u);

    // Re-syncing without movement is a no-op.
    act = sb_ime_plan_sync(&st, 1.0f);
    assert(!act.send_commit && st.commit_serial == 1u);

    // UI scale change updates surface-local cursor rectangle.
    act = sb_ime_plan_sync(&st, 1.5f);
    assert(!act.send_enable && act.send_rect && act.send_commit);
    assert(act.rect.x == 29 && act.rect.y == 24 && act.rect.w == 3 && act.rect.h == 36);
    assert(st.commit_serial == 2u);

    // Explicit active cursor moves rect and deduplicates sub-pixel repeats.
    sb_ime_set_cursor(&st, (UiImeCursor){ .x = 100.0f, .y = 20.0f, .w = 1.5f, .h = 24.0f, .active = 1u });
    act = sb_ime_plan_sync(&st, 1.0f);
    assert(!act.send_enable && act.send_rect && act.send_commit);
    assert(act.rect.x == 100 && act.rect.y == 20 && act.rect.w == 2 && act.rect.h == 24);
    assert(st.commit_serial == 3u);

    sb_ime_set_cursor(&st, (UiImeCursor){ .x = 100.1f, .y = 20.0f, .w = 1.6f, .h = 24.0f, .active = 1u });
    act = sb_ime_plan_sync(&st, 1.0f);
    assert(!act.send_commit && st.commit_serial == 3u);

    // Non-finite and extreme coordinates clamp safely.
    sb_ime_set_cursor(&st, (UiImeCursor){ .x = NAN, .y = INFINITY, .w = -5.0f, .h = 1e9f, .active = 1u });
    SbImeRect cr = sb_ime_compute_rect(&st, NAN);
    assert(cr.x == 19 && cr.y == 16 && cr.w == 1 && cr.h == SB_IME_COORD_MAX);

    // Explicit inactive cursor disables and clears active/pending preedit.
    sb_ime_stage_preedit(&st, "ni", 2, 2);
    SbImeDoneOut out;
    sb_ime_apply_done(&st, st.commit_serial, &out);
    assert(st.preedit_len == 2u);
    sb_ime_stage_commit(&st, "x");
    sb_ime_set_cursor(&st, (UiImeCursor){ .active = 0u });
    assert(st.preedit_len == 0u && st.pend_commit_len == 0u);
    act = sb_ime_plan_sync(&st, 1.0f);
    assert(act.send_disable && act.send_commit && !act.send_enable && !st.enabled);
    assert(st.commit_serial == 4u);

    // Leave while disabled does not send a second disable; keeps cursor_explicit when reset_explicit=false.
    bool had = true, send_dis = true;
    sb_ime_on_leave(&st, false, false, &had, &send_dis);
    assert(!had && !send_dis && st.cursor_explicit && st.commit_serial == 4u);

    // Re-enter while explicitly inactive stays disabled.
    assert(!sb_ime_on_enter(&st));
    act = sb_ime_plan_sync(&st, 1.0f);
    assert(!act.send_commit && !st.enabled && st.commit_serial == 4u);

    // Hide (reset_explicit=true) restores default-enabled behavior on next enter.
    sb_ime_on_leave(&st, true, true, &had, &send_dis);
    assert(!st.cursor_explicit && !send_dis && st.commit_serial == 4u);
    assert(!sb_ime_on_enter(&st));
    act = sb_ime_plan_sync(&st, 1.0f);
    assert(act.send_enable && act.send_commit && st.commit_serial == 5u);

    // Compositor leave (emit_disable=false) clears preedit without sending disable or bumping serial.
    sb_ime_stage_preedit(&st, "あ", 3, 3);
    sb_ime_apply_done(&st, 5u, &out);
    sb_ime_on_leave(&st, false, false, &had, &send_dis);
    assert(had && !send_dis && !st.entered && !st.enabled && st.preedit_len == 0u);
    assert(st.commit_serial == 5u);

    // Client hide (emit_disable=true) while enabled requests disable and increments serial.
    assert(!sb_ime_on_enter(&st));
    act = sb_ime_plan_sync(&st, 1.0f);
    assert(act.send_enable && act.send_commit && st.commit_serial == 6u);
    sb_ime_stage_preedit(&st, "い", 3, 3);
    sb_ime_apply_done(&st, 6u, &out);
    // Duplicate enter without leave clears leftover active preedit.
    assert(sb_ime_on_enter(&st) && st.preedit_len == 0u);
    act = sb_ime_plan_sync(&st, 1.0f);
    assert(act.send_enable && st.commit_serial == 7u);
    sb_ime_stage_preedit(&st, "う", 3, 3);
    sb_ime_apply_done(&st, 7u, &out);
    sb_ime_on_leave(&st, true, true, &had, &send_dis);
    assert(had && send_dis && !st.entered && !st.enabled && st.preedit_len == 0u);
    assert(st.commit_serial == 8u);

    // Destroy resets commit_serial for a future zwp_text_input_v3 instance.
    sb_ime_on_destroy(&st);
    assert(st.commit_serial == 0u && st.last_done_serial == 0u);
}

static void test_atomic_done_and_serial(void) {
    SbImeState st = { 0 };
    SbImeDoneOut out;

    // Events before enter are discarded on done.
    sb_ime_stage_commit(&st, "你好");
    sb_ime_apply_done(&st, 0u, &out);
    assert(!out.applied && !out.has_commit && st.pend_commit_len == 0u);

    sb_ime_on_enter(&st);
    (void)sb_ime_plan_sync(&st, 1.0f);
    assert(st.commit_serial == 1u);

    // Staging does not mutate active preedit before done; later events overwrite earlier ones.
    sb_ime_stage_preedit(&st, "n", 1, 1);
    sb_ime_stage_preedit(&st, "nihao", 5, 5);
    sb_ime_stage_commit(&st, "discard");
    sb_ime_stage_commit(&st, NULL);
    assert(st.preedit_len == 0u);

    sb_ime_apply_done(&st, 1u, &out);
    assert(out.applied && out.serial_matched);
    assert(!out.clear_preedit && !out.has_commit && out.emit_preedit);
    assert(out.preedit_len == 5u && out.preedit_sel_start == 5u && out.preedit_sel_end == 5u);
    assert(strcmp(st.preedit, "nihao") == 0);

    // Identical preedit on next done deduplicates cleanly.
    sb_ime_stage_preedit(&st, "nihao", 5, 5);
    sb_ime_apply_done(&st, 1u, &out);
    assert(out.applied && !out.clear_preedit && !out.emit_preedit && !out.has_commit);

    // Partial commit + remaining preedit + delete_surrounding in one atomic done.
    sb_ime_stage_delete_surrounding(&st, 1u, 2u);
    sb_ime_stage_delete_surrounding(&st, UINT32_MAX, 3u);
    sb_ime_stage_commit(&st, "你");
    sb_ime_stage_preedit(&st, "hao", 3, 3);
    sb_ime_apply_done(&st, 1u, &out);
    assert(out.applied && out.serial_matched);
    assert(out.clear_preedit);
    assert(out.del_before == SB_IME_DEL_MAX && out.del_after == 3u);
    assert(out.has_commit && out.commit_composed && out.commit_len == 3u);
    assert(out.commit_first_scalar == 0x4F60u);
    assert(strcmp(out.commit_buf, "你") == 0);
    assert(out.emit_preedit && out.preedit_len == 3u && strcmp(st.preedit, "hao") == 0);
    assert(st.pend_del_before == 0u && st.pend_del_after == 0u);

    // Commit with NO preedit_string in the cycle clears existing preedit (double-buffered reset).
    sb_ime_stage_commit(&st, "好");
    sb_ime_apply_done(&st, 1u, &out);
    assert(out.applied && out.clear_preedit && out.has_commit && out.commit_composed);
    assert(out.commit_first_scalar == 0x597Du && !out.emit_preedit && st.preedit_len == 0u);
    assert(out.del_before == 0u && out.del_after == 0u);

    // Empty done with no active preedit emits nothing.
    sb_ime_apply_done(&st, 1u, &out);
    assert(out.applied && !out.clear_preedit && !out.has_commit && !out.emit_preedit);

    // Direct commit with no prior preedit sets commit_composed = false.
    // Mismatched serial still applies text per text-input-unstable-v3, with serial_matched = false.
    sb_ime_stage_commit(&st, "한글");
    sb_ime_apply_done(&st, 99u, &out);
    assert(out.applied && !out.serial_matched && st.last_done_serial == 99u);
    assert(out.has_commit && !out.commit_composed && out.commit_len == 6u);
    assert(out.commit_first_scalar == 0xD55Cu);
    assert(st.commit_serial == 1u);

    // preedit_string(NULL, -1, -1) clears active preedit.
    sb_ime_stage_preedit(&st, "にほん", 3, 6);
    sb_ime_apply_done(&st, 1u, &out);
    assert(st.preedit_len == 9u);
    sb_ime_stage_preedit(&st, NULL, -1, -1);
    sb_ime_apply_done(&st, 1u, &out);
    assert(out.clear_preedit && !out.emit_preedit && st.preedit_len == 0u);

    // Pending state is dropped on leave before done.
    sb_ime_stage_preedit(&st, "ghost", 5, 5);
    sb_ime_stage_commit(&st, "ghost");
    bool had = false, dis = true;
    sb_ime_on_leave(&st, false, false, &had, &dis);
    assert(!had && !dis && st.pend_preedit_len == 0u && st.pend_commit_len == 0u);
    assert(st.commit_serial == 1u);
    sb_ime_apply_done(&st, st.commit_serial, &out);
    assert(!out.applied);
}

static void test_utf8_cursor_and_oversized_guards(void) {
    SbImeState st = { 0 };
    SbImeDoneOut out;
    sb_ime_on_enter(&st);
    (void)sb_ime_plan_sync(&st, 1.0f);

    // Invalid UTF-8 at byte 0: 0xFF, overlong, UTF-16 surrogate, > U+10FFFF, truncated.
    const char *bad[] = {
        "\xFF\xFE",
        "\xC0\xAF",
        "\xED\xA0\x80",
        "\xF4\x90\x80\x80",
        "\xE3\x81",
        ("\x80" "abc"),
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        sb_ime_stage_commit(&st, bad[i]);
        sb_ime_stage_preedit(&st, bad[i], 0, 2);
        sb_ime_apply_done(&st, 1u, &out);
        assert(out.applied && !out.has_commit && !out.emit_preedit && st.preedit_len == 0u);
    }

    // Interior invalid UTF-8 clamps to the valid RFC-3629 prefix.
    sb_ime_stage_commit(&st, "ok\xFF" "bad");
    sb_ime_apply_done(&st, 1u, &out);
    assert(out.has_commit && out.commit_len == 2u && strcmp(out.commit_buf, "ok") == 0);

    // Preedit cursor: hidden (-1, -1), mid-scalar, reversed, and out-of-bounds.
    sb_ime_stage_preedit(&st, "にほん", -1, -1);
    sb_ime_apply_done(&st, 1u, &out);
    assert(out.preedit_sel_start == 0u && out.preedit_sel_end == 0u);

    sb_ime_stage_preedit(&st, "にほん", 1, 5); // mid 'に' (0..3) and mid 'ほ' (3..6)
    sb_ime_apply_done(&st, 1u, &out);
    assert(out.preedit_sel_start == 0u && out.preedit_sel_end == 3u);

    sb_ime_stage_preedit(&st, "にほん", 6, 3); // reversed
    sb_ime_apply_done(&st, 1u, &out);
    assert(out.preedit_sel_start == 3u && out.preedit_sel_end == 6u);

    sb_ime_stage_preedit(&st, "にほん", 9999, 9999); // past end
    sb_ime_apply_done(&st, 1u, &out);
    assert(out.preedit_sel_start == 9u && out.preedit_sel_end == 9u);

    // Small-buffer read clamps on a UTF-8 boundary and NUL-terminates when space remains.
    uint8_t small[5];
    memset(small, 0xAA, sizeof(small));
    size_t rn = sb_ime_read_preedit(&st, small, sizeof(small));
    assert(rn == 3u && memcmp(small, "に", 3) == 0 && small[3] == 0u);
    assert(sb_ime_read_preedit(&st, NULL, 16) == 0u);
    assert(sb_ime_read_preedit(&st, small, 0) == 0u);

    // Oversized multi-byte string: 'x' + 400 * "あ" (1201 bytes) -> 1021 bytes (1 + 340*3 <= 1023).
    char big[1 + 400 * 3 + 1];
    big[0] = 'x';
    for (size_t i = 0; i < 400; i++) {
        big[1 + i * 3 + 0] = (char)0xE3;
        big[1 + i * 3 + 1] = (char)0x81;
        big[1 + i * 3 + 2] = (char)0x82;
    }
    big[sizeof(big) - 1] = '\0';

    sb_ime_stage_preedit(&st, big, 0, (int32_t)sizeof(big));
    sb_ime_stage_commit(&st, big);
    sb_ime_apply_done(&st, 1u, &out);
    assert(out.has_commit && out.commit_len == 1021u);
    assert(valid_utf8((const uint8_t *)out.commit_buf, out.commit_len));
    assert(out.commit_buf[1021] == '\0');
    assert(out.emit_preedit && out.preedit_len == 1021u && out.preedit_sel_end == 1021u);
    assert(valid_utf8((const uint8_t *)st.preedit, st.preedit_len));
    assert(st.preedit[1021] == '\0');
}

static bool pop_ev(LinuxShell *s, HostEvent *ev) {
    if (s->head == s->tail) return false;
    *ev = s->inbox[s->head];
    s->head = (s->head + 1u) % INBOX_CAP;
    return true;
}

static void test_shell_callbacks_and_fifo_pairing(void) {
    LinuxShell *s = (LinuxShell *)calloc(1, sizeof(LinuxShell));
    assert(s != NULL);
    pthread_mutex_init(&s->inbox_mu, NULL);
    s->kind = GUI2_LINUX_SURFACE_WAYLAND;
    s->ui_scale = 1.0f;
    struct wl_surface *my_surf = (struct wl_surface *)(uintptr_t)0x1000u;
    struct wl_surface *other_surf = (struct wl_surface *)(uintptr_t)0x2000u;
    s->wl_surf = my_surf;

    // Enter on another surface is ignored.
    sb_sh_wl_ti_l.enter(s, NULL, other_surf);
    assert(!s->ime.entered);

    // Enter on our surface enables (wl_ti is NULL so no wire call is made).
    sb_sh_wl_ti_l.enter(s, NULL, my_surf);
    assert(s->ime.entered && s->ime.enabled && s->ime.commit_serial == 1u);

    // Preedit -> done -> commit -> done produces paired HostEvents and FIFO entry.
    sb_sh_wl_ti_l.preedit_string(s, NULL, "に", 3, 3);
    assert(s->head == s->tail);
    sb_sh_wl_ti_l.done(s, NULL, 1u);

    HostEvent ev;
    assert(pop_ev(s, &ev) && ev.kind == UI_EV_PREEDIT && ev.mods == 3u && ev.a == 3 && ev.b == 3);
    assert(!pop_ev(s, &ev));

    sb_sh_wl_ti_l.commit_string(s, NULL, "日本");
    sb_sh_wl_ti_l.done(s, NULL, 1u);
    assert(pop_ev(s, &ev) && ev.kind == UI_EV_PREEDIT && ev.mods == 0u);
    assert(pop_ev(s, &ev) && ev.kind == UI_EV_COMMIT && ev.mods == UI_COMMIT_COMPOSED &&
           ev.a == 6 && ev.b == 0x65E5);
    assert(!pop_ev(s, &ev));

    uint8_t buf[64];
    assert(sb_ime_pop_commit(&s->ime, buf, sizeof(buf)) == 6u);
    assert(memcmp(buf, "日本", 6) == 0 && buf[6] == 0u);
    assert(s->ime.commits.count == 0u);

    // Stale serial does not flush cursor_dirty; matching serial does.
    sb_ime_set_cursor(&s->ime, (UiImeCursor){ .x = 80.0f, .y = 16.0f, .w = 2.0f, .h = 24.0f, .active = 1u });
    assert(s->ime.cursor_dirty);
    sb_sh_wl_ti_l.done(s, NULL, 0u);
    assert(s->ime.cursor_dirty && s->ime.commit_serial == 1u);
    sb_sh_wl_ti_l.done(s, NULL, 1u);
    assert(!s->ime.cursor_dirty && s->ime.commit_serial == 2u);

    // Saturated inbox rolls back UiImeCommitQueue so FIFO and inbox never desync.
    for (uint32_t i = 0; i < INBOX_CAP - 1u; i++) {
        assert(sb_sh_inbox_push_locked(s, (HostEvent){ .kind = GUI2_EV_KEY, .a = 'a' }));
    }
    assert(!sb_sh_inbox_push_locked(s, (HostEvent){ .kind = GUI2_EV_KEY, .a = 'b' }));
    sb_sh_wl_ti_l.commit_string(s, NULL, "drop");
    sb_sh_wl_ti_l.done(s, NULL, 2u);
    assert(s->ime.commits.count == 0u);
    s->head = s->tail = 0u;

    // Saturated UiImeCommitQueue never emits an orphaned UI_EV_COMMIT.
    for (uint32_t i = 0; i < UI_IME_COMMIT_MAX + 3u; i++) {
        sb_sh_wl_ti_l.commit_string(s, NULL, "a");
        sb_sh_wl_ti_l.done(s, NULL, 2u);
    }
    uint32_t commit_evs = 0u;
    while (pop_ev(s, &ev)) {
        if (ev.kind == UI_EV_COMMIT) commit_evs++;
    }
    assert(commit_evs == UI_IME_COMMIT_MAX && s->ime.commits.count == UI_IME_COMMIT_MAX);

    // Leave on another surface is ignored; leave with NULL surface clears active preedit.
    sb_sh_wl_ti_l.preedit_string(s, NULL, "か", 3, 3);
    sb_sh_wl_ti_l.done(s, NULL, 2u);
    assert(pop_ev(s, &ev) && ev.kind == UI_EV_PREEDIT && ev.mods == 3u);
    sb_sh_wl_ti_l.leave(s, NULL, other_surf);
    assert(s->ime.entered && s->ime.preedit_len == 3u);
    sb_sh_wl_ti_l.leave(s, NULL, NULL);
    assert(!s->ime.entered && s->ime.preedit_len == 0u);
    assert(pop_ev(s, &ev) && ev.kind == UI_EV_PREEDIT && ev.mods == 0u);

    pthread_mutex_destroy(&s->inbox_mu);
    free(s);
}

// ---- Fake AF_UNIX Wayland wire server for zwp_text_input_v3 ----

typedef struct {
    uint32_t obj;
    uint16_t op;
    uint32_t len;
    uint8_t  body[128];
} FwlMsg;

static void fwl_put_u32(uint8_t *buf, size_t *off, uint32_t v) { memcpy(buf + *off, &v, 4u); *off += 4u; }
static void fwl_put_i32(uint8_t *buf, size_t *off, int32_t v) { memcpy(buf + *off, &v, 4u); *off += 4u; }

static void fwl_put_str(uint8_t *buf, size_t *off, const char *s) {
    if (!s) { fwl_put_u32(buf, off, 0u); return; }
    uint32_t len = (uint32_t)strlen(s) + 1u;
    fwl_put_u32(buf, off, len);
    memcpy(buf + *off, s, len);
    *off += len;
    while ((*off & 3u) != 0u) buf[(*off)++] = 0u;
}

static void fwl_send(int fd, uint32_t obj, uint16_t op, const uint8_t *pl, size_t plen) {
    uint8_t msg[256];
    size_t total = 8u + plen;
    assert(total <= sizeof(msg) && (total & 3u) == 0u);
    size_t off = 0u;
    fwl_put_u32(msg, &off, obj);
    fwl_put_u32(msg, &off, ((uint32_t)total << 16) | (uint32_t)op);
    if (plen > 0u) memcpy(msg + off, pl, plen);
    size_t sent = 0u;
    while (sent < total) {
        ssize_t w = send(fd, msg + sent, total - sent, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        assert(w > 0);
        sent += (size_t)w;
    }
}

static void fwl_read_exact(int fd, uint8_t *buf, size_t n) {
    size_t got = 0u;
    while (got < n) {
        ssize_t r = recv(fd, buf + got, n - got, 0);
        if (r < 0 && errno == EINTR) continue;
        assert(r > 0);
        got += (size_t)r;
    }
}

static size_t fwl_drain(int sfd, FwlMsg *out, size_t cap) {
    size_t n = 0u;
    for (;;) {
        struct pollfd pfd = { .fd = sfd, .events = POLLIN };
        int pr = poll(&pfd, 1, 0);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0 || !(pfd.revents & POLLIN)) break;
        assert(n < cap);
        uint8_t hdr[8];
        fwl_read_exact(sfd, hdr, 8u);
        uint32_t obj = 0u, szop = 0u;
        memcpy(&obj, hdr, 4u);
        memcpy(&szop, hdr + 4u, 4u);
        uint32_t sz = szop >> 16;
        assert(sz >= 8u && (sz - 8u) <= sizeof(out[n].body));
        out[n].obj = obj;
        out[n].op = (uint16_t)(szop & 0xFFFFu);
        out[n].len = sz - 8u;
        if (out[n].len > 0u) fwl_read_exact(sfd, out[n].body, out[n].len);
        n++;
    }
    return n;
}

static void fwl_client_read(struct wl_display *dpy) {
    while (wl_display_prepare_read(dpy) != 0) {
        assert(wl_display_dispatch_pending(dpy) >= 0);
    }
    struct pollfd pfd = { .fd = wl_display_get_fd(dpy), .events = POLLIN };
    int pr = poll(&pfd, 1, 1000);
    assert(pr > 0 && (pfd.revents & POLLIN));
    assert(wl_display_read_events(dpy) == 0);
    assert(wl_display_dispatch_pending(dpy) >= 0);
}

static void fwl_send_global(int sfd, uint32_t reg_id, uint32_t name, const char *iface, uint32_t ver) {
    uint8_t pl[128];
    size_t o = 0u;
    fwl_put_u32(pl, &o, name);
    fwl_put_str(pl, &o, iface);
    fwl_put_u32(pl, &o, ver);
    fwl_send(sfd, reg_id, 0u, pl, o);
}

static void fwl_send_preedit(int sfd, uint32_t ti_id, const char *text, int32_t b, int32_t e) {
    uint8_t pl[128];
    size_t o = 0u;
    fwl_put_str(pl, &o, text);
    fwl_put_i32(pl, &o, b);
    fwl_put_i32(pl, &o, e);
    fwl_send(sfd, ti_id, 2u, pl, o);
}

static void fwl_send_commit(int sfd, uint32_t ti_id, const char *text) {
    uint8_t pl[128];
    size_t o = 0u;
    fwl_put_str(pl, &o, text);
    fwl_send(sfd, ti_id, 3u, pl, o);
}

static void fwl_send_u32(int sfd, uint32_t obj, uint16_t op, uint32_t v) {
    uint8_t pl[4]; size_t o = 0u; fwl_put_u32(pl, &o, v); fwl_send(sfd, obj, op, pl, o);
}

static void fwl_expect_rect(const FwlMsg *m, uint32_t ti_id, int32_t x, int32_t y, int32_t w, int32_t h) {
    assert(m->obj == ti_id && m->op == SB_ZWP_TI_V3_SET_CURSOR_RECTANGLE && m->len == 16u);
    int32_t got[4];
    memcpy(got, m->body, sizeof(got));
    assert(got[0] == x && got[1] == y && got[2] == w && got[3] == h);
}

static void fwl_expect_enable_batch(
    const FwlMsg *msgs, size_t n, uint32_t ti_id, int32_t x, int32_t y, int32_t w, int32_t h
) {
    assert(n == 4u);
    assert(msgs[0].obj == ti_id && msgs[0].op == SB_ZWP_TI_V3_ENABLE && msgs[0].len == 0u);
    assert(msgs[1].obj == ti_id && msgs[1].op == SB_ZWP_TI_V3_SET_CONTENT_TYPE && msgs[1].len == 8u);
    uint32_t ct[2];
    memcpy(ct, msgs[1].body, sizeof(ct));
    assert(ct[0] == SB_ZWP_TI_V3_CONTENT_HINT_NONE && ct[1] == SB_ZWP_TI_V3_CONTENT_PURPOSE_NORMAL);
    fwl_expect_rect(&msgs[2], ti_id, x, y, w, h);
    assert(msgs[3].obj == ti_id && msgs[3].op == SB_ZWP_TI_V3_COMMIT && msgs[3].len == 0u);
}

static void fwl_reg_global(void *d, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
    LinuxShell *s = (LinuxShell *)d;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        s->wl_comp = wl_registry_bind(reg, name, &wl_compositor_interface, ver < 4u ? ver : 4u);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        s->wl_seat = wl_registry_bind(reg, name, &wl_seat_interface, ver < 5u ? ver : 5u);
        sb_sh_wl_ime_maybe_create(s);
    } else if (strcmp(iface, sb_zwp_text_input_manager_v3_interface.name) == 0) {
        s->wl_ti_mgr = wl_registry_bind(reg, name, &sb_zwp_text_input_manager_v3_interface, 1u);
        sb_sh_wl_ime_maybe_create(s);
    }
}

static void fwl_reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener fwl_reg_l = { .global = fwl_reg_global, .global_remove = fwl_reg_remove };

static uint32_t fwl_parse_bind_new_id(const FwlMsg *m, uint32_t *out_name, uint32_t *out_ver) {
    uint32_t name = 0u, slen = 0u, ver = 0u, nid = 0u;
    assert(m->len >= 16u);
    memcpy(&name, m->body, 4u);
    memcpy(&slen, m->body + 4u, 4u);
    size_t pad = (slen + 3u) & ~3u;
    assert(8u + pad + 8u <= m->len);
    memcpy(&ver, m->body + 8u + pad, 4u);
    memcpy(&nid, m->body + 8u + pad + 4u, 4u);
    if (out_name) *out_name = name;
    if (out_ver) *out_ver = ver;
    return nid;
}

static void test_wayland_wire_protocol(void) {
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) == 0);
    int sfd = fds[1];

    LinuxShell *s = (LinuxShell *)calloc(1, sizeof(LinuxShell));
    assert(s != NULL);
    pthread_mutex_init(&s->inbox_mu, NULL);
    s->kind = GUI2_LINUX_SURFACE_WAYLAND;
    s->base_scale = 2.0f;
    s->ui_scale = 1.5f;
    s->scale = 3.0f; // wl_surface v4 -> buffer_scale 2 -> surface-local scale 1.5
    s->wl_dpy = wl_display_connect_to_fd(fds[0]);
    assert(s->wl_dpy != NULL);

    // 1. Registry bind: advertise manager before seat to verify order-independent creation.
    s->wl_reg = wl_display_get_registry(s->wl_dpy);
    wl_registry_add_listener(s->wl_reg, &fwl_reg_l, s);
    assert(wl_display_flush(s->wl_dpy) >= 0);

    FwlMsg msgs[16];
    size_t n = fwl_drain(sfd, msgs, 16u);
    assert(n == 1u && msgs[0].obj == 1u && msgs[0].op == 1u && msgs[0].len == 4u);
    uint32_t reg_id = 0u;
    memcpy(&reg_id, msgs[0].body, 4u);

    fwl_send_global(sfd, reg_id, 10u, "wl_compositor", 4u);
    fwl_send_global(sfd, reg_id, 11u, "zwp_text_input_manager_v3", 1u);
    fwl_send_global(sfd, reg_id, 12u, "wl_seat", 5u);
    fwl_client_read(s->wl_dpy);
    assert(s->wl_comp && s->wl_seat && s->wl_ti_mgr && s->wl_ti);
    s->wl_surf = wl_compositor_create_surface(s->wl_comp);
    assert(s->wl_surf != NULL && wl_display_flush(s->wl_dpy) >= 0);

    n = fwl_drain(sfd, msgs, 16u);
    assert(n == 5u);
    uint32_t comp_id = 0u, mgr_id = 0u, seat_id = 0u, ti_id = 0u, surf_id = 0u;
    for (size_t i = 0; i < 3u; i++) {
        assert(msgs[i].obj == reg_id && msgs[i].op == 0u);
        uint32_t gname = 0u, gver = 0u;
        uint32_t nid = fwl_parse_bind_new_id(&msgs[i], &gname, &gver);
        if (gname == 10u) { assert(gver == 4u); comp_id = nid; }
        else if (gname == 11u) { assert(gver == 1u); mgr_id = nid; }
        else if (gname == 12u) { assert(gver == 5u); seat_id = nid; }
    }
    assert(comp_id && mgr_id && seat_id);
    assert(msgs[3].obj == mgr_id && msgs[3].op == SB_ZWP_TI_MGR_V3_GET_TEXT_INPUT && msgs[3].len == 8u);
    uint32_t ti_seat = 0u;
    memcpy(&ti_id, msgs[3].body, 4u);
    memcpy(&ti_seat, msgs[3].body + 4u, 4u);
    assert(ti_id != 0u && ti_seat == seat_id);
    assert(msgs[4].obj == comp_id && msgs[4].op == 0u && msgs[4].len == 4u);
    memcpy(&surf_id, msgs[4].body, 4u);

    // 2. enter(surface) -> enable + set_content_type + scaled default rect + commit (serial 1).
    uint32_t srv_serial = 0u;
    fwl_send_u32(sfd, ti_id, 0u, surf_id);
    fwl_client_read(s->wl_dpy);
    n = fwl_drain(sfd, msgs, 16u);
    fwl_expect_enable_batch(msgs, n, ti_id, 29, 24, 3, 36);
    srv_serial++;
    assert(s->ime.commit_serial == srv_serial);

    // 3. Double-buffered preedit_string is held until done.
    fwl_send_preedit(sfd, ti_id, "nihao", 5, 5);
    fwl_client_read(s->wl_dpy);
    assert(s->head == s->tail && s->ime.preedit_len == 0u);
    fwl_send_u32(sfd, ti_id, 5u, srv_serial);
    fwl_client_read(s->wl_dpy);
    HostEvent ev;
    assert(pop_ev(s, &ev) && ev.kind == UI_EV_PREEDIT && ev.mods == 5u && ev.a == 5 && ev.b == 5);
    assert(!pop_ev(s, &ev));

    // 4. Atomic delete_surrounding_text + commit_string + preedit_string + done.
    uint8_t del_pl[8];
    size_t del_o = 0u;
    fwl_put_u32(del_pl, &del_o, 2u);
    fwl_put_u32(del_pl, &del_o, 1u);
    fwl_send(sfd, ti_id, 4u, del_pl, del_o);
    fwl_send_commit(sfd, ti_id, "你");
    fwl_send_preedit(sfd, ti_id, "hao", 3, 3);
    fwl_send_u32(sfd, ti_id, 5u, srv_serial);
    fwl_client_read(s->wl_dpy);
    assert(pop_ev(s, &ev) && ev.kind == UI_EV_PREEDIT && ev.mods == 0u);
    assert(pop_ev(s, &ev) && ev.kind == UI_EV_COMMIT && ev.mods == UI_COMMIT_COMPOSED &&
           ev.a == 3 && ev.b == 0x4F60);
    assert(pop_ev(s, &ev) && ev.kind == UI_EV_PREEDIT && ev.mods == 3u && ev.a == 3 && ev.b == 3);
    assert(!pop_ev(s, &ev));
    uint8_t buf[64];
    assert(sb_ime_pop_commit(&s->ime, buf, sizeof(buf)) == 3u && memcmp(buf, "你", 3) == 0);

    // 5. Nullable (?s) strings clear active preedit cleanly over the wire.
    fwl_send_preedit(sfd, ti_id, NULL, -1, -1);
    fwl_send_commit(sfd, ti_id, NULL);
    fwl_send_u32(sfd, ti_id, 5u, srv_serial);
    fwl_client_read(s->wl_dpy);
    assert(pop_ev(s, &ev) && ev.kind == UI_EV_PREEDIT && ev.mods == 0u);
    assert(!pop_ev(s, &ev) && s->ime.preedit_len == 0u);

    // 6. Invalid UTF-8 over the wire is dropped/clamped to the valid RFC-3629 prefix.
    fwl_send_commit(sfd, ti_id, "\xFF\xFE");
    fwl_send_preedit(sfd, ti_id, "ok\xFF" "bad", 0, 6);
    fwl_send_u32(sfd, ti_id, 5u, srv_serial);
    fwl_client_read(s->wl_dpy);
    assert(pop_ev(s, &ev) && ev.kind == UI_EV_PREEDIT && ev.mods == 2u && ev.a == 0 && ev.b == 2);
    assert(!pop_ev(s, &ev) && s->ime.commits.count == 0u);
    assert(sb_ime_read_preedit(&s->ime, buf, sizeof(buf)) == 2u && memcmp(buf, "ok", 2) == 0);

    // 7. Explicit cursor rect scales to surface-local coords (1.5x) and commits (serial 2).
    sb_ime_set_cursor(&s->ime, (UiImeCursor){ .x = 100.0f, .y = 20.0f, .w = 2.0f, .h = 24.0f, .active = 1u });
    sb_sh_wl_ime_sync_cursor(s);
    n = fwl_drain(sfd, msgs, 16u);
    assert(n == 2u);
    fwl_expect_rect(&msgs[0], ti_id, 150, 30, 3, 36);
    assert(msgs[1].obj == ti_id && msgs[1].op == SB_ZWP_TI_V3_COMMIT);
    srv_serial++;
    assert(s->ime.commit_serial == srv_serial);

    // 8. Stale done serial defers dirty cursor flush; matching serial flushes (serial 3).
    sb_ime_set_cursor(&s->ime, (UiImeCursor){ .x = 200.0f, .y = 20.0f, .w = 2.0f, .h = 24.0f, .active = 1u });
    fwl_send_preedit(sfd, ti_id, "ok", 0, 2);
    fwl_send_u32(sfd, ti_id, 5u, srv_serial - 1u);
    fwl_client_read(s->wl_dpy);
    assert(fwl_drain(sfd, msgs, 16u) == 0u && s->ime.cursor_dirty);
    fwl_send_preedit(sfd, ti_id, "ok", 0, 2);
    fwl_send_u32(sfd, ti_id, 5u, srv_serial);
    fwl_client_read(s->wl_dpy);
    n = fwl_drain(sfd, msgs, 16u);
    assert(n == 2u);
    fwl_expect_rect(&msgs[0], ti_id, 300, 30, 3, 36);
    assert(msgs[1].obj == ti_id && msgs[1].op == SB_ZWP_TI_V3_COMMIT);
    srv_serial++;
    assert(s->ime.commit_serial == srv_serial);

    // 9. Compositor leave clears preedit and sends NO disable/commit (serial stays aligned).
    fwl_send_u32(sfd, ti_id, 1u, surf_id);
    fwl_client_read(s->wl_dpy);
    assert(pop_ev(s, &ev) && ev.kind == UI_EV_PREEDIT && ev.mods == 0u);
    assert(!pop_ev(s, &ev) && !s->ime.entered && !s->ime.enabled);
    assert(fwl_drain(sfd, msgs, 16u) == 0u && s->ime.commit_serial == srv_serial);

    // 10. Re-enter re-enables with the saved cursor rect (serial 4, still synced).
    fwl_send_u32(sfd, ti_id, 0u, surf_id);
    fwl_client_read(s->wl_dpy);
    n = fwl_drain(sfd, msgs, 16u);
    fwl_expect_enable_batch(msgs, n, ti_id, 300, 30, 3, 36);
    srv_serial++;
    assert(s->ime.commit_serial == srv_serial);

    // 11. Client hide sends disable + commit once (serial 5) and clears active preedit.
    fwl_send_preedit(sfd, ti_id, "か", 3, 3);
    fwl_send_u32(sfd, ti_id, 5u, srv_serial);
    fwl_client_read(s->wl_dpy);
    assert(pop_ev(s, &ev) && ev.kind == UI_EV_PREEDIT && ev.mods == 3u);
    sb_sh_wl_ime_on_hide(s);
    sb_sh_wl_ime_on_hide(s); // idempotent when called again from surface-ext teardown
    assert(pop_ev(s, &ev) && ev.kind == UI_EV_PREEDIT && ev.mods == 0u);
    n = fwl_drain(sfd, msgs, 16u);
    assert(n == 2u);
    assert(msgs[0].obj == ti_id && msgs[0].op == SB_ZWP_TI_V3_DISABLE && msgs[0].len == 0u);
    assert(msgs[1].obj == ti_id && msgs[1].op == SB_ZWP_TI_V3_COMMIT && msgs[1].len == 0u);
    srv_serial++;
    assert(s->ime.commit_serial == srv_serial && !s->ime.cursor_explicit);

    // 12. Surface-local scale helper: viewport uses ui_scale; wl_surface v2 (no buffer_scale) uses scale.
    s->wl_viewport = (struct sb_wp_viewport *)(uintptr_t)0x1u;
    assert(fabsf(sb_sh_wl_ime_surface_scale(s) - 1.5f) < 1e-5f);
    s->wl_viewport = NULL;
    assert(fabsf(sb_sh_wl_ime_surface_scale(s) - 1.5f) < 1e-5f);
    struct wl_compositor *comp_v2 = wl_registry_bind(s->wl_reg, 10u, &wl_compositor_interface, 2u);
    struct wl_surface *surf_v2 = wl_compositor_create_surface(comp_v2);
    struct wl_surface *surf_v4 = s->wl_surf;
    s->wl_surf = surf_v2;
    assert(fabsf(sb_sh_wl_ime_surface_scale(s) - 3.0f) < 1e-5f);
    s->wl_surf = surf_v4;
    wl_surface_destroy(surf_v2);
    wl_compositor_destroy(comp_v2);
    assert(wl_display_flush(s->wl_dpy) >= 0);
    (void)fwl_drain(sfd, msgs, 16u);

    // 13. Destroy emits zwp_text_input_v3.destroy then zwp_text_input_manager_v3.destroy.
    sb_sh_wl_ime_destroy(s);
    assert(wl_display_flush(s->wl_dpy) >= 0);
    n = fwl_drain(sfd, msgs, 16u);
    assert(n == 2u);
    assert(msgs[0].obj == ti_id && msgs[0].op == SB_ZWP_TI_V3_DESTROY && msgs[0].len == 0u);
    assert(msgs[1].obj == mgr_id && msgs[1].op == SB_ZWP_TI_MGR_V3_DESTROY && msgs[1].len == 0u);
    assert(s->ime.commit_serial == 0u && !s->wl_ti && !s->wl_ti_mgr);

    wl_surface_destroy(s->wl_surf);
    wl_seat_destroy(s->wl_seat);
    wl_compositor_destroy(s->wl_comp);
    wl_registry_destroy(s->wl_reg);
    wl_display_disconnect(s->wl_dpy);
    close(sfd);
    pthread_mutex_destroy(&s->inbox_mu);
    free(s);
}

int main(void) {
    test_protocol_descriptors();
    test_enter_leave_and_cursor_sync();
    test_atomic_done_and_serial();
    test_utf8_cursor_and_oversized_guards();
    test_shell_callbacks_and_fifo_pairing();
    test_wayland_wire_protocol();
    printf("ime_linux_test: ok\n");
    return 0;
}
