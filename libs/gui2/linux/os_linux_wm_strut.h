// Per-monitor EWMH _NET_WM_STRUT_PARTIAL / _NET_WM_STRUT work area math for X11.
// Pure C11 so wm_linux_test.c can test it without an X server.
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t v[12]; // EWMH _NET_WM_STRUT_PARTIAL cardinals
} OsLinX11Strut;

// Expand a legacy 4-cardinal _NET_WM_STRUT into a full-edge partial strut.
static inline bool os_lin_x11_strut_from_legacy(
    const uint32_t s4[4], int32_t root_w, int32_t root_h, OsLinX11Strut *out
) {
    if (!s4 || !out || root_w <= 0 || root_h <= 0) return false;
    if (s4[0] == 0u && s4[1] == 0u && s4[2] == 0u && s4[3] == 0u) return false;
    *out = (OsLinX11Strut){ .v = {
        s4[0], s4[1], s4[2], s4[3],
        0u, (uint32_t)(root_h - 1),
        0u, (uint32_t)(root_h - 1),
        0u, (uint32_t)(root_w - 1),
        0u, (uint32_t)(root_w - 1),
    } };
    return true;
}

static inline bool os_lin_x11_strut_nonzero(const OsLinX11Strut *s) {
    return s && (s->v[0] != 0u || s->v[1] != 0u || s->v[2] != 0u || s->v[3] != 0u);
}

// Compute the usable rect [x, y, w, h] of one monitor after subtracting EWMH partial struts
// measured from the root window edges [0, root_w) x [0, root_h). Start/end spans are inclusive.
// An edge is trimmed only when the strut boundary falls strictly inside the monitor so a panel
// on an adjacent or shorter monitor never wipes out a neighbor.
static inline void os_lin_x11_apply_struts(
    const int32_t mon[4], int32_t root_w, int32_t root_h,
    const OsLinX11Strut *struts, uint32_t nstruts, int32_t out[4]
) {
    const int64_t mx1 = mon[0];
    const int64_t my1 = mon[1];
    const int64_t mx2 = mx1 + mon[2];
    const int64_t my2 = my1 + mon[3];
    int64_t vx1 = mx1, vy1 = my1, vx2 = mx2, vy2 = my2;
    if (root_w > 0 && root_h > 0 && struts) {
        for (uint32_t i = 0; i < nstruts; i++) {
            const uint32_t *s = struts[i].v;
            if (s[0] > 0u) {
                int64_t edge = (int64_t)s[0], a = (int64_t)s[4], b = (int64_t)s[5];
                if (a <= b && a < my2 && b >= my1 && edge > mx1 && edge < mx2 && edge > vx1) vx1 = edge;
            }
            if (s[1] > 0u) {
                int64_t edge = (int64_t)root_w - (int64_t)s[1], a = (int64_t)s[6], b = (int64_t)s[7];
                if (a <= b && a < my2 && b >= my1 && edge > mx1 && edge < mx2 && edge < vx2) vx2 = edge;
            }
            if (s[2] > 0u) {
                int64_t edge = (int64_t)s[2], a = (int64_t)s[8], b = (int64_t)s[9];
                if (a <= b && a < mx2 && b >= mx1 && edge > my1 && edge < my2 && edge > vy1) vy1 = edge;
            }
            if (s[3] > 0u) {
                int64_t edge = (int64_t)root_h - (int64_t)s[3], a = (int64_t)s[10], b = (int64_t)s[11];
                if (a <= b && a < mx2 && b >= mx1 && edge > my1 && edge < my2 && edge < vy2) vy2 = edge;
            }
        }
    }
    if (vx2 <= vx1 || vy2 <= vy1) {
        out[0] = mon[0]; out[1] = mon[1]; out[2] = mon[2]; out[3] = mon[3];
        return;
    }
    out[0] = (int32_t)vx1;
    out[1] = (int32_t)vy1;
    out[2] = (int32_t)(vx2 - vx1);
    out[3] = (int32_t)(vy2 - vy1);
}
