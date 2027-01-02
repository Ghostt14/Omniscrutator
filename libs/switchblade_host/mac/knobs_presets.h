// Named preset list parsing, ID helpers, layout sizing, and modal NSAlert helpers for Glass Studio
// (knobs_mac.m). Kept header-only so tests/knobs_mac_test.m can exercise the logic headlessly.
#pragma once
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "knobs_tables.h"

#define KNOB_SAVED_ROW_H       21.0
#define KNOB_SAVED_ROW_STEP    25.0
#define KNOB_SAVED_MAX_ROWS    4
#define KNOB_SAVED_ACTION_H    21.0
#define KNOB_PENDING_NAME_CAP  256

static inline uint32_t knobs_preset_id_from_word(uint32_t word) {
    return word & KNOB_PRESET_ID_MASK;
}

static inline uint32_t knobs_clear_preset_id(uint32_t word) {
    return word & ~KNOB_PRESET_ID_MASK;
}

static inline bool knobs_is_saved_preset_id(uint32_t id) {
    return (id >= KNOB_CUSTOM_ID_BASE && id <= 9u) ||
           (id >= KNOB_SAVED_ID_BASE && id <= KNOB_PRESET_ID_MASK);
}

@interface Gui2KnobSavedPreset : NSObject
@property (nonatomic, assign) uint32_t presetId;
@property (nonatomic, copy) NSString *name;
@end

// Parse `<id>\t<name>\n` UTF-8 rows pushed by Blood's GlassSlots.encode_knobs_tsv.
// Skips malformed, non-saved-ID, empty-name, and duplicate-ID rows; caps at KNOB_MAX_SAVED_PRESETS.
static inline NSArray<Gui2KnobSavedPreset *> *knobs_parse_presets_tsv(const uint8_t *bytes, size_t len) {
    NSMutableArray<Gui2KnobSavedPreset *> *out = [NSMutableArray array];
    if (!bytes || len == 0) return out;
    NSString *raw = [[NSString alloc] initWithBytes:bytes length:len encoding:NSUTF8StringEncoding];
    if (!raw || raw.length == 0) return out;
    NSMutableSet<NSNumber *> *seen = [NSMutableSet set];
    NSArray<NSString *> *lines = [raw componentsSeparatedByString:@"\n"];
    for (NSString *line in lines) {
        if (out.count >= KNOB_MAX_SAVED_PRESETS) break;
        NSString *clean = [line hasSuffix:@"\r"] ? [line substringToIndex:line.length - 1] : line;
        if (clean.length == 0) continue;
        NSRange tab = [clean rangeOfString:@"\t"];
        if (tab.location == NSNotFound || tab.location == 0) continue;
        NSString *idPart = [clean substringToIndex:tab.location];
        NSString *namePart = [clean substringFromIndex:tab.location + 1];
        if ([namePart rangeOfString:@"\t"].location != NSNotFound) continue;
        const char *idCStr = idPart.UTF8String;
        if (!idCStr || idCStr[0] < '0' || idCStr[0] > '9') continue;
        char *endp = NULL;
        unsigned long long parsed = strtoull(idCStr, &endp, 10);
        if (!endp || *endp != '\0' || parsed > KNOB_PRESET_ID_MASK) continue;
        uint32_t pid = (uint32_t)parsed;
        if (!knobs_is_saved_preset_id(pid)) continue;
        NSNumber *key = @(pid);
        if ([seen containsObject:key]) continue;
        NSString *trimmed = [namePart stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        if (trimmed.length == 0) continue;
        [seen addObject:key];
        Gui2KnobSavedPreset *item = [[Gui2KnobSavedPreset alloc] init];
        item.presetId = pid;
        item.name = trimmed;
        [out addObject:item];
    }
    return out;
}

static inline NSString *knobs_next_default_name(NSArray<Gui2KnobSavedPreset *> *presets) {
    for (NSUInteger n = 1; n <= KNOB_MAX_SAVED_PRESETS + 1; n++) {
        NSString *cand = [NSString stringWithFormat:@"Custom %lu", (unsigned long)n];
        BOOL used = NO;
        for (Gui2KnobSavedPreset *p in presets) {
            if ([p.name caseInsensitiveCompare:cand] == NSOrderedSame) { used = YES; break; }
        }
        if (!used) return cand;
    }
    return @"Custom";
}

static inline Gui2KnobSavedPreset *knobs_find_preset(NSArray<Gui2KnobSavedPreset *> *presets, uint32_t pid) {
    if (pid == 0) return nil;
    for (Gui2KnobSavedPreset *p in presets) {
        if (p.presetId == pid) return p;
    }
    return nil;
}

static inline CGFloat knobs_saved_content_height(NSUInteger count) {
    if (count == 0) return 0.0;
    NSUInteger rows = (count + 1u) / 2u;
    return (CGFloat)rows * KNOB_SAVED_ROW_STEP - (KNOB_SAVED_ROW_STEP - KNOB_SAVED_ROW_H);
}

static inline CGFloat knobs_saved_scroll_height(NSUInteger count) {
    if (count == 0) return 0.0;
    NSUInteger rows = (count + 1u) / 2u;
    if (rows > KNOB_SAVED_MAX_ROWS) rows = KNOB_SAVED_MAX_ROWS;
    return (CGFloat)rows * KNOB_SAVED_ROW_STEP - (KNOB_SAVED_ROW_STEP - KNOB_SAVED_ROW_H);
}

// Run a modal NSAlert above Switchblade's status-level launcher and Glass Studio panels.
// AppKit's -[NSAlert runModal] resets the alert window to NSModalPanelWindowLevel, so temporarily
// lower visible status-level windows and restore them (plus key focus) once the alert closes.
static inline NSModalResponse knobs_run_modal_alert(NSAlert *alert, NSWindow *knobsPanel,
                                                    NSView *focusView, atomic_bool *promptFlag) {
    bool expected = false;
    if (!atomic_compare_exchange_strong(promptFlag, &expected, true)) {
        return NSModalResponseCancel;
    }
    NSMutableArray<NSWindow *> *lowered = [NSMutableArray array];
    NSMutableArray<NSNumber *> *levels = [NSMutableArray array];
    NSWindow *launcherWin = nil;
    for (NSWindow *w in [NSApp windows]) {
        if (!w.isVisible || w == alert.window) continue;
        if (w != knobsPanel && w.canBecomeKeyWindow && ![w isKindOfClass:[NSColorPanel class]] && !launcherWin) {
            launcherWin = w;
        }
        if (w.level >= NSModalPanelWindowLevel) {
            [lowered addObject:w];
            [levels addObject:@(w.level)];
            w.level = NSNormalWindowLevel;
        }
    }
    [alert layout];
    alert.window.level = MAX(NSModalPanelWindowLevel, NSStatusWindowLevel + 1);
    alert.window.collectionBehavior = NSWindowCollectionBehaviorMoveToActiveSpace |
                                      NSWindowCollectionBehaviorFullScreenAuxiliary;
    alert.window.hidesOnDeactivate = NO;
    if (focusView) {
        alert.window.initialFirstResponder = focusView;
        [alert.window makeFirstResponder:focusView];
    }
    [NSApp activate];
    [alert.window orderFrontRegardless];
    NSModalResponse resp = [alert runModal];
    for (NSUInteger i = 0; i < lowered.count; i++) {
        lowered[i].level = (NSWindowLevel)levels[i].integerValue;
    }
    atomic_store(promptFlag, false);
    if (launcherWin && launcherWin.isVisible && launcherWin.canBecomeKeyWindow) {
        [launcherWin makeKeyAndOrderFront:nil];
    }
    return resp;
}

static inline NSString *knobs_prompt_preset_name(NSWindow *knobsPanel, NSString *title,
                                                 NSString *confirmTitle, NSString *initialValue,
                                                 atomic_bool *promptFlag) {
    NSAlert *a = [[NSAlert alloc] init];
    a.messageText = title;
    NSTextField *field = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 240, 24)];
    field.stringValue = initialValue ?: @"";
    field.placeholderString = @"Preset name";
    field.usesSingleLineMode = YES;
    a.accessoryView = field;
    NSButton *ok = [a addButtonWithTitle:confirmTitle];
    ok.keyEquivalent = @"\r";
    NSButton *cancel = [a addButtonWithTitle:@"Cancel"];
    cancel.keyEquivalent = @"\033";
    [field selectText:nil];
    NSModalResponse resp = knobs_run_modal_alert(a, knobsPanel, field, promptFlag);
    if (resp != NSAlertFirstButtonReturn) return nil;
    return [field.stringValue copy] ?: @"";
}

static inline size_t knobs_copy_utf8_trunc(NSString *s, char *dst, size_t cap) {
    if (!dst || cap == 0 || !s) return 0;
    NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding];
    size_t n = d ? d.length : 0;
    if (n > cap) {
        n = cap;
        const uint8_t *p = (const uint8_t *)d.bytes;
        while (n > 0 && (p[n] & 0xC0u) == 0x80u) n--;
    }
    if (n > 0) memcpy(dst, d.bytes, n);
    return n;
}

static inline NSTextField *knobs_make_label(NSRect frame, NSString *text, CGFloat size, NSFontWeight weight,
                                            NSColor *color, NSTextAlignment align, BOOL mono) {
    NSTextField *tf = [NSTextField labelWithString:text];
    tf.frame = frame;
    tf.font = mono
        ? [NSFont monospacedDigitSystemFontOfSize:size weight:weight]
        : [NSFont systemFontOfSize:size weight:weight];
    tf.textColor = color;
    tf.alignment = align;
    tf.drawsBackground = NO;
    tf.bordered = NO;
    tf.editable = NO;
    tf.selectable = NO;
    return tf;
}

static inline NSButton *knobs_make_pill_button(NSRect frame, NSString *title, CGFloat fontSize,
                                               NSFontWeight weight, NSColor *tint, CGFloat bgAlpha,
                                               id target, SEL action) {
    NSButton *b = [NSButton buttonWithTitle:title target:target action:action];
    b.frame = frame;
    b.bordered = NO;
    b.wantsLayer = YES;
    b.layer.cornerRadius = 6.0;
    b.layer.cornerCurve = kCACornerCurveContinuous;
    b.layer.backgroundColor = [[NSColor colorWithWhite:1.0 alpha:bgAlpha] CGColor];
    b.font = [NSFont systemFontOfSize:fontSize weight:weight];
    b.contentTintColor = tint;
    b.lineBreakMode = NSLineBreakByTruncatingTail;
    return b;
}

static inline void knobs_add_slider_row(
    NSView *parent, CGFloat W, CGFloat y, NSString *title, float minV, float maxV,
    NSInteger tag, id target, SEL action, NSColor *midText, NSColor *hiText,
    NSSlider * __strong *outSlider, NSTextField * __strong *outVal
) {
    [parent addSubview:knobs_make_label(NSMakeRect(16, y + 1, 92, 16), title, 11.0, NSFontWeightRegular, midText, NSTextAlignmentLeft, NO)];
    NSSlider *sl = [NSSlider sliderWithValue:minV minValue:minV maxValue:maxV target:target action:action];
    sl.frame = NSMakeRect(110, y, 138, 18);
    sl.controlSize = NSControlSizeMini;
    sl.continuous = YES;
    sl.tag = tag;
    [parent addSubview:sl];
    NSTextField *vl = knobs_make_label(NSMakeRect(W - 64, y + 1, 48, 16), @"0", 10.5, NSFontWeightMedium, hiText, NSTextAlignmentRight, YES);
    [parent addSubview:vl];
    if (outSlider) *outSlider = sl;
    if (outVal) *outVal = vl;
}

static inline NSView *knobs_make_hue_track(NSRect frame) {
    NSView *hueTrack = [[NSView alloc] initWithFrame:frame];
    hueTrack.wantsLayer = YES;
    hueTrack.layer.cornerRadius = 2.5;
    hueTrack.layer.masksToBounds = YES;
    CAGradientLayer *grad = [CAGradientLayer layer];
    grad.frame = hueTrack.bounds;
    grad.startPoint = CGPointMake(0.0, 0.5);
    grad.endPoint = CGPointMake(1.0, 0.5);
    grad.colors = @[
        (id)[NSColor colorWithSRGBRed:0.85 green:0.32 blue:0.32 alpha:0.55].CGColor,
        (id)[NSColor colorWithSRGBRed:0.86 green:0.68 blue:0.28 alpha:0.55].CGColor,
        (id)[NSColor colorWithSRGBRed:0.32 green:0.76 blue:0.46 alpha:0.55].CGColor,
        (id)[NSColor colorWithSRGBRed:0.28 green:0.70 blue:0.84 alpha:0.55].CGColor,
        (id)[NSColor colorWithSRGBRed:0.36 green:0.48 blue:0.88 alpha:0.55].CGColor,
        (id)[NSColor colorWithSRGBRed:0.74 green:0.36 blue:0.80 alpha:0.55].CGColor,
        (id)[NSColor colorWithSRGBRed:0.85 green:0.32 blue:0.32 alpha:0.55].CGColor,
    ];
    [hueTrack.layer addSublayer:grad];
    return hueTrack;
}

static inline NSMenu *knobs_make_preset_menu(id target, uint32_t pid, SEL renameSel, SEL deleteSel) {
    NSMenu *menu = [[NSMenu alloc] initWithTitle:@""];
    NSMenuItem *ren = [[NSMenuItem alloc] initWithTitle:@"Rename..." action:renameSel keyEquivalent:@""];
    ren.target = target;
    ren.tag = (NSInteger)pid;
    NSMenuItem *del = [[NSMenuItem alloc] initWithTitle:@"Delete..." action:deleteSel keyEquivalent:@""];
    del.target = target;
    del.tag = (NSInteger)pid;
    [menu addItem:ren];
    [menu addItem:del];
    return menu;
}

static inline bool knobs_confirm_delete_preset(NSWindow *knobsPanel, NSString *name,
                                               atomic_bool *promptFlag) {
    NSAlert *a = [[NSAlert alloc] init];
    a.messageText = [NSString stringWithFormat:@"Delete \"%@\"?", name ?: @"preset"];
    a.informativeText = @"This preset will be removed.";
    NSButton *del = [a addButtonWithTitle:@"Delete"];
    del.hasDestructiveAction = YES;
    NSButton *cancel = [a addButtonWithTitle:@"Cancel"];
    cancel.keyEquivalent = @"\033";
    return knobs_run_modal_alert(a, knobsPanel, nil, promptFlag) == NSAlertFirstButtonReturn;
}
