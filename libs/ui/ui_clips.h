// The frame's clip table, the same on both GPU hosts (mac/metal_mac.m, linux/wgpu_linux.c).
// FrameBuffers.clips (blood_ui_present_frame's clips) fill clip-buffer slots 0..fb_cn, and each
// StrokeInst.meta[0] / TriInst.meta[0] names one of them or UI_NO_CLIP. The host appends the clips
// it shapes TextRuns and IconRuns with from fb_cn on, so neither overwrites the other.
#ifndef UI_CLIPS_H
#define UI_CLIPS_H

#include <stdbool.h>
#include <stdint.h>
#include "mac/ui_types.h"

#ifndef UI_NO_CLIP
#define UI_NO_CLIP 0xFFFFFFFFu
#endif
// StrokeInst.meta[2] bit: the stroke draws on the modal overlay layer (ui.canvas.STROKE_OVERLAY).
#define UI_STROKE_OVERLAY 4u
// QuadInst.flags / ImageInst.flags bit 5: bits 16..31 select FrameBuffers.clips[slot].
#ifndef UI_FLAG_CLIP_INDEX
#define UI_FLAG_CLIP_INDEX 32u
#endif
// TextRun.align / IconRun.kind bit 6: lane 0 of clip holds a bit-copied uint32_t slot in 0..fb_cn.
#ifndef UI_RUN_CLIP_INDEX
#define UI_RUN_CLIP_INDEX 0x40u
#endif
#ifndef UI_ICON_CLIP_INDEX
#define UI_ICON_CLIP_INDEX 0x40u
#endif

// The clip-table ceiling, the same fact as `MAX_CLIPS` in libs/ui/gpu_abi.blood and the three hosts
// (a `_Static_assert` in each host keeps them equal). A frame may carry this many distinct clips;
// one that names a slot past its `fb_cn` (or past this cap) is dropped by the host.
#define UI_CLIP_CAP 16384u

// Whether `cix` names one of the frame's clips (or none at all). A slot at or past `fb_cn` would
// read a shaped text or icon clip, and one past the table would read out of bounds: either falls
// closed — the host drops the instance — and never draws it across the whole window.
static inline bool clip_ok(uint32_t cix, uint32_t fb_cn) {
    return cix == UI_NO_CLIP || cix < fb_cn;
}

static inline bool inst_clip_ok(uint32_t flags, uint32_t fb_cn) {
    return (flags & UI_FLAG_CLIP_INDEX) == 0u || (flags >> 16u) < fb_cn;
}

static inline float ui_clip_corner_eff(float r, float dx, float dy) {
    if (!(r > 0.01f && r < 1e9f) || dx >= r || dy >= r) return 0.0f;
    float rx = r - dx;
    float ry = r - dy;
    if (rx * rx + ry * ry <= r * r) return 0.0f;
    float d = dx > dy ? dx : dy;
    return r > d ? (r - d) : 0.0f;
}

// Intersects a rounded ClipRect with an axis-aligned rectangle (x, y, w, h).
// Matches ui.slab.clip_rounded_to: inherited radii are intentionally NOT shrunk to the sub-rect
// (w, h) so clip_coverage and rect_holds evaluate the exact parent corner arc (e.g. a 16 pt text
// line inside a 24 pt rounded card) and never expand past the parent arc.
static inline ClipRect ui_clip_intersect_aabb(ClipRect parent, float x, float y, float w, float h) {
    ClipRect out;
    out.rect = (blood_f32x4){ x, y, w, h };
    out.radii = (blood_f32x4){ 0.0f, 0.0f, 0.0f, 0.0f };
    if (!(w > 0.0f && w < 1e9f) || !(h > 0.0f && h < 1e9f)) return out;
    float r0 = (parent.radii[0] > 0.01f && parent.radii[0] < 1e9f) ? parent.radii[0] : 0.0f;
    float r1 = (parent.radii[1] > 0.01f && parent.radii[1] < 1e9f) ? parent.radii[1] : 0.0f;
    float r2 = (parent.radii[2] > 0.01f && parent.radii[2] < 1e9f) ? parent.radii[2] : 0.0f;
    float r3 = (parent.radii[3] > 0.01f && parent.radii[3] < 1e9f) ? parent.radii[3] : 0.0f;
    float m0 = r0 > r1 ? r0 : r1;
    float m1 = r2 > r3 ? r2 : r3;
    if (!((m0 > m1 ? m0 : m1) > 0.01f)) return out;
    float px0 = parent.rect[0], py0 = parent.rect[1];
    float px1 = px0 + parent.rect[2], py1 = py0 + parent.rect[3];
    float dl = x > px0 ? (x - px0) : 0.0f;
    float dt = y > py0 ? (y - py0) : 0.0f;
    float dr = px1 > (x + w) ? (px1 - (x + w)) : 0.0f;
    float db = py1 > (y + h) ? (py1 - (y + h)) : 0.0f;
    float tl = ui_clip_corner_eff(r0, dl, dt);
    float tr = ui_clip_corner_eff(r1, dr, dt);
    float br = ui_clip_corner_eff(r2, dr, db);
    float bl = ui_clip_corner_eff(r3, dl, db);
    out.radii = (blood_f32x4){ tl, tr, br, bl };
    return out;
}

// Whether strokes[0..sn] upload as they are: base strokes before overlay strokes, no overlay
// stroke cut off past cap, and every clip index in 0..fb_cn. When so, *base_n is the base count.
static inline bool strokes_direct(
    const StrokeInst *strokes, uint32_t sn, uint64_t stroke_count, uint32_t cap, uint32_t fb_cn,
    uint32_t *base_n
) {
    bool seen_ov = false;
    uint32_t base = 0;
    for (uint32_t i = 0; i < sn; i++) {
        uint32_t cix = strokes[i].meta[0];
        if (cix != UI_NO_CLIP && cix >= fb_cn) return false;
        if ((strokes[i].meta[2] & UI_STROKE_OVERLAY) != 0u) {
            seen_ov = true;
        } else if (seen_ov) {
            return false;
        } else {
            base++;
        }
    }
    if (seen_ov && stroke_count > cap) return false;
    *base_n = base;
    return true;
}

#endif
