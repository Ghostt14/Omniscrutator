// Menu bar status item icon, accessibility label, and context menu helpers
// (libs/switchblade_host/mac/status_item_mac.h).
#pragma once
#import <Cocoa/Cocoa.h>
#include <stdbool.h>
#include <string.h>
#include "../../ui/switchblade_mark.h"

static inline NSString *switchblade_status_bar_label(bool keep_awake) {
    return keep_awake ? @"Switchblade · Keep Awake On" : @"Switchblade";
}

// 20x20 pt template image. The diagonal mark runs bottom-left to top-right,
// leaving the bottom-right corner open for a crisp 4x4 pt Keep Awake badge dot.
static inline NSImage *switchblade_status_bar_image(bool keep_awake) {
    NSImage *img = [NSImage imageWithSize:NSMakeSize(20.0, 20.0) flipped:NO drawingHandler:^BOOL(NSRect dstRect) {
        CGContextRef ctx = NSGraphicsContext.currentContext.CGContext;
        if (!ctx) return NO;
        const CGFloat w = dstRect.size.width;
        const CGFloat h = dstRect.size.height;
        CGContextSaveGState(ctx);
        CGContextTranslateCTM(ctx, dstRect.origin.x, dstRect.origin.y);
        CGContextSetFillColorWithColor(ctx, NSColor.blackColor.CGColor);
        switchblade_mark(ctx, w, h);
        if (keep_awake) {
            const CGFloat s = (w < h ? w : h) / 20.0;
            const CGFloat d = 4.0 * s;
            const CGFloat inset = 2.0 * s;
            CGContextFillEllipseInRect(ctx, CGRectMake(w - inset - d, inset, d, d));
        }
        CGContextRestoreGState(ctx);
        return YES;
    }];
    img.template = YES;
    img.accessibilityDescription = switchblade_status_bar_label(keep_awake);
    return img;
}

// Updates only the icon, tooltip, and accessibility label so any live
// menu_bar_title (title, attributedTitle, imagePosition, item length) stays intact.
static inline void switchblade_apply_status_bar_icon(NSStatusBarButton *btn, bool keep_awake) {
    if (!btn) return;
    NSString *label = switchblade_status_bar_label(keep_awake);
    btn.image = switchblade_status_bar_image(keep_awake);
    btn.toolTip = label;
    btn.accessibilityLabel = label;
}

typedef struct {
    SEL join_meeting;
    SEL dismiss_meeting;
    SEL turn_off_keep_awake;
    SEL open_app;
    SEL open_schedule;
    SEL open_settings;
    SEL hide_icon;
    SEL quit_app;
} SwitchbladeStatusMenuActions;

static inline NSMenu *switchblade_build_status_bar_menu(
    id target,
    const char *meeting_utf8,
    bool keep_awake,
    SwitchbladeStatusMenuActions actions
) {
    NSMenu *menu = [[NSMenu alloc] initWithTitle:@"Switchblade"];
    bool has_top = false;

    bool can_dismiss = false;
    if (meeting_utf8 && meeting_utf8[0] != '\0') {
        NSString *title = nil;
        const char *tab = strchr(meeting_utf8, '\t');
        if (tab) {
            can_dismiss = (tab[1] == 'D' && tab[2] == '\0');
            size_t len = (size_t)(tab - meeting_utf8);
            if (len > 0) {
                title = [[NSString alloc] initWithBytes:meeting_utf8 length:len encoding:NSUTF8StringEncoding];
            }
        } else {
            title = [NSString stringWithUTF8String:meeting_utf8];
        }
        if (title.length > 0) {
            NSMenuItem *meetingItem = [[NSMenuItem alloc] initWithTitle:title action:actions.join_meeting keyEquivalent:@""];
            meetingItem.target = target;
            [menu addItem:meetingItem];
            has_top = true;
        }
    }

    if (can_dismiss && actions.dismiss_meeting) {
        NSMenuItem *dismissItem = [[NSMenuItem alloc] initWithTitle:@"Dismiss This Event" action:actions.dismiss_meeting keyEquivalent:@""];
        dismissItem.target = target;
        [menu addItem:dismissItem];
        has_top = true;
    }

    if (keep_awake) {
        NSMenuItem *awakeItem = [[NSMenuItem alloc] initWithTitle:@"Turn Off Keep Awake" action:actions.turn_off_keep_awake keyEquivalent:@""];
        awakeItem.target = target;
        [menu addItem:awakeItem];
        has_top = true;
    }

    if (has_top) [menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem *openItem = [[NSMenuItem alloc] initWithTitle:@"Open Switchblade" action:actions.open_app keyEquivalent:@""];
    openItem.target = target;
    [menu addItem:openItem];

    if (actions.open_schedule) {
        NSMenuItem *schedItem = [[NSMenuItem alloc] initWithTitle:@"Open Schedule" action:actions.open_schedule keyEquivalent:@""];
        schedItem.target = target;
        [menu addItem:schedItem];
    }

    NSMenuItem *settingsItem = [[NSMenuItem alloc] initWithTitle:@"Settings" action:actions.open_settings keyEquivalent:@","];
    settingsItem.keyEquivalentModifierMask = NSEventModifierFlagCommand;
    settingsItem.target = target;
    [menu addItem:settingsItem];

    NSMenuItem *hideItem = [[NSMenuItem alloc] initWithTitle:@"Hide Menu Bar Icon" action:actions.hide_icon keyEquivalent:@""];
    hideItem.target = target;
    [menu addItem:hideItem];

    [menu addItem:[NSMenuItem separatorItem]];

    NSMenuItem *quitItem = [[NSMenuItem alloc] initWithTitle:@"Quit Switchblade" action:actions.quit_app keyEquivalent:@"q"];
    quitItem.keyEquivalentModifierMask = NSEventModifierFlagCommand;
    quitItem.target = target;
    [menu addItem:quitItem];

    return menu;
}
