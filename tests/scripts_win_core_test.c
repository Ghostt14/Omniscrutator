// clang -std=c23 -O2 -Wall -Wextra -Werror tests/scripts_win_core_test.c -o .build/scripts_win_core_test
// Pure unit tests for Windows speedtest upload sizing/rate and disk eject summary (#1341, #1342).
#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "../libs/switchblade_host/win/scripts_win_core.h"

static bool near(double a, double b) {
    return fabs(a - b) < 1e-6;
}

int main(void) {
    const uint64_t min_bytes = 262144u;
    double mbps = 0.0;

    // #1341: 500 KB probe at 1 Mbps finishes in 4.0 s (no step-up needed).
    assert(wb_speed_upload_mbps(500000u, 4.0, min_bytes, true, true, false, false, &mbps));
    assert(near(mbps, 1.0));
    assert(!wb_speed_should_step_up_upload(true, 4.0, 30.0));

    // 2 Mbps: 500 KB in 2.0 s (no step-up).
    assert(wb_speed_upload_mbps(500000u, 2.0, min_bytes, true, true, false, false, &mbps));
    assert(near(mbps, 2.0));
    assert(!wb_speed_should_step_up_upload(true, 2.0, 30.0));

    // 4 Mbps and 10 Mbps: 500 KB finishes in < 1.2 s, steps up to 5 MB.
    assert(wb_speed_should_step_up_upload(true, 1.0, 30.0));
    assert(wb_speed_should_step_up_upload(true, 0.4, 30.0));
    assert(wb_speed_upload_mbps(5000000u, 4.0, min_bytes, true, true, false, false, &mbps));
    assert(near(mbps, 10.0));

    // Very fast loopback (<= 5 ms): small probe skips rate, still steps up to 5 MB.
    assert(!wb_speed_upload_mbps(500000u, 0.001, min_bytes, true, true, false, false, &mbps));
    assert(wb_speed_should_step_up_upload(true, 0.001, 30.0));
    assert(!wb_speed_should_step_up_upload(true, 0.4, 0.0));
    assert(!wb_speed_should_step_up_upload(false, 0.4, 30.0));

    // Very slow uplink hitting the 15 s deadline: partial allowed only on initial probe >= min_bytes.
    assert(wb_speed_upload_mbps(375000u, 15.0, min_bytes, false, false, true, false, &mbps));
    assert(near(mbps, 0.2));
    assert(!wb_speed_upload_mbps(375000u, 15.0, min_bytes, false, false, false, false, &mbps));
    assert(!wb_speed_upload_mbps(100000u, 15.0, min_bytes, false, false, true, false, &mbps));

    // Rejected outcomes: cancelled, non-2xx, zero bytes, NaN elapsed.
    assert(!wb_speed_upload_mbps(500000u, 4.0, min_bytes, true, true, false, true, &mbps));
    assert(!wb_speed_upload_mbps(500000u, 4.0, min_bytes, true, false, false, false, &mbps));
    assert(!wb_speed_upload_mbps(0u, 4.0, min_bytes, true, true, false, false, &mbps));
    assert(!wb_speed_upload_mbps(500000u, NAN, min_bytes, true, true, false, false, &mbps));

    // #1342: Eject All Disks counts attempted drives and reports failed count separately.
    int32_t ev = -1;
    assert(wb_eject_summary(0u, 0u, &ev) == 0u && ev == 0);
    assert(wb_eject_summary(2u, 0u, &ev) == 3u && ev == 0);
    assert(wb_eject_summary(1u, 1u, &ev) == 3u && ev == 1);
    assert(wb_eject_summary(0u, 2u, &ev) == 3u && ev == 2);
    assert(wb_eject_summary(0u, 1u, &ev) == 2u && ev == 1);
    assert(wb_eject_summary(0u, (uint64_t)INT32_MAX + 5u, &ev) == (uint64_t)INT32_MAX + 6u &&
           ev == INT32_MAX);

    printf("scripts_win_core_test: ok\n");
    return 0;
}
