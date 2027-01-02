#pragma once

// Lower the launcher panel below NSModalPanelWindowLevel while a modal import dialog runs.
// AppKit's -[NSAlert runModal] resets the alert window to NSModalPanelWindowLevel, which would
// otherwise sit behind the launcher panel at NSStatusWindowLevel.
static inline void launcher_import_prepare_modal(NSWindow *launcher_panel, bool launcher_visible,
                                                 NSWindow *modal_window) {
    if (launcher_panel && (launcher_visible || launcher_panel.isVisible)) {
        launcher_panel.level = NSNormalWindowLevel;
    }
    if (modal_window) {
        modal_window.level = MAX(NSModalPanelWindowLevel, NSStatusWindowLevel + 1);
        modal_window.collectionBehavior = NSWindowCollectionBehaviorMoveToActiveSpace |
                                          NSWindowCollectionBehaviorFullScreenAuxiliary;
        modal_window.hidesOnDeactivate = NO;
    }
}

// The native chooser has closed. Show the complete Blood plan before the only write.
// Cancel is the default; Return carried over from the picker must never accept it.
static uint64_t launcher_import_review(uint64_t host, const uint8_t *lines, uint64_t len,
                                       uint64_t ready, uint64_t skipped, uint64_t expanding) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || d->headless || !lines || !len || !NSThread.isMainThread) return 0;
    @autoreleasepool {
        NSString *review = [[NSString alloc] initWithBytes:lines length:len encoding:NSUTF8StringEncoding];
        if (!review) return 0;
        NSAlert *a = [[NSAlert alloc] init];
        a.messageText = ready ? @"Review Import" : @"Nothing to Import";
        NSString *counts = [NSString stringWithFormat:@"%llu ready · %llu skipped", ready, skipped];
        a.informativeText = expanding && ready
            ? [counts stringByAppendingString:@"\nAutomatic snippet expansion is on. Eligible keywords will expand as you type in other apps."]
            : counts;
        NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(0, 0, 470, 270)];
        scroll.borderType = NSBezelBorder;
        scroll.hasVerticalScroller = YES;
        NSTextView *text = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, scroll.contentSize.width, 270)];
        text.editable = NO;
        text.selectable = YES;
        text.verticallyResizable = YES;
        text.horizontallyResizable = NO;
        text.autoresizingMask = NSViewWidthSizable;
        text.maxSize = NSMakeSize(CGFLOAT_MAX, CGFLOAT_MAX);
        text.textContainer.widthTracksTextView = YES;
        text.textContainerInset = NSMakeSize(8, 8);
        text.font = [NSFont systemFontOfSize:NSFont.systemFontSize];
        text.string = review;
        [text setAccessibilityLabel:@"Items to add and reasons for skipping items"];
        scroll.documentView = text;
        a.accessoryView = scroll;
        NSButton *cancel = [a addButtonWithTitle:ready ? @"Cancel" : @"Done"];
        cancel.keyEquivalent = @"\r";
        if (ready) {
            NSButton *accept = [a addButtonWithTitle:[NSString stringWithFormat:@"Import %llu", ready]];
            accept.keyEquivalent = @"\r";
            accept.keyEquivalentModifierMask = NSEventModifierFlagCommand;
        }
        if (!launcher_import_begin()) return 0;
        NSWindow *panel = desktop_window(d);
        [a layout];
        launcher_import_prepare_modal(panel, atomic_load(&d->visible), a.window);
        [NSApp activate];
        [a.window orderFrontRegardless];
        NSModalResponse choice = [a runModal];
        launcher_import_end();
        if (desktop_current() != d) return 0;
        (void)switchblade_mac_reassert_panel_key(host);
        return ready && choice == NSAlertSecondButtonReturn;
    }
}

// Prompt for a Raycast .rayconfig passphrase with an NSSecureTextField while keeping the alert
// above the lowered launcher panel. Returns UTF-8 bytes written (> 0), 0 on cancel, -2 on empty
// submission, or -1 on error / passphrase exceeding cap. Never logs or persists the passphrase.
static inline void launcher_import_zero(uint8_t *buf, uint64_t cap) {
    volatile uint8_t *p = buf;
    for (uint64_t i = 0; i < cap; i++) p[i] = 0;
}

static int64_t launcher_import_password(uint64_t host, uint64_t retry, uint8_t *buf, uint64_t cap) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || d->headless || !buf || cap == 0 || !NSThread.isMainThread) return -1;
    launcher_import_zero(buf, cap);
    @autoreleasepool {
        NSAlert *a = [[NSAlert alloc] init];
        a.messageText = @"Enter Backup Passphrase";
        a.informativeText = retry
            ? @"Incorrect passphrase. Enter the passphrase for this Raycast backup."
            : @"This Raycast .rayconfig backup is encrypted. The passphrase is used only in memory and is not saved.";
        NSSecureTextField *field = [[NSSecureTextField alloc] initWithFrame:NSMakeRect(0, 0, 300, 24)];
        field.placeholderString = @"Passphrase";
        [field setAccessibilityLabel:@"Backup passphrase"];
        a.accessoryView = field;
        NSButton *unlock = [a addButtonWithTitle:@"Unlock"];
        unlock.keyEquivalent = @"\r";
        NSButton *cancel = [a addButtonWithTitle:@"Cancel"];
        cancel.keyEquivalent = @"\x1b";
        if (!launcher_import_begin()) return 0;
        NSWindow *panel = desktop_window(d);
        [a layout];
        launcher_import_prepare_modal(panel, atomic_load(&d->visible), a.window);
        a.window.initialFirstResponder = field;
        [NSApp activate];
        [a.window orderFrontRegardless];
        NSModalResponse choice = [a runModal];
        launcher_import_end();
        if (desktop_current() != d) {
            field.stringValue = @"";
            return 0;
        }
        (void)switchblade_mac_reassert_panel_key(host);
        if (choice != NSAlertFirstButtonReturn) {
            field.stringValue = @"";
            return 0;
        }
        NSString *pw = field.stringValue ?: @"";
        if (pw.length == 0) {
            field.stringValue = @"";
            return -2;
        }
        NSUInteger used = 0;
        NSRange rem = NSMakeRange(0, 0);
        BOOL ok = [pw getBytes:buf
                     maxLength:(NSUInteger)cap
                    usedLength:&used
                      encoding:NSUTF8StringEncoding
                       options:0
                         range:NSMakeRange(0, pw.length)
                remainingRange:&rem];
        field.stringValue = @"";
        pw = nil;
        if (!ok || rem.length > 0 || used == 0) {
            launcher_import_zero(buf, cap);
            return -1;
        }
        return (int64_t)used;
    }
}