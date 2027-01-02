// Synthetic regression tests for libs/switchblade_host/mac/sys_schedule_mac.m.
// Never instantiates EKEventStore or touches the user's calendars.
//
// Compile & run (also run with non-Gregorian -AppleLocale values to verify #548):
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework EventKit -framework AVFoundation \
//     tests/calendar_mac_test.m -o /tmp/sb_calendar_mac_test && \
//   /tmp/sb_calendar_mac_test -AppleLocale en_US@calendar=gregorian && \
//   /tmp/sb_calendar_mac_test -AppleLocale th_TH@calendar=buddhist && \
//   /tmp/sb_calendar_mac_test -AppleLocale ja_JP@calendar=japanese
#import "../libs/switchblade_host/mac/sys_schedule_mac.m"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int g_notify_count = 0;

uint64_t switchblade_mac_ax_is_trusted(void) { return 0; }
uint64_t gui2_contacts_perm_bits(void) { return 0; }
uint64_t gui2_media_perm_bits(void) { return 0; }
uint64_t switchblade_desktop_live_host(uint64_t host) { return host; }
void switchblade_desktop_notify_host(uint64_t host, int32_t menu_a) {
    (void)host;
    assert(menu_a == SWITCHBLADE_MENU_SCHEDULE_READY);
    g_notify_count++;
}
void switchblade_desktop_notify_b(uint64_t host, int32_t menu_a, int32_t b) {
    (void)host; (void)menu_a; (void)b;
}

static NSString *make_teams_url(NSUInteger total_len, NSString *suffix) {
    NSString *prefix = @"https://teams.microsoft.com/l/meetup-join/demo?context=";
    assert(total_len >= prefix.length + suffix.length);
    NSString *padded = [prefix stringByPaddingToLength:(total_len - suffix.length)
                                            withString:@"a"
                                       startingAtIndex:0];
    return [padded stringByAppendingString:suffix];
}

static NSArray<NSString *> *event_lines(NSString *tsv) {
    NSMutableArray<NSString *> *rows = [NSMutableArray array];
    for (NSString *line in [tsv componentsSeparatedByString:@"\n"]) {
        if ([line hasPrefix:@"EV\t"]) [rows addObject:line];
    }
    return rows;
}

static bool append_fixture(NSMutableString *out, size_t *out_bytes, size_t max_bytes,
    NSMutableSet<NSString *> *seen, NSUInteger *count,
    NSString *cal_name, NSString *title, NSString *loc, NSString *url, NSString *notes) {
    return switchblade_schedule_append_row(out, out_bytes, max_bytes, seen, count,
        1800000000LL, 1800001800LL, false, 96, 165, 250, @"60a5fa",
        cal_name, title, loc, url, notes, 0, 0, false);
}

// #548: Gregorian draft components stay in Gregorian year 2027 regardless of currentCalendar.
static void test_gregorian_draft_date(void) {
    NSTimeZone *tz = [NSTimeZone timeZoneWithName:@"Asia/Bangkok"];
    assert(tz != nil);
    NSDate *start = switchblade_schedule_draft_start_date(2027, 3, 16, 13, 0, tz);
    assert(start != nil);

    NSCalendar *greg = [NSCalendar calendarWithIdentifier:NSCalendarIdentifierGregorian];
    greg.timeZone = tz;
    assert([greg component:NSCalendarUnitYear fromDate:start] == 2027);
    assert([greg component:NSCalendarUnitMonth fromDate:start] == 3);
    assert([greg component:NSCalendarUnitDay fromDate:start] == 16);
    assert([greg component:NSCalendarUnitHour fromDate:start] == 13);
    assert([greg component:NSCalendarUnitMinute fromDate:start] == 0);

    // All-day +1 day calculation also uses the Gregorian calendar anchored to the same zone.
    NSCalendar *cal = switchblade_schedule_gregorian_calendar(tz);
    assert([cal.calendarIdentifier isEqualToString:NSCalendarIdentifierGregorian]);
    assert([cal.timeZone isEqualToTimeZone:tz]);
    NSDate *end = [cal dateByAddingUnit:NSCalendarUnitDay value:1 toDate:start options:0];
    assert([greg component:NSCalendarUnitYear fromDate:end] == 2027);
    assert([greg component:NSCalendarUnitMonth fromDate:end] == 3);
    assert([greg component:NSCalendarUnitDay fromDate:end] == 17);

    // Default (nil) time zone uses localTimeZone and still stays Gregorian.
    NSTimeZone *localTz = [NSTimeZone localTimeZone];
    NSDate *localStart = switchblade_schedule_draft_start_date(2027, 3, 16, 13, 0, nil);
    assert(localStart != nil);
    greg.timeZone = localTz;
    assert([greg component:NSCalendarUnitYear fromDate:localStart] == 2027);
    assert([greg component:NSCalendarUnitMonth fromDate:localStart] == 3);
    assert([greg component:NSCalendarUnitDay fromDate:localStart] == 16);
    assert([greg component:NSCalendarUnitHour fromDate:localStart] == 13);
    assert([greg component:NSCalendarUnitMinute fromDate:localStart] == 0);
}

// #549: simultaneous same-title events keep distinct rooms/links while collapsing mirrored copies.
static void test_simultaneous_same_title_dedupe(void) {
    NSMutableString *out = [NSMutableString stringWithString:@"STATUS\tok\n"];
    size_t out_bytes = (size_t)[out lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    NSUInteger count = 0;

    // Two distinct Meet URLs with the same title and times: both kept.
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"Standup", @"", @"https://meet.google.com/aaa-bbbb-ccc", @""));
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"Standup", @"", @"https://meet.google.com/xyz-abcd-efg", @""));
    assert(count == 2);

    // Mirrored copy on another calendar with different title case and same URL/room/notes: collapsed.
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Personal", @"standup", @"", @"https://meet.google.com/aaa-bbbb-ccc", @""));
    assert(count == 2);

    // Distinct links in location (empty URL): both kept.
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"Standup", @"https://meet.google.com/loc-one-room", @"", @""));
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"Standup", @"https://meet.google.com/loc-two-room", @"", @""));
    assert(count == 4);

    // Distinct links in notes (empty URL and location): both kept.
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"Standup", @"", @"", @"Join https://zoom.us/j/111"));
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"Standup", @"", @"", @"Join https://zoom.us/j/222"));
    assert(count == 6);

    // Case-sensitive query tokens in URL and 221-byte URLs differing only in the last byte.
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"Standup", @"", make_teams_url(221, @"A"), @""));
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"Standup", @"", make_teams_url(221, @"a"), @""));
    assert(count == 8);
    assert(event_lines(out).count == 8);
}

// #550: meeting URLs longer than 220 bytes survive intact up to SB_SCHED_URL_MAX_BYTES,
// control characters are sanitized, and the TSV buffer cap stops on whole UTF-8 rows.
static void test_long_meeting_urls_and_buffer_cap(void) {
    NSMutableString *out = [NSMutableString stringWithString:@"STATUS\tok\n"];
    size_t out_bytes = (size_t)[out lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    NSUInteger count = 0;

    NSString *u220 = make_teams_url(220, @"Z");
    NSString *u221 = make_teams_url(221, @"Z");
    NSString *u2048 = make_teams_url(SB_SCHED_URL_MAX_BYTES, @"Z");
    NSString *u2049 = make_teams_url(SB_SCHED_URL_MAX_BYTES + 1u, @"Z");
    NSString *uCtrl = @"https://teams.microsoft.com/l/meetup-join/demo?a=1\tb=2\nc=3\rd=4";

    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count, @"Work", @"T220", @"", u220, @""));
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count, @"Work", @"T221", @"", u221, @""));
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count, @"Work", @"T2048", @"", u2048, @""));
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count, @"Work", @"T2049", @"", u2049, @""));
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count, @"Work", @"TCtrl", @"", uCtrl, @""));
    assert(count == 5);

    // Round-trip through the real TSV slot read path.
    uint64_t seq = g2_tsv_slot_next_seq(&g_sched_slot);
    store_schedule_tsv(out, seq, 1);
    assert(g_notify_count == 1);
    static uint8_t read_buf[sizeof(g_sched_buf)];
    uint64_t n = switchblade_mac_schedule_read(1, read_buf, sizeof(read_buf));
    assert(n == out_bytes);
    NSString *got = [[NSString alloc] initWithBytes:read_buf length:(NSUInteger)n encoding:NSUTF8StringEncoding];
    NSArray<NSString *> *rows = event_lines(got);
    assert(rows.count == 5);

    NSArray<NSString *> *c0 = [rows[0] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *c1 = [rows[1] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *c2 = [rows[2] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *c3 = [rows[3] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *c4 = [rows[4] componentsSeparatedByString:@"\t"];
    assert(c0.count == 16 && [c0[10] isEqualToString:u220] && [c0[15] isEqualToString:@"0"]);
    assert(c1.count == 16 && [c1[10] isEqualToString:u221]);
    assert(c2.count == 16 && [c2[10] isEqualToString:u2048]);
    assert(c3.count == 16 && [c3[10] lengthOfBytesUsingEncoding:NSUTF8StringEncoding] == SB_SCHED_URL_MAX_BYTES);
    assert([c3[10] hasSuffix:@"a"]);
    assert(c4.count == 16 && [c4[10] isEqualToString:@"https://teams.microsoft.com/l/meetup-join/demo?a=1 b=2 c=3 d=4"]);

    // Tight buffer cap: a 2048-byte URL row fits once, and the second is rejected cleanly.
    NSMutableString *tight = [NSMutableString stringWithString:@"STATUS\tok\n"];
    size_t tight_bytes = (size_t)[tight lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    NSMutableSet<NSString *> *tight_seen = [NSMutableSet set];
    NSUInteger tight_count = 0;
    const size_t tight_cap = 2500u;
    assert(append_fixture(tight, &tight_bytes, tight_cap, tight_seen, &tight_count, @"Work", @"One", @"", u2048, @""));
    assert(tight_count == 1 && tight_bytes < tight_cap);
    size_t before = tight_bytes;
    assert(!append_fixture(tight, &tight_bytes, tight_cap, tight_seen, &tight_count, @"Work", @"Two", @"", u2048, @""));
    assert(tight_count == 1 && tight_bytes == before);
    assert([tight hasSuffix:@"\n"]);
}

static NSString *fmt_date_in_tz(NSDate *d, NSTimeZone *tz) {
    NSDateFormatter *f = [[NSDateFormatter alloc] init];
    f.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    f.calendar = [NSCalendar calendarWithIdentifier:NSCalendarIdentifierGregorian];
    f.timeZone = tz;
    f.dateFormat = @"yyyy-MM-dd HH:mm Z";
    return [f stringFromDate:d];
}

// #562: meeting links crossing or starting past the 160/320-byte location/notes preview caps are
// promoted intact into the URL column instead of being clipped to a bare homepage or dropped.
static void test_meeting_url_preserved_across_preview_caps(void) {
    NSString *base = @"https://meet.google.com/";
    NSString *roomA = @"https://meet.google.com/aaa-bbbb-ccc";
    NSString *roomB = @"https://meet.google.com/xyz-abcd-efg";
    NSString *locIntro = [@"" stringByPaddingToLength:(160u - base.length)
                                           withString:@"Agenda: "
                                      startingAtIndex:0];
    NSString *notesIntro = [@"" stringByPaddingToLength:(320u - base.length)
                                             withString:@"Agenda: "
                                        startingAtIndex:0];

    NSMutableString *out = [NSMutableString stringWithString:@"STATUS\tok\n"];
    size_t out_bytes = (size_t)[out lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    NSUInteger count = 0;

    // Location boundary (136-byte prefix + 24-byte base = 160 bytes).
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"Design", [locIntro stringByAppendingString:roomA], @"", @""));
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"Engineering", [locIntro stringByAppendingString:roomB], @"", @""));
    // Same-title events whose distinct rooms sit past byte 160 stay distinct; mirror collapses.
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"Design", [locIntro stringByAppendingString:roomB], @"", @""));
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Personal", @"design", [locIntro stringByAppendingString:roomA], @"", @""));
    assert(count == 3);

    // Notes boundary (296-byte prefix + 24-byte base = 320 bytes).
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"NotesA", @"", @"", [notesIntro stringByAppendingString:roomA]));
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"NotesB", @"", @"", [notesIntro stringByAppendingString:roomB]));
    assert(count == 5);

    // Link starting well past 320 bytes, wrapped in punctuation, after a non-meeting URL and bare homepage.
    NSString *farIntro = [@"" stringByPaddingToLength:380u withString:@"Note " startingAtIndex:0];
    NSString *farNotes = [NSString stringWithFormat:@"https://example.com/doc https://meet.google.com/ %@ <%@>.",
        farIntro, roomA];
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"Far", @"", @"", farNotes));

    // Non-meeting event URL is still used for dedupe while the room link in notes is promoted.
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"DocSync", @"", @"https://example.com/doc1", [notesIntro stringByAppendingString:roomA]));
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"DocSync", @"", @"https://example.com/doc2", [notesIntro stringByAppendingString:roomA]));

    // Existing meeting URL in the dedicated URL field takes precedence over location/notes.
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"Explicit", [locIntro stringByAppendingString:roomB], roomA, @""));

    // Scheme-less Zoom and custom-scheme links past 320 bytes are promoted intact.
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"ZoomBare", @"", @"", [farIntro stringByAppendingString:@"zoom.us/j/123456789,"]));
    assert(append_fixture(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        @"Work", @"ZoomApp", @"", @"", [farIntro stringByAppendingString:@"zoommtg://zoom.us/join?confno=42"]));
    assert(count == 11);

    NSArray<NSString *> *rows = event_lines(out);
    assert(rows.count == 11);
    NSArray<NSString *> *r0 = [rows[0] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *r1 = [rows[1] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *r2 = [rows[2] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *r3 = [rows[3] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *r4 = [rows[4] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *r5 = [rows[5] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *r6 = [rows[6] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *r7 = [rows[7] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *r8 = [rows[8] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *r9 = [rows[9] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *r10 = [rows[10] componentsSeparatedByString:@"\t"];
    assert(r0.count == 16 && [r0[9] lengthOfBytesUsingEncoding:NSUTF8StringEncoding] == 160u);
    assert([r0[9] hasSuffix:base] && [r0[10] isEqualToString:roomA]);
    assert([r1[10] isEqualToString:roomB]);
    assert([r2[10] isEqualToString:roomB]);
    assert([r3[11] lengthOfBytesUsingEncoding:NSUTF8StringEncoding] == 320u);
    assert([r3[10] isEqualToString:roomA] && [r4[10] isEqualToString:roomB]);
    assert([r5[10] isEqualToString:roomA]);
    assert([r6[10] isEqualToString:roomA] && [r7[10] isEqualToString:roomA]);
    assert([r8[10] isEqualToString:roomA]);
    assert([r9[10] isEqualToString:@"zoom.us/j/123456789"]);
    assert([r10[10] isEqualToString:@"zoommtg://zoom.us/join?confno=42"]);

    // Bare provider homepages and empty schemes are never extracted as rooms.
    NSArray<NSString *> *bare = @[
        @"https://meet.google.com/", @"https://meet.google.com/?authuser=0",
        @"https://meet.google.com/#top", @"https://g.co/meet/",
        @"https://zoom.us/j/", @"https://teams.microsoft.com/",
        @"https://facetime.apple.com/", @"facetime://", @"zoommtg://"
    ];
    for (NSString *s in bare) {
        assert(switchblade_schedule_extract_meeting_url(s) == nil);
    }
    assert([switchblade_schedule_extract_meeting_url(@"https://facetime.apple.com/join#v=1")
        isEqualToString:@"https://facetime.apple.com/join#v=1"]);
}

// #568: explicit wall-clock ranges resolve the requested local end time across DST transitions,
// while fixed durations preserve elapsed seconds and all-day events stay midnight-to-midnight.
static void test_draft_end_date_across_dst(void) {
    NSTimeZone *berlin = [NSTimeZone timeZoneWithName:@"Europe/Berlin"];
    assert(berlin != nil);

    // Spring forward: 2027-03-28 (02:00 +0100 -> 03:00 +0200).
    NSDate *spStart = switchblade_schedule_draft_start_date(2027, 3, 28, 1, 30, berlin);
    assert([fmt_date_in_tz(spStart, berlin) isEqualToString:@"2027-03-28 01:30 +0100"]);
    NSDate *spRange = switchblade_schedule_draft_end_date(spStart, 2027, 3, 28, 1, 30, 120, false, true, berlin);
    assert([fmt_date_in_tz(spRange, berlin) isEqualToString:@"2027-03-28 03:30 +0200"]);
    assert(llround([spRange timeIntervalSinceDate:spStart]) == 3600);
    NSDate *spDur = switchblade_schedule_draft_end_date(spStart, 2027, 3, 28, 1, 30, 120, false, false, berlin);
    assert([fmt_date_in_tz(spDur, berlin) isEqualToString:@"2027-03-28 04:30 +0200"]);
    assert(llround([spDur timeIntervalSinceDate:spStart]) == 7200);
    NSDate *spDay0 = switchblade_schedule_draft_start_date(2027, 3, 28, 0, 0, berlin);
    NSDate *spDay1 = switchblade_schedule_draft_end_date(spDay0, 2027, 3, 28, 0, 0, 60, true, false, berlin);
    assert([fmt_date_in_tz(spDay1, berlin) isEqualToString:@"2027-03-29 00:00 +0200"]);

    // Fall back: 2027-10-31 (03:00 +0200 -> 02:00 +0100).
    NSDate *faStart = switchblade_schedule_draft_start_date(2027, 10, 31, 1, 30, berlin);
    assert([fmt_date_in_tz(faStart, berlin) isEqualToString:@"2027-10-31 01:30 +0200"]);
    NSDate *faRange = switchblade_schedule_draft_end_date(faStart, 2027, 10, 31, 1, 30, 120, false, true, berlin);
    assert([fmt_date_in_tz(faRange, berlin) isEqualToString:@"2027-10-31 03:30 +0100"]);
    assert(llround([faRange timeIntervalSinceDate:faStart]) == 10800);
    NSDate *faDur = switchblade_schedule_draft_end_date(faStart, 2027, 10, 31, 1, 30, 120, false, false, berlin);
    assert([fmt_date_in_tz(faDur, berlin) isEqualToString:@"2027-10-31 02:30 +0100"]);
    assert(llround([faDur timeIntervalSinceDate:faStart]) == 7200);
    NSDate *faDay0 = switchblade_schedule_draft_start_date(2027, 10, 31, 0, 0, berlin);
    NSDate *faDay1 = switchblade_schedule_draft_end_date(faDay0, 2027, 10, 31, 0, 0, 60, true, false, berlin);
    assert([fmt_date_in_tz(faDay1, berlin) isEqualToString:@"2027-11-01 00:00 +0100"]);

    // Control day (no transition): both forms end at 03:30 +0200.
    NSDate *ctStart = switchblade_schedule_draft_start_date(2027, 3, 29, 1, 30, berlin);
    NSDate *ctRange = switchblade_schedule_draft_end_date(ctStart, 2027, 3, 29, 1, 30, 120, false, true, berlin);
    NSDate *ctDur = switchblade_schedule_draft_end_date(ctStart, 2027, 3, 29, 1, 30, 120, false, false, berlin);
    assert([fmt_date_in_tz(ctRange, berlin) isEqualToString:@"2027-03-29 03:30 +0200"]);
    assert([fmt_date_in_tz(ctDur, berlin) isEqualToString:@"2027-03-29 03:30 +0200"]);

    // Month-boundary rollover for wall-clock end.
    NSDate *roStart = switchblade_schedule_draft_start_date(2027, 3, 31, 23, 30, berlin);
    NSDate *roEnd = switchblade_schedule_draft_end_date(roStart, 2027, 3, 31, 23, 30, 60, false, true, berlin);
    assert([fmt_date_in_tz(roEnd, berlin) isEqualToString:@"2027-04-01 00:30 +0200"]);
}

// #569: Schedule search window counts local calendar days across DST transitions (no lost final hour).
static void test_search_window_across_dst(void) {
    NSTimeZone *berlin = [NSTimeZone timeZoneWithName:@"Europe/Berlin"];
    assert(berlin != nil);
    NSDate *s = nil, *e = nil;

    // 1460-day max horizon starting in CEST and ending in CET (2028 is a leap year).
    NSDate *mar29 = switchblade_schedule_draft_start_date(2027, 3, 29, 12, 0, berlin);
    switchblade_schedule_search_window(mar29, 1460, berlin, &s, &e);
    assert([fmt_date_in_tz(s, berlin) isEqualToString:@"2027-03-29 00:00 +0200"]);
    assert([fmt_date_in_tz(e, berlin) isEqualToString:@"2031-03-28 00:00 +0100"]);
    NSDate *lateEv = switchblade_schedule_draft_start_date(2031, 3, 27, 23, 30, berlin);
    assert([lateEv compare:e] == NSOrderedAscending);

    // Clamping above 1460 days matches 1460.
    switchblade_schedule_search_window(mar29, 5000, berlin, &s, &e);
    assert([fmt_date_in_tz(e, berlin) isEqualToString:@"2031-03-28 00:00 +0100"]);

    // 90-day horizon (and default 0 -> 90) crossing autumn fall-back.
    NSDate *sep1 = switchblade_schedule_draft_start_date(2027, 9, 1, 12, 0, berlin);
    switchblade_schedule_search_window(sep1, 90, berlin, &s, &e);
    assert([fmt_date_in_tz(s, berlin) isEqualToString:@"2027-09-01 00:00 +0200"]);
    assert([fmt_date_in_tz(e, berlin) isEqualToString:@"2027-11-30 00:00 +0100"]);
    switchblade_schedule_search_window(sep1, 0, berlin, &s, &e);
    assert([fmt_date_in_tz(e, berlin) isEqualToString:@"2027-11-30 00:00 +0100"]);

    // Control: both endpoints in CEST.
    NSDate *apr1 = switchblade_schedule_draft_start_date(2027, 4, 1, 12, 0, berlin);
    switchblade_schedule_search_window(apr1, 1460, berlin, &s, &e);
    assert([fmt_date_in_tz(e, berlin) isEqualToString:@"2031-03-31 00:00 +0200"]);

    // Spring-forward: CET -> CEST stays on 00:00 instead of overshooting to 01:00.
    NSDate *jan1 = switchblade_schedule_draft_start_date(2027, 1, 1, 12, 0, berlin);
    switchblade_schedule_search_window(jan1, 90, berlin, &s, &e);
    assert([fmt_date_in_tz(s, berlin) isEqualToString:@"2027-01-01 00:00 +0100"]);
    assert([fmt_date_in_tz(e, berlin) isEqualToString:@"2027-04-01 00:00 +0200"]);
}

// #1065: column 15 marks EventKit birthday-calendar rows independently of localized calendar names.
static void test_birthday_calendar_marker(void) {
    NSMutableString *out = [NSMutableString stringWithString:@"STATUS\tok\n"];
    size_t out_bytes = (size_t)[out lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    NSUInteger count = 0;

    assert(switchblade_schedule_append_row(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        1700000000LL, 1700086400LL, true, 96, 165, 250, @"60a5fa",
        @"Geburtstage", @"Anna Schmidt (Geburtstag)", @"", @"", @"", 3600, 3600, true));
    assert(switchblade_schedule_append_row(out, &out_bytes, sizeof(g_sched_buf), seen, &count,
        1700000000LL, 1700086400LL, true, 96, 165, 250, @"60a5fa",
        @"Work", @"Annual Review", @"", @"", @"", 3600, 3600, false));

    NSArray<NSString *> *rows = event_lines(out);
    assert(rows.count == 2);
    NSArray<NSString *> *bday = [rows[0] componentsSeparatedByString:@"\t"];
    NSArray<NSString *> *work = [rows[1] componentsSeparatedByString:@"\t"];
    assert(bday.count == 16 && [bday[15] isEqualToString:@"1"]);
    assert(work.count == 16 && [work[15] isEqualToString:@"0"]);

    // #1073: explicit wall-clock range ending at midnight rolls to 00:00 the next day.
    NSTimeZone *berlin = [NSTimeZone timeZoneWithName:@"Europe/Berlin"];
    NSDate *start = switchblade_schedule_draft_start_date(2027, 1, 31, 20, 0, berlin);
    NSDate *end = switchblade_schedule_draft_end_date(start, 2027, 1, 31, 20, 0, 240, false, true, berlin);
    assert([fmt_date_in_tz(end, berlin) isEqualToString:@"2027-02-01 00:00 +0100"]);
}

@interface SbFakeParticipant : NSObject
@property (nonatomic) BOOL isCurrentUser;
@property (nonatomic) EKParticipantStatus participantStatus;
@end
@implementation SbFakeParticipant
@end

@interface SbFakeEvent : NSObject
@property (nonatomic, copy) NSString *title;
@property (nonatomic, copy) NSString *location;
@property (nonatomic, copy) NSString *notes;
@property (nonatomic, copy) NSString *birthdayContactIdentifier;
@property (nonatomic, strong) NSDate *startDate;
@property (nonatomic, strong) NSDate *endDate;
@property (nonatomic, strong) NSURL *URL;
@property (nonatomic) BOOL isAllDay;
@property (nonatomic) EKEventStatus status;
@property (nonatomic, strong) id calendar;
@property (nonatomic, copy) NSArray *attendees;
@end
@implementation SbFakeEvent
@end

@interface SbFakeEventStore : NSObject
@property (nonatomic, copy) NSArray *events;
@end
@implementation SbFakeEventStore
- (NSPredicate *)predicateForEventsWithStartDate:(NSDate *)a endDate:(NSDate *)b calendars:(NSArray *)c {
    (void)a; (void)b; (void)c;
    return [NSPredicate predicateWithValue:YES];
}
- (NSArray *)eventsMatchingPredicate:(NSPredicate *)p {
    (void)p;
    return self.events;
}
@end

static SbFakeParticipant *make_participant(BOOL is_me, EKParticipantStatus status) {
    SbFakeParticipant *p = [SbFakeParticipant new];
    p.isCurrentUser = is_me;
    p.participantStatus = status;
    return p;
}

static SbFakeEvent *make_fake_meeting(NSString *title, double in_minutes, EKEventStatus status, NSArray *attendees) {
    SbFakeEvent *e = [SbFakeEvent new];
    e.title = title;
    e.startDate = [NSDate dateWithTimeIntervalSinceNow:in_minutes * 60.0];
    e.endDate = [e.startDate dateByAddingTimeInterval:1800.0];
    e.URL = [NSURL URLWithString:@"https://meet.example.com/abc-defg-hij"];
    e.status = status;
    e.attendees = attendees;
    return e;
}

// #1283: meetings declined by the current user are skipped, while accepted, pending,
// tentative, other-attendee-declined, and attendee-less events remain.
static void test_declined_event_skipped(void) {
    SbFakeEventStore *store = [SbFakeEventStore new];
    store.events = @[
        make_fake_meeting(@"Canceled by organizer", 10, EKEventStatusCanceled,
                          @[make_participant(YES, EKParticipantStatusAccepted)]),
        make_fake_meeting(@"Declined by me", 20, EKEventStatusConfirmed,
                          @[make_participant(NO, EKParticipantStatusAccepted),
                            make_participant(YES, EKParticipantStatusDeclined)]),
        make_fake_meeting(@"Declined by colleague", 30, EKEventStatusConfirmed,
                          @[make_participant(NO, EKParticipantStatusDeclined),
                            make_participant(YES, EKParticipantStatusAccepted)]),
        make_fake_meeting(@"Pending reply", 40, EKEventStatusConfirmed,
                          @[make_participant(YES, EKParticipantStatusPending)]),
        make_fake_meeting(@"Tentative reply", 50, EKEventStatusConfirmed,
                          @[make_participant(YES, EKParticipantStatusTentative)]),
        make_fake_meeting(@"Solo focus block", 60, EKEventStatusConfirmed, nil),
    ];
    fetch_eventkit_events((EKEventStore *)store, 1, g2_tsv_slot_next_seq(&g_sched_slot), 1);
    NSString *tsv = [NSString stringWithUTF8String:g_sched_buf];
    assert(tsv != nil && [tsv hasPrefix:@"STATUS\tok\n"]);
    assert(![tsv containsString:@"Canceled by organizer"]);
    assert(![tsv containsString:@"Declined by me"]);
    assert([tsv containsString:@"Declined by colleague"]);
    assert([tsv containsString:@"Pending reply"]);
    assert([tsv containsString:@"Tentative reply"]);
    assert([tsv containsString:@"Solo focus block"]);
    assert(event_lines(tsv).count == 4);
}

int main(void) {
    @autoreleasepool {
        test_gregorian_draft_date();
        test_simultaneous_same_title_dedupe();
        test_long_meeting_urls_and_buffer_cap();
        test_meeting_url_preserved_across_preview_caps();
        test_draft_end_date_across_dst();
        test_search_window_across_dst();
        test_birthday_calendar_marker();
        test_declined_event_skipped();
        printf("calendar_mac_test (%s): OK\n",
            [NSCalendar currentCalendar].calendarIdentifier.UTF8String);
    }
    return 0;
}
