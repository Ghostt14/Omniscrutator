// Compatibility shim bridging Switchblade's pinned libs/ui/ui_host_abi.h (48 functions)
// to the newer upstream Blood pkg/ui/win backend (D3D12 + DComp + DirectWrite + UIA),
// keeping libs/ui/ui_host_abi.h and the macOS/Linux hosts untouched.
#pragma once
#include "../../ui_host_abi.h"

#ifndef UI_WINDOW_LIGHT
#define UI_WINDOW_LIGHT           0x4000u
#endif
#ifndef UI_WINDOW_TABBED
#define UI_WINDOW_TABBED          0x8000u
#endif

#ifndef UI_CURSOR_DEFAULT
#define UI_CURSOR_DEFAULT         0u
#define UI_CURSOR_POINTER         1u
#define UI_CURSOR_TEXT            2u
#define UI_CURSOR_RESIZE_EW       3u
#define UI_CURSOR_RESIZE_NS       4u
#endif

#ifndef UI_OVERLAY_HIT_CAP
#define UI_OVERLAY_HIT_CAP        16384u
#endif

#ifndef UI_EV_KEY_UP
#define UI_EV_KEY_UP              18u
#endif
#ifndef UI_EV_REOPEN
#define UI_EV_REOPEN              19u
#endif
#ifndef UI_QUIT_APP
#define UI_QUIT_APP               1u
#endif

#ifndef UI_KEY_F1
#define UI_KEY_F1                 0xF704
#define UI_KEY_F2                 0xF705
#define UI_KEY_F3                 0xF706
#define UI_KEY_F4                 0xF707
#define UI_KEY_F5                 0xF708
#define UI_KEY_F6                 0xF709
#define UI_KEY_F7                 0xF70A
#define UI_KEY_F8                 0xF70B
#define UI_KEY_F9                 0xF70C
#define UI_KEY_F10                0xF70D
#define UI_KEY_F11                0xF70E
#define UI_KEY_F12                0xF70F
#endif
#ifndef UI_KEY_INSERT
#define UI_KEY_INSERT             0xF727
#endif

#ifndef UI_A11Y_ROLE_RADIO_BUTTON
#define UI_A11Y_ROLE_RADIO_BUTTON 12u
#define UI_A11Y_ROLE_IMAGE        13u
#endif
#ifndef UI_A11Y_FLAG_READ_ONLY
#define UI_A11Y_FLAG_READ_ONLY    32u
#endif

#ifndef UI_MOD_REPEAT
#define UI_MOD_REPEAT             16u
#endif
#ifndef UI_MOD_RIGHT_BUTTON
#define UI_MOD_RIGHT_BUTTON       32u
#endif
#ifndef UI_CLOSE_WRONG_THREAD
#define UI_CLOSE_WRONG_THREAD     1uLL
#endif

#ifndef UI_WHEEL_PHASE_NONE
#define UI_WHEEL_PHASE_NONE       0u
#define UI_WHEEL_PHASE_MAY_BEGIN  1u
#define UI_WHEEL_PHASE_BEGAN      2u
#define UI_WHEEL_PHASE_CHANGED    3u
#define UI_WHEEL_PHASE_STATIONARY 4u
#define UI_WHEEL_PHASE_ENDED      5u
#define UI_WHEEL_PHASE_CANCELLED  6u
#define UI_WHEEL_PHASE_SHIFT      16u
#define UI_WHEEL_MOMENTUM_SHIFT   19u
#define UI_WHEEL_PHASE_MASK       (0x7u << UI_WHEEL_PHASE_SHIFT)
#define UI_WHEEL_MOMENTUM_MASK    (0x7u << UI_WHEEL_MOMENTUM_SHIFT)
#define UI_WHEEL_PRECISE          (1u << 22)
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Extra upstream WindowHost prototypes defined by shell_win.c (not yet in pinned ui_host_abi.h).
uint64_t blood_ui_now_ns(void);
uint64_t blood_ui_adopt(uint64_t host);
uint64_t blood_ui_set_title(uint64_t host, const uint8_t *title_ptr, uint64_t title_len);
uint64_t blood_ui_set_theme(uint64_t host, uint64_t light);
uint64_t blood_ui_set_cursor(uint64_t host, uint32_t kind);
uint64_t blood_ui_set_overlay_hits(uint64_t host, const ClipRect *rects_ptr, uint64_t rects_len, uint64_t blocking_len);
void     blood_ui_wait(uint64_t wait_ms);
uint64_t blood_ui_watch_fd(uint64_t host, int32_t fd, uint32_t event_kind);
uint64_t blood_ui_rearm_fd(uint64_t watch);
uint64_t blood_ui_unwatch_fd(uint64_t watch);
uint64_t blood_ui_font_features(uint64_t host, uint64_t face, const uint8_t *features_ptr, uint64_t features_len);

#ifdef __cplusplus
}
#endif
