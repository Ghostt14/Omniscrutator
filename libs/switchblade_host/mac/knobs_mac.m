// Companion floating Glass Studio HUD panel for Switchblade (macOS 26).
// Non-activating NSPanel: stays open beside the launcher so you can pick a preset and tune color,
// tint, frost and Liquid Glass at 120 Hz without stealing focus or dismissing Switchblade.
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <math.h>
#include <stdatomic.h>
#include <string.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"
#include "knobs_tables.h"
#include "knobs_presets.h"

@implementation Gui2KnobSavedPreset
@end

static atomic_bool g_knobs_prompt_active = false;

bool gui2_knobs_prompt_active(void) {
    return atomic_load(&g_knobs_prompt_active);
}

// Keep the macOS Color Panel above Switchblade's status-level window so live wheel spinning stays
// visible, and showing while Switchblade is not the active app: its panels never activate it.
static void knobs_float_color_panel(NSColorPanel *cp) {
    cp.hidesOnDeactivate = NO;
    cp.level = NSStatusWindowLevel + 1;
    cp.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
}

@interface Gui2KnobsFlippedView : NSView
@end

@implementation Gui2KnobsFlippedView
- (BOOL)isFlipped { return YES; }
@end

@interface Gui2KnobsPanel : NSPanel
@end

@implementation Gui2KnobsPanel
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

@interface Gui2KnobsController : NSObject {
    NSSlider *_sliders[KNOB_SLIDER_COUNT];
    NSTextField *_valLabels[KNOB_SLIDER_COUNT];
    NSButton *_builtinBtns[KNOB_THEME_COUNT];
    CALayer *_presetDots[KNOB_THEME_COUNT];
    NSButton *_swatchBtns[KNOB_SWATCH_COUNT];
    char _pendingName[KNOB_PENDING_NAME_CAP];
    size_t _pendingNameLen;
}
@property (nonatomic, strong) Gui2KnobsPanel *panel;
@property (nonatomic, strong) NSVisualEffectView *bgView;
@property (nonatomic, strong) Gui2KnobsFlippedView *rootView;
@property (nonatomic, strong) NSScrollView *savedScroll;
@property (nonatomic, strong) Gui2KnobsFlippedView *savedDoc;
@property (nonatomic, strong) Gui2KnobsFlippedView *savedActions;
@property (nonatomic, strong) NSButton *addPresetBtn;
@property (nonatomic, strong) NSButton *renamePresetBtn;
@property (nonatomic, strong) NSButton *deletePresetBtn;
@property (nonatomic, strong) NSMutableArray<NSButton *> *savedBtns;
@property (nonatomic, copy) NSArray<Gui2KnobSavedPreset *> *savedPresets;
@property (nonatomic, assign) uint32_t editingId;
@property (nonatomic, assign) CGFloat savedTopY;
@property (nonatomic, strong) Gui2KnobsFlippedView *bodyContainer;
@property (nonatomic, assign) CGFloat bodyBaseH;
@property (nonatomic, strong) NSView *advContainer;
@property (nonatomic, strong) NSView *footerContainer;
@property (nonatomic, strong) NSButton *advToggleBtn;
@property (nonatomic, strong) NSSegmentedControl *styleSeg;
@property (nonatomic, strong) NSColorWell *colorWell;
@property (nonatomic, strong) NSSlider *hueSlider;
@property (nonatomic, strong) NSSlider *satSlider;
@property (nonatomic, strong) NSSlider *toneSlider;
@property (nonatomic, strong) NSTextField *hueValLabel;
@property (nonatomic, strong) NSTextField *satValLabel;
@property (nonatomic, strong) NSTextField *toneValLabel;
@property (nonatomic, assign) float colorHue;    // 0..360 deg
@property (nonatomic, assign) float colorSat;    // 0..1 tint strength
@property (nonatomic, assign) float colorVal;    // kToneMin..kToneMax glass base brightness
@property (nonatomic, assign) BOOL advExpanded;
@property (nonatomic, assign) CGFloat advHeight;
@property (nonatomic, assign) SwitchbladeGlassKnobs knobs;
@property (nonatomic, assign) Gui2KnobsCallback callback;
@property (nonatomic, assign) void *callbackCtx;
// A user drag is kept as an offset from the launcher card, so the panel follows the card to any screen.
@property (nonatomic, assign) BOOL hasUserOffset;
@property (nonatomic, assign) NSPoint userOffset;
@property (nonatomic, assign) NSRect lastCardRect;
@property (nonatomic, assign) BOOL positioning;
@property (nonatomic, assign) BOOL syncing;
- (instancetype)initWithCallback:(Gui2KnobsCallback)cb ctx:(void *)ctx;
- (void)syncFromKnobs:(const SwitchbladeGlassKnobs *)k;
- (void)syncPresetsFromBytes:(const uint8_t *)bytes length:(size_t)len;
- (size_t)takePendingName:(uint8_t *)buf cap:(size_t)cap;
- (void)positionBesideLauncherFrame:(NSRect)launcherCardScreenRect;
@end

@implementation Gui2KnobsController

- (instancetype)initWithCallback:(Gui2KnobsCallback)cb ctx:(void *)ctx {
    self = [super init];
    if (!self) return nil;
    _callback = cb;
    _callbackCtx = ctx;
    _colorHue = 30.0f;
    _colorSat = 0.0f;
    _colorVal = 14.0f / 255.0f;
    _advExpanded = NO;
    _savedBtns = [NSMutableArray array];
    _savedPresets = @[];
    _editingId = 0;
    _pendingNameLen = 0;
    memset(&_knobs, 0, sizeof(_knobs));

    const CGFloat W = 316.0;
    const CGFloat footerH = 48.0;

    NSWindowStyleMask mask = NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel;
    Gui2KnobsPanel *p = [[Gui2KnobsPanel alloc] initWithContentRect:NSMakeRect(0, 0, W, 480.0)
                                                          styleMask:mask
                                                            backing:NSBackingStoreBuffered
                                                              defer:NO];
    g2_hud_panel_configure(p, NSStatusWindowLevel, YES);
    p.hasShadow = YES;
    p.movableByWindowBackground = YES;
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(onPanelMoved:) name:NSWindowDidMoveNotification object:p];
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(onColorPanelShown:) name:NSWindowDidBecomeKeyNotification object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(onColorPanelClosed:) name:NSWindowWillCloseNotification object:nil];
    self.panel = p;

    NSVisualEffectView *bg = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, W, 480.0)];
    bg.material = NSVisualEffectMaterialHUDWindow;
    bg.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    bg.state = NSVisualEffectStateActive;
    bg.appearance = [NSAppearance appearanceNamed:NSAppearanceNameVibrantDark];
    bg.wantsLayer = YES;
    bg.layer.cornerRadius = 18.0;
    bg.layer.cornerCurve = kCACornerCurveContinuous;
    bg.layer.masksToBounds = YES;
    bg.layer.borderWidth = 1.0;
    bg.layer.borderColor = [[NSColor colorWithWhite:1.0 alpha:0.13] CGColor];
    bg.layer.backgroundColor = [[NSColor colorWithWhite:0.08 alpha:0.74] CGColor];
    self.bgView = bg;

    Gui2KnobsFlippedView *root = [[Gui2KnobsFlippedView alloc] initWithFrame:NSMakeRect(0, 0, W, 480.0)];
    [bg addSubview:root];
    self.rootView = root;
    p.contentView = bg;

    CGFloat y = 12.0;
    NSColor *hiText = [NSColor colorWithWhite:0.94 alpha:1.0];
    NSColor *midText = [NSColor colorWithWhite:0.74 alpha:1.0];
    NSColor *dimText = [NSColor colorWithWhite:0.50 alpha:1.0];

    [root addSubview:knobs_make_label(NSMakeRect(16, y, 160, 18), @"Glass Studio", 12.5, NSFontWeightSemibold, hiText, NSTextAlignmentLeft, NO)];
    [root addSubview:knobs_make_label(NSMakeRect(W - 76, y + 1, 36, 16), @"⌘,", 11.0, NSFontWeightMedium, dimText, NSTextAlignmentRight, YES)];

    NSButton *closeBtn = [NSButton buttonWithTitle:@"×" target:self action:@selector(onClose:)];
    closeBtn.frame = NSMakeRect(W - 34, y - 2, 22, 22);
    closeBtn.bordered = NO;
    closeBtn.font = [NSFont systemFontOfSize:15.0 weight:NSFontWeightRegular];
    closeBtn.contentTintColor = midText;
    [root addSubview:closeBtn];
    y += 28.0;

    // PRESETS: the five neutral built-ins, airiest to densest, three to a row, followed by only
    // the user's saved named presets (scrollable 2-column grid) and New Preset / Rename / Delete.
    const CGFloat builtinRowsH = (CGFloat)((KNOB_THEME_COUNT + 2) / 3) * 25.0 + 4.0;
    [root addSubview:knobs_make_label(NSMakeRect(16, y, 200, 14), @"PRESETS", 9.5, NSFontWeightSemibold, dimText, NSTextAlignmentLeft, NO)];
    y += 18.0;
    CGFloat btnW = (W - 32.0 - 10.0) / 3.0;
    for (int i = 0; i < KNOB_THEME_COUNT; i++) {
        CGFloat top = y + (CGFloat)(i / 3) * 25.0;
        NSString *title = [NSString stringWithUTF8String:kGlassThemes[i].name];
        NSRect bf = NSMakeRect(16.0 + (CGFloat)(i % 3) * (btnW + 5.0), top, btnW, 21.0);
        NSButton *b = knobs_make_pill_button(bf, title, 11.0, NSFontWeightMedium, hiText, 0.08, self, @selector(onPreset:));
        b.tag = (NSInteger)kGlassThemes[i].preset_id;
        CALayer *dot = [CALayer layer];
        dot.frame = CGRectMake(7.0, 5.5, 10.0, 10.0);
        dot.cornerRadius = 5.0;
        dot.borderWidth = 1.0;
        [b.layer addSublayer:dot];
        _presetDots[i] = dot;
        [root addSubview:b];
        _builtinBtns[i] = b;
    }
    self.savedTopY = y + builtinRowsH;

    NSScrollView *sv = [[NSScrollView alloc] initWithFrame:NSMakeRect(16.0, self.savedTopY, W - 32.0, 0.0)];
    sv.drawsBackground = NO;
    sv.borderType = NSNoBorder;
    sv.hasVerticalScroller = YES;
    sv.hasHorizontalScroller = NO;
    sv.autohidesScrollers = YES;
    sv.scrollerStyle = NSScrollerStyleOverlay;
    Gui2KnobsFlippedView *doc = [[Gui2KnobsFlippedView alloc] initWithFrame:NSMakeRect(0, 0, W - 32.0, 0.0)];
    sv.documentView = doc;
    sv.hidden = YES;
    [root addSubview:sv];
    self.savedScroll = sv;
    self.savedDoc = doc;

    Gui2KnobsFlippedView *acts = [[Gui2KnobsFlippedView alloc] initWithFrame:NSMakeRect(16.0, self.savedTopY, W - 32.0, KNOB_SAVED_ACTION_H)];
    self.addPresetBtn = knobs_make_pill_button(NSMakeRect(0, 0, 104.0, KNOB_SAVED_ACTION_H), @"+ New Preset", 10.5, NSFontWeightMedium, midText, 0.06, self, @selector(onNewPreset:));
    self.renamePresetBtn = knobs_make_pill_button(NSMakeRect(W - 32.0 - 118.0, 0, 60.0, KNOB_SAVED_ACTION_H), @"Rename", 10.5, NSFontWeightMedium, midText, 0.06, self, @selector(onRenameActive:));
    self.deletePresetBtn = knobs_make_pill_button(NSMakeRect(W - 32.0 - 52.0, 0, 52.0, KNOB_SAVED_ACTION_H), @"Delete", 10.5, NSFontWeightMedium, midText, 0.06, self, @selector(onDeleteActive:));
    self.renamePresetBtn.hidden = YES;
    self.deletePresetBtn.hidden = YES;
    [acts addSubview:self.addPresetBtn];
    [acts addSubview:self.renamePresetBtn];
    [acts addSubview:self.deletePresetBtn];
    [root addSubview:acts];
    self.savedActions = acts;

    // Everything below PRESETS sits in bodyContainer so saved-preset growth shifts it in one move.
    Gui2KnobsFlippedView *body = [[Gui2KnobsFlippedView alloc] initWithFrame:NSMakeRect(0, 0, W, 360.0)];
    CGFloat by = 0.0;

    // COLOR & TINT section: 7 curated tint swatches + live macOS Color Well + Hue / Tint / Base sliders.
    [body addSubview:knobs_make_label(NSMakeRect(16, by, 200, 14), @"COLOR & TINT", 9.5, NSFontWeightSemibold, dimText, NSTextAlignmentLeft, NO)];
    by += 18.0;

    CGFloat swX = 16.0;
    for (int i = 0; i < KNOB_SWATCH_COUNT; i++) {
        NSButton *sb = [NSButton buttonWithTitle:@"" target:self action:@selector(onSwatch:)];
        sb.tag = i;
        sb.frame = NSMakeRect(swX, by, 24.0, 24.0);
        sb.bordered = NO;
        sb.wantsLayer = YES;
        sb.layer.cornerRadius = 12.0;
        sb.layer.backgroundColor = [nscolor_from_rgb24(kTintSwatches[i].dot_rgb) CGColor];
        sb.layer.borderWidth = 1.0;
        sb.layer.borderColor = [[NSColor colorWithWhite:1.0 alpha:0.22] CGColor];
        sb.toolTip = [NSString stringWithUTF8String:kTintSwatches[i].name];
        [body addSubview:sb];
        _swatchBtns[i] = sb;
        swX += 31.0;
    }

    NSColorWell *well = [[NSColorWell alloc] initWithFrame:NSMakeRect(W - 56.0, by, 40.0, 24.0)];
    if (@available(macOS 13.0, *)) well.colorWellStyle = NSColorWellStyleMinimal;
    well.color = nscolor_from_rgb24(0x0E0E0Eu);
    well.target = self;
    well.action = @selector(onColorWell:);
    well.toolTip = @"Pick any custom glass color";
    [body addSubview:well];
    self.colorWell = well;
    by += 32.0;

    [body addSubview:knobs_make_hue_track(NSMakeRect(112, by + 6, 134, 5))];

    NSSlider *hsl = nil; NSTextField *hvl = nil;
    knobs_add_slider_row(body, W, by, @"Hue", 0.0f, 360.0f, 1000, self, @selector(onColorSlider:), midText, hiText, &hsl, &hvl);
    self.hueSlider = hsl; self.hueValLabel = hvl;
    by += 23.0;

    NSSlider *ssl = nil; NSTextField *svl = nil;
    knobs_add_slider_row(body, W, by, @"Color Tint", 0.0f, 1.0f, 1001, self, @selector(onColorSlider:), midText, hiText, &ssl, &svl);
    self.satSlider = ssl; self.satValLabel = svl;
    by += 23.0;

    NSSlider *tsl = nil; NSTextField *tvl = nil;
    knobs_add_slider_row(body, W, by, @"Base Tone", 0.0f, 1.0f, 1002, self, @selector(onColorSlider:), midText, hiText, &tsl, &tvl);
    self.toneSlider = tsl; self.toneValLabel = tvl;
    by += 28.0;

    // LOOK section: 5 everyday Liquid Glass sliders.
    [body addSubview:knobs_make_label(NSMakeRect(16, by, 200, 14), @"GLASS & SURFACE", 9.5, NSFontWeightSemibold, dimText, NSTextAlignmentLeft, NO)];
    by += 17.0;

    for (int i = 0; i < KNOB_PRIMARY_COUNT; i++) {
        const KnobRowSpec *sp = &kKnobSpecs[i];
        knobs_add_slider_row(body, W, by, [NSString stringWithUTF8String:sp->label],
                       sp->min_v, sp->max_v, i, self, @selector(onSlider:),
                       midText, hiText, &_sliders[i], &_valLabels[i]);
        by += 23.0;
    }

    by += 4.0;
    NSButton *advBtn = [NSButton buttonWithTitle:@"▸  Fine-tune Shader" target:self action:@selector(onToggleAdvanced:)];
    advBtn.frame = NSMakeRect(14, by, W - 28, 22);
    advBtn.bordered = NO;
    advBtn.alignment = NSTextAlignmentLeft;
    advBtn.font = [NSFont systemFontOfSize:11.0 weight:NSFontWeightMedium];
    advBtn.contentTintColor = midText;
    [body addSubview:advBtn];
    self.advToggleBtn = advBtn;
    by += 24.0;
    self.bodyBaseH = by;

    // Collapsible advanced container (hidden by default).
    CGFloat advY = 4.0;
    CGFloat advH = 28.0 + (CGFloat)(KNOB_SLIDER_COUNT - KNOB_PRIMARY_COUNT) * 23.0 + 6.0;
    self.advHeight = advH;
    Gui2KnobsFlippedView *adv = [[Gui2KnobsFlippedView alloc] initWithFrame:NSMakeRect(0, by, W, advH)];
    adv.hidden = YES;

    [adv addSubview:knobs_make_label(NSMakeRect(16, advY + 3, 110, 16), @"Liquid Glass", 11.0, NSFontWeightRegular, midText, NSTextAlignmentLeft, NO)];
    NSSegmentedControl *seg = [NSSegmentedControl segmentedControlWithLabels:@[@"Regular", @"Clear"]
                                                                trackingMode:NSSegmentSwitchTrackingSelectOne
                                                                      target:self
                                                                      action:@selector(onStyleChanged:)];
    seg.frame = NSMakeRect(W - 156, advY, 140, 21);
    seg.controlSize = NSControlSizeSmall;
    seg.selectedSegment = 0;
    [adv addSubview:seg];
    self.styleSeg = seg;
    advY += 28.0;

    for (int i = KNOB_PRIMARY_COUNT; i < KNOB_SLIDER_COUNT; i++) {
        const KnobRowSpec *sp = &kKnobSpecs[i];
        knobs_add_slider_row(adv, W, advY, [NSString stringWithUTF8String:sp->label],
                       sp->min_v, sp->max_v, i, self, @selector(onSlider:),
                       midText, hiText, &_sliders[i], &_valLabels[i]);
        advY += 23.0;
    }
    [body addSubview:adv];
    self.advContainer = adv;

    // Footer container: divider + Reset | Copy | Save.
    Gui2KnobsFlippedView *foot = [[Gui2KnobsFlippedView alloc] initWithFrame:NSMakeRect(0, by, W, footerH)];
    NSView *div = [[NSView alloc] initWithFrame:NSMakeRect(16, 4, W - 32, 0.75)];
    div.wantsLayer = YES;
    div.layer.backgroundColor = [[NSColor colorWithWhite:1.0 alpha:0.10] CGColor];
    [foot addSubview:div];

    CGFloat fw = (W - 32.0 - 12.0) / 3.0;
    static NSString *const kFootTitles[3] = { @"Reset", @"Copy", @"Save" };
    SEL footSels[3] = { @selector(onReset:), @selector(onCopy:), @selector(onSave:) };
    for (int i = 0; i < 3; i++) {
        NSButton *b = knobs_make_pill_button(NSMakeRect(16.0 + (CGFloat)i * (fw + 6.0), 14, fw, 26.0),
                                       kFootTitles[i], 11.5,
                                       (i == 2 ? NSFontWeightSemibold : NSFontWeightMedium),
                                       hiText, (i == 2 ? 0.16 : 0.08), self, footSels[i]);
        b.layer.cornerRadius = 7.0;
        [foot addSubview:b];
    }
    [body addSubview:foot];
    self.footerContainer = foot;

    [root addSubview:body];
    self.bodyContainer = body;
    [self applyLayoutHeight:NO];
    return self;
}

- (void)applyLayoutHeight:(BOOL)keepTopEdge {
    const CGFloat W = 316.0;
    const CGFloat footerH = 48.0;
    CGFloat scrollH = knobs_saved_scroll_height(self.savedPresets.count);
    CGFloat docH = knobs_saved_content_height(self.savedPresets.count);
    self.savedScroll.hidden = (scrollH <= 0.0);
    self.savedScroll.frame = NSMakeRect(16.0, self.savedTopY, W - 32.0, scrollH);
    self.savedDoc.frame = NSMakeRect(0, 0, W - 32.0, docH);
    CGFloat actY = self.savedTopY + (scrollH > 0.0 ? (scrollH + 5.0) : 0.0);
    self.savedActions.frame = NSMakeRect(16.0, actY, W - 32.0, KNOB_SAVED_ACTION_H);
    CGFloat bodyY = actY + KNOB_SAVED_ACTION_H + 12.0;

    self.advContainer.hidden = !self.advExpanded;
    self.advToggleBtn.title = self.advExpanded ? @"▾  Fine-tune Shader" : @"▸  Fine-tune Shader";
    CGFloat footY = self.advExpanded ? (self.bodyBaseH + self.advHeight) : self.bodyBaseH;
    self.footerContainer.frame = NSMakeRect(0, footY, W, footerH);
    CGFloat bodyH = footY + footerH;
    self.bodyContainer.frame = NSMakeRect(0, bodyY, W, bodyH);

    CGFloat H = bodyY + bodyH;
    self.bgView.frame = NSMakeRect(0, 0, W, H);
    self.rootView.frame = NSMakeRect(0, 0, W, H);
    NSRect pf = self.panel.frame;
    if (keepTopEdge) {
        CGFloat top = NSMaxY(pf);
        pf.size = NSMakeSize(W, H);
        pf.origin.y = top - H;
    } else {
        pf.size = NSMakeSize(W, H);
    }
    self.positioning = YES;
    [self.panel setFrame:pf display:YES];
    self.positioning = NO;
}

- (uint32_t)targetSavedPresetId {
    uint32_t active = knobs_preset_id_from_word(_knobs.preset_id);
    if (knobs_find_preset(self.savedPresets, active)) return active;
    if (active == 0 && knobs_find_preset(self.savedPresets, self.editingId)) return self.editingId;
    return 0;
}

- (void)rebuildSavedPresetButtons {
    for (NSButton *b in self.savedBtns) [b removeFromSuperview];
    [self.savedBtns removeAllObjects];
    const CGFloat colW = (316.0 - 32.0 - 6.0) / 2.0;
    NSColor *hiText = [NSColor colorWithWhite:0.94 alpha:1.0];
    for (NSUInteger i = 0; i < self.savedPresets.count; i++) {
        Gui2KnobSavedPreset *item = self.savedPresets[i];
        CGFloat x = (CGFloat)(i % 2u) * (colW + 6.0);
        CGFloat y = (CGFloat)(i / 2u) * KNOB_SAVED_ROW_STEP;
        NSButton *b = knobs_make_pill_button(NSMakeRect(x, y, colW, KNOB_SAVED_ROW_H),
                                       item.name, 10.5, NSFontWeightMedium, hiText, 0.08,
                                       self, @selector(onPreset:));
        b.tag = (NSInteger)item.presetId;
        b.toolTip = item.name;
        b.menu = knobs_make_preset_menu(self, item.presetId, @selector(onMenuRename:), @selector(onMenuDelete:));
        [self.savedDoc addSubview:b];
        [self.savedBtns addObject:b];
    }
    BOOL atCap = self.savedPresets.count >= KNOB_MAX_SAVED_PRESETS;
    self.addPresetBtn.enabled = !atCap;
    self.addPresetBtn.alphaValue = atCap ? 0.45 : 1.0;
    [self applyLayoutHeight:self.panel.isVisible];
    [self refreshPresetButtons];
}

- (void)refreshPresetButtons {
    uint32_t active_id = knobs_preset_id_from_word(_knobs.preset_id);
    uint32_t target_id = [self targetSavedPresetId];
    BOOL light = (_knobs.preset_id & KNOB_LIGHT_APPEARANCE_BIT) != 0u;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    for (int i = 0; i < KNOB_THEME_COUNT; i++) {
        _presetDots[i].backgroundColor = [nscolor_from_rgb24(light ? kGlassThemes[i].light_rgb : kGlassThemes[i].dark_rgb) CGColor];
        _presetDots[i].borderColor = [[nscolor_from_rgb24(light ? kGlassThemes[i].light_rim_rgb : kGlassThemes[i].dark_rim_rgb) colorWithAlphaComponent:light ? 0.80 : 0.50] CGColor];
    }
    [CATransaction commit];
    for (int i = 0; i < KNOB_THEME_COUNT; i++) {
        BOOL active = (active_id == (uint32_t)_builtinBtns[i].tag);
        _builtinBtns[i].layer.backgroundColor = [[NSColor colorWithWhite:1.0 alpha:(active ? 0.22 : 0.08)] CGColor];
        _builtinBtns[i].layer.borderWidth = active ? 1.0 : 0.0;
        _builtinBtns[i].layer.borderColor = active ? [[NSColor colorWithWhite:1.0 alpha:0.28] CGColor] : nil;
    }
    for (NSUInteger i = 0; i < self.savedBtns.count && i < self.savedPresets.count; i++) {
        NSButton *b = self.savedBtns[i];
        Gui2KnobSavedPreset *item = self.savedPresets[i];
        BOOL active = (active_id == item.presetId);
        BOOL modified = (!active && active_id == 0 && target_id == item.presetId);
        b.title = modified ? [item.name stringByAppendingString:@" •"] : item.name;
        CGFloat bgA = active ? 0.22 : (modified ? 0.14 : 0.08);
        b.layer.backgroundColor = [[NSColor colorWithWhite:1.0 alpha:bgA] CGColor];
        b.layer.borderWidth = (active || modified) ? 1.0 : 0.0;
        b.layer.borderColor = (active || modified)
            ? [[NSColor colorWithWhite:1.0 alpha:(active ? 0.28 : 0.18)] CGColor]
            : nil;
    }
    BOOL showEdit = (target_id != 0);
    self.renamePresetBtn.hidden = !showEdit;
    self.deletePresetBtn.hidden = !showEdit;
}

- (void)refreshSwatchRings {
    for (int i = 0; i < KNOB_SWATCH_COUNT; i++) {
        BOOL match = (_knobs.fill_rgb != 0 && (_knobs.fill_rgb & KNOB_RGB_MASK) == kTintSwatches[i].fill_rgb);
        if (i == 0 && _colorSat < 0.02f) match = YES;
        _swatchBtns[i].layer.borderWidth = match ? 2.0 : 1.0;
        _swatchBtns[i].layer.borderColor = match
            ? [[NSColor colorWithWhite:1.0 alpha:0.92] CGColor]
            : [[NSColor colorWithWhite:1.0 alpha:0.22] CGColor];
    }
}

- (void)refreshColorControls {
    self.hueSlider.floatValue = _colorHue;
    self.satSlider.floatValue = _colorSat;
    self.toneSlider.floatValue = tone_to_slider(_colorVal);
    self.hueValLabel.stringValue = [NSString stringWithFormat:@"%.0f°", _colorHue];
    self.satValLabel.stringValue = [NSString stringWithFormat:@"%.0f%%", _colorSat * 100.0f];
    self.toneValLabel.stringValue = [NSString stringWithFormat:@"%.0f%%", _colorVal * 100.0f];
    self.colorWell.color = nscolor_from_rgb24(knobs_unpack_rgb(_knobs.fill_rgb, 0x0E0E0Eu));
    [self refreshSwatchRings];
}

- (void)adoptColorFromFill:(uint32_t)rgb neutral:(BOOL)neutral {
    float h = _colorHue, s = 0.0f, v = 14.0f / 255.0f;
    rgb24_to_hsv(rgb, &h, &s, &v);
    _colorHue = h;
    _colorVal = fminf(fmaxf(v, kToneMin), kToneMax);
    _colorSat = neutral ? 0.0f : fminf(s / glass_tint_gain(_colorVal), 1.0f);
}

- (void)commitColorChange {
    _knobs.preset_id = knobs_clear_preset_id(_knobs.preset_id);
    [self refreshColorControls];
    [self refreshPresetButtons];
    if (_callback) _callback(_callbackCtx, SWITCHBLADE_MENU_GLASS_CHANGED, 98, &_knobs);
}

- (void)commitColorFromHSV {
    uint32_t fill = 0, rim = 0;
    glass_colors_from_hsv(_colorHue, fminf(fmaxf(_colorSat, 0.0f), 1.0f), fminf(fmaxf(_colorVal, kToneMin), kToneMax), &fill, &rim);
    _knobs.fill_rgb = knobs_pack_rgb(fill);
    _knobs.rim_rgb = knobs_pack_rgb(rim);
    [self commitColorChange];
}

- (void)syncFromKnobs:(const SwitchbladeGlassKnobs *)k {
    if (!k) return;
    _syncing = YES;
    _knobs = *k;
    uint32_t active = knobs_preset_id_from_word(k->preset_id);
    if (active != 0) {
        self.editingId = knobs_find_preset(self.savedPresets, active) ? active : 0;
    }
    self.styleSeg.selectedSegment = (k->native_style >= 0.5f) ? 1 : 0;
    [self adoptColorFromFill:knobs_unpack_rgb(k->fill_rgb, 0x0E0E0Eu) neutral:NO];
    [self refreshColorControls];
    for (int i = 0; i < KNOB_SLIDER_COUNT; i++) {
        float fv = get_knob_field(k, i);
        _sliders[i].floatValue = fv;
        _valLabels[i].stringValue = format_knob_value(fv, kKnobSpecs[i].fmt_kind);
    }
    [self refreshPresetButtons];
    _syncing = NO;
}

- (void)syncPresetsFromBytes:(const uint8_t *)bytes length:(size_t)len {
    self.savedPresets = knobs_parse_presets_tsv(bytes, len);
    if (self.editingId != 0 && !knobs_find_preset(self.savedPresets, self.editingId)) {
        self.editingId = 0;
    }
    uint32_t active = knobs_preset_id_from_word(_knobs.preset_id);
    if (active != 0 && knobs_find_preset(self.savedPresets, active)) {
        self.editingId = active;
    }
    [self rebuildSavedPresetButtons];
}

- (void)storePendingName:(NSString *)name {
    _pendingNameLen = knobs_copy_utf8_trunc(name, _pendingName, sizeof(_pendingName));
}

- (size_t)takePendingName:(uint8_t *)buf cap:(size_t)cap {
    if (!buf || cap == 0 || _pendingNameLen == 0) {
        _pendingNameLen = 0;
        return 0;
    }
    size_t n = _pendingNameLen < cap ? _pendingNameLen : cap;
    memcpy(buf, _pendingName, n);
    _pendingNameLen = 0;
    return n;
}

- (void)positionBesideLauncherFrame:(NSRect)cardRect {
    if (NSIsEmptyRect(cardRect)) return;
    self.lastCardRect = cardRect;
    NSSize ps = self.panel.frame.size;
    NSScreen *scr = [NSScreen mainScreen];
    for (NSScreen *s in [NSScreen screens]) {
        if (NSIntersectsRect(s.frame, cardRect)) { scr = s; break; }
    }
    NSRect vf = scr ? scr.visibleFrame : NSMakeRect(0, 0, 1440, 900);
    CGFloat x, y;
    if (self.hasUserOffset) {
        x = cardRect.origin.x + self.userOffset.x;
        y = cardRect.origin.y + self.userOffset.y;
        if (x + ps.width > NSMaxX(vf) - 10.0) x = NSMaxX(vf) - 10.0 - ps.width;
        if (y + ps.height > NSMaxY(vf)) y = NSMaxY(vf) - ps.height;
    } else {
        x = NSMaxX(cardRect) + 14.0;
        if (x + ps.width > NSMaxX(vf) - 10.0) x = NSMinX(cardRect) - ps.width - 14.0;
        y = NSMaxY(cardRect) - ps.height;
    }
    if (x < NSMinX(vf) + 10.0) x = NSMinX(vf) + 10.0;
    if (y < NSMinY(vf) + 10.0) y = NSMinY(vf) + 10.0;
    self.positioning = YES;
    [self.panel setFrameOrigin:NSMakePoint(floor(x), floor(y))];
    self.positioning = NO;
}

- (void)onPanelMoved:(NSNotification *)n {
    (void)n;
    if (!self.positioning && self.panel.isVisible && !NSIsEmptyRect(self.lastCardRect)) {
        NSPoint o = self.panel.frame.origin;
        self.userOffset = NSMakePoint(o.x - self.lastCardRect.origin.x, o.y - self.lastCardRect.origin.y);
        self.hasUserOffset = YES;
    }
}

- (void)onColorPanelShown:(NSNotification *)n {
    if (!self.panel.isVisible) return;
    if ([n.object isKindOfClass:[NSColorPanel class]]) knobs_float_color_panel((NSColorPanel *)n.object);
}

// The launcher takes key back whether or not Switchblade is the active app: its panel is non-activating.
- (void)onColorPanelClosed:(NSNotification *)n {
    if (!self.panel.isVisible) return;
    if ([n.object isKindOfClass:[NSColorPanel class]]) {
        for (NSWindow *w in [NSApp windows]) {
            if (w != self.panel && w != n.object && w.isVisible && w.canBecomeKeyWindow) {
                [w makeKeyAndOrderFront:nil];
                break;
            }
        }
    }
}

- (void)dealloc {
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (void)onSwatch:(NSButton *)sender {
    if (_syncing) return;
    NSInteger idx = sender.tag;
    if (idx < 0 || idx >= KNOB_SWATCH_COUNT) return;
    _knobs.fill_rgb = knobs_pack_rgb(kTintSwatches[idx].fill_rgb);
    _knobs.rim_rgb = knobs_pack_rgb(kTintSwatches[idx].rim_rgb);
    [self adoptColorFromFill:kTintSwatches[idx].fill_rgb neutral:(idx == 0)];
    [self commitColorChange];
}

- (void)onColorWell:(NSColorWell *)sender {
    if (_syncing) return;
    if ([NSColorPanel sharedColorPanelExists]) knobs_float_color_panel([NSColorPanel sharedColorPanel]);
    uint32_t rgb = rgb24_from_nscolor(sender.color);
    float h = _colorHue, s = 0.0f, v = 0.10f;
    rgb24_to_hsv(rgb, &h, &s, &v);
    float picked_s = fminf(fmaxf(s, 0.0f), 1.0f);
    uint32_t unused_fill = 0, rim = 0;
    glass_colors_from_hsv(h, picked_s, v, &unused_fill, &rim);
    _knobs.fill_rgb = knobs_pack_rgb(rgb);
    _knobs.rim_rgb = knobs_pack_rgb(rim);
    [self adoptColorFromFill:rgb neutral:(picked_s < 0.015f)];
    [self commitColorChange];
}

- (void)onColorSlider:(NSSlider *)sender {
    if (_syncing) return;
    if (sender.tag == 1000) {
        _colorHue = sender.floatValue;
        if (_colorSat < 0.04f) _colorSat = 0.30f;
    } else if (sender.tag == 1001) {
        _colorSat = sender.floatValue;
    } else if (sender.tag == 1002) {
        _colorVal = tone_from_slider(sender.floatValue);
    }
    [self commitColorFromHSV];
}

- (void)onToggleAdvanced:(id)sender {
    (void)sender;
    self.advExpanded = !self.advExpanded;
    [self applyLayoutHeight:YES];
}

- (void)onSlider:(NSSlider *)sender {
    if (_syncing) return;
    int idx = (int)sender.tag;
    if (idx < 0 || idx >= KNOB_SLIDER_COUNT) return;
    float v = sender.floatValue;
    set_knob_field(&_knobs, idx, v);
    _knobs.preset_id = knobs_clear_preset_id(_knobs.preset_id);
    _valLabels[idx].stringValue = format_knob_value(v, kKnobSpecs[idx].fmt_kind);
    [self refreshPresetButtons];
    if (_callback) _callback(_callbackCtx, SWITCHBLADE_MENU_GLASS_CHANGED, idx, &_knobs);
}

- (void)onStyleChanged:(NSSegmentedControl *)sender {
    if (_syncing) return;
    _knobs.native_style = (sender.selectedSegment == 1) ? 1.0f : 0.0f;
    _knobs.preset_id = knobs_clear_preset_id(_knobs.preset_id);
    [self refreshPresetButtons];
    if (_callback) _callback(_callbackCtx, SWITCHBLADE_MENU_GLASS_CHANGED, 99, &_knobs);
}

- (void)onPreset:(NSButton *)sender {
    if (_syncing) return;
    int32_t pid = (int32_t)sender.tag;
    if (_callback) _callback(_callbackCtx, SWITCHBLADE_MENU_GLASS_PRESET, pid, &_knobs);
}

- (void)promptRenamePresetId:(uint32_t)pid {
    Gui2KnobSavedPreset *item = knobs_find_preset(self.savedPresets, pid);
    if (!item) return;
    NSString *name = knobs_prompt_preset_name(self.panel, @"Rename Preset", @"Rename", item.name, &g_knobs_prompt_active);
    if (!name) return;
    [self storePendingName:name];
    if (_callback) _callback(_callbackCtx, SWITCHBLADE_MENU_GLASS_RENAME, (int32_t)pid, &_knobs);
}

- (void)promptDeletePresetId:(uint32_t)pid {
    Gui2KnobSavedPreset *item = knobs_find_preset(self.savedPresets, pid);
    if (!item) return;
    if (!knobs_confirm_delete_preset(self.panel, item.name, &g_knobs_prompt_active)) return;
    if (_callback) _callback(_callbackCtx, SWITCHBLADE_MENU_GLASS_DELETE, (int32_t)pid, &_knobs);
}

- (void)onNewPreset:(id)sender {
    (void)sender;
    if (self.savedPresets.count >= KNOB_MAX_SAVED_PRESETS) return;
    NSString *def = knobs_next_default_name(self.savedPresets);
    NSString *name = knobs_prompt_preset_name(self.panel, @"New Glass Preset", @"Save", def, &g_knobs_prompt_active);
    if (!name) return;
    [self storePendingName:name];
    if (_callback) _callback(_callbackCtx, SWITCHBLADE_MENU_GLASS_NEW, 0, &_knobs);
}

- (void)onRenameActive:(id)sender {
    (void)sender;
    [self promptRenamePresetId:[self targetSavedPresetId]];
}

- (void)onDeleteActive:(id)sender {
    (void)sender;
    [self promptDeletePresetId:[self targetSavedPresetId]];
}

- (void)onMenuRename:(NSMenuItem *)sender {
    [self promptRenamePresetId:(uint32_t)sender.tag];
}

- (void)onMenuDelete:(NSMenuItem *)sender {
    [self promptDeletePresetId:(uint32_t)sender.tag];
}

- (void)onReset:(id)sender {
    (void)sender;
    if (_callback) _callback(_callbackCtx, SWITCHBLADE_MENU_GLASS_PRESET, 1, &_knobs);
}

- (void)onCopy:(id)sender {
    (void)sender;
    if (_callback) _callback(_callbackCtx, SWITCHBLADE_MENU_GLASS_COPY, 0, &_knobs);
}

- (void)onSave:(id)sender {
    uint32_t target = [self targetSavedPresetId];
    if (target == 0) {
        [self onNewPreset:sender];
        return;
    }
    if (_callback) _callback(_callbackCtx, SWITCHBLADE_MENU_GLASS_SAVE, (int32_t)target, &_knobs);
}

- (void)onClose:(id)sender {
    (void)sender;
    if ([NSColorPanel sharedColorPanelExists] && [[NSColorPanel sharedColorPanel] isVisible]) {
        [[NSColorPanel sharedColorPanel] orderOut:nil];
    }
    [self.panel orderOut:nil];
    if (_callback) _callback(_callbackCtx, SWITCHBLADE_MENU_KNOBS_CLOSED, 0, &_knobs);
}

@end

void *gui2_knobs_create(Gui2KnobsCallback cb, void *ctx) {
    Gui2KnobsController *ctrl = [[Gui2KnobsController alloc] initWithCallback:cb ctx:ctx];
    return (__bridge_retained void *)ctrl;
}

void gui2_knobs_sync(void *handle, const SwitchbladeGlassKnobs *knobs) {
    if (!handle || !knobs) return;
    [(__bridge Gui2KnobsController *)handle syncFromKnobs:knobs];
}

void gui2_knobs_sync_presets(void *handle, const uint8_t *tsv, size_t len) {
    if (!handle) return;
    [(__bridge Gui2KnobsController *)handle syncPresetsFromBytes:tsv length:len];
}

uint64_t gui2_knobs_take_pending_name(void *handle, uint8_t *buf, uint64_t cap) {
    if (!handle) return 0;
    return (uint64_t)[(__bridge Gui2KnobsController *)handle takePendingName:buf cap:(size_t)cap];
}

void gui2_knobs_set_visible(void *handle, bool visible, NSRect launcherCardScreenRect) {
    if (!handle) return;
    Gui2KnobsController *ctrl = (__bridge Gui2KnobsController *)handle;
    if (visible) {
        [ctrl positionBesideLauncherFrame:launcherCardScreenRect];
        [ctrl.panel orderFrontRegardless];
        dispatch_async(dispatch_get_main_queue(), ^{ knobs_float_color_panel([NSColorPanel sharedColorPanel]); });
    } else {
        if ([NSColorPanel sharedColorPanelExists] && [[NSColorPanel sharedColorPanel] isVisible]) {
            [[NSColorPanel sharedColorPanel] orderOut:nil];
        }
        [ctrl.panel orderOut:nil];
    }
}

void gui2_knobs_destroy(void *handle) {
    if (!handle) return;
    Gui2KnobsController *ctrl = (__bridge_transfer Gui2KnobsController *)handle;
    [ctrl.panel close];
    ctrl = nil;
}
