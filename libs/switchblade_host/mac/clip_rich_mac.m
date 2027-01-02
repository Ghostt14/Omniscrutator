// Rich clipboard flavors (libs/switchblade_host/mac/clip_rich_mac.m, #182):
// - Reads the RTF or HTML an app put beside the text the last poll returned, only while the pasteboard
//   is still that change, not concealed and not from a password manager; an oversized flavor is skipped.
// - Writes or pastes a clip back with its RTF and HTML on one pasteboard item, so rich editors keep the
//   formatting and plain-text fields still read the string.
#include "desktop_internal.h"
#include <string.h>

static NSPasteboardType clip_rich_type(uint64_t fmt) {
    return fmt == 0uLL ? NSPasteboardTypeRTF : NSPasteboardTypeHTML;
}

uint64_t switchblade_mac_clipboard_read_rich(uint64_t host, uint64_t fmt, uint8_t *out_buf, uint64_t out_cap) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !out_buf || out_cap == 0 || fmt > 1uLL || d->headless) return 0;
    @autoreleasepool {
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        if (pb.changeCount != d->pb_last_change_count) return 0;
        NSRunningApplication *front = [[NSWorkspace sharedWorkspace] frontmostApplication];
        if (g2_pasteboard_has_concealed_marker(pb) || (front && ax_is_password_manager_bundle(front.bundleIdentifier))) return 0;
        NSPasteboardType type = clip_rich_type(fmt);
        if ([pb availableTypeFromArray:@[type]] == nil) return 0;
        // stringForType: joins plain text across all items, while dataForType: returns only the
        // first item carrying this flavor. Require a single item (failing closed on nil) so one
        // item's RTF or HTML is never paired with combined multi-item plain text.
        NSArray<NSPasteboardItem *> *items = pb.pasteboardItems;
        if (!items || items.count != 1) return 0;
        NSData *data = [pb dataForType:type];
        if (pb.changeCount != d->pb_last_change_count) return 0;
        if (!data || data.length == 0 || (uint64_t)data.length > out_cap) return 0;
        memcpy(out_buf, data.bytes, data.length);
        return (uint64_t)data.length;
    }
}

static bool clip_rich_write_item(NSPasteboard *pb, NSString *text, const uint8_t *rtf, uint64_t rtf_len, const uint8_t *html, uint64_t html_len) {
    NSPasteboardItem *item = [[NSPasteboardItem alloc] init];
    if (![item setString:text forType:NSPasteboardTypeString]) return false;
    if (rtf && rtf_len > 0) [item setData:[NSData dataWithBytes:rtf length:(NSUInteger)rtf_len] forType:NSPasteboardTypeRTF];
    if (html && html_len > 0) [item setData:[NSData dataWithBytes:html length:(NSUInteger)html_len] forType:NSPasteboardTypeHTML];
    [pb clearContents];
    return [pb writeObjects:@[item]] ? true : false;
}

uint64_t switchblade_mac_write_clipboard_rich(uint64_t host, const uint8_t *text, uint64_t text_len, const uint8_t *rtf, uint64_t rtf_len, const uint8_t *html, uint64_t html_len) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !text || text_len == 0 || d->headless) return 0;
    @autoreleasepool {
        NSString *str = g2_ns_from_utf8(text, text_len);
        if (!str || str.length == 0) return 0;
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        bool ok = clip_rich_write_item(pb, str, rtf, rtf_len, html, html_len);
        if (ok) switchblade_clip_mark_seen(d, pb.changeCount);
        return ok ? 1uLL : 0uLL;
    }
}

uint64_t switchblade_mac_ax_paste_back_rich(uint64_t host, const uint8_t *text, uint64_t text_len, const uint8_t *rtf, uint64_t rtf_len, const uint8_t *html, uint64_t html_len) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!d || !text || text_len == 0 || d->headless) return 0;
    @autoreleasepool {
        NSString *str = g2_ns_from_utf8(text, text_len);
        if (!str || str.length == 0) return 0;
        NSData *rtf_data = (rtf && rtf_len > 0) ? [NSData dataWithBytes:rtf length:(NSUInteger)rtf_len] : nil;
        NSData *html_data = (html && html_len > 0) ? [NSData dataWithBytes:html length:(NSUInteger)html_len] : nil;
        return desktop_run_paste_back_tx(host, d, true, 0uLL, ^bool(NSPasteboard *pb) {
            return clip_rich_write_item(pb, str, rtf_data.bytes, (uint64_t)rtf_data.length, html_data.bytes, (uint64_t)html_data.length);
        });
    }
}
