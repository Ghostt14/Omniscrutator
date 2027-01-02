// Pure, OS-independent Outlook appointment filter and span helpers for schedule_win.c.
// No Win32 or COM headers so tests/schedule_win_core_test.c can run on any host.
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Outlook object model constants (OlMeetingStatus and OlResponseStatus).
#define OL_MEETING_CANCELED 5
#define OL_MEETING_RECEIVED_AND_CANCELED 7
#define OL_RESPONSE_DECLINED 4

// True when an Outlook appointment's MeetingStatus and optional ResponseStatus should be kept.
// Skips organizer-canceled meetings (#659) and invitations the user declined (#1871).
static inline bool sched_win_keep_status(
    bool has_meeting_status, long meeting_status,
    bool has_response_status, long response_status
) {
    if (has_meeting_status &&
        (meeting_status == OL_MEETING_CANCELED ||
         meeting_status == OL_MEETING_RECEIVED_AND_CANCELED)) {
        return false;
    }
    if (has_response_status && response_status == OL_RESPONSE_DECLINED) {
        return false;
    }
    return true;
}

// Validate and normalize an Outlook appointment's [start_s, end_s] span.
// Rejects negative starts and inverted spans (end_s < start_s). Keeps 0-minute timed
// appointments (end_s == start_s) used as reminders (#1872), and gives a 0-length all-day
// appointment a one-day exclusive span.
static inline bool sched_win_normalize_span(
    int64_t start_s, int64_t *end_s, int64_t start_tz, int64_t *end_tz, bool all_day
) {
    if (!end_s || !end_tz) return false;
    if (start_s < 0 || *end_s < start_s) return false;
    if (all_day && *end_s <= start_s) {
        *end_s = start_s + 86400ll;
        *end_tz = start_tz;
    }
    return true;
}
