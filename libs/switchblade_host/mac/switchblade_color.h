// Exact IEC 61966-2-1 & CSS Color 4 linear sRGB -> Display P3 helpers for Switchblade's macOS host.
#pragma once
#include <math.h>
#include <stdint.h>

static inline float switchblade_srgb_u8_to_lin(uint8_t c) {
    float v = (float)c / 255.0f;
    return (v <= 0.04045f) ? (v / 12.92f) : powf((v + 0.055f) / 1.055f, 2.4f);
}

static inline float switchblade_lin_to_srgb(float x) {
    if (x <= 0.0f) return 0.0f;
    if (x >= 1.0f) return 1.0f;
    return (x <= 0.0031308f) ? (12.92f * x) : (1.055f * powf(x, 1.0f / 2.4f) - 0.055f);
}

static inline void switchblade_srgb_u8_to_p3_lin(uint8_t r, uint8_t g, uint8_t b, float *pr, float *pg, float *pb) {
    float sr = switchblade_srgb_u8_to_lin(r);
    float sg = switchblade_srgb_u8_to_lin(g);
    float sb = switchblade_srgb_u8_to_lin(b);
    *pr = 0.8224620f * sr + 0.1775380f * sg;
    *pg = 0.0331942f * sr + 0.9668058f * sg;
    *pb = 0.0170826f * sr + 0.0723974f * sg + 0.9105199f * sb;
}
