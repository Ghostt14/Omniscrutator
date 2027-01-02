// Compile with clang -std=c23 -Ilibs/switchblade_host/mac tests/keys_win.c -luser32 -o .build/keys_test.exe
// Run the hook state machine directly. No hook is installed and no real input is read or sent.
#define WIN32_LEAN_AND_MEAN 1
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
    WORD vk;
    DWORD flags;
    ULONG_PTR extra;
} SentKey;

static SentKey sent[128];
static size_t sent_n;
static UINT held;

static void reset_sent(void) {
    sent_n = 0;
}

static size_t count_sent(WORD vk, bool up) {
    size_t n = 0;
    for (size_t i = 0; i < sent_n; i++) {
        bool is_up = (sent[i].flags & KEYEVENTF_KEYUP) != 0u;
        if (sent[i].vk == vk && is_up == up) n++;
    }
    return n;
}

static bool fake_down[256];
static SHORT fake_state(int vk) {
    if (vk >= 0 && vk < 256 && fake_down[vk]) return (SHORT)0x8000;
    return 0;
}
static UINT fake_send(UINT count, INPUT *in, int size) {
    assert(count == 1 && size == sizeof(INPUT));
    assert(sent_n < sizeof(sent) / sizeof(sent[0]));
    sent[sent_n++] = (SentKey){
        .vk = in->ki.wVk,
        .flags = in->ki.dwFlags,
        .extra = in->ki.dwExtraInfo,
    };
    if (in->ki.dwFlags & KEYEVENTF_KEYUP) { assert(held); held--; }
    else held++;
    return 1;
}
static LRESULT fake_next(HHOOK h, int code, WPARAM wp, LPARAM lp) {
    (void)h; (void)code; (void)wp; (void)lp;
    return 0;
}
static HWND fake_panel_hwnd;
static HWND fake_fg_hwnd;
static HWND fake_fg(void) {
    return fake_fg_hwnd;
}
#define SendInput fake_send
#define GetAsyncKeyState fake_state
#define CallNextHookEx fake_next
#define GetForegroundWindow fake_fg
#include "../libs/switchblade_host/win/keys_win.c"

static uint64_t last_kind;
static int64_t last;
static size_t post_n;
uint64_t blood_ui_post_event(uint64_t h, uint64_t k, uint64_t m, int64_t a, int64_t b) {
    (void)h; (void)m; (void)b;
    last_kind = k;
    last = a;
    post_n++;
    return 1;
}

static size_t rec_win_n;
static uint32_t rec_win_last;
static size_t rec_key_n;
static uint32_t rec_key_vk;
static uint32_t rec_key_mods;
static uint32_t rec_key_down;
static uint32_t rec_key_repeat;
static uint64_t rec_active_last;

void *ui_win_hwnd_for_host(uint64_t h) {
    return h != 0u ? (void *)fake_panel_hwnd : NULL;
}
uint64_t blood_win_set_recorder_active(uint64_t h, uint64_t enabled) {
    if (h == 0u || !fake_panel_hwnd) return 0u;
    rec_active_last = enabled;
    return 1u;
}
uint64_t blood_win_post_recorder_win(uint64_t h, uint32_t is_held) {
    (void)h;
    rec_win_last = is_held;
    rec_win_n++;
    return 1u;
}
uint64_t blood_win_post_recorder_key(uint64_t h, uint32_t vk, uint32_t scan, uint32_t extended,
                                     uint32_t mods, uint32_t down, uint32_t repeat) {
    (void)h; (void)scan; (void)extended;
    rec_key_vk = vk;
    rec_key_mods = mods;
    rec_key_down = down;
    rec_key_repeat = repeat;
    rec_key_n++;
    return 1u;
}

static LRESULT press_ex(WORD key, WPARAM event, DWORD flags, ULONG_PTR extra) {
    KBDLLHOOKSTRUCT k = { .vkCode = key, .flags = flags, .dwExtraInfo = extra };
    return hk_proc(HC_ACTION, event, (LPARAM)&k);
}

static LRESULT press(WORD key, WPARAM event, DWORD flags) {
    return press_ex(key, event, flags, 0);
}

static void assert_all_tagged(void) {
    for (size_t i = 0; i < sent_n; i++) {
        assert(sent[i].extra == SB_HK_INJECT_TAG);
    }
}

static void assert_no_hyper_mods(void) {
    assert(count_sent(VK_LCONTROL, false) == 0 && count_sent(VK_LCONTROL, true) == 0);
    assert(count_sent(VK_LMENU, false) == 0 && count_sent(VK_LMENU, true) == 0);
    assert(count_sent(VK_LWIN, false) == 0 && count_sent(VK_LWIN, true) == 0);
    assert(count_sent(VK_LSHIFT, false) == 0 && count_sent(VK_LSHIFT, true) == 0);
}

int main(void) {
    g_hk_host = 1;
    g_hk_hyper_on = true;
    g_hk_hyper_shift = 0;
    g_hk_hyper_quick = SB_HK_QUICK_ESCAPE;

    // 1. Injected input and our own injection tag pass through untouched.
    reset_sent();
    assert(!press(VK_CAPITAL, WM_KEYDOWN, LLKHF_INJECTED) && held == 0 && sent_n == 0);
    assert(!press_ex(VK_CAPITAL, WM_KEYDOWN, 0, SB_HK_INJECT_TAG) && held == 0 && sent_n == 0);
    assert(!press_ex(UI_WIN_MASK_VK, WM_SYSKEYDOWN, LLKHF_ALTDOWN, SB_HK_INJECT_TAG) && held == 0 && sent_n == 0);
    assert(!press_ex(UI_WIN_MASK_VK, WM_SYSKEYUP, LLKHF_ALTDOWN | LLKHF_INJECTED, SB_HK_INJECT_TAG) && held == 0 && sent_n == 0);

    // 2. Quick tap defers modifier injection: zero Ctrl+Alt+Win(+Shift) emitted (no Office key).
    for (uint32_t shift = 0; shift <= 1; shift++) {
        g_hk_hyper_shift = shift;
        reset_sent();
        assert(press(VK_CAPITAL, WM_KEYDOWN, 0) && held == 0 && sent_n == 0);
        assert(press(VK_CAPITAL, WM_KEYDOWN, 0) && held == 0 && sent_n == 0);
        assert(press(VK_CAPITAL, WM_KEYUP, 0) && held == 0);
        assert_no_hyper_mods();
        assert(count_sent(SB_HK_MASK_VK, false) == 0);
        assert(sent_n == 2 && sent[0].vk == VK_ESCAPE && !(sent[0].flags & KEYEVENTF_KEYUP));
        assert(sent[1].vk == VK_ESCAPE && (sent[1].flags & KEYEVENTF_KEYUP));
        assert_all_tagged();
    }

    // 3. Pressing only a modifier while holding Hyperkey still does not inject Ctrl+Alt+Win.
    g_hk_hyper_shift = 0;
    reset_sent();
    assert(press(VK_CAPITAL, WM_KEYDOWN, 0) && sent_n == 0);
    assert(!press(VK_LSHIFT, WM_KEYDOWN, 0) && held == 0 && sent_n == 0);
    assert(!press(VK_LSHIFT, WM_KEYUP, 0) && held == 0 && sent_n == 0);
    assert(press(VK_CAPITAL, WM_KEYUP, 0) && held == 0);
    assert_no_hyper_mods();

    // 4. Chord injection happens on the first non-modifier key; VK_LWIN carries KEYEVENTF_EXTENDEDKEY.
    g_hk_hyper_shift = 1;
    reset_sent();
    assert(press(VK_CAPITAL, WM_KEYDOWN, 0) && held == 0 && sent_n == 0);
    assert(!press('T', WM_KEYDOWN, 0) && held == 4);
    assert(press(VK_CAPITAL, WM_KEYDOWN, 0) && held == 4 && sent_n == 4);
    assert(press(VK_CAPITAL, WM_KEYUP, 0) && held == 0);
    assert(count_sent(VK_ESCAPE, false) == 0);
    assert(count_sent(SB_HK_MASK_VK, false) == 0);
    assert(count_sent(VK_LCONTROL, false) == 1 && count_sent(VK_LCONTROL, true) == 1);
    assert(count_sent(VK_LMENU, false) == 1 && count_sent(VK_LMENU, true) == 1);
    assert(count_sent(VK_LWIN, false) == 1 && count_sent(VK_LWIN, true) == 1);
    assert(count_sent(VK_LSHIFT, false) == 1 && count_sent(VK_LSHIFT, true) == 1);
    for (size_t i = 0; i < sent_n; i++) {
        bool ext = (sent[i].flags & KEYEVENTF_EXTENDEDKEY) != 0u;
        assert(ext == (sent[i].vk == VK_LWIN));
    }
    assert_all_tagged();

    // 5. Extended key flag also applies to VK_RWIN, VK_RMENU, and VK_RCONTROL.
    reset_sent();
    const WORD ext_vks[] = { VK_LWIN, VK_RWIN, VK_RMENU, VK_RCONTROL };
    for (size_t i = 0; i < sizeof(ext_vks) / sizeof(ext_vks[0]); i++) {
        hk_send(ext_vks[i], false);
        hk_send(ext_vks[i], true);
    }
    assert(held == 0 && sent_n == 8);
    for (size_t i = 0; i < sent_n; i++) {
        assert((sent[i].flags & KEYEVENTF_EXTENDEDKEY) != 0u);
    }
    assert_all_tagged();

    // 6. Releasing injected Alt/Win without a consuming chord emits the mask key first.
    reset_sent();
    hk_ensure_mods(0);
    assert(held == 3);
    reset_sent();
    hk_release_mods(false);
    assert(held == 0 && sent_n == 5);
    assert(sent[0].vk == SB_HK_MASK_VK && !(sent[0].flags & KEYEVENTF_KEYUP));
    assert(sent[1].vk == SB_HK_MASK_VK && (sent[1].flags & KEYEVENTF_KEYUP));
    assert(sent[2].vk == VK_LWIN && (sent[2].flags & KEYEVENTF_KEYUP));
    assert(sent[3].vk == VK_LMENU && (sent[3].flags & KEYEVENTF_KEYUP));
    assert(sent[4].vk == VK_LCONTROL && (sent[4].flags & KEYEVENTF_KEYUP));
    assert_all_tagged();

    // 7. Opt-in Alt+Tab passes through when off, and masks Alt-up on commit and cancel when on.
    g_hk_hyper_shift = 0;
    last = 0;
    reset_sent();
    assert(!press(VK_TAB, WM_SYSKEYDOWN, LLKHF_ALTDOWN) && last == 0 && sent_n == 0);

    g_hk_cmd_tab_on = true;
    assert(press(VK_TAB, WM_SYSKEYDOWN, LLKHF_ALTDOWN) && last == SWITCHBLADE_MENU_CMD_TAB_NEXT);
    assert(press(VK_TAB, WM_SYSKEYUP, LLKHF_ALTDOWN));
    reset_sent();
    assert(!press(VK_LMENU, WM_SYSKEYUP, 0) && last == SWITCHBLADE_MENU_CMD_TAB_COMMIT);
    assert(held == 0 && sent_n == 2);
    assert(sent[0].vk == SB_HK_MASK_VK && !(sent[0].flags & KEYEVENTF_KEYUP));
    assert(sent[1].vk == SB_HK_MASK_VK && (sent[1].flags & KEYEVENTF_KEYUP));
    assert_all_tagged();

    assert(press(VK_TAB, WM_SYSKEYDOWN, LLKHF_ALTDOWN) && last == SWITCHBLADE_MENU_CMD_TAB_NEXT);
    reset_sent();
    assert(press(VK_ESCAPE, WM_SYSKEYDOWN, LLKHF_ALTDOWN) && last == SWITCHBLADE_MENU_CMD_TAB_CANCEL);
    assert(held == 0 && sent_n == 2);
    assert(sent[0].vk == SB_HK_MASK_VK && !(sent[0].flags & KEYEVENTF_KEYUP));
    assert(sent[1].vk == SB_HK_MASK_VK && (sent[1].flags & KEYEVENTF_KEYUP));
    assert_all_tagged();

    // Hyperkey+Alt+Tab is treated as a Hyperkey chord, not hijacked by the Alt+Tab switcher.
    last = 0;
    reset_sent();
    assert(press(VK_CAPITAL, WM_KEYDOWN, 0));
    assert(!press(VK_TAB, WM_SYSKEYDOWN, LLKHF_ALTDOWN) && last == 0 && held == 3);
    assert(press(VK_CAPITAL, WM_KEYUP, 0) && held == 0);

    // 8. Desktop switch (Win+L / Ctrl+Alt+Del / UAC) posts both resets and releases held modifiers.
    MSG msg;
    (void)PeekMessageW(&msg, NULL, 0u, 0u, PM_NOREMOVE);
    reset_sent();
    assert(press(VK_CAPITAL, WM_KEYDOWN, 0));
    assert(!press('T', WM_KEYDOWN, 0) && held == 3);
    h_cmd_tab_active = true;
    h_tab_down = true;
    h_copilot.f23_down = true;
    h_double_tap.slots[0].phase = SB_DT_WAIT_SECOND;
    h_recorder.lwin_down = true;
    rec_win_n = 0;

    hk_win_event_proc(NULL, EVENT_SYSTEM_FOREGROUND, NULL, 0, 0, 0, 0);
    assert(!PeekMessageW(&msg, NULL, SB_HK_MSG_RESET_HYPER, SB_HK_MSG_RESET_RECORDER, PM_REMOVE));

    hk_win_event_proc(NULL, EVENT_SYSTEM_DESKTOPSWITCH, NULL, 0, 0, 0, 0);
    bool got_hyper = false;
    bool got_cmd_tab = false;
    bool got_copilot = false;
    bool got_dt = false;
    bool got_rec = false;
    while (PeekMessageW(&msg, NULL, SB_HK_MSG_RESET_HYPER, SB_HK_MSG_RESET_RECORDER, PM_REMOVE)) {
        if (msg.message == SB_HK_MSG_RESET_HYPER) got_hyper = true;
        if (msg.message == SB_HK_MSG_RESET_CMD_TAB) got_cmd_tab = true;
        if (msg.message == SB_HK_MSG_RESET_COPILOT) got_copilot = true;
        if (msg.message == SB_HK_MSG_RESET_DOUBLE_TAP) got_dt = true;
        if (msg.message == SB_HK_MSG_RESET_RECORDER) got_rec = true;
        assert(hk_handle_msg(msg.message));
    }
    assert(got_hyper && got_cmd_tab && got_copilot && got_dt && got_rec);
    assert(held == 0 && h_mods_down == 0u);
    assert(!h_hyper_held && !h_hyper_chorded && !h_cmd_tab_active && !h_tab_down && !h_copilot.f23_down);
    assert(h_double_tap.slots[0].phase == SB_DT_IDLE);
    assert(!sb_win_recorder_has_pending(&h_recorder) && rec_win_n == 1 && rec_win_last == 0u);

    // 9. Opt-in Copilot key (Win+Shift+F23): off passes through; on swallows F23, masks Win,
    //    posts SWITCHBLADE_EV_HOTKEY on key-down, ignores repeats/injected, and lets Win/Shift up pass.
    fake_down[VK_LWIN] = true;
    fake_down[VK_LSHIFT] = true;
    reset_sent();
    post_n = 0;
    last_kind = 0;
    last = 0;
    assert(!press(VK_F23, WM_KEYDOWN, 0) && post_n == 0 && sent_n == 0);

    g_hk_copilot_on = true;
    assert(!press(VK_F23, WM_KEYDOWN, LLKHF_INJECTED) && post_n == 0 && sent_n == 0);
    assert(!press_ex(VK_F23, WM_KEYDOWN, 0, SB_HK_INJECT_TAG) && post_n == 0 && sent_n == 0);

    fake_down[VK_LCONTROL] = true;
    assert(!press(VK_F23, WM_KEYDOWN, 0) && post_n == 0 && sent_n == 0);
    fake_down[VK_LCONTROL] = false;

    assert(press(VK_F23, WM_KEYDOWN, 0));
    assert(post_n == 1 && last_kind == SWITCHBLADE_EV_HOTKEY && last == SB_HK_HOTKEY_TOGGLE);
    assert(held == 0 && sent_n == 2);
    assert(sent[0].vk == SB_HK_MASK_VK && !(sent[0].flags & KEYEVENTF_KEYUP));
    assert(sent[1].vk == SB_HK_MASK_VK && (sent[1].flags & KEYEVENTF_KEYUP));
    assert_all_tagged();

    assert(press(VK_F23, WM_KEYDOWN, 0) && post_n == 1 && sent_n == 2);
    assert(press(VK_F23, WM_KEYUP, 0) && post_n == 1 && sent_n == 2);
    fake_down[VK_LSHIFT] = false;
    assert(!press(VK_LSHIFT, WM_KEYUP, 0));
    fake_down[VK_LWIN] = false;
    assert(!press(VK_LWIN, WM_KEYUP, 0));

    // 10. Opt-in double-tap modifier summon: never swallows, fires on second release,
    //     cancels on chords, mouse-down, and injected events.
    g_hk_copilot_on = false;
    sb_double_tap_map_clear(&g_hk_double_tap_map);
    assert(sb_double_tap_map_bind(&g_hk_double_tap_map, SB_DT_SUMMON_ID, SB_WIN_MOD_CMD));
    assert(sb_double_tap_map_bind(&g_hk_double_tap_map, 100u, SB_WIN_MOD_SHIFT));
    hk_reset_double_tap();
    post_n = 0;
    last_kind = 0;
    last = 0;
    assert(!press(VK_LCONTROL, WM_KEYDOWN, 0) && post_n == 0);
    assert(!press(VK_LCONTROL, WM_KEYUP, 0) && post_n == 0);
    assert(!press(VK_LCONTROL, WM_KEYDOWN, 0) && post_n == 0);
    assert(!press(VK_LCONTROL, WM_KEYUP, 0) && post_n == 1);
    assert(last_kind == SWITCHBLADE_EV_HOTKEY && last == SB_HK_HOTKEY_TOGGLE);

    // Ctrl+C followed by a bare Ctrl tap does not fire.
    post_n = 0;
    assert(!press(VK_LCONTROL, WM_KEYDOWN, 0));
    assert(!press('C', WM_KEYDOWN, 0));
    assert(!press('C', WM_KEYUP, 0));
    assert(!press(VK_LCONTROL, WM_KEYUP, 0));
    assert(!press(VK_LCONTROL, WM_KEYDOWN, 0));
    assert(!press(VK_LCONTROL, WM_KEYUP, 0) && post_n == 0);

    // Mouse-down between taps cancels.
    assert(!hk_mouse_proc(HC_ACTION, WM_LBUTTONDOWN, 0));
    assert(!press(VK_LCONTROL, WM_KEYDOWN, 0));
    assert(!press(VK_LCONTROL, WM_KEYUP, 0) && post_n == 0);

    // Injected event between taps cancels.
    assert(!press(VK_LCONTROL, WM_KEYDOWN, LLKHF_INJECTED));
    assert(!press(VK_LCONTROL, WM_KEYDOWN, 0));
    assert(!press(VK_LCONTROL, WM_KEYUP, 0) && post_n == 0);

    // Custom double-tap hotkey (Shift -> 100) fires its own id alongside summon (Ctrl -> 1).
    post_n = 0;
    assert(!press(VK_LSHIFT, WM_KEYDOWN, 0) && post_n == 0);
    assert(!press(VK_LSHIFT, WM_KEYUP, 0) && post_n == 0);
    assert(!press(VK_LSHIFT, WM_KEYDOWN, 0) && post_n == 0);
    assert(!press(VK_LSHIFT, WM_KEYUP, 0) && post_n == 1);
    assert(last_kind == SWITCHBLADE_EV_HOTKEY && last == 100);
    assert(switchblade_mac_set_double_tap_hotkey(1u, 101u, SB_WIN_MOD_CMD) == 0u);
    assert(switchblade_mac_set_double_tap_hotkey(1u, 101u, SB_WIN_MOD_CTRL) == 0u);

    // 11. Hotkey recorder captures Win and Win+<key> only while active and panel is foreground.
    fake_panel_hwnd = NULL;
    assert(switchblade_mac_set_hotkey_recorder(0u, 1u) == 0u);
    assert(switchblade_mac_set_hotkey_recorder(1u, 1u) == 0u);
    assert(switchblade_mac_set_hotkey_recorder(1u, 0u) == 0u);

    fake_panel_hwnd = (HWND)(uintptr_t)0x1234u;
    fake_fg_hwnd = fake_panel_hwnd;
    g_hk_recorder_on = true;
    g_hk_recorder_hwnd = fake_panel_hwnd;
    rec_win_n = 0;
    rec_key_n = 0;
    post_n = 0;

    // Global double-tap is suppressed while the recorder is focused (recorder tracks it itself).
    assert(!press(VK_LCONTROL, WM_KEYDOWN, 0));
    assert(!press(VK_LCONTROL, WM_KEYUP, 0));
    assert(!press(VK_LCONTROL, WM_KEYDOWN, 0));
    assert(!press(VK_LCONTROL, WM_KEYUP, 0) && post_n == 0);

    // Injected Win is ignored; physical LWin + Shift + K is swallowed and posted with Win+Shift.
    assert(!press(VK_LWIN, WM_KEYDOWN, LLKHF_INJECTED) && rec_win_n == 0);
    assert(press(VK_LWIN, WM_KEYDOWN, 0) && rec_win_n == 1 && rec_win_last == 1u);
    assert(!press(VK_LSHIFT, WM_KEYDOWN, 0));
    fake_down[VK_LSHIFT] = true;
    assert(press('K', WM_KEYDOWN, 0) && rec_key_n == 1 && rec_key_vk == 'K'
           && rec_key_mods == (SB_WIN_MOD_CTRL | SB_WIN_MOD_SHIFT)
           && rec_key_down == 1u && rec_key_repeat == 0u);
    assert(press('K', WM_KEYUP, 0) && rec_key_n == 2 && rec_key_down == 0u);
    fake_down[VK_LSHIFT] = false;
    assert(!press(VK_LSHIFT, WM_KEYUP, 0));

    // Plain Win+L passes through; LWin up clears Win; bare Escape passes through.
    assert(!press('L', WM_KEYDOWN, 0) && rec_key_n == 2);
    assert(press(VK_LWIN, WM_KEYUP, 0) && rec_win_n == 2 && rec_win_last == 0u);
    assert(!press(VK_ESCAPE, WM_KEYDOWN, 0));

    // Focus loss while LWin is held clears Win, lets other app's key through, and drains LWin up.
    assert(press(VK_LWIN, WM_KEYDOWN, 0) && rec_win_n == 3 && rec_win_last == 1u);
    fake_fg_hwnd = (HWND)(uintptr_t)0x5678u;
    assert(!press('A', WM_KEYDOWN, 0) && rec_win_n == 4 && rec_win_last == 0u);
    assert(press(VK_LWIN, WM_KEYUP, 0) && !sb_win_recorder_has_pending(&h_recorder));
    assert(!press(VK_LWIN, WM_KEYDOWN, 0));

    // Deactivate message while LWin is held clears Win and drains its orphaned key-up.
    fake_fg_hwnd = fake_panel_hwnd;
    assert(press(VK_LWIN, WM_KEYDOWN, 0) && rec_win_last == 1u);
    g_hk_recorder_on = false;
    assert(hk_handle_msg(SB_HK_MSG_DEACTIVATE_RECORDER));
    assert(!sb_win_recorder_win_held(&h_recorder) && rec_win_last == 0u);
    assert(press(VK_LWIN, WM_KEYUP, 0) && !sb_win_recorder_has_pending(&h_recorder));

    // Disabling with a live HWND clears shell recorder state and returns 1.
    g_hk_hyper_on = false;
    g_hk_cmd_tab_on = false;
    sb_double_tap_map_clear(&g_hk_double_tap_map);
    g_hk_recorder_on = true;
    rec_active_last = 1u;
    assert(switchblade_mac_set_hotkey_recorder(1u, 0u) == 1u);
    assert(!g_hk_recorder_on && g_hk_recorder_hwnd == NULL && rec_active_last == 0u);

    // 12. User-confirmed hotkey overrides (#1619): Win+V, Win+N, Alt mask, Ctrl no-mask, repeat,
    // key-up swallow, injected ignore, recorder skip, desktop-switch reset, and unbind.
    g_hk_host = 1u;
    sb_win_override_map_clear(&g_hk_overrides);
    sb_win_override_reset(&h_override);
    assert(blood_win_set_override_hotkey(0u, 100u, 'V', SB_WIN_MOD_CTRL) == 0u);
    assert(blood_win_set_override_hotkey(1u, 100u, 'L', SB_WIN_MOD_CTRL) == 0u);
    assert(blood_win_set_override_hotkey(1u, 100u, VK_TAB, SB_WIN_MOD_ALT) == 0u);
    assert(blood_win_set_override_hotkey(1u, 999u, 0u, 0u) == 0u);
    fake_panel_hwnd = NULL;
    assert(blood_win_set_override_hotkey(1u, 100u, 'V', SB_WIN_MOD_CTRL) == 0u);
    fake_panel_hwnd = (HWND)(uintptr_t)0x1234u;

    assert(sb_win_override_map_bind(&g_hk_overrides, 100u, 'V', SB_WIN_MOD_CTRL));
    assert(sb_win_override_map_bind(&g_hk_overrides, 101u, 'K', SB_WIN_MOD_CMD | SB_WIN_MOD_SHIFT));
    reset_sent();
    post_n = 0;
    fake_down[VK_LWIN] = true;
    // Injected Win+V and tagged Win+V are ignored.
    assert(!press_ex('V', WM_KEYDOWN, LLKHF_INJECTED, 0) && post_n == 0 && sent_n == 0);
    assert(!press_ex('V', WM_KEYDOWN, 0, SB_HK_INJECT_TAG) && post_n == 0 && sent_n == 0);
    // Physical Win+V swallows, sends 0xE8 mask down+up, and posts SWITCHBLADE_EV_HOTKEY(100).
    assert(press('V', WM_KEYDOWN, 0));
    assert(post_n == 1 && last_kind == SWITCHBLADE_EV_HOTKEY && last == 100);
    assert(count_sent(UI_WIN_MASK_VK, false) == 1 && count_sent(UI_WIN_MASK_VK, true) == 1 && held == 0);
    assert(sent[0].extra == SB_HK_INJECT_TAG && sent[1].extra == SB_HK_INJECT_TAG);
    // Repeat is swallowed without re-firing or re-masking.
    assert(press('V', WM_KEYDOWN, 0) && post_n == 1 && sent_n == 2);
    // Win lifts first; matching V key-up is still swallowed.
    fake_down[VK_LWIN] = false;
    assert(press('V', WM_KEYUP, 0) && post_n == 1 && !sb_win_override_has_pending(&h_override));

    // Ctrl+Shift+K swallows and fires without injecting a mask key.
    reset_sent();
    fake_down[VK_LCONTROL] = true;
    fake_down[VK_LSHIFT] = true;
    assert(press('K', WM_KEYDOWN, 0) && post_n == 2 && last == 101 && sent_n == 0);
    assert(hk_handle_msg(SB_HK_MSG_RESET_OVERRIDE) && !sb_win_override_has_pending(&h_override));
    assert(!press('K', WM_KEYUP, 0));
    // Recorder active skips overrides.
    g_hk_recorder_on = true;
    g_hk_recorder_hwnd = fake_panel_hwnd;
    fake_fg_hwnd = fake_panel_hwnd;
    assert(!press('K', WM_KEYDOWN, 0) && post_n == 2);
    g_hk_recorder_on = false;
    g_hk_recorder_hwnd = NULL;
    fake_down[VK_LCONTROL] = false;
    fake_down[VK_LSHIFT] = false;
    // Unbind of the last slot removes it cleanly without installing a hook.
    assert(sb_win_override_map_unbind(&g_hk_overrides, 101u));
    assert(blood_win_set_override_hotkey(1u, 100u, 0u, 0u) == 1u);
    assert(g_hk_overrides.count == 0u);
    assert(sb_win_override_map_bind(&g_hk_overrides, 101u, 'K', SB_WIN_MOD_CMD | SB_WIN_MOD_SHIFT));

    // 13. Shutdown clears enabled flags cleanly when no hook thread is running.
    g_hk_recorder_on = true;
    g_hk_recorder_hwnd = fake_panel_hwnd;
    switchblade_win_keys_shutdown();
    assert(!g_hk_hyper_on && !g_hk_cmd_tab_on && !g_hk_copilot_on && !g_hk_recorder_on
           && g_hk_recorder_hwnd == NULL && sb_double_tap_map_mask(&g_hk_double_tap_map) == 0u
           && g_hk_overrides.count == 0u);

    // 14. Right Shift (key 3) works as Hyperkey while Left Shift stays a normal Shift key.
    assert(switchblade_mac_hyperkey_set(1u, 3u << SB_HK_KEY_OFFSET, NULL, 0u, NULL, 0u, NULL, 0u) == 0u);
    assert(g_hk_hyper_key == 3u && hk_hyper_vk(g_hk_hyper_key) == VK_RSHIFT && !g_hk_hyper_on);
    g_hk_hyper_on = true;
    g_hk_hyper_quick = SB_HK_QUICK_ESCAPE;
    g_hk_hyper_shift = 0u;
    reset_sent();
    assert(!press(VK_LSHIFT, WM_KEYDOWN, 0) && held == 0 && sent_n == 0);
    assert(!press(VK_LSHIFT, WM_KEYUP, 0) && held == 0 && sent_n == 0);
    // Orphan Right Shift key-up (held before enabling) passes through so Shift cannot stick.
    assert(!press(VK_RSHIFT, WM_KEYUP, 0) && held == 0 && sent_n == 0);
    // Quick tap swallows Right Shift and sends Escape without injecting Hyper modifiers.
    assert(press(VK_RSHIFT, WM_KEYDOWN, 0) && held == 0 && sent_n == 0);
    assert(press(VK_RSHIFT, WM_KEYUP, 0) && held == 0);
    assert_no_hyper_mods();
    assert(count_sent(VK_ESCAPE, false) == 1 && count_sent(VK_ESCAPE, true) == 1);
    // Chord with shift = 0 injects Ctrl+Alt+Win only (no Shift).
    reset_sent();
    assert(press(VK_RSHIFT, WM_KEYDOWN, 0) && held == 0);
    assert(!press('T', WM_KEYDOWN, 0) && held == 3);
    assert(count_sent(VK_LSHIFT, false) == 0);
    assert(press(VK_RSHIFT, WM_KEYUP, 0) && held == 0);
    assert(count_sent(VK_LSHIFT, true) == 0);
    // Chord with shift = 1 injects and releases VK_LSHIFT alongside Ctrl+Alt+Win.
    g_hk_hyper_shift = 1u;
    reset_sent();
    assert(press(VK_RSHIFT, WM_KEYDOWN, 0) && held == 0);
    assert(!press('T', WM_KEYDOWN, 0) && held == 4);
    assert(press(VK_RSHIFT, WM_KEYUP, 0) && held == 0);
    assert(count_sent(VK_LSHIFT, false) == 1 && count_sent(VK_LSHIFT, true) == 1);
    // Physically held Left Shift is neither duplicated nor released when Right Shift lifts.
    fake_down[VK_LSHIFT] = true;
    reset_sent();
    assert(press(VK_RSHIFT, WM_KEYDOWN, 0) && held == 0);
    assert(!press('T', WM_KEYDOWN, 0) && held == 3);
    assert(press(VK_RSHIFT, WM_KEYUP, 0) && held == 0);
    assert(count_sent(VK_LSHIFT, false) == 0 && count_sent(VK_LSHIFT, true) == 0);
    fake_down[VK_LSHIFT] = false;
    assert_all_tagged();
    g_hk_hyper_on = false;
    g_hk_hyper_key = 0u;

    // 15. Left Ctrl (4), Left Alt (7), Left Shift (8), and synced aliases (5, 6) decode cleanly in bits 4-7
    // without bleeding into quick-press bits 2-3.
    const struct { uint32_t key; WORD vk; } extra_keys[] = {
        { 4u, VK_LCONTROL }, { 5u, VK_RCONTROL }, { 6u, VK_LCONTROL }, { 7u, VK_LMENU }, { 8u, VK_LSHIFT },
    };
    for (size_t i = 0; i < sizeof(extra_keys) / sizeof(extra_keys[0]); i++) {
        uint64_t cfg = (uint64_t)(extra_keys[i].key << SB_HK_KEY_OFFSET) | SWITCHBLADE_HYPERKEY_QUICK_ESCAPE;
        assert(switchblade_mac_hyperkey_set(1u, cfg, NULL, 0u, NULL, 0u, NULL, 0u) == 0u);
        assert(g_hk_hyper_key == extra_keys[i].key && g_hk_hyper_quick == SB_HK_QUICK_ESCAPE);
        assert(hk_hyper_vk(g_hk_hyper_key) == extra_keys[i].vk && !g_hk_hyper_on);
    }
    // Left Ctrl (key 4) chord injects synthetic VK_LCONTROL/VK_LMENU/VK_LWIN and releases them on key-up.
    g_hk_hyper_on = true;
    g_hk_hyper_key = 4u;
    g_hk_hyper_shift = 0u;
    reset_sent();
    assert(press(VK_LCONTROL, WM_KEYDOWN, 0) && held == 0 && sent_n == 0);
    assert(!press('T', WM_KEYDOWN, 0) && held == 3);
    assert(count_sent(VK_LCONTROL, false) == 1 && count_sent(VK_LMENU, false) == 1 && count_sent(VK_LWIN, false) == 1);
    assert(press(VK_LCONTROL, WM_KEYUP, 0) && held == 0);
    assert(count_sent(VK_LCONTROL, true) == 1 && count_sent(VK_LMENU, true) == 1 && count_sent(VK_LWIN, true) == 1);
    assert_all_tagged();
    g_hk_hyper_on = false;
    g_hk_hyper_key = 0u;

    puts("PASS: Hyperkey deferred tap, chords, extended keys, mask key, Alt+Tab, Copilot key, double-tap, recorder, desktop-switch reset, and shutdown");
}
