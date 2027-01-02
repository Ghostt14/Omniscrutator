// Pure battery conversion for the Windows System Monitor sampler (SYSTEM_POWER_STATUS fields).
// No Win32 headers, so tests/sysmon_win_core_test.c can compile and run on any host.
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int state;
    int pct;
    int health;
    int cycles;
    int minutes;
} SysmonBattery;

// Convert SYSTEM_POWER_STATUS fields into the SYSMON_V1 BAT row values:
// state: 0 absent/unknown, 1 on battery, 2 charging, 3 charged, 4 on AC (not charging).
// pct, health, cycles, minutes: -1 when unknown. Windows exposes neither design capacity (health)
// nor cycle count through GetSystemPowerStatus, so both stay -1.
// Win32 uses 255 as an "unknown" sentinel (not a bitmask) for ACLineStatus, BatteryFlag and
// BatteryLifePercent, and 0xFFFFFFFF for an unknown BatteryLifeTime.
static inline SysmonBattery sysmon_battery_from_fields(uint8_t ac_line_status,
                                                       uint8_t battery_flag,
                                                       uint8_t battery_life_pct,
                                                       uint32_t battery_life_time) {
    SysmonBattery b = { 0, 0, -1, -1, -1 };
    bool flag_known = battery_flag != 255u;
    if (flag_known && (battery_flag & 128u) != 0u) return b; // no system battery (desktops)
    int pct = battery_life_pct <= 100u ? (int)battery_life_pct : -1;
    if (!flag_known && pct < 0) return b;
    bool charging = flag_known && (battery_flag & 8u) != 0u;
    bool ac = ac_line_status == 1u;
    bool ac_known = ac_line_status == 0u || ac_line_status == 1u;
    if (charging) {
        b.state = 2;
    } else if (ac) {
        b.state = pct >= 100 ? 3 : 4;
    } else {
        b.state = 1;
    }
    b.pct = pct;
    if (b.state == 1 && ac_known && battery_life_time != 0xFFFFFFFFu) {
        uint64_t mins = (uint64_t)battery_life_time / 60u;
        if (mins <= 6000u) b.minutes = (int)mins;
    }
    return b;
}
