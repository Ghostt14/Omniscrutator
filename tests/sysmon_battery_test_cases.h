// Multi-battery composite sampler tests (#1267).
// Included only by desktop_launch_linux_test.c.
#pragma once

static void write_energy_bat(const char *dir, const char *status, const char *cap,
                             const char *e_now, const char *e_full, const char *e_design,
                             const char *power_now) {
    make_psu_file(dir, "type", "Battery\n");
    make_psu_file(dir, "present", "1\n");
    if (status) make_psu_file(dir, "status", status);
    if (cap) make_psu_file(dir, "capacity", cap);
    if (e_now) make_psu_file(dir, "energy_now", e_now);
    if (e_full) make_psu_file(dir, "energy_full", e_full);
    if (e_design) make_psu_file(dir, "energy_full_design", e_design);
    if (power_now) make_psu_file(dir, "power_now", power_now);
}

static void test_sysmon_battery_composite(void) {
    char base[] = "/tmp/sb-bat2-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char b0[512], b1[512], out[4096];
    snprintf(b0, sizeof(b0), "%s/BAT0", base);
    snprintf(b1, sizeof(b1), "%s/BAT1", base);
    assert(mkdir(b0, 0700) == 0 && mkdir(b1, 0700) == 0);

    // #1267 repro in both directory-entry orders: 1.2/23 Wh discharging + 21.6/24 Wh idle.
    for (int swap = 0; swap < 2; swap++) {
        const char *da = swap ? b1 : b0;
        const char *db = swap ? b0 : b1;
        write_energy_bat(da, "Discharging\n", "5\n", "1200000\n", "23000000\n", NULL, "9000000\n");
        write_energy_bat(db, "Unknown\n", "90\n", "21600000\n", "24000000\n", NULL, "0\n");
        size_t n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
        out[n] = '\0';
        assert(strstr(out, "PSU\tstatus\tDischarging\n") != NULL);
        assert(strstr(out, "PSU\tcapacity\t49\n") != NULL);
        assert(strstr(out, "PSU\tenergy_now\t22800000\n") != NULL);
        assert(strstr(out, "PSU\tenergy_full\t47000000\n") != NULL);
        assert(strstr(out, "PSU\tpower_now\t9000000\n") != NULL);
        assert(strstr(out, "PSU\tenergy_full_design\t") == NULL);
        assert(count_substr(out, "PSU\tcapacity\t") == 1);
    }

    // Empty slot (present=0) and peripheral (scope=Device) are ignored; Mains online is kept.
    char empty[512], dev[512], ac[512];
    snprintf(empty, sizeof(empty), "%s/BAT2", base);
    snprintf(dev, sizeof(dev), "%s/hidpp_mouse", base);
    snprintf(ac, sizeof(ac), "%s/AC", base);
    assert(mkdir(empty, 0700) == 0 && mkdir(dev, 0700) == 0 && mkdir(ac, 0700) == 0);
    make_psu_file(empty, "type", "Battery\n");
    make_psu_file(empty, "present", "0\n");
    make_psu_file(empty, "capacity", "0\n");
    make_psu_file(dev, "type", "Battery\n");
    make_psu_file(dev, "scope", "Device\n");
    make_psu_file(dev, "capacity", "10\n");
    make_psu_file(ac, "type", "Mains\n");
    make_psu_file(ac, "online", "1\n");

    // Full + Charging -> Charging; design capacity emitted only when every battery reports it.
    write_energy_bat(b0, "Full\n", "100\n", "20000000\n", "20000000\n", "25000000\n", "0\n");
    write_energy_bat(b1, "Charging\n", "50\n", "10000000\n", "20000000\n", NULL, "15000000\n");
    size_t n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tac_online\t1\n") != NULL);
    assert(strstr(out, "PSU\tstatus\tCharging\n") != NULL);
    assert(strstr(out, "PSU\tcapacity\t75\n") != NULL);
    assert(strstr(out, "PSU\tenergy_full_design\t") == NULL);
    make_psu_file(b1, "energy_full_design", "25000000\n");
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tenergy_full_design\t50000000\n") != NULL);

    // Full + Not charging -> Not charging; Full + Full -> Full.
    make_psu_file(b1, "status", "Not charging\n");
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tstatus\tNot charging\n") != NULL);
    make_psu_file(b1, "status", "Full\n");
    make_psu_file(b1, "energy_now", "20000000\n");
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tstatus\tFull\n") != NULL);
    assert(strstr(out, "PSU\tcapacity\t100\n") != NULL);

    // Dual charge_* batteries with a negative current_now sum magnitudes.
    rm_rf(b0); rm_rf(b1);
    assert(mkdir(b0, 0700) == 0 && mkdir(b1, 0700) == 0);
    make_psu_file(b0, "type", "Battery\n");
    make_psu_file(b0, "status", "Discharging\n");
    make_psu_file(b0, "charge_now", "1000000\n");
    make_psu_file(b0, "charge_full", "2000000\n");
    make_psu_file(b0, "current_now", "-1500000\n");
    make_psu_file(b1, "type", "Battery\n");
    make_psu_file(b1, "status", "Not charging\n");
    make_psu_file(b1, "charge_now", "2000000\n");
    make_psu_file(b1, "charge_full", "2000000\n");
    make_psu_file(b1, "current_now", "0\n");
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tstatus\tDischarging\n") != NULL);
    assert(strstr(out, "PSU\tcapacity\t75\n") != NULL);
    assert(strstr(out, "PSU\tcharge_now\t3000000\n") != NULL);
    assert(strstr(out, "PSU\tcharge_full\t4000000\n") != NULL);
    assert(strstr(out, "PSU\tcurrent_now\t1500000\n") != NULL);

    // Mixed energy_* + charge_* converts charge_* via voltage_now (10 V: 1 Ah -> 10 Wh, 2 Ah -> 20 Wh).
    rm_rf(b1);
    assert(mkdir(b1, 0700) == 0);
    make_psu_file(b0, "voltage_now", "10000000\n");
    write_energy_bat(b1, "Unknown\n", "100\n", "20000000\n", "20000000\n", NULL, "0\n");
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tcapacity\t75\n") != NULL);
    assert(strstr(out, "PSU\tenergy_now\t30000000\n") != NULL);
    assert(strstr(out, "PSU\tenergy_full\t40000000\n") != NULL);
    assert(strstr(out, "PSU\tpower_now\t15000000\n") != NULL);

    // Capacity-only batteries fall back to the rounded average percentage.
    rm_rf(b0); rm_rf(b1);
    assert(mkdir(b0, 0700) == 0 && mkdir(b1, 0700) == 0);
    make_psu_file(b0, "type", "Battery\n");
    make_psu_file(b0, "status", "Discharging\n");
    make_psu_file(b0, "capacity", "5\n");
    make_psu_file(b1, "type", "Battery\n");
    make_psu_file(b1, "status", "Unknown\n");
    make_psu_file(b1, "capacity", "90\n");
    n = os_lin_sysmon_battery_from(base, out, sizeof(out) - 1u);
    out[n] = '\0';
    assert(strstr(out, "PSU\tstatus\tDischarging\n") != NULL);
    assert(strstr(out, "PSU\tcapacity\t48\n") != NULL);

    rm_rf(base);
}
