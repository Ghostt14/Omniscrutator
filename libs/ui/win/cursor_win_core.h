// Pure C23 hit-test helper for Windows I-beam cursors over committed
// UI_A11Y_ROLE_TEXT_FIELD nodes. No Win32 headers, so tests run on any host.
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

// Matches libs/ui/ui_host_abi.h (checked with static_assert in uia_win.c).
#define UI_WIN_CURSOR_ROLE_TEXT_FIELD 8u
#define UI_WIN_CURSOR_FLAG_DISABLED   8u

// Returns true when client-space pixel (client_x, client_y) falls inside the
// half-open logical rect [x, x + w) x [y, y + h) of an enabled text-field node,
// scaled by dpi_scale * ui_scale (each defaulting to 1.0 when non-positive or non-finite).
static inline bool ui_win_text_field_hit(
    uint8_t role, uint8_t flags,
    double x, double y, double w, double h,
    float dpi_scale, float ui_scale,
    double client_x, double client_y
) {
    if (role != UI_WIN_CURSOR_ROLE_TEXT_FIELD) return false;
    if ((flags & UI_WIN_CURSOR_FLAG_DISABLED) != 0u) return false;
    if (!isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h)) return false;
    if (w <= 0.0 || h <= 0.0) return false;
    if (!isfinite(client_x) || !isfinite(client_y)) return false;
    double ds = (isfinite(dpi_scale) && dpi_scale > 0.0f) ? (double)dpi_scale : 1.0;
    double us = (isfinite(ui_scale) && ui_scale > 0.0f) ? (double)ui_scale : 1.0;
    double es = ds * us;
    if (!isfinite(es) || es <= 0.0) return false;
    double lx = client_x / es;
    double ly = client_y / es;
    return lx >= x && lx < x + w && ly >= y && ly < y + h;
}
