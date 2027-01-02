// AppKit screen points (bottom-left origin). Pure geometry: no window or display required.
#pragma once
#import <Foundation/NSGeometry.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#define SB_PANEL_OFFSET_MAX_PT   32768.0
#define SB_PANEL_ANCHOR_H_MIN_PT 16.0
#define SB_PANEL_ANCHOR_H_MAX_PT 4096.0

typedef enum {
    SBPanelSnapYNone = 0,
    SBPanelSnapYThird = 1,
    SBPanelSnapYHalf = 2,
} SBPanelSnapY;

// Persisted launcher placement relative to the active display's work area.
// Snapped axes re-resolve against the current display; unsnapped axes use
// work-area offsets so display origin shifts and unplugs clamp cleanly.
typedef struct {
    bool    valid;
    bool    snap_x;
    uint8_t snap_y;     // SBPanelSnapY
    CGFloat offset_x;   // NSMinX(frame) - NSMinX(work)
    CGFloat top_inset;  // NSMaxY(work) - NSMaxY(frame)
    CGFloat anchor_h;   // logical panel height in pt when saved (for snapped Y)
} SBPanelSavedPlacement;

static inline bool panel_placement_saved_is_valid(const SBPanelSavedPlacement *p) {
    if (!p || !p->valid) return false;
    if (p->snap_y > (uint8_t)SBPanelSnapYHalf) return false;
    if (!isfinite(p->offset_x) || fabs(p->offset_x) > SB_PANEL_OFFSET_MAX_PT) return false;
    if (!isfinite(p->top_inset) || fabs(p->top_inset) > SB_PANEL_OFFSET_MAX_PT) return false;
    if (!isfinite(p->anchor_h) ||
        p->anchor_h < SB_PANEL_ANCHOR_H_MIN_PT ||
        p->anchor_h > SB_PANEL_ANCHOR_H_MAX_PT) {
        return false;
    }
    return true;
}

// Upper-third stays relative to visibleFrame (below the menu bar); halfway uses the
// full display frame so the bar aligns with the physical screen center.
static inline CGFloat panel_snap_y_target(
    uint8_t kind, NSRect screen_frame, NSRect visible_frame
) {
    if (kind == (uint8_t)SBPanelSnapYThird) {
        return NSMaxY(visible_frame) - NSHeight(visible_frame) / 3.0;
    }
    return NSMidY(screen_frame);
}

// Never snap a tall panel so high that its top drag bar slides behind the menu bar.
static inline bool panel_snap_y_fits(CGFloat target_y, CGFloat panel_h, NSRect visible_frame) {
    CGFloat origin_y = round(target_y - panel_h * 0.5);
    return (origin_y + panel_h) <= NSMaxY(visible_frame);
}

static inline NSRect panel_placement_default(
    NSRect work, CGFloat w, CGFloat h, CGFloat scale,
    CGFloat *out_free_x, CGFloat *out_free_y
) {
    // Reserve the expanded panel even for a one-line search. Keep the existing top
    // gap as a ceiling on large displays where the panel already sits higher.
    CGFloat free_x = fmax(0, NSWidth(work) - w);
    CGFloat free_y = fmax(0, NSHeight(work) - round(460 * scale));
    CGFloat x = NSMinX(work) + round(free_x / 2);
    CGFloat top = NSMaxY(work) - round(fmin(free_y * 0.40, NSHeight(work) * 0.22));
    if (out_free_x) *out_free_x = free_x;
    if (out_free_y) *out_free_y = free_y;
    return NSMakeRect(x, top - h, w, h);
}

static inline NSRect panel_placement(NSRect work, NSSize logical, CGFloat scale,
                                     NSRect current, NSRect *automatic) {
    CGFloat w = round(logical.width * scale);
    CGFloat h = round(logical.height * scale);
    CGFloat free_x = 0;
    CGFloat free_y = 0;
    NSRect def = panel_placement_default(work, w, h, scale, &free_x, &free_y);
    CGFloat x = NSMinX(def);
    CGFloat top = NSMaxY(def);

    // A drag or a restored origin moves the top center. Height changes leave it
    // pinned, and scaling can shift it by half a point when rounding the width.
    BOOL moved = !NSIsEmptyRect(*automatic) &&
        (fabs(NSMidX(current) - NSMidX(*automatic)) > 1 || fabs(NSMaxY(current) - NSMaxY(*automatic)) > 1);
    *automatic = def;
    if (moved && NSPointInRect(NSMakePoint(NSMidX(current), NSMidY(current)), work)) {
        x = fmin(fmax(NSMinX(current), NSMinX(work)), NSMinX(work) + free_x);
        top = fmin(fmax(NSMaxY(current), NSMaxY(work) - free_y), NSMaxY(work));
    }
    return NSMakeRect(x, top - h, w, h);
}

static inline SBPanelSavedPlacement panel_placement_capture(
    NSRect frame, NSRect work, bool snap_x, uint8_t snap_y, CGFloat anchor_h
) {
    SBPanelSavedPlacement empty = { 0 };
    if (NSIsEmptyRect(frame) || NSIsEmptyRect(work)) return empty;
    SBPanelSavedPlacement out = {
        .valid = true,
        .snap_x = snap_x,
        .snap_y = snap_y,
        .offset_x = NSMinX(frame) - NSMinX(work),
        .top_inset = NSMaxY(work) - NSMaxY(frame),
        .anchor_h = anchor_h,
    };
    return panel_placement_saved_is_valid(&out) ? out : empty;
}

// Resolve a saved placement against the current display while keeping the top edge
// anchored to the saved panel height and clamped to the expanded-panel work area.
static inline NSRect panel_placement_resolve_saved(
    NSRect screen_frame, NSRect work, NSSize logical, CGFloat scale,
    const SBPanelSavedPlacement *saved, NSRect *automatic
) {
    if (!panel_placement_saved_is_valid(saved) ||
        NSIsEmptyRect(work) || !isfinite(scale) || scale <= 0.0) {
        return panel_placement(work, logical, scale, NSZeroRect, automatic);
    }
    CGFloat w = round(logical.width * scale);
    CGFloat h = round(logical.height * scale);
    CGFloat free_x = 0;
    CGFloat free_y = 0;
    NSRect def = panel_placement_default(work, w, h, scale, &free_x, &free_y);
    if (automatic) *automatic = def;

    NSRect sf = NSIsEmptyRect(screen_frame) ? work : screen_frame;
    CGFloat x = saved->snap_x
        ? round(NSMidX(sf) - w * 0.5)
        : (NSMinX(work) + saved->offset_x);
    CGFloat top = 0;
    if (saved->snap_y == (uint8_t)SBPanelSnapYThird ||
        saved->snap_y == (uint8_t)SBPanelSnapYHalf) {
        CGFloat ref_h = round(saved->anchor_h * scale);
        CGFloat target_y = panel_snap_y_target(saved->snap_y, sf, work);
        top = round(target_y - ref_h * 0.5) + ref_h;
    } else {
        top = NSMaxY(work) - saved->top_inset;
    }
    x = fmin(fmax(x, NSMinX(work)), NSMinX(work) + free_x);
    top = fmin(fmax(top, NSMaxY(work) - free_y), NSMaxY(work));
    return NSMakeRect(x, top - h, w, h);
}

// Forget any dragged offset so the next panel_placement call returns the default anchor.
static inline void panel_placement_reset(NSRect *automatic) {
    *automatic = NSZeroRect;
}

// AppKit screen frames are unflipped (bottom-left origin) and [NSEvent mouseLocation]
// reports y == NSMaxY(frame) on a display's top row. NSMouseInRect(..., NO) includes
// the top edge and excludes the bottom edge, unlike NSPointInRect.
static inline BOOL panel_screen_contains_mouse(NSPoint mouse, NSRect frame) {
    return NSMouseInRect(mouse, frame, NO);
}
