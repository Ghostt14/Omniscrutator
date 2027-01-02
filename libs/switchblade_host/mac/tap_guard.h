// The port owner is the only writer. Every installation path must respect the
// deadline, including requests from settings and the Hyperkey health check.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define TAP_COOLDOWN_NS 5000000000ull
#define TAP_HEALTHY_NS 60000000000ull

// One delayed retry after timeout. Another disable within a minute, or an
// explicit user disable, leaves input alone for the rest of this process.
static inline uint64_t tap_retry_deadline(uint64_t previous, uint64_t now, bool timeout) {
    if (!timeout || previous == UINT64_MAX) return UINT64_MAX;
    if (previous && (now < previous || now - previous < TAP_HEALTHY_NS)) return UINT64_MAX;
    return now + TAP_COOLDOWN_NS;
}
