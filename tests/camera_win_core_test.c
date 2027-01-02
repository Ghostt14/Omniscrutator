// clang -std=c23 -O2 -Wall -Wextra -Werror tests/camera_win_core_test.c -o .build/camera_win_core_test
// Pure checks for Windows camera privacy precedence (libs/switchblade_host/win/camera_win_util.h).
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

#include "../libs/switchblade_host/win/camera_win_util.h"

static void run_camera_win_core_tests(void) {
    // Policy DWORD mapping.
    assert(sbcam_privacy_policy_decision(0u) == SBCAM_PRIVACY_USER_CONTROL);
    assert(sbcam_privacy_policy_decision(1u) == SBCAM_PRIVACY_FORCE_ALLOW);
    assert(sbcam_privacy_policy_decision(2u) == SBCAM_PRIVACY_FORCE_DENY);
    assert(sbcam_privacy_policy_decision(99u) == SBCAM_PRIVACY_USER_CONTROL);

    // Case-insensitive ASCII "Deny" matching with strict length check.
    assert(sbcam_privacy_value_denied(L"Deny"));
    assert(sbcam_privacy_value_denied(L"deny"));
    assert(sbcam_privacy_value_denied(L"DENY"));
    assert(sbcam_privacy_value_denied(L"dEnY"));
    assert(!sbcam_privacy_value_denied(L"Allow"));
    assert(!sbcam_privacy_value_denied(L"Denied"));
    assert(!sbcam_privacy_value_denied(L"Den"));
    assert(!sbcam_privacy_value_denied(L""));
    assert(!sbcam_privacy_value_denied(NULL));

    // User control: missing or Allow values permit capture.
    assert(sbcam_privacy_allows(SBCAM_PRIVACY_USER_CONTROL, NULL, NULL, NULL));
    assert(sbcam_privacy_allows(SBCAM_PRIVACY_USER_CONTROL, L"Allow", NULL, NULL));
    assert(sbcam_privacy_allows(SBCAM_PRIVACY_USER_CONTROL, L"Allow", L"Allow", NULL));
    assert(sbcam_privacy_allows(SBCAM_PRIVACY_USER_CONTROL, L"Allow", L"Allow", L"Allow"));

    // User control: "Let desktop apps access your camera" (NonPackaged) Deny blocks capture,
    // even when global webcam and per-exe entries say Allow (#1775).
    assert(!sbcam_privacy_allows(SBCAM_PRIVACY_USER_CONTROL, L"Allow", L"Deny", NULL));
    assert(!sbcam_privacy_allows(SBCAM_PRIVACY_USER_CONTROL, L"Allow", L"deny", L"Allow"));
    assert(!sbcam_privacy_allows(SBCAM_PRIVACY_USER_CONTROL, NULL, L"DENY", NULL));

    // User control: global webcam Deny blocks capture even when NonPackaged/per-exe say Allow.
    assert(!sbcam_privacy_allows(SBCAM_PRIVACY_USER_CONTROL, L"Deny", NULL, NULL));
    assert(!sbcam_privacy_allows(SBCAM_PRIVACY_USER_CONTROL, L"Deny", L"Allow", L"Allow"));

    // User control: per-exe Deny blocks capture when global and NonPackaged say Allow.
    assert(!sbcam_privacy_allows(SBCAM_PRIVACY_USER_CONTROL, L"Allow", L"Allow", L"Deny"));
    assert(!sbcam_privacy_allows(SBCAM_PRIVACY_USER_CONTROL, NULL, NULL, L"Deny"));

    // Group policy overrides all user ConsentStore toggles.
    assert(!sbcam_privacy_allows(SBCAM_PRIVACY_FORCE_DENY, L"Allow", L"Allow", L"Allow"));
    assert(!sbcam_privacy_allows(SBCAM_PRIVACY_FORCE_DENY, NULL, NULL, NULL));
    assert(sbcam_privacy_allows(SBCAM_PRIVACY_FORCE_ALLOW, L"Deny", L"Deny", L"Deny"));
    assert(sbcam_privacy_allows(SBCAM_PRIVACY_FORCE_ALLOW, NULL, NULL, NULL));
}

#ifndef SB_CAMERA_WIN_CORE_TEST_EMBED
int main(void) {
    run_camera_win_core_tests();
    printf("camera_win_core_test: ok\n");
    return 0;
}
#endif
