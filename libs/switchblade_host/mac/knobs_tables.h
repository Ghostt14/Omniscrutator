// Tables and color math for the Glass Studio panel (knobs_mac.m): the slider rows, the tint
// swatches, the built-in theme grid, and the HSV helpers the color controls share.
#pragma once
#import <Cocoa/Cocoa.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include "switchblade_abi.h"
#include "switchblade_mac_util.h"

enum {
    KNOB_PRIMARY_COUNT = 5,
    KNOB_SLIDER_COUNT  = 12,
    KNOB_SWATCH_COUNT  = 7,
    KNOB_THEME_COUNT       = 5,
    KNOB_MAX_SAVED_PRESETS = 64,
    KNOB_CUSTOM_ID_BASE    = 4,
    KNOB_SAVED_ID_BASE     = 16,
};

typedef struct {
    const char *label;
    float min_v;
    float max_v;
    uint8_t fmt_kind; // 0=pct, 1=2dec, 2=3dec, 3=px, 4=4dec
    size_t offset;
} KnobRowSpec;

static const KnobRowSpec kKnobSpecs[KNOB_SLIDER_COUNT] = {
    { "Veil",           0.00f, 0.96f,  0, offsetof(SwitchbladeGlassKnobs, fill_alpha)     },
    { "Frost Blur",     0.00f, 1.00f,  0, offsetof(SwitchbladeGlassKnobs, backdrop_frost) },
    { "Glass Tint",     0.00f, 0.85f,  0, offsetof(SwitchbladeGlassKnobs, native_tint)    },
    { "Edge Rim",       0.00f, 0.30f,  0, offsetof(SwitchbladeGlassKnobs, rim_alpha)      },
    { "Edge Glow",      0.00f, 0.12f,  2, offsetof(SwitchbladeGlassKnobs, edge_glow)      },
    // Advanced shader fine-tune
    { "Liquid Glass",   0.00f, 1.00f,  0, offsetof(SwitchbladeGlassKnobs, glass_opacity)  },
    { "Drop Shadow",    0.00f, 0.90f,  0, offsetof(SwitchbladeGlassKnobs, shadow_opacity) },
    { "Edge Width",     2.00f, 28.0f,  3, offsetof(SwitchbladeGlassKnobs, edge_band_px)   },
    { "Rim Focus",      0.00f, 1.00f,  1, offsetof(SwitchbladeGlassKnobs, rim_focus)      },
    { "Inner Wash",     0.00f, 0.015f, 4, offsetof(SwitchbladeGlassKnobs, inner_wash)     },
    { "Pill Fill",      0.00f, 0.06f,  2, offsetof(SwitchbladeGlassKnobs, pill_fill)      },
    { "Pill Rim",       0.00f, 0.06f,  2, offsetof(SwitchbladeGlassKnobs, pill_rim)       },
};

// Low 10 bits of SwitchbladeGlassKnobs.preset_id carry the active preset ID (0..=1023).
// Bit 10 says the launcher is drawing its Light theme (GLASS_KNOBS_LIGHT_BIT in src/ui/glass.blood).
// Bit 11 is reserved for explicit theme.toml surface alpha on Linux (GLASS_KNOBS_SURFACE_ALPHA_BIT).
// Bits 14..16 are reserved for the Windows DWM backdrop.
#define KNOB_PRESET_ID_MASK        0x3FFu
#define KNOB_LIGHT_APPEARANCE_BIT 0x400u
// Bit 24 marks an explicit fill_rgb/rim_rgb so #000000 is distinct from unset 0 (GLASS_KNOBS_RGB_SET_BIT).
#define KNOB_RGB_SET_BIT          0x01000000u
#define KNOB_RGB_MASK             0x00FFFFFFu

static inline uint32_t knobs_pack_rgb(uint32_t rgb24) {
    return KNOB_RGB_SET_BIT | (rgb24 & KNOB_RGB_MASK);
}
static inline uint32_t knobs_unpack_rgb(uint32_t packed, uint32_t fallback) {
    return packed ? (packed & KNOB_RGB_MASK) : fallback;
}

// The built-in presets as the grid shows them, airiest to densest: name, preset ID, then the dot
// each wears in the Dark and in the Light theme (how the glass looks over a mid-gray desktop, and
// its hairline's color). They mirror GlassConfig.for_preset_in in src/glass.blood, and
// src/glass_tests.blood fails when a row here drifts from it.
typedef struct {
    const char *name;
    uint32_t preset_id;
    uint32_t dark_rgb;
    uint32_t dark_rim_rgb;
    uint32_t light_rgb;
    uint32_t light_rim_rgb;
} GlassThemeSpec;

static const GlassThemeSpec kGlassThemes[KNOB_THEME_COUNT] = {
    { "Mist", 10, 0x4A4A4Au, 0xF2F2F2u, 0xDBDBDBu, 0x202020u },
    { "Dusk", 1, 0x191919u, 0xF2F2F2u, 0xE5E5E5u, 0x202020u },
    { "Obsidian", 2, 0x131313u, 0xF8F8F8u, 0xEBEBEBu, 0x1C1C1Cu },
    { "Carbon", 3, 0x0E0E0Eu, 0xECECECu, 0xEFEFEFu, 0x242424u },
    { "Solid", 11, 0x0A0A0Au, 0xECECECu, 0xF4F4F4u, 0x282828u },
};

// Curated tint swatches: pure neutral plus subtle chromatic dark glass bases.
typedef struct {
    const char *name;
    uint32_t fill_rgb;
    uint32_t rim_rgb;
    uint32_t dot_rgb;
} TintSwatch;

static const TintSwatch kTintSwatches[KNOB_SWATCH_COUNT] = {
    { "Pure Neutral", 0x0E0E0Eu, 0xF2F2F2u, 0x3A3A3Cu },
    { "Warm Carbon",  0x18130Fu, 0xFCEEE0u, 0x6B4F38u },
    { "Graphite",     0x141417u, 0xECECF2u, 0x4A4A56u },
    { "Rose Smoke",   0x1C1016u, 0xFCE6F0u, 0x7D425Cu },
    { "Deep Moss",    0x0E1813u, 0xE4F7ECu, 0x35694Fu },
    { "Amber Bronze", 0x1B150Du, 0xFDF0D6u, 0x856430u },
    { "Midnight",     0x0E1420u, 0xE4EEFCu, 0x355180u },
};

static inline NSString *format_knob_value(float v, uint8_t fmt_kind) {
    static NSString *const kFmts[5] = { @"%.0f%%", @"%.2f", @"%.3f", @"%.1f px", @"%.4f" };
    float scaled = (fmt_kind == 0) ? (v * 100.0f) : v;
    return [NSString stringWithFormat:kFmts[fmt_kind < 5 ? fmt_kind : 4], scaled];
}

static inline float get_knob_field(const SwitchbladeGlassKnobs *k, int idx) {
    return (idx >= 0 && idx < KNOB_SLIDER_COUNT) ? *(const float *)((const char *)k + kKnobSpecs[idx].offset) : 0.0f;
}

static inline void set_knob_field(SwitchbladeGlassKnobs *k, int idx, float v) {
    if (idx >= 0 && idx < KNOB_SLIDER_COUNT) *(float *)((char *)k + kKnobSpecs[idx].offset) = v;
}

static inline uint32_t hsv_to_rgb24(float h_deg, float sat, float val) {
    float h = fmodf(fmaxf(h_deg, 0.0f), 360.0f) / 60.0f;
    float s = fminf(fmaxf(sat, 0.0f), 1.0f);
    float v = fminf(fmaxf(val, 0.0f), 1.0f);
    int i = (int)floorf(h) % 6;
    float f = h - floorf(h);
    float p = v * (1.0f - s);
    float q = v * (1.0f - s * f);
    float t = v * (1.0f - s * (1.0f - f));
    float r = v, g = t, b = p;
    switch (i) {
        case 0: r = v; g = t; b = p; break;
        case 1: r = q; g = v; b = p; break;
        case 2: r = p; g = v; b = t; break;
        case 3: r = p; g = q; b = v; break;
        case 4: r = t; g = p; b = v; break;
        default: r = v; g = p; b = q; break;
    }
    uint32_t r8 = (uint32_t)lroundf(fminf(fmaxf(r * 255.0f, 0.0f), 255.0f));
    uint32_t g8 = (uint32_t)lroundf(fminf(fmaxf(g * 255.0f, 0.0f), 255.0f));
    uint32_t b8 = (uint32_t)lroundf(fminf(fmaxf(b * 255.0f, 0.0f), 255.0f));
    return (r8 << 16) | (g8 << 8) | b8;
}

static inline void rgb24_to_hsv(uint32_t rgb, float *out_h, float *out_s, float *out_v) {
    float r = (float)((rgb >> 16) & 0xFFu) / 255.0f;
    float g = (float)((rgb >> 8) & 0xFFu) / 255.0f;
    float b = (float)(rgb & 0xFFu) / 255.0f;
    float mx = fmaxf(r, fmaxf(g, b));
    float mn = fminf(r, fminf(g, b));
    float d = mx - mn;
    float h = *out_h;
    if (d > 0.001f) {
        if (mx == r) h = 60.0f * fmodf((g - b) / d + 6.0f, 6.0f);
        else if (mx == g) h = 60.0f * ((b - r) / d + 2.0f);
        else h = 60.0f * ((r - g) / d + 4.0f);
    }
    *out_h = h;
    *out_s = (mx > 0.001f) ? (d / mx) : 0.0f;
    *out_v = mx;
}

// The Base Tone range: near-black to white. Glass at or above kLightGlassTone is light glass (the
// app draws dark ink on it), which wants a whisper of tint and a dark rim, where dark glass takes a
// rich tint and a bright rim in the tint's hue.
static const float kToneMin = 0.02f;
static const float kToneMax = 1.0f;
static const float kLightGlassTone = 0.74f;
// How much of the Color Tint slider reaches the fill's saturation, on dark and on light glass.
static inline float glass_tint_gain(float tone) { return tone >= kLightGlassTone ? 0.10f : 0.72f; }

// The Base Tone slider runs 0..1 on a 2.4 gamma, so the dark tones most glass lives in get the
// first half of its travel.
static inline float tone_from_slider(float t) {
    return kToneMin + (kToneMax - kToneMin) * powf(fminf(fmaxf(t, 0.0f), 1.0f), 2.4f);
}
static inline float tone_to_slider(float tone) {
    return powf(fminf(fmaxf((tone - kToneMin) / (kToneMax - kToneMin), 0.0f), 1.0f), 1.0f / 2.4f);
}

// The fill and rim of a glass of hue `hue`, tint strength `sat` (0..1) and base tone `tone`.
static inline void glass_colors_from_hsv(float hue, float sat, float tone, uint32_t *fill, uint32_t *rim) {
    bool light = tone >= kLightGlassTone;
    if (sat < 0.015f) {
        // Pure zero-cast neutral monochrome.
        uint32_t g8 = (uint32_t)lroundf(tone * 255.0f);
        *fill = (g8 << 16) | (g8 << 8) | g8;
        *rim = light ? 0x2A2A2Au : 0xF2F2F2u;
    } else {
        *fill = hsv_to_rgb24(hue, sat * glass_tint_gain(tone), tone);
        *rim = light ? hsv_to_rgb24(hue, sat * 0.40f, 0.30f) : hsv_to_rgb24(hue, sat * 0.45f, 0.96f);
    }
}

static inline NSColor *nscolor_from_rgb24(uint32_t rgb) {
    CGFloat r = (CGFloat)((rgb >> 16) & 0xFFu) / 255.0;
    CGFloat g = (CGFloat)((rgb >> 8) & 0xFFu) / 255.0;
    CGFloat b = (CGFloat)(rgb & 0xFFu) / 255.0;
    return [NSColor colorWithSRGBRed:r green:g blue:b alpha:1.0];
}

static inline uint32_t rgb24_from_nscolor(NSColor *col) {
    uint8_t r8 = 0, g8 = 0, b8 = 0;
    if (!g2_nscolor_to_srgb_u8(col, &r8, &g8, &b8)) return 0x0E0E0Eu;
    return ((uint32_t)r8 << 16) | ((uint32_t)g8 << 8) | (uint32_t)b8;
}