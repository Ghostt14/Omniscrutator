// Internal shared declarations for Switchblade Linux icon atlas and rasterizers (libs/gui2/linux/icon_linux*.c).
// Non-inline internal symbols use the sb_icon_* prefix to keep the public ABI namespace clean.
#pragma once

#include <cairo/cairo.h>
#include <stdbool.h>
#include <stdint.h>

#define ICON_MAX_FILE_BYTES (8LL * 1024LL * 1024LL)

static inline uint64_t sb_icon_fnv1a_bytes(const uint8_t *p, uint32_t n) {
    uint64_t h = 14695981039346656037uLL;
    for (uint32_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211uLL;
    }
    return h;
}

// icon_linux_render.c
void sb_icon_cairo_rrect(cairo_t *cr, double x, double y, double w, double h, double r);
void sb_icon_draw_sf_symbol(cairo_t *cr, const char *name, uint32_t px_w, uint32_t px_h, uint8_t weight);
void sb_icon_draw_app_tile(cairo_t *cr, const char *path, uint32_t px_w, uint32_t px_h);
bool sb_icon_try_draw_svg_or_png(cairo_t *cr, const char *path, uint32_t px_w, uint32_t px_h);
bool sb_icon_draw_thumb_png_cover(cairo_t *cr, const char *path, uint32_t px_w, uint32_t px_h, double rad_px);
