// Localized Notification Center dismiss-action matching for macOS Accessibility.
// Reads NotificationCenter.app's own Localizable.loctable once so Clear, Clear All,
// and Close match in any system language (including when Switchblade uses a different
// per-app language).
#pragma once
#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>

static inline NSString *sb_nc_dismiss_action_label(NSString *raw) {
    if (!raw || raw.length == 0) return @"";
    if ([raw hasPrefix:@"Name:"]) {
        NSString *rest = [raw substringFromIndex:5];
        NSRange nl = [rest rangeOfString:@"\n"];
        return (nl.location != NSNotFound) ? [rest substringToIndex:nl.location] : rest;
    }
    return raw;
}

static inline void sb_nc_add_dismiss_value(NSMutableSet<NSString *> *dst, id val) {
    if ([val isKindOfClass:[NSString class]] && [(NSString *)val length] > 0) {
        [dst addObject:(NSString *)val];
    }
}

static inline void sb_nc_load_dismiss_labels(NSDictionary *loctable,
                                             NSMutableSet<NSString *> *clear_out,
                                             NSMutableSet<NSString *> *close_out) {
    [clear_out addObject:@"Clear"];
    [clear_out addObject:@"Clear All"];
    [close_out addObject:@"Close"];
    if (![loctable isKindOfClass:[NSDictionary class]]) return;
    for (id key in loctable) {
        id entry = loctable[key];
        if (![entry isKindOfClass:[NSDictionary class]]) continue;
        NSDictionary *strings = (NSDictionary *)entry;
        sb_nc_add_dismiss_value(clear_out, strings[@"Clear"]);
        sb_nc_add_dismiss_value(clear_out, strings[@"Clear All"]);
        sb_nc_add_dismiss_value(close_out, strings[@"Close"]);
    }
}

static inline void sb_nc_default_dismiss_labels(NSSet<NSString *> **clear_out,
                                                NSSet<NSString *> **close_out) {
    static NSSet<NSString *> *s_clear = nil;
    static NSSet<NSString *> *s_close = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSMutableSet<NSString *> *clr = [NSMutableSet set];
        NSMutableSet<NSString *> *cls = [NSMutableSet set];
        NSString *nc_path = @"/System/Library/CoreServices/NotificationCenter.app";
        NSString *lt_path = [nc_path stringByAppendingPathComponent:@"Contents/Resources/Localizable.loctable"];
        NSDictionary *lt = [NSDictionary dictionaryWithContentsOfFile:lt_path];
        sb_nc_load_dismiss_labels(lt, clr, cls);
        if (!lt) {
            NSBundle *nc = [NSBundle bundleWithPath:nc_path];
            if (nc) {
                sb_nc_add_dismiss_value(clr, [nc localizedStringForKey:@"Clear" value:nil table:nil]);
                sb_nc_add_dismiss_value(clr, [nc localizedStringForKey:@"Clear All" value:nil table:nil]);
                sb_nc_add_dismiss_value(cls, [nc localizedStringForKey:@"Close" value:nil table:nil]);
            }
        }
        s_clear = [clr copy];
        s_close = [cls copy];
    });
    if (clear_out) *clear_out = s_clear;
    if (close_out) *close_out = s_close;
}

// Pick the best dismiss action from an AXUIElementCopyActionNames array, preferring
// Clear / Clear All over Close. Returns an unretained element owned by `actions`.
static inline CFStringRef sb_nc_pick_dismiss_action(CFArrayRef actions,
                                                    NSSet<NSString *> *clear_set,
                                                    NSSet<NSString *> *close_set) {
    if (!actions) return NULL;
    CFStringRef clear = NULL;
    CFStringRef close = NULL;
    CFIndex n = CFArrayGetCount(actions);
    for (CFIndex i = 0; i < n; i++) {
        CFStringRef a = (CFStringRef)CFArrayGetValueAtIndex(actions, i);
        if (!a || CFGetTypeID(a) != CFStringGetTypeID()) continue;
        NSString *label = sb_nc_dismiss_action_label((__bridge NSString *)a);
        if (!clear && [clear_set containsObject:label]) clear = a;
        else if (!close && [close_set containsObject:label]) close = a;
    }
    return clear ? clear : close;
}
