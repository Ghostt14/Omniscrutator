#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NANOSVG_IMPLEMENTATION
#include "third_party/nanosvg.h"
#define NANOSVGRAST_IMPLEMENTATION
#include "third_party/nanosvgrast.h"

bool gui2_linux_rasterize_svg_rgba(const char *path, uint32_t px_w, uint32_t px_h, uint8_t *out_rgba) {
    if (!path || !out_rgba || px_w == 0 || px_h == 0) return false;
    NSVGimage *img = nsvgParseFromFile(path, "px", 96.0f);
    if (!img) return false;
    if (img->width <= 0.0f || img->height <= 0.0f) {
        nsvgDelete(img);
        return false;
    }
    NSVGrasterizer *rast = nsvgCreateRasterizer();
    if (!rast) {
        nsvgDelete(img);
        return false;
    }
    float sx = (float)px_w / img->width;
    float sy = (float)px_h / img->height;
    float sc = sx < sy ? sx : sy;
    float tx = ((float)px_w - img->width * sc) * 0.5f;
    float ty = ((float)px_h - img->height * sc) * 0.5f;
    memset(out_rgba, 0, (size_t)px_w * (size_t)px_h * 4u);
    nsvgRasterize(rast, img, tx, ty, sc, out_rgba, (int)px_w, (int)px_h, (int)(px_w * 4u));
    nsvgDeleteRasterizer(rast);
    nsvgDelete(img);
    return true;
}
