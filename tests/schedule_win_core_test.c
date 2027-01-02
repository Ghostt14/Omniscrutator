// clang -std=c23 -O2 -Wall -Wextra -Werror tests/schedule_win_core_test.c -o .build/schedule_win_core_test
// Pure unit tests for Windows Outlook appointment status filtering and span normalization (#1871, #1872).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../libs/switchblade_host/win/schedule_win_core.h"

static_assert(OL_MEETING_CANCELED == 5, "olMeetingCanceled");
static_assert(OL_MEETING_RECEIVED_AND_CANCELED == 7, "olMeetingReceivedAndCanceled");
static_assert(OL_RESPONSE_DECLINED == 4, "olResponseDeclined");

static void test_keep_status(void) {
    // Missing properties default to kept.
    assert(sched_win_keep_status(false, 5, false, 4));

    // OlMeetingStatus: 0 non-meeting, 1 meeting, 3 received kept; 5 and 7 canceled skipped.
    assert(sched_win_keep_status(true, 0, false, 0));
    assert(sched_win_keep_status(true, 1, false, 0));
    assert(sched_win_keep_status(true, 3, false, 0));
    assert(!sched_win_keep_status(true, 5, false, 0));
    assert(!sched_win_keep_status(true, 7, false, 0));
    assert(!sched_win_keep_status(true, 7, true, 3));

    // #1871: OlResponseStatus: 0 none, 1 organized, 2 tentative, 3 accepted, 5 not responded kept;
    // 4 declined skipped.
    assert(sched_win_keep_status(true, 0, true, 0));
    assert(sched_win_keep_status(true, 1, true, 1));
    assert(sched_win_keep_status(true, 3, true, 2));
    assert(sched_win_keep_status(true, 3, true, 3));
    assert(!sched_win_keep_status(true, 3, true, 4));
    assert(sched_win_keep_status(true, 3, true, 5));
    assert(!sched_win_keep_status(false, 0, true, 4));
}

static void test_normalize_span(void) {
    const int64_t t0 = 1700000000ll;
    int64_t end_s = 0;
    int64_t end_tz = 0;

    // #1872: 0-minute timed appointment is kept with end_s == start_s.
    end_s = t0;
    end_tz = -18000;
    assert(sched_win_normalize_span(t0, &end_s, -18000, &end_tz, false));
    assert(end_s == t0 && end_tz == -18000);

    // Normal timed appointment is kept unchanged (including across a DST offset change).
    end_s = t0 + 1800ll;
    end_tz = -14400;
    assert(sched_win_normalize_span(t0, &end_s, -18000, &end_tz, false));
    assert(end_s == t0 + 1800ll && end_tz == -14400);

    // Inverted and negative-start spans are rejected for both timed and all-day events.
    end_s = t0 - 1ll;
    end_tz = 0;
    assert(!sched_win_normalize_span(t0, &end_s, 0, &end_tz, false));
    assert(!sched_win_normalize_span(t0, &end_s, 0, &end_tz, true));
    end_s = 100ll;
    assert(!sched_win_normalize_span(-1ll, &end_s, 0, &end_tz, false));

    // 0-length all-day appointment still gets a one-day exclusive span and start_tz.
    end_s = t0;
    end_tz = 3600;
    assert(sched_win_normalize_span(t0, &end_s, 7200, &end_tz, true));
    assert(end_s == t0 + 86400ll && end_tz == 7200);

    // Normal multi-day all-day appointment is preserved.
    end_s = t0 + 2ll * 86400ll;
    end_tz = 3600;
    assert(sched_win_normalize_span(t0, &end_s, 7200, &end_tz, true));
    assert(end_s == t0 + 2ll * 86400ll && end_tz == 3600);

    // Null output pointers fail cleanly.
    assert(!sched_win_normalize_span(t0, NULL, 0, &end_tz, false));
    assert(!sched_win_normalize_span(t0, &end_s, 0, NULL, false));
}

int main(void) {
    test_keep_status();
    test_normalize_span();
    printf("schedule_win_core_test: ok\n");
    return 0;
}
