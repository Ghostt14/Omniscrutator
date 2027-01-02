// clang -std=c23 -O2 -Wall -Wextra -Werror tests/panel_win_core_test.c -o .build/panel_win_core_test
// Pure C23 tests for Windows panel DWM backdrop decoding and pre-22H2 fallback.
#include <assert.h>
#include <stdio.h>

#include "../libs/switchblade_host/win/panel_win_core.h"

int main(void) {
    int bd = 0;
    assert(!sb_panel_decode_backdrop(0u, NULL));
    assert(sb_panel_decode_backdrop(0u << 14, &bd) && bd == SB_PANEL_BACKDROP_NONE);
    assert(sb_panel_decode_backdrop((1u << 14) | 0x3FFFu, &bd) && bd == SB_PANEL_BACKDROP_MAINWINDOW);
    assert(sb_panel_decode_backdrop(2u << 14, &bd) && bd == SB_PANEL_BACKDROP_TRANSIENTWINDOW);
    assert(sb_panel_decode_backdrop(3u << 14, &bd) && bd == SB_PANEL_BACKDROP_TABBEDWINDOW);
    assert(sb_panel_decode_backdrop(4u << 14, &bd) && bd == SB_PANEL_BACKDROP_NONE);
    assert(!sb_panel_decode_backdrop(5u << 14, &bd));
    assert(!sb_panel_decode_backdrop(7u << 14, &bd));

    // Effective Light appearance rides preset_id bit 10 (0x400), disjoint from preset/backdrop bits.
    assert(!sb_panel_decode_light_appearance(0u));
    assert(!sb_panel_decode_light_appearance(0x3FFu | 0x800u | (3u << 14)));
    assert(sb_panel_decode_light_appearance(SB_PANEL_KNOB_LIGHT_APPEARANCE_BIT));
    assert(sb_panel_decode_light_appearance(2u | 0x400u | (2u << 14)));

    // Auto and None never extend the DWM frame, even when DWMWA_SYSTEMBACKDROP_TYPE succeeds.
    SbPanelBackdropFrame f = sb_panel_backdrop_frame(SB_PANEL_BACKDROP_NONE, true);
    assert(f.corner == SB_PANEL_CORNER_DONOTROUND && f.frame_margin == 0);
    f = sb_panel_backdrop_frame(SB_PANEL_BACKDROP_NONE, false);
    assert(f.corner == SB_PANEL_CORNER_DONOTROUND && f.frame_margin == 0);

    // Explicit Mica/Acrylic/Tabbed extend the frame only when DWMWA_SYSTEMBACKDROP_TYPE succeeds.
    const int explicit_modes[] = {
        SB_PANEL_BACKDROP_MAINWINDOW,
        SB_PANEL_BACKDROP_TRANSIENTWINDOW,
        SB_PANEL_BACKDROP_TABBEDWINDOW,
    };
    for (size_t i = 0u; i < sizeof(explicit_modes) / sizeof(explicit_modes[0]); i++) {
        f = sb_panel_backdrop_frame(explicit_modes[i], true);
        assert(f.corner == SB_PANEL_CORNER_ROUND && f.frame_margin == -1);

        // Windows 10 and Windows 11 21H2 return E_INVALIDARG: keep margins at 0 and do not round via DWM.
        f = sb_panel_backdrop_frame(explicit_modes[i], false);
        assert(f.corner == SB_PANEL_CORNER_DONOTROUND && f.frame_margin == 0);
    }

    // Windows 10/11 Start menu and Search flyout executable detection (ASCII, case-insensitive).
    assert(!sb_panel_is_shell_launcher_exe(NULL));
    assert(!sb_panel_is_shell_launcher_exe(""));
    assert(sb_panel_is_shell_launcher_exe("StartMenuExperienceHost.exe"));
    assert(sb_panel_is_shell_launcher_exe("startmenuexperiencehost.EXE"));
    assert(sb_panel_is_shell_launcher_exe("SearchHost.exe"));
    assert(sb_panel_is_shell_launcher_exe("searchhost.exe"));
    assert(sb_panel_is_shell_launcher_exe("SearchApp.exe"));
    assert(!sb_panel_is_shell_launcher_exe("explorer.exe"));
    assert(!sb_panel_is_shell_launcher_exe("notepad.exe"));
    assert(!sb_panel_is_shell_launcher_exe("SearchHost.exe.bak"));
    assert(!sb_panel_is_shell_launcher_exe("C:\\Windows\\SearchHost.exe"));

    // Post-show foreground reassert: allows Start -> SearchHost/tray handoff when summoned over
    // Start, while never stealing focus from an unrelated app or a Start click after a normal show.
    const uintptr_t panel = 0x1000u;
    const uintptr_t start_hwnd = 0x2000u;
    const uintptr_t search_hwnd = 0x3000u;
    const uintptr_t app_hwnd = 0x4000u;
    assert(sb_panel_may_reassert_foreground((SbPanelReassertState){
        .hwnd = panel, .fg_hwnd = search_hwnd, .show_fg_hwnd = start_hwnd,
        .show_fg_is_shell_launcher = true, .fg_is_shell_handoff = true,
    }));
    assert(sb_panel_may_reassert_foreground((SbPanelReassertState){
        .hwnd = panel, .fg_hwnd = search_hwnd, .show_fg_hwnd = search_hwnd,
        .show_fg_is_shell_launcher = true, .fg_is_shell_handoff = true,
    }));
    assert(!sb_panel_may_reassert_foreground((SbPanelReassertState){
        .hwnd = panel, .fg_hwnd = app_hwnd, .show_fg_hwnd = start_hwnd,
        .show_fg_is_shell_launcher = true, .fg_is_shell_handoff = false,
    }));
    assert(!sb_panel_may_reassert_foreground((SbPanelReassertState){
        .hwnd = panel, .fg_hwnd = start_hwnd, .show_fg_hwnd = app_hwnd,
        .show_fg_is_shell_launcher = false, .fg_is_shell_handoff = true,
    }));
    assert(!sb_panel_may_reassert_foreground((SbPanelReassertState){
        .hwnd = panel, .fg_hwnd = panel, .show_fg_hwnd = start_hwnd,
        .fg_is_ours = true, .show_fg_is_shell_launcher = true, .fg_is_shell_handoff = true,
    }));
    assert(!sb_panel_may_reassert_foreground((SbPanelReassertState){
        .hwnd = 0u, .fg_hwnd = search_hwnd, .show_fg_hwnd = start_hwnd,
        .show_fg_is_shell_launcher = true, .fg_is_shell_handoff = true,
    }));

    // Foreground restore on hide skips cloaked Start/Search flyout hosts.
    const SbPanelRestoreState base_restore = {
        .suppressed = false, .prev_hwnd = app_hwnd, .prev_is_valid = true,
        .prev_is_ours = false, .prev_is_shell_launcher = false,
        .cur_fg = panel, .panel_hwnd = panel, .cur_fg_is_ours = true,
    };
    assert(sb_panel_should_restore_foreground(base_restore));
    SbPanelRestoreState rs = base_restore;
    rs.prev_hwnd = search_hwnd;
    rs.prev_is_shell_launcher = true;
    assert(!sb_panel_should_restore_foreground(rs));
    rs = base_restore;
    rs.suppressed = true;
    assert(!sb_panel_should_restore_foreground(rs));
    rs = base_restore;
    rs.cur_fg = start_hwnd;
    rs.cur_fg_is_ours = false;
    assert(!sb_panel_should_restore_foreground(rs));

    // Start/Search dismiss-and-claim state machine (#546).
    {
        const uintptr_t tray_hwnd = 0x5000u;
        const uintptr_t other_app = 0x6000u;
        assert(SB_PANEL_ESC_INJECT_TAG != 0u);
        assert(SB_PANEL_ESC_INJECT_TAG != 0x5342484Bu); // Distinct from UI_WIN_INJECT_TAG.

        // Null and idle safety.
        assert(!sb_panel_dismiss_active(NULL));
        assert(!sb_panel_dismiss_suppresses_blur(NULL, 100u));
        sb_panel_dismiss_reset(NULL);
        sb_panel_dismiss_begin(NULL, 100u);
        assert(sb_panel_dismiss_step(NULL, (SbPanelDismissInput){ 0 }) == SB_PANEL_DISMISS_ACT_NONE);
        assert(!sb_panel_dismiss_note_esc(NULL, true, 100u));
        assert(!sb_panel_dismiss_note_claim(NULL, true, 100u));

        SbPanelDismissState d = { 0 };
        assert(!sb_panel_dismiss_active(&d));
        assert(!sb_panel_dismiss_suppresses_blur(&d, 100u));
        assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
            .now_ms = 100u, .panel_hwnd = panel, .fg_hwnd = search_hwnd,
            .panel_visible = true, .fg_is_shell_launcher = true,
        }) == SB_PANEL_DISMISS_ACT_NONE);
        assert(!sb_panel_dismiss_note_esc(&d, true, 100u));
        assert(!sb_panel_dismiss_note_claim(&d, false, 100u));

        // Direct claim succeeds without sending Escape.
        sb_panel_dismiss_begin(&d, 1000u);
        assert(sb_panel_dismiss_active(&d));
        assert(sb_panel_dismiss_suppresses_blur(&d, 1000u));
        assert(sb_panel_dismiss_suppresses_blur(&d, 1399u));
        assert(!sb_panel_dismiss_suppresses_blur(&d, 1400u));
        SbPanelDismissInput in = {
            .now_ms = 1012u, .panel_hwnd = panel, .fg_hwnd = search_hwnd,
            .panel_visible = true, .fg_is_shell_launcher = true,
        };
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(!d.esc_sent && d.tried_direct);
        assert(!sb_panel_dismiss_note_claim(&d, true, 1012u));
        assert(!sb_panel_dismiss_active(&d));
        assert(!sb_panel_dismiss_suppresses_blur(&d, 1012u));

        // Happy path (no modifiers held, e.g. F20): direct try fails -> Esc once -> wait for
        // SearchHost to leave -> claim over restored previous app window -> done.
        sb_panel_dismiss_begin(&d, 1000u);
        in = (SbPanelDismissInput){
            .now_ms = 1012u, .panel_hwnd = panel, .fg_hwnd = search_hwnd,
            .panel_visible = true, .fg_is_shell_launcher = true,
        };
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(sb_panel_dismiss_note_claim(&d, false, 1012u));
        assert(d.phase == SB_PANEL_DISMISS_WAIT_MODS);
        in.now_ms = 1024u;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_SEND_ESC);
        assert(sb_panel_dismiss_note_esc(&d, true, 1024u));
        assert(d.phase == SB_PANEL_DISMISS_WAIT_CLOSE && d.esc_sent);
        assert(d.deadline_ms == 1024u + SB_PANEL_DISMISS_CLOSE_WAIT_MS);
        // Calling note_esc again outside WAIT_MODS is rejected.
        assert(!sb_panel_dismiss_note_esc(&d, true, 1025u));
        in.now_ms = 1036u;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_WAIT);
        in.now_ms = 1048u;
        in.fg_hwnd = app_hwnd;
        in.fg_is_shell_launcher = false;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(d.phase == SB_PANEL_DISMISS_CLAIMING && d.handoff_hwnd == app_hwnd);
        assert(!sb_panel_dismiss_note_claim(&d, true, 1048u));
        assert(!sb_panel_dismiss_active(&d));

        // Held modifiers (e.g. Alt+Space / Ctrl+Shift+Space): wait across Start -> SearchHost
        // handoff, keep blur suppressed past 180 ms, send Esc once released, then handle
        // NULL -> Shell_TrayWnd -> previous app handoff retries.
        sb_panel_dismiss_begin(&d, 1000u);
        in = (SbPanelDismissInput){
            .now_ms = 1012u, .panel_hwnd = panel, .fg_hwnd = start_hwnd,
            .panel_visible = true, .fg_is_shell_launcher = true, .modifiers_down = true,
        };
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(sb_panel_dismiss_note_claim(&d, false, 1012u));
        in.now_ms = 1250u;
        in.fg_hwnd = search_hwnd;
        assert(sb_panel_dismiss_suppresses_blur(&d, 1250u));
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_WAIT);
        in.now_ms = 1360u;
        in.modifiers_down = false;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_SEND_ESC);
        assert(sb_panel_dismiss_note_esc(&d, true, 1360u));
        assert(sb_panel_dismiss_suppresses_blur(&d, 1500u));
        assert(!sb_panel_dismiss_suppresses_blur(&d, 1660u));
        in.now_ms = 1372u;
        in.fg_hwnd = 0u;
        in.fg_is_shell_launcher = false;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(sb_panel_dismiss_note_claim(&d, false, 1372u));
        in.now_ms = 1384u;
        in.fg_hwnd = tray_hwnd;
        in.fg_is_shell_desktop = true;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(sb_panel_dismiss_note_claim(&d, false, 1384u));
        in.now_ms = 1396u;
        in.fg_hwnd = app_hwnd;
        in.fg_is_shell_desktop = false;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(d.handoff_hwnd == app_hwnd);
        assert(sb_panel_dismiss_note_claim(&d, false, 1396u));
        // Same handoff window may retry within deadline.
        in.now_ms = 1408u;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(!sb_panel_dismiss_note_claim(&d, true, 1408u));
        assert(!sb_panel_dismiss_active(&d));

        // Modifiers held past the 400 ms deadline never send Escape.
        sb_panel_dismiss_begin(&d, 2000u);
        in = (SbPanelDismissInput){
            .now_ms = 2012u, .panel_hwnd = panel, .fg_hwnd = search_hwnd,
            .panel_visible = true, .fg_is_shell_launcher = true, .modifiers_down = true,
        };
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(sb_panel_dismiss_note_claim(&d, false, 2012u));
        in.now_ms = 2399u;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_WAIT);
        in.now_ms = 2400u;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_DONE);
        assert(!sb_panel_dismiss_active(&d));

        // SendInput failure (e.g. UIPI) aborts cleanly without looping.
        sb_panel_dismiss_begin(&d, 3000u);
        in = (SbPanelDismissInput){
            .now_ms = 3012u, .panel_hwnd = panel, .fg_hwnd = search_hwnd,
            .panel_visible = true, .fg_is_shell_launcher = true,
        };
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(sb_panel_dismiss_note_claim(&d, false, 3012u));
        in.now_ms = 3024u;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_SEND_ESC);
        assert(!sb_panel_dismiss_note_esc(&d, false, 3024u));
        assert(!sb_panel_dismiss_active(&d));

        // Start/Search staying open past 300 ms after Escape gives up without a second Escape.
        sb_panel_dismiss_begin(&d, 4000u);
        d.tried_direct = true;
        in.now_ms = 4010u;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_SEND_ESC);
        assert(sb_panel_dismiss_note_esc(&d, true, 4010u));
        in.now_ms = 4309u;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_WAIT);
        in.now_ms = 4310u;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_DONE);
        assert(!sb_panel_dismiss_active(&d));

        // Monotonic esc_sent guard prevents sending Escape twice in WAIT_MODS.
        sb_panel_dismiss_begin(&d, 4500u);
        d.tried_direct = true;
        d.esc_sent = true;
        in.now_ms = 4510u;
        assert(sb_panel_dismiss_step(&d, in) == SB_PANEL_DISMISS_ACT_DONE);
        assert(!sb_panel_dismiss_active(&d));

        // Normal app taking foreground before Escape cancels without sending Escape or stealing.
        sb_panel_dismiss_begin(&d, 5000u);
        assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
            .now_ms = 5012u, .panel_hwnd = panel, .fg_hwnd = app_hwnd, .panel_visible = true,
        }) == SB_PANEL_DISMISS_ACT_DONE);
        assert(!sb_panel_dismiss_active(&d));

        // Start closing on its own to tray before Escape claims without Escape, and refuses to
        // steal if a normal app then takes foreground without our Escape.
        sb_panel_dismiss_begin(&d, 5100u);
        assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
            .now_ms = 5112u, .panel_hwnd = panel, .fg_hwnd = tray_hwnd,
            .panel_visible = true, .fg_is_shell_desktop = true,
        }) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(!d.esc_sent && d.phase == SB_PANEL_DISMISS_CLAIMING);
        assert(sb_panel_dismiss_note_claim(&d, false, 5112u));
        assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
            .now_ms = 5124u, .panel_hwnd = panel, .fg_hwnd = app_hwnd, .panel_visible = true,
        }) == SB_PANEL_DISMISS_ACT_DONE);
        assert(!sb_panel_dismiss_active(&d));

        // Mouse button held when a normal app takes foreground after Escape cancels.
        sb_panel_dismiss_begin(&d, 6000u);
        d.tried_direct = true;
        assert(sb_panel_dismiss_note_esc(&d, true, 6010u));
        assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
            .now_ms = 6022u, .panel_hwnd = panel, .fg_hwnd = app_hwnd,
            .panel_visible = true, .mouse_down = true,
        }) == SB_PANEL_DISMISS_ACT_DONE);
        assert(!sb_panel_dismiss_active(&d));

        // Switching to a different normal app, clicking during CLAIMING, reopening Start, or
        // hitting the CLAIMING deadline all stop cleanly.
        sb_panel_dismiss_begin(&d, 7000u);
        assert(sb_panel_dismiss_note_esc(&d, true, 7010u));
        assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
            .now_ms = 7022u, .panel_hwnd = panel, .fg_hwnd = app_hwnd, .panel_visible = true,
        }) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(sb_panel_dismiss_note_claim(&d, false, 7022u));
        assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
            .now_ms = 7034u, .panel_hwnd = panel, .fg_hwnd = other_app, .panel_visible = true,
        }) == SB_PANEL_DISMISS_ACT_DONE);

        sb_panel_dismiss_begin(&d, 7100u);
        assert(sb_panel_dismiss_note_esc(&d, true, 7110u));
        assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
            .now_ms = 7122u, .panel_hwnd = panel, .fg_hwnd = app_hwnd, .panel_visible = true,
        }) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
            .now_ms = 7134u, .panel_hwnd = panel, .fg_hwnd = app_hwnd,
            .panel_visible = true, .mouse_down = true,
        }) == SB_PANEL_DISMISS_ACT_DONE);

        sb_panel_dismiss_begin(&d, 7200u);
        assert(sb_panel_dismiss_note_esc(&d, true, 7210u));
        assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
            .now_ms = 7222u, .panel_hwnd = panel, .fg_hwnd = app_hwnd, .panel_visible = true,
        }) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
            .now_ms = 7234u, .panel_hwnd = panel, .fg_hwnd = start_hwnd,
            .panel_visible = true, .fg_is_shell_launcher = true,
        }) == SB_PANEL_DISMISS_ACT_DONE);

        sb_panel_dismiss_begin(&d, 7300u);
        assert(sb_panel_dismiss_note_esc(&d, true, 7310u));
        assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
            .now_ms = 7322u, .panel_hwnd = panel, .fg_hwnd = app_hwnd, .panel_visible = true,
        }) == SB_PANEL_DISMISS_ACT_CLAIM);
        assert(!sb_panel_dismiss_note_claim(&d, false, 7610u));
        assert(!sb_panel_dismiss_active(&d));

        // Panel hidden, null hwnd, or panel already foreground cancels in every active phase.
        const SbPanelDismissPhase phases[] = {
            SB_PANEL_DISMISS_WAIT_MODS,
            SB_PANEL_DISMISS_WAIT_CLOSE,
            SB_PANEL_DISMISS_CLAIMING,
        };
        for (size_t i = 0u; i < sizeof(phases) / sizeof(phases[0]); i++) {
            d = (SbPanelDismissState){ .phase = phases[i], .deadline_ms = 9000u };
            assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
                .now_ms = 8000u, .panel_hwnd = panel, .fg_hwnd = search_hwnd,
                .panel_visible = false, .fg_is_shell_launcher = true,
            }) == SB_PANEL_DISMISS_ACT_DONE);
            assert(!sb_panel_dismiss_active(&d));

            d = (SbPanelDismissState){ .phase = phases[i], .deadline_ms = 9000u };
            assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
                .now_ms = 8000u, .panel_hwnd = 0u, .fg_hwnd = search_hwnd,
                .panel_visible = true, .fg_is_shell_launcher = true,
            }) == SB_PANEL_DISMISS_ACT_DONE);
            assert(!sb_panel_dismiss_active(&d));

            d = (SbPanelDismissState){ .phase = phases[i], .deadline_ms = 9000u };
            assert(sb_panel_dismiss_step(&d, (SbPanelDismissInput){
                .now_ms = 8000u, .panel_hwnd = panel, .fg_hwnd = panel,
                .panel_visible = true, .fg_is_ours = true,
            }) == SB_PANEL_DISMISS_ACT_DONE);
            assert(!sb_panel_dismiss_active(&d));
        }

        // Deadline arithmetic saturates cleanly near UINT64_MAX.
        sb_panel_dismiss_begin(&d, UINT64_MAX - 5u);
        assert(d.deadline_ms == UINT64_MAX);
        assert(sb_panel_dismiss_suppresses_blur(&d, UINT64_MAX - 1u));
        assert(!sb_panel_dismiss_suppresses_blur(&d, UINT64_MAX));
    }

    printf("panel_win_core_test: ok\n");
    return 0;
}
