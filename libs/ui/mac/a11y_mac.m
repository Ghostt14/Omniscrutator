// Native macOS accessibility cache (libs/ui/mac/a11y_mac.m):
// Bridges incremental ui.slab.Access / TreeUpdate diffs (UiA11yNode) to persistent
// NSAccessibilityElement objects without touching mut App state during VoiceOver queries.
// Works headless when ns_view_or_null == NULL (zero display wakes or AppKit windows).
#if !__has_feature(objc_arc)
#error "libs/ui/mac requires -fobjc-arc"
#endif
#import <Cocoa/Cocoa.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "ui_abi.h"

#define A11Y_MAX_PARENT_DEPTH 128u

@class UiA11yStore;

static NSAccessibilityRole ns_role_for(uint8_t role) {
    switch (role) {
        case UI_A11Y_ROLE_GROUP:       return NSAccessibilityGroupRole;
        case UI_A11Y_ROLE_GRID:        return NSAccessibilityGridRole;
        case UI_A11Y_ROLE_SCROLL_VIEW: return NSAccessibilityScrollAreaRole;
        case UI_A11Y_ROLE_LIST:        return NSAccessibilityListRole;
        case UI_A11Y_ROLE_LIST_ITEM:   return NSAccessibilityRowRole;
        case UI_A11Y_ROLE_HEADING:     return NSAccessibilityStaticTextRole;
        case UI_A11Y_ROLE_LABEL:       return NSAccessibilityStaticTextRole;
        case UI_A11Y_ROLE_BUTTON:      return NSAccessibilityButtonRole;
        case UI_A11Y_ROLE_TEXT_FIELD:  return NSAccessibilityTextFieldRole;
        case UI_A11Y_ROLE_SWITCH:      return NSAccessibilityCheckBoxRole;
        case UI_A11Y_ROLE_DIALOG:      return NSAccessibilityGroupRole;
        case UI_A11Y_ROLE_EMBED:       return NSAccessibilityGroupRole;
        default:                       return NSAccessibilityGroupRole;
    }
}

static NSString *utf8_slice(const uint8_t *bytes, uint64_t total, uint32_t at, uint32_t len) {
    if (!bytes || len == 0u) return @"";
    uint64_t start = (uint64_t)at;
    uint64_t span = (uint64_t)len;
    if (start > total || span > total - start) return @"";
    NSString *s = [[NSString alloc] initWithBytes:bytes + start
                                           length:(NSUInteger)span
                                         encoding:NSUTF8StringEncoding];
    if (!s) {
        // Invalid UTF-8 bytes fall back to lossy ASCII '?' replacement rather than returning nil.
        NSMutableString *safe = [NSMutableString stringWithCapacity:(NSUInteger)span];
        for (uint64_t i = 0; i < span; i++) {
            uint8_t b = bytes[start + i];
            unichar ch = (b < 128u) ? (unichar)b : (unichar)'?';
            [safe appendFormat:@"%C", ch];
        }
        return safe;
    }
    return s;
}

@interface UiA11yElement : NSAccessibilityElement
@property (nonatomic, weak)   UiA11yStore *store;
@property (nonatomic, assign) uint64_t     nodeId;
@property (nonatomic, assign) uint64_t     parentId;
@property (nonatomic, assign) uint8_t      roleRaw;
@property (nonatomic, assign) uint8_t      flagsRaw;
@property (nonatomic, assign) float        relX;
@property (nonatomic, assign) float        relY;
@property (nonatomic, assign) float        relW;
@property (nonatomic, assign) float        relH;
@property (nonatomic, assign) uint32_t     posInSet;
@property (nonatomic, assign) uint32_t     setSize;
@property (nonatomic, copy)   NSString    *labelText;
@property (nonatomic, copy)   NSString    *valueText;
@property (nonatomic, assign) NSUInteger   orderIndex;
@property (nonatomic, assign) uint64_t     seenSeq;
@property (nonatomic, assign) uint64_t     addedSeq;
@property (nonatomic, assign) uint8_t      visitState;
@property (nonatomic, strong) NSMutableArray<UiA11yElement *> *childList;
- (void)invalidateElement;
@end

@interface UiA11yStore : NSObject
@property (nonatomic, weak)   NSView *hostView;
@property (nonatomic, assign) UiA11yActionCb actionCb;
@property (nonatomic, assign) void *actionCtx;
@property (nonatomic, assign) float uiScale;
@property (nonatomic, assign) uint64_t focusId;
@property (nonatomic, assign) uint64_t updateSeq;
@property (nonatomic, strong) NSMutableDictionary<NSNumber *, UiA11yElement *> *byId;
@property (nonatomic, strong) NSMutableArray<UiA11yElement *> *order;
@property (nonatomic, strong) NSMutableArray<UiA11yElement *> *roots;
- (NSRect)screenFrameForElement:(UiA11yElement *)el;
- (void)emitAction:(uint32_t)action nodeId:(uint64_t)nodeId;
- (void)rebuildLinks;
@end

@implementation UiA11yElement

- (instancetype)initWithNodeId:(uint64_t)nid store:(UiA11yStore *)store {
    self = [super init];
    if (self) {
        _nodeId = nid;
        _store = store;
        _labelText = @"";
        _valueText = @"";
        _childList = [NSMutableArray array];
    }
    return self;
}

- (BOOL)isAccessibilityElement {
    return YES;
}

- (NSAccessibilityRole)accessibilityRole {
    return ns_role_for(self.roleRaw);
}

- (NSAccessibilitySubrole)accessibilitySubrole {
    if (self.roleRaw == UI_A11Y_ROLE_LIST_ITEM) return NSAccessibilityTableRowSubrole;
    if (self.roleRaw == UI_A11Y_ROLE_DIALOG) return NSAccessibilityDialogSubrole;
    return nil;
}

- (NSString *)accessibilityRoleDescription {
    if (self.roleRaw == UI_A11Y_ROLE_HEADING) return @"heading";
    if (self.roleRaw == UI_A11Y_ROLE_DIALOG) return @"dialog";
    if (self.setSize > 0u && self.posInSet > 0u) {
        return [NSString stringWithFormat:@"%u of %u", self.posInSet, self.setSize];
    }
    return NSAccessibilityRoleDescription(self.accessibilityRole, self.accessibilitySubrole);
}

// Avoid duplicate VoiceOver speech: buttons speak via accessibilityTitle, static text
// (label/heading) speaks via accessibilityValue when valueText is empty, and matching
// labelText/valueText pairs are exposed only once.
- (NSString *)accessibilityLabel {
    if (self.labelText.length == 0) return nil;
    if (self.roleRaw == UI_A11Y_ROLE_BUTTON) return nil;
    // A switch speaks its label through accessibilityTitle and its state through the @0/@1 value.
    if (self.roleRaw == UI_A11Y_ROLE_SWITCH) return nil;
    if ((self.roleRaw == UI_A11Y_ROLE_LABEL || self.roleRaw == UI_A11Y_ROLE_HEADING) &&
        self.valueText.length == 0) {
        return nil;
    }
    if (self.valueText.length > 0 && [self.labelText isEqualToString:self.valueText]) return nil;
    return self.labelText;
}

- (NSString *)accessibilityTitle {
    if ((self.roleRaw == UI_A11Y_ROLE_BUTTON || self.roleRaw == UI_A11Y_ROLE_SWITCH) &&
        self.labelText.length > 0) {
        return self.labelText;
    }
    return nil;
}

- (id)accessibilityValue {
    // A check box value is always an explicit NSNumber: "off" must not read as "no value".
    if (self.roleRaw == UI_A11Y_ROLE_SWITCH) {
        return ((self.flagsRaw & UI_A11Y_FLAG_CHECKED) != 0u) ? @1 : @0;
    }
    if (self.valueText.length > 0) {
        if (self.roleRaw == UI_A11Y_ROLE_BUTTON && [self.valueText isEqualToString:self.labelText]) {
            return (self.flagsRaw & UI_A11Y_FLAG_CHECKED) != 0u ? @1 : nil;
        }
        return self.valueText;
    }
    if (self.roleRaw == UI_A11Y_ROLE_LABEL || self.roleRaw == UI_A11Y_ROLE_HEADING) {
        return self.labelText.length > 0 ? self.labelText : nil;
    }
    if ((self.flagsRaw & UI_A11Y_FLAG_CHECKED) != 0u) return @1;
    return nil;
}

// The OS may retain a removed object across a later reuse of the same id.
- (void)invalidateElement {
    self.store = nil;
    self.flagsRaw = UI_A11Y_FLAG_DISABLED;
    [self.childList removeAllObjects];
}

- (BOOL)isAccessibilityEnabled {
    return (self.flagsRaw & UI_A11Y_FLAG_DISABLED) == 0u;
}

- (BOOL)isAccessibilitySelected {
    return (self.flagsRaw & UI_A11Y_FLAG_SELECTED) != 0u;
}

- (BOOL)isAccessibilityExpanded {
    return (self.flagsRaw & UI_A11Y_FLAG_EXPANDED) != 0u;
}

- (BOOL)isAccessibilityFocused {
    UiA11yStore *st = self.store;
    return st != nil && st.focusId == self.nodeId && self.nodeId != 0uLL;
}

- (NSInteger)accessibilityNumberOfCharacters {
    return (NSInteger)self.valueText.length;
}

- (NSRange)accessibilitySelectedTextRange {
    NSView *view = self.store.hostView;
    if (self.roleRaw != UI_A11Y_ROLE_TEXT_FIELD || !self.isAccessibilityFocused ||
        ![view conformsToProtocol:@protocol(NSTextInputClient)]) return NSMakeRange(NSNotFound, 0);
    NSRange r = [(id<NSTextInputClient>)view selectedRange];
    // The host value excludes a marked, provisional replacement.
    if (r.location > self.valueText.length) return NSMakeRange(NSNotFound, 0);
    return NSMakeRange(r.location, MIN(r.length, self.valueText.length - r.location));
}

- (NSString *)accessibilitySelectedText {
    NSRange r = [self accessibilitySelectedTextRange];
    return r.location == NSNotFound ? nil : [self.valueText substringWithRange:r];
}

- (void)setAccessibilityFocused:(BOOL)focused {
    if (!focused) return;
    UiA11yStore *st = self.store;
    if (st) [st emitAction:UI_A11Y_ACT_FOCUS nodeId:self.nodeId];
}

- (NSInteger)accessibilityIndex {
    return self.posInSet > 0u ? (NSInteger)(self.posInSet - 1u) : 0;
}

- (NSInteger)accessibilityRowCount {
    if (self.roleRaw == UI_A11Y_ROLE_LIST && self.childList.count > 0) {
        for (UiA11yElement *child in self.childList) {
            if (child.setSize > 0u) return (NSInteger)child.setSize;
        }
        return (NSInteger)self.childList.count;
    }
    return 0;
}

- (id)accessibilityParent {
    UiA11yStore *st = self.store;
    if (!st) return nil;
    if (self.parentId != 0uLL) {
        UiA11yElement *p = st.byId[@(self.parentId)];
        if (p && p != self) return p;
    }
    return st.hostView;
}

- (NSArray *)accessibilityChildren {
    return [self.childList copy];
}

- (NSRect)accessibilityFrame {
    UiA11yStore *st = self.store;
    return st ? [st screenFrameForElement:self] : NSZeroRect;
}

- (BOOL)accessibilityPerformPress {
    if ((self.flagsRaw & UI_A11Y_FLAG_DISABLED) != 0u) return NO;
    UiA11yStore *st = self.store;
    if (!st) return NO;
    [st emitAction:UI_A11Y_ACT_PRESS nodeId:self.nodeId];
    return YES;
}

- (id)accessibilityHitTest:(NSPoint)point {
    NSArray<UiA11yElement *> *kids = self.childList;
    for (NSInteger i = (NSInteger)kids.count - 1; i >= 0; i--) {
        UiA11yElement *child = kids[(NSUInteger)i];
        id hit = [child accessibilityHitTest:point];
        if (hit) return hit;
    }
    return NSPointInRect(point, [self accessibilityFrame]) ? self : nil;
}

@end

static uint64_t next_update_seq(UiA11yStore *st) {
    st.updateSeq += 1uLL;
    if (st.updateSeq == 0uLL) {
        for (UiA11yElement *el in st.byId.allValues) {
            el.seenSeq = 0uLL;
            el.addedSeq = 0uLL;
        }
        st.updateSeq = 1uLL;
    }
    return st.updateSeq;
}

@implementation UiA11yStore

- (instancetype)initWithView:(NSView *)view cb:(UiA11yActionCb)cb ctx:(void *)ctx {
    self = [super init];
    if (self) {
        _hostView = view;
        _actionCb = cb;
        _actionCtx = ctx;
        _uiScale = 1.0f;
        _focusId = 0uLL;
        _updateSeq = 0uLL;
        _byId = [NSMutableDictionary dictionary];
        _order = [NSMutableArray array];
        _roots = [NSMutableArray array];
    }
    return self;
}

- (NSRect)screenFrameForElement:(UiA11yElement *)el {
    double ax = isfinite(el.relX) ? (double)el.relX : 0.0;
    double ay = isfinite(el.relY) ? (double)el.relY : 0.0;
    uint64_t pid = el.parentId;
    uint32_t depth = 0u;
    while (pid != 0uLL && depth < A11Y_MAX_PARENT_DEPTH) {
        UiA11yElement *p = self.byId[@(pid)];
        if (!p || p == el) break;
        if (isfinite(p.relX)) ax += (double)p.relX;
        if (isfinite(p.relY)) ay += (double)p.relY;
        pid = p.parentId;
        depth++;
    }
    double rw = (isfinite(el.relW) && el.relW > 0.0f) ? (double)el.relW : 0.0;
    double rh = (isfinite(el.relH) && el.relH > 0.0f) ? (double)el.relH : 0.0;
    double sc = (isfinite(self.uiScale) && self.uiScale > 0.0f) ? (double)self.uiScale : 1.0;
    NSRect vr = NSMakeRect(ax * sc, ay * sc, rw * sc, rh * sc);
    NSView *view = self.hostView;
    if (!view || !view.window) return vr;
    NSRect wr = [view convertRect:vr toView:nil];
    return [view.window convertRectToScreen:wr];
}

- (void)emitAction:(uint32_t)action nodeId:(uint64_t)nodeId {
    if (self.actionCb && nodeId != 0uLL) {
        self.actionCb(self.actionCtx, action, nodeId);
    }
}

// Blood normally sends a forest in declaration order. A parent on the active path
// must precede its child, which proves acyclicity without a second walk. The order
// array retains every element while we replace child lists. A partial update may
// legitimately put a parent later (or omit it); rebuild from scratch in that case.
- (BOOL)linkPreorder {
    UiA11yElement *path[A11Y_MAX_PARENT_DEPTH];
    NSUInteger depth = 0;
    [self.roots removeAllObjects];
    for (UiA11yElement *el in self.order) {
        uint64_t parent = el.parentId;
        if (!parent) {
            depth = 0;
        } else {
            while (depth && path[depth - 1].nodeId != parent) depth--;
            if (!depth) return NO;
        }
        if (depth == A11Y_MAX_PARENT_DEPTH) return NO;
        [el.childList removeAllObjects];
        if (depth) [path[depth - 1].childList addObject:el];
        else [self.roots addObject:el];
        path[depth++] = el;
    }
    return YES;
}

- (void)rebuildLinks {
    if ([self linkPreorder]) return;
    [self.roots removeAllObjects];
    for (UiA11yElement *el in self.order) {
        [el.childList removeAllObjects];
        el.visitState = 0u;
    }
    // O(N) 3-color parent-chain cycle detection (0 = unvisited, 1 = active path, 2 = acyclic).
    // Clears parentId on the broken edge so accessibilityParent and screenFrameForElement: never loop,
    // while leaving unresolved (not-yet-inserted) parentIds intact for future incremental updates.
    NSMutableArray<UiA11yElement *> *path = [NSMutableArray array];
    for (UiA11yElement *start in self.order) {
        UiA11yElement *cur = start;
        if (cur.visitState == 2u) continue;
        [path removeAllObjects];
        while (cur && cur.visitState == 0u) {
            cur.visitState = 1u;
            [path addObject:cur];
            cur = (cur.parentId != 0uLL) ? self.byId[@(cur.parentId)] : nil;
        }
        if (cur && cur.visitState == 1u) {
            cur.parentId = 0uLL;
        }
        for (UiA11yElement *visited in path) {
            visited.visitState = 2u;
        }
    }
    // Link children in strict declaration order (never hash-sorted by nodeId).
    for (UiA11yElement *el in self.order) {
        UiA11yElement *p = (el.parentId != 0uLL) ? self.byId[@(el.parentId)] : nil;
        if (p && p != el) {
            [p.childList addObject:el];
        } else {
            [self.roots addObject:el];
        }
    }
}

@end

struct UiMacA11y {
    // Retained UiA11yStore via CFBridgingRetain so no ARC strong pointers sit inside calloc memory.
    void *store_ref;
};

static inline UiA11yStore *store_of(UiMacA11y *a) {
    return (a && a->store_ref) ? (__bridge UiA11yStore *)a->store_ref : nil;
}

UiMacA11y *ui_mac_a11y_create(void *ns_view_or_null, UiA11yActionCb cb, void *ctx) {
    UiMacA11y *a = calloc(1, sizeof(UiMacA11y));
    if (!a) return NULL;
    @autoreleasepool {
        NSView *view = ns_view_or_null ? (__bridge NSView *)ns_view_or_null : nil;
        UiA11yStore *st = [[UiA11yStore alloc] initWithView:view cb:cb ctx:ctx];
        a->store_ref = (void *)CFBridgingRetain(st);
    }
    return a;
}

void ui_mac_a11y_set_ui_scale(UiMacA11y *a, float ui_scale) {
    UiA11yStore *st = store_of(a);
    if (!st || !isfinite(ui_scale) || !(ui_scale > 0.0f)) return;
    st.uiScale = ui_scale;
}

bool ui_mac_a11y_update(
    UiMacA11y *a,
    const UiA11yNode *nodes, uint64_t node_count,
    const uint64_t *removed, uint64_t removed_count,
    const uint8_t *text_bytes, uint64_t text_len,
    uint64_t focus_id, bool has_focus
) {
    UiA11yStore *st = store_of(a);
    if (!st) return false;
    if (node_count > 0 && !nodes) return false;
    if (removed_count > 0 && !removed) return false;
    @autoreleasepool {
        uint64_t prev_focus = st.focusId;
        UiA11yElement *prev_focus_el = (prev_focus != 0uLL) ? st.byId[@(prev_focus)] : nil;
        bool structure_changed = false;
        bool bounds_changed = false;
        bool field_bounds_changed = false;
        NSMutableIndexSet *deleted = nil;
        for (uint64_t i = 0; i < removed_count; i++) {
            NSNumber *key = @(removed[i]);
            UiA11yElement *el = st.byId[key];
            if (el) {
                if (el.roleRaw == UI_A11Y_ROLE_TEXT_FIELD) field_bounds_changed = true;
                if (!deleted) deleted = [NSMutableIndexSet indexSet];
                [deleted addIndex:el.orderIndex];
                [el invalidateElement];
                [st.byId removeObjectForKey:key];
                structure_changed = true;
            }
            if (st.focusId == removed[i]) st.focusId = 0uLL;
        }
        if (deleted) {
            NSMutableArray<UiA11yElement *> *order = st.order;
            [order removeObjectsAtIndexes:deleted];
            for (NSUInteger i = deleted.firstIndex; i < order.count; i++) order[i].orderIndex = i;
        }

        NSView *view = st.hostView;
        NSMutableArray<UiA11yElement *> *title_changed_els = nil;
        NSMutableArray<UiA11yElement *> *value_changed_els = nil;
        uint64_t seq = next_update_seq(st);
        NSUInteger distinct_count = 0;
        bool has_new = false;
        bool existing_reordered = false;
        bool full_reordered = false;
        NSUInteger prev_existing_idx = 0;
        bool have_prev_existing = false;
        NSUInteger prev_any_idx = 0;
        bool have_prev_any = false;

        for (uint64_t i = 0; i < node_count; i++) {
            const UiA11yNode *n = &nodes[i];
            if (n->id == 0uLL) continue;
            NSNumber *key = @(n->id);
            UiA11yElement *el = st.byId[key];
            bool is_new = (el == nil);
            if (is_new) {
                has_new = true;
                el = [[UiA11yElement alloc] initWithNodeId:n->id store:st];
                el.orderIndex = st.order.count;
                el.addedSeq = seq;
                st.byId[key] = el;
                [st.order addObject:el];
                structure_changed = true;
            } else if (el.parentId != n->parent) {
                structure_changed = true;
            }
            if (el.seenSeq != seq) {
                el.seenSeq = seq;
                distinct_count++;
                NSUInteger idx = el.orderIndex;
                if (!is_new) {
                    if (have_prev_existing && idx < prev_existing_idx) existing_reordered = true;
                    prev_existing_idx = idx;
                    have_prev_existing = true;
                }
                if (have_prev_any && idx < prev_any_idx) full_reordered = true;
                prev_any_idx = idx;
                have_prev_any = true;
            }
            NSString *next_label = utf8_slice(text_bytes, text_len, n->label_at, n->label_len);
            NSString *next_value = utf8_slice(text_bytes, text_len, n->value_at, n->value_len);
            if (!is_new) {
                if (el.relX != n->x || el.relY != n->y || el.relW != n->w || el.relH != n->h ||
                    el.roleRaw != n->role) {
                    bounds_changed = true;
                }
                if (view) {
                    bool label_diff = ![el.labelText isEqualToString:next_label];
                    bool value_diff = ![el.valueText isEqualToString:next_value];
                    bool checked_diff = ((el.flagsRaw ^ n->flags) & UI_A11Y_FLAG_CHECKED) != 0u;
                    if ((n->role == UI_A11Y_ROLE_BUTTON || n->role == UI_A11Y_ROLE_SWITCH) && label_diff) {
                        if (!title_changed_els) title_changed_els = [NSMutableArray array];
                        [title_changed_els addObject:el];
                    }
                    bool static_text_diff = (n->role == UI_A11Y_ROLE_LABEL || n->role == UI_A11Y_ROLE_HEADING) &&
                                            label_diff && next_value.length == 0;
                    if (value_diff || checked_diff || static_text_diff) {
                        if (!value_changed_els) value_changed_els = [NSMutableArray array];
                        [value_changed_els addObject:el];
                    }
                }
            }
            if ((el.roleRaw == UI_A11Y_ROLE_TEXT_FIELD || n->role == UI_A11Y_ROLE_TEXT_FIELD) &&
                (is_new || el.roleRaw != n->role || el.flagsRaw != n->flags || el.relX != n->x ||
                 el.relY != n->y || el.relW != n->w || el.relH != n->h)) field_bounds_changed = true;
            el.parentId = n->parent;
            el.roleRaw = n->role;
            el.flagsRaw = n->flags;
            el.relX = n->x;
            el.relY = n->y;
            el.relW = n->w;
            el.relH = n->h;
            el.posInSet = n->pos_in_set;
            el.setSize = n->set_size;
            el.labelText = next_label;
            el.valueText = next_value;
        }

        if (distinct_count == st.order.count && full_reordered) {
            uint64_t rseq = next_update_seq(st);
            NSMutableArray<UiA11yElement *> *rebuilt = [NSMutableArray arrayWithCapacity:st.order.count];
            for (uint64_t i = 0; i < node_count; i++) {
                if (nodes[i].id == 0uLL) continue;
                NSNumber *k = @(nodes[i].id);
                UiA11yElement *el = st.byId[k];
                if (!el || el.seenSeq == rseq) continue;
                el.seenSeq = rseq;
                el.orderIndex = rebuilt.count;
                [rebuilt addObject:el];
            }
            st.order = rebuilt;
            structure_changed = true;
        } else if (existing_reordered || full_reordered) {
            if (existing_reordered) {
                NSMutableArray<NSNumber *> *slots = [NSMutableArray array];
                for (NSUInteger idx = 0; idx < st.order.count; idx++) {
                    UiA11yElement *el = st.order[idx];
                    if (el && el.seenSeq == seq && el.addedSeq != seq) {
                        [slots addObject:@(idx)];
                    }
                }
                uint64_t eseq = next_update_seq(st);
                NSUInteger out_pos = 0;
                for (uint64_t i = 0; i < node_count && out_pos < slots.count; i++) {
                    if (nodes[i].id == 0uLL) continue;
                    NSNumber *k = @(nodes[i].id);
                    UiA11yElement *el = st.byId[k];
                    if (!el || el.addedSeq == seq || el.seenSeq == eseq) continue;
                    el.seenSeq = eseq;
                    NSUInteger slot = slots[out_pos++].unsignedIntegerValue;
                    st.order[slot] = el;
                    el.orderIndex = slot;
                }
            }
            if (has_new && full_reordered) {
                uint64_t nseq = next_update_seq(st);
                NSMutableDictionary<NSNumber *, NSMutableArray<UiA11yElement *> *> *before = [NSMutableDictionary dictionary];
                NSMutableArray<UiA11yElement *> *pending_new = [NSMutableArray array];
                for (uint64_t i = 0; i < node_count; i++) {
                    if (nodes[i].id == 0uLL) continue;
                    NSNumber *k = @(nodes[i].id);
                    UiA11yElement *el = st.byId[k];
                    if (!el || el.seenSeq == nseq) continue;
                    el.seenSeq = nseq;
                    if (el.addedSeq == seq) {
                        [pending_new addObject:el];
                    } else if (pending_new.count > 0) {
                        before[k] = pending_new;
                        pending_new = [NSMutableArray array];
                    }
                }
                NSMutableArray<UiA11yElement *> *rebuilt = [NSMutableArray arrayWithCapacity:st.order.count];
                for (UiA11yElement *el in st.order) {
                    if (el.addedSeq == seq) continue;
                    for (UiA11yElement *added in before[@(el.nodeId)]) {
                        added.orderIndex = rebuilt.count;
                        [rebuilt addObject:added];
                    }
                    el.orderIndex = rebuilt.count;
                    [rebuilt addObject:el];
                }
                for (UiA11yElement *added in pending_new) {
                    added.orderIndex = rebuilt.count;
                    [rebuilt addObject:added];
                }
                st.order = rebuilt;
            }
            structure_changed = true;
        }

        if (structure_changed) [st rebuildLinks];
        if (field_bounds_changed && view.window) [view.window invalidateCursorRectsForView:view];

        uint64_t next_focus = st.focusId;
        if (has_focus) {
            next_focus = (focus_id != 0uLL && st.byId[@(focus_id)] != nil) ? focus_id : 0uLL;
        }
        st.focusId = next_focus;
        UiA11yElement *next_focus_el = (next_focus != 0uLL) ? st.byId[@(next_focus)] : nil;
        bool focus_changed = (next_focus != prev_focus) || (next_focus_el != prev_focus_el);

        if (view) {
            if (structure_changed || bounds_changed) {
                NSAccessibilityPostNotification(view, NSAccessibilityLayoutChangedNotification);
            }
            for (UiA11yElement *tel in title_changed_els) {
                NSAccessibilityPostNotification(tel, NSAccessibilityTitleChangedNotification);
            }
            for (UiA11yElement *vel in value_changed_els) {
                NSAccessibilityPostNotification(vel, NSAccessibilityValueChangedNotification);
            }
            if (focus_changed) {
                id target = next_focus_el ? (id)next_focus_el : (id)view;
                NSAccessibilityPostNotification(target, NSAccessibilityFocusedUIElementChangedNotification);
            }
        }
    }
    return true;
}

bool ui_mac_a11y_announce(UiMacA11y *a, const uint8_t *text, uint64_t text_len, bool polite) {
    UiA11yStore *st = store_of(a);
    if (!st || !text || text_len == 0u) return false;
    @autoreleasepool {
        uint32_t clamped = text_len > UINT32_MAX ? UINT32_MAX : (uint32_t)text_len;
        NSString *msg = utf8_slice(text, text_len, 0u, clamped);
        if (msg.length == 0) return false;
        NSView *view = st.hostView;
        if (view && view.window) {
            NSAccessibilityPriorityLevel prio = polite
                ? NSAccessibilityPriorityMedium
                : NSAccessibilityPriorityHigh;
            NSDictionary *info = @{
                NSAccessibilityAnnouncementKey: msg,
                NSAccessibilityPriorityKey: @(prio),
            };
            NSAccessibilityPostNotificationWithUserInfo(
                view.window,
                NSAccessibilityAnnouncementRequestedNotification,
                info
            );
        }
    }
    return true;
}

// Cursor rects follow the same committed bounds as accessibility hit testing.
// No global NSCursor changes, even during a modal tracking loop.
void ui_mac_a11y_reset_cursor_rects(UiMacA11y *a) {
    UiA11yStore *st = store_of(a);
    NSView *view = st.hostView;
    if (!view.window) return;
    for (UiA11yElement *el in st.byId.objectEnumerator) {
        if (el.roleRaw != UI_A11Y_ROLE_TEXT_FIELD || !el.isAccessibilityEnabled) continue;
        NSRect rect = [view.window convertRectFromScreen:el.accessibilityFrame];
        rect = NSIntersectionRect([view convertRect:rect fromView:nil], view.visibleRect);
        if (!NSIsEmptyRect(rect)) [view addCursorRect:rect cursor:NSCursor.IBeamCursor];
    }
}

void *ui_mac_a11y_root_children(UiMacA11y *a) {
    UiA11yStore *st = store_of(a);
    if (!st) return NULL;
    return (__bridge void *)st.roots;
}

void *ui_mac_a11y_focused_element(UiMacA11y *a) {
    UiA11yStore *st = store_of(a);
    if (!st || st.focusId == 0uLL) return NULL;
    UiA11yElement *el = st.byId[@(st.focusId)];
    return el ? (__bridge void *)el : NULL;
}

void *ui_mac_a11y_hit_test(UiMacA11y *a, float screen_x, float screen_y) {
    UiA11yStore *st = store_of(a);
    if (!st) return NULL;
    NSPoint pt = NSMakePoint((CGFloat)screen_x, (CGFloat)screen_y);
    NSArray<UiA11yElement *> *roots = st.roots;
    for (NSInteger i = (NSInteger)roots.count - 1; i >= 0; i--) {
        UiA11yElement *r = roots[(NSUInteger)i];
        id hit = [r accessibilityHitTest:pt];
        if (hit) return (__bridge void *)hit;
    }
    return NULL;
}

uint64_t ui_mac_a11y_node_count(UiMacA11y *a) {
    UiA11yStore *st = store_of(a);
    return st ? (uint64_t)st.byId.count : 0uLL;
}

void ui_mac_a11y_detach(UiMacA11y *a) {
    UiA11yStore *st = store_of(a);
    if (!st) return;
    st.hostView = nil;
    st.actionCb = NULL;
    st.actionCtx = NULL;
}

void ui_mac_a11y_destroy(UiMacA11y *a) {
    if (!a) return;
    @autoreleasepool {
        if (a->store_ref) {
            UiA11yStore *st = (UiA11yStore *)CFBridgingRelease(a->store_ref);
            a->store_ref = NULL;
            st.hostView = nil;
            st.actionCb = NULL;
            st.actionCtx = NULL;
            for (UiA11yElement *el in st.order) {
                [el invalidateElement];
            }
            [st.roots removeAllObjects];
            [st.order removeAllObjects];
            [st.byId removeAllObjects];
        }
    }
    free(a);
}
