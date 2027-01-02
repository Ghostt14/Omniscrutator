// Async macOS Spotlight screenshot search (kMDItemIsScreenCapture == 1) for screenshots on disk.
// Included by sys_media_mac.m; no filesystem traversal, no Vision OCR on typing, no new permissions.
#pragma once
#import <CoreServices/CoreServices.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define SS_BUF_CAP      131072u
#define SS_QUERY_MAX    256u
#define SS_MAX_TOKENS   6u
#define SS_MD_MAX_COUNT 512
#define SS_OUT_LIMIT    120u

static char g_ss_buf[SS_BUF_CAP];
static G2TsvSlot g_ss_slot = G2_TSV_SLOT_INIT(g_ss_buf, true);
static atomic_uint_fast64_t g_ss_req_seq = 0uLL;

static dispatch_queue_t ss_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = g2_serial_queue("com.kitlangton.switchblade.screenshots", QOS_CLASS_USER_INITIATED);
    });
    return q;
}

static bool ss_is_image_path(NSString *path) {
    if (!path || path.length < 2u || ![path hasPrefix:@"/"]) return false;
    if ([path containsString:@"/../"] || [path hasSuffix:@"/.."] || [path containsString:@"/.Trash/"]) return false;
    NSString *ext = path.pathExtension.lowercaseString;
    if (ext.length == 0) return false;
    return [ext isEqualToString:@"png"] || [ext isEqualToString:@"jpg"] || [ext isEqualToString:@"jpeg"]
        || [ext isEqualToString:@"heic"] || [ext isEqualToString:@"heif"] || [ext isEqualToString:@"tiff"]
        || [ext isEqualToString:@"tif"] || [ext isEqualToString:@"webp"] || [ext isEqualToString:@"gif"]
        || [ext isEqualToString:@"bmp"];
}

static NSString *ss_escape_md_token(NSString *tok) {
    NSMutableString *out = [NSMutableString stringWithCapacity:tok.length + 4u];
    for (NSUInteger i = 0; i < tok.length; i++) {
        unichar c = [tok characterAtIndex:i];
        if (c < 0x20u || c == 0x7Fu) continue;
        if (c == '\\' || c == '"' || c == '\'' || c == '*' || c == '?') [out appendString:@"\\"];
        [out appendFormat:@"%C", c];
    }
    return out;
}

static NSString *ss_build_predicate(NSString *query, bool *is_search_out) {
    *is_search_out = false;
    if (!query || query.length == 0) return @"kMDItemIsScreenCapture == 1";
    NSCharacterSet *ws = [NSCharacterSet whitespaceAndNewlineCharacterSet];
    NSArray<NSString *> *parts = [query componentsSeparatedByCharactersInSet:ws];
    NSMutableString *pred = [NSMutableString stringWithString:@"kMDItemIsScreenCapture == 1"];
    NSUInteger used = 0;
    for (NSString *raw in parts) {
        if (raw.length == 0) continue;
        NSString *esc = ss_escape_md_token(raw);
        if (esc.length == 0) continue;
        [pred appendFormat:@" && (kMDItemFSName == \"*%@*\"cdw || kMDItemDisplayName == \"*%@*\"cdw || kMDItemTextContent == \"*%@*\"cdw)", esc, esc, esc];
        used++;
        if (used >= SS_MAX_TOKENS) break;
    }
    *is_search_out = (used > 0);
    return pred;
}

static uint64_t ss_attr_u64(MDItemRef item, CFStringRef key) {
    id v = CFBridgingRelease(MDItemCopyAttribute(item, key));
    if ([v isKindOfClass:[NSNumber class]]) {
        long long n = [(NSNumber *)v longLongValue];
        return n > 0 ? (uint64_t)n : 0uLL;
    }
    return 0uLL;
}

static uint64_t ss_attr_epoch_s(MDItemRef item) {
    id v = CFBridgingRelease(MDItemCopyAttribute(item, kMDItemContentCreationDate));
    if (![v isKindOfClass:[NSDate class]]) {
        v = CFBridgingRelease(MDItemCopyAttribute(item, kMDItemFSContentChangeDate));
    }
    if ([v isKindOfClass:[NSDate class]]) {
        double t = [(NSDate *)v timeIntervalSince1970];
        return t > 0.0 ? (uint64_t)t : 0uLL;
    }
    return 0uLL;
}

static NSString *ss_run_query(uint64_t req_seq, NSString *query) {
    bool is_search = false;
    NSString *pred = ss_build_predicate(query, &is_search);
    CFTypeRef sort_attrs[1] = { kMDItemFSContentChangeDate };
    CFArrayRef sort_arr = CFArrayCreate(kCFAllocatorDefault, sort_attrs, 1, &kCFTypeArrayCallBacks);
    MDQueryRef mq = MDQueryCreate(kCFAllocatorDefault, (__bridge CFStringRef)pred, NULL, sort_arr);
    if (sort_arr) CFRelease(sort_arr);
    if (!mq) {
        return [NSString stringWithFormat:@"ERR\t%llu\tunavailable\n", (unsigned long long)req_seq];
    }
    (void)MDQuerySetSortOptionFlagsForAttribute(mq, kMDItemFSContentChangeDate, kMDQueryReverseSortOrderFlag);
    MDQuerySetMaxCount(mq, SS_MD_MAX_COUNT);
    CFTypeRef scopes[1] = { kMDQueryScopeHome };
    CFArrayRef scope_arr = CFArrayCreate(kCFAllocatorDefault, scopes, 1, &kCFTypeArrayCallBacks);
    if (scope_arr) {
        MDQuerySetSearchScope(mq, scope_arr, 0);
        CFRelease(scope_arr);
    }
    Boolean ok = MDQueryExecute(mq, kMDQuerySynchronous);
    if (!ok) {
        CFRelease(mq);
        return [NSString stringWithFormat:@"ERR\t%llu\tunavailable\n", (unsigned long long)req_seq];
    }
    MDQueryDisableUpdates(mq);
    CFIndex total = MDQueryGetResultCount(mq);
    NSMutableArray<NSDictionary *> *rows = [NSMutableArray arrayWithCapacity:(NSUInteger)(total > 0 ? total : 1)];
    for (CFIndex i = 0; i < total; i++) {
        if (atomic_load(&g_ss_req_seq) != req_seq) {
            MDQueryStop(mq);
            CFRelease(mq);
            return nil;
        }
        MDItemRef item = (MDItemRef)MDQueryGetResultAtIndex(mq, i);
        if (!item) continue;
        id raw_path = CFBridgingRelease(MDItemCopyAttribute(item, kMDItemPath));
        if (![raw_path isKindOfClass:[NSString class]]) continue;
        NSString *path = (NSString *)raw_path;
        if (!ss_is_image_path(path)) continue;
        id raw_name = CFBridgingRelease(MDItemCopyAttribute(item, kMDItemFSName));
        NSString *name = ([raw_name isKindOfClass:[NSString class]] && [(NSString *)raw_name length] > 0)
            ? (NSString *)raw_name : path.lastPathComponent;
        if (name.length == 0 || [name hasPrefix:@"."]) continue;
        uint64_t mtime_s = ss_attr_epoch_s(item);
        uint64_t w = ss_attr_u64(item, kMDItemPixelWidth);
        uint64_t h = ss_attr_u64(item, kMDItemPixelHeight);
        uint64_t sz = ss_attr_u64(item, kMDItemFSSize);
        NSString *line = [NSString stringWithFormat:@"R\t%llu\t%llu\t%llu\t%llu\t%@\t%@\n",
            (unsigned long long)mtime_s, (unsigned long long)w, (unsigned long long)h,
            (unsigned long long)sz, g2_tsv_field_ns(name, 512u), g2_tsv_field_ns(path, PATH_MAX - 1u)];
        [rows addObject:@{ @"m": @(mtime_s), @"n": name, @"l": line }];
    }
    MDQueryStop(mq);
    CFRelease(mq);
    [rows sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
        uint64_t ma = [a[@"m"] unsignedLongLongValue];
        uint64_t mb = [b[@"m"] unsignedLongLongValue];
        if (ma != mb) return ma > mb ? NSOrderedAscending : NSOrderedDescending;
        return [(NSString *)a[@"n"] compare:(NSString *)b[@"n"]];
    }];
    NSUInteger keep = rows.count < SS_OUT_LIMIT ? rows.count : SS_OUT_LIMIT;
    NSMutableString *out = [NSMutableString stringWithCapacity:256u + keep * 140u];
    [out appendFormat:@"OK\t%llu\t%@\t%lu\n",
        (unsigned long long)req_seq, is_search ? @"search" : @"recent", (unsigned long)keep];
    for (NSUInteger i = 0; i < keep; i++) [out appendString:rows[i][@"l"]];
    return out;
}

static uint64_t ss_search_start(uint64_t host, uint64_t seq, const uint8_t *query, uint64_t query_len) {
    if (seq == 0) {
        atomic_store(&g_ss_req_seq, 0uLL);
        (void)g2_tsv_slot_next_seq(&g_ss_slot);
        uint8_t discard = 0;
        (void)g2_tsv_slot_read(&g_ss_slot, &discard, 1u, true);
        return 1u;
    }
    uint64_t h = switchblade_desktop_live_host(host);
    if (!h) return 0u;
    NSString *qstr = @"";
    if (query_len > 0) {
        if (!query) return 0u;
        size_t n = g2_utf8_floor(query, (size_t)query_len, SS_QUERY_MAX);
        qstr = g2_ns_from_utf8(query, (uint64_t)n);
        if (!qstr) return 0u;
    }
    atomic_store(&g_ss_req_seq, seq);
    uint64_t slot_seq = g2_tsv_slot_next_seq(&g_ss_slot);
    dispatch_async(ss_queue(), ^{
        @autoreleasepool {
            if (atomic_load(&g_ss_req_seq) != seq) return;
            NSString *payload = ss_run_query(seq, qstr);
            if (!payload || atomic_load(&g_ss_req_seq) != seq) return;
            if (g2_tsv_slot_store(&g_ss_slot, slot_seq, payload)) {
                (void)blood_ui_post_event(h, SWITCHBLADE_EV_TICK, 0u, SWITCHBLADE_TICK_ANIMATION, 0);
            }
        }
    });
    return 1u;
}
