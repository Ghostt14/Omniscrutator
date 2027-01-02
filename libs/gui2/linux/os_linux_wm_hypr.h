// Hyprland socket1 command formatting and [[BATCH]] reply validation.
// Kept standalone so unit tests can exercise it directly alongside os_linux_wm.c.
#pragma once

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef WM_OP_SET_FRAME
#define WM_OP_SET_FRAME 0u
#define WM_OP_EXIT_FS   1u
#define WM_OP_ENTER_FS  2u
#endif

static inline bool wm_hypr_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static inline const char *wm_hypr_find_bytes(const char *hay, size_t hlen,
                                             const char *needle, size_t nlen) {
    if (!hay || !needle || nlen == 0 || hlen < nlen) return NULL;
    for (size_t i = 0; i <= hlen - nlen; i++) {
        if (memcmp(hay + i, needle, nlen) == 0) return hay + i;
    }
    return NULL;
}

// Hyprland's socket1 joins [[BATCH]] replies with "\n\n\n" (src/ipc/s1/S1.cpp).
// Require every command's trimmed reply to be literally "ok".
static inline bool wm_hypr_reply_ok(const char *reply, size_t len, size_t expected_cmds) {
    if (!reply || len == 0 || expected_cmds == 0) return false;
    size_t pos = 0;
    size_t count = 0;
    for (;;) {
        const char *sep = wm_hypr_find_bytes(reply + pos, len - pos, "\n\n\n", 3u);
        size_t seg_end = sep ? (size_t)(sep - reply) : len;
        size_t a = pos;
        size_t b = seg_end;
        while (a < b && wm_hypr_is_space(reply[a])) a++;
        while (b > a && wm_hypr_is_space(reply[b - 1u])) b--;
        if (b - a != 2u || reply[a] != 'o' || reply[a + 1u] != 'k') return false;
        count++;
        if (!sep) break;
        pos = seg_end + 3u;
    }
    return count == expected_cmds;
}

// Hyprland's Lua config provider evaluates `dispatch <in>` as `return hl.dispatch(<in>)`
// (src/ipc/s1/Commands.cpp). Legacy commands fail luaL_loadstring before running, so they
// have no side effects and report `hl.dispatch(` in the syntax error and hint note.
static inline bool wm_hypr_reply_is_lua_mode(const char *reply, size_t len) {
    static const char marker[] = "hl.dispatch(";
    return wm_hypr_find_bytes(reply, len, marker, sizeof(marker) - 1u) != NULL;
}

// Format a [[BATCH]] request for either legacy hyprlang dispatchers or Hyprland's Lua
// dispatchers (verified against Hyprland v0.57.2 LuaBindingsDispatchers.cpp and
// LuaBindingsInternal.cpp). Only hex window addresses and integer coordinates are
// interpolated. Returns the number of batched commands, or 0 on invalid op or truncation.
static inline size_t wm_hypr_format_cmd(char *out, size_t cap, bool lua,
                                        uint64_t addr, int32_t x, int32_t y,
                                        int32_t w, int32_t h, uint64_t op) {
    if (!out || cap == 0) return 0;
    int n = 0;
    size_t expected = 0;
    if (op == WM_OP_SET_FRAME) {
        if (lua) {
            expected = 4u;
            // Clear maximized (1) and fullscreen (2) first; Hyprland refuses resize/move while
            // fullscreen. float uses parseToggleStr ("enable"/"on"), not "set" (which toggles).
            n = snprintf(out, cap,
                         "[[BATCH]]dispatch hl.dsp.window.fullscreen_state({ internal = 0, client = 0, action = \"set\", window = \"address:0x%" PRIx64 "\" })"
                         ";dispatch hl.dsp.window.float({ action = \"enable\", window = \"address:0x%" PRIx64 "\" })"
                         ";dispatch hl.dsp.window.resize({ x = %" PRId32 ", y = %" PRId32 ", relative = false, window = \"address:0x%" PRIx64 "\" })"
                         ";dispatch hl.dsp.window.move({ x = %" PRId32 ", y = %" PRId32 ", relative = false, window = \"address:0x%" PRIx64 "\" })",
                         addr, addr, w, h, addr, x, y, addr);
        } else {
            expected = 5u;
            // Legacy fullscreenstate targets the active window, so focus the target first.
            n = snprintf(out, cap,
                         "[[BATCH]]dispatch focuswindow address:0x%" PRIx64
                         ";dispatch fullscreenstate 0 0"
                         ";dispatch setfloating address:0x%" PRIx64
                         ";dispatch resizewindowpixel exact %" PRId32 " %" PRId32 ",address:0x%" PRIx64
                         ";dispatch movewindowpixel exact %" PRId32 " %" PRId32 ",address:0x%" PRIx64,
                         addr, addr, w, h, addr, x, y, addr);
        }
    } else if (op == WM_OP_EXIT_FS || op == WM_OP_ENTER_FS) {
        int fs_state = (op == WM_OP_ENTER_FS) ? 2 : 0;
        expected = 2u;
        if (lua) {
            // focus is hl.dsp.focus (not hl.dsp.window.focus) and warns when the target is missing.
            // fullscreen_state with action = "set" is idempotent and clears both FSMODE_MAXIMIZED (1)
            // and FSMODE_FULLSCREEN (2) when exiting to FSMODE_NONE (0).
            n = snprintf(out, cap,
                         "[[BATCH]]dispatch hl.dsp.focus({ window = \"address:0x%" PRIx64 "\" })"
                         ";dispatch hl.dsp.window.fullscreen_state({ internal = %d, client = %d, action = \"set\", window = \"address:0x%" PRIx64 "\" })",
                         addr, fs_state, fs_state, addr);
        } else {
            n = snprintf(out, cap,
                         "[[BATCH]]dispatch focuswindow address:0x%" PRIx64 ";dispatch fullscreenstate %d %d",
                         addr, fs_state, fs_state);
        }
    } else {
        return 0;
    }
    if (n <= 0 || (size_t)n >= cap) return 0;
    return expected;
}
