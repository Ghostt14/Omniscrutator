// clang -std=c23 -O2 -Wall -Wextra -Werror tests/sysmon_win_core_test.c -o .build/sysmon_win_core_test
// Pure checks for Windows SYSTEM_POWER_STATUS -> SYSMON_V1 battery conversion.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "../libs/switchblade_host/win/sysmon_win_core.h"

static void test_partially_unknown_readings(void) {
    // Unknown BatteryFlag (255 has bit 8 set) must not be read as Charging.
    SysmonBattery a = sysmon_battery_from_fields(0u, 255u, 54u, 3600u);
    assert(a.state == 1 && a.pct == 54 && a.minutes == 60 && a.health == -1 && a.cycles == -1);

    // Control: known flag 0, offline, 54%, 1 hour left.
    SysmonBattery b = sysmon_battery_from_fields(0u, 0u, 54u, 3600u);
    assert(b.state == 1 && b.pct == 54 && b.minutes == 60);

    // Unknown BatteryLifePercent (255) stays -1 instead of collapsing to 0%.
    SysmonBattery c = sysmon_battery_from_fields(1u, 8u, 255u, 0xFFFFFFFFu);
    assert(c.state == 2 && c.pct == -1 && c.minutes == -1);

    // Control: known charging, 54%.
    SysmonBattery d = sysmon_battery_from_fields(1u, 8u, 54u, 0xFFFFFFFFu);
    assert(d.state == 2 && d.pct == 54 && d.minutes == -1);

    // Measured 0% stays 0 and remains distinguishable from unknown (-1).
    SysmonBattery z = sysmon_battery_from_fields(1u, 8u, 0u, 0xFFFFFFFFu);
    assert(z.state == 2 && z.pct == 0 && z.minutes == -1);

    // Out-of-range percentage (> 100) is also treated as unknown.
    SysmonBattery oor = sysmon_battery_from_fields(1u, 8u, 101u, 0xFFFFFFFFu);
    assert(oor.state == 2 && oor.pct == -1 && oor.minutes == -1);
}

static void test_ac_and_absent_sentinels(void) {
    // Both flag and percentage unknown -> absent/unavailable.
    SysmonBattery unk = sysmon_battery_from_fields(255u, 255u, 255u, 0xFFFFFFFFu);
    assert(unk.state == 0 && unk.minutes == -1);

    // No-battery bit (128) wins even when other flag bits are set, as long as flag != 255.
    SysmonBattery none = sysmon_battery_from_fields(1u, 128u | 8u, 50u, 0xFFFFFFFFu);
    assert(none.state == 0);

    // Unknown AC line status suppresses remaining-time reporting.
    SysmonBattery ac_unk = sysmon_battery_from_fields(255u, 255u, 54u, 3600u);
    assert(ac_unk.state == 1 && ac_unk.pct == 54 && ac_unk.minutes == -1);

    // On AC with unknown flag and <100% (or unknown %) is OnAc (4), not Charging or Charged.
    SysmonBattery on_ac = sysmon_battery_from_fields(1u, 255u, 54u, 0xFFFFFFFFu);
    assert(on_ac.state == 4 && on_ac.pct == 54 && on_ac.minutes == -1);
    SysmonBattery on_ac_unk_pct = sysmon_battery_from_fields(1u, 0u, 255u, 0xFFFFFFFFu);
    assert(on_ac_unk_pct.state == 4 && on_ac_unk_pct.pct == -1 && on_ac_unk_pct.minutes == -1);

    // On AC at 100% without the charging bit reports Charged (3).
    SysmonBattery full = sysmon_battery_from_fields(1u, 1u, 100u, 0xFFFFFFFFu);
    assert(full.state == 3 && full.pct == 100 && full.minutes == -1);

    // Runtime above 6000 minutes is ignored as bogus.
    SysmonBattery huge = sysmon_battery_from_fields(0u, 0u, 80u, 6001u * 60u);
    assert(huge.state == 1 && huge.pct == 80 && huge.minutes == -1);
}

int main(void) {
    test_partially_unknown_readings();
    test_ac_and_absent_sentinels();
    printf("sysmon_win_core_test: ok\n");
    return 0;
}
