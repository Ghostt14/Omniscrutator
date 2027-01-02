// Linux /sys/class/power_supply battery sampler (single and composite multi-battery).
// Included only by os_linux_sysmon.c.
#pragma once

static bool sysmon_lin_parse_u64(const char *s, uint64_t *out) {
    if (!s || s[0] < '0' || s[0] > '9') return false;
    uint64_t v = 0u;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        uint64_t d = (uint64_t)(*p - '0');
        if (v > (UINT64_MAX - d) / 10u) return false;
        v = v * 10u + d;
    }
    *out = v;
    return true;
}

static bool sysmon_lin_parse_abs_u64(const char *s, uint64_t *out) {
    if (!s) return false;
    if (s[0] == '-' || s[0] == '+') s++;
    return sysmon_lin_parse_u64(s, out);
}

static uint64_t sysmon_lin_sat_add(uint64_t a, uint64_t b) {
    return (a > UINT64_MAX - b) ? UINT64_MAX : (a + b);
}

static uint32_t sysmon_lin_ratio_pct(uint64_t now, uint64_t full) {
    if (full == 0u) return 0u;
    if (now >= full) return 100u;
    uint64_t pct = (now <= UINT64_MAX / 100u) ? (now * 100u) / full : now / (full / 100u);
    return pct > 100u ? 100u : (uint32_t)pct;
}

static uint32_t sysmon_lin_ratio_pct_round(uint64_t now, uint64_t full) {
    if (full == 0u) return 0u;
    if (now >= full) return 100u;
    uint64_t half = full / 2u;
    if (now <= (UINT64_MAX - half) / 100u) {
        uint64_t pct = (now * 100u + half) / full;
        return pct > 100u ? 100u : (uint32_t)pct;
    }
    return sysmon_lin_ratio_pct(now, full);
}

static bool sysmon_lin_bat_read(const char *dir, const char *name, char *val, size_t cap) {
    char path[640];
    int pn = snprintf(path, sizeof(path), "%s/%s", dir, name);
    return pn > 0 && (size_t)pn < sizeof(path) && sysmon_lin_read_line(path, val, cap);
}

static bool sysmon_lin_bat_read_u64(const char *dir, const char *name, uint64_t *out) {
    char val[64];
    return sysmon_lin_bat_read(dir, name, val, sizeof(val)) && sysmon_lin_parse_u64(val, out);
}

static bool sysmon_lin_bat_read_abs_u64(const char *dir, const char *name, uint64_t *out) {
    char val[64];
    return sysmon_lin_bat_read(dir, name, val, sizeof(val)) && sysmon_lin_parse_abs_u64(val, out);
}

// Convert microamp-hours or microamps to microwatt-hours or microwatts using microvolts.
static bool sysmon_lin_ua_to_uw(uint64_t ua, uint64_t uv, uint64_t *out) {
    if (uv == 0u) return false;
#if defined(__SIZEOF_INT128__)
    unsigned __int128 prod = (unsigned __int128)ua * (unsigned __int128)uv / 1000000u;
    *out = (prod > (unsigned __int128)UINT64_MAX) ? UINT64_MAX : (uint64_t)prod;
    return true;
#else
    if (ua > UINT64_MAX / uv) return false;
    *out = (ua * uv) / 1000000u;
    return true;
#endif
}

typedef struct {
    uint32_t count;
    uint32_t status_count;
    uint32_t full_count;
    bool     any_charging;
    bool     any_discharging;
    bool     any_not_charging;
    // Direct energy_* (uWh/uW) totals.
    uint32_t e_count;
    uint32_t e_design_count;
    bool     any_power;
    uint64_t e_now, e_full, e_design, power_now;
    // Direct charge_* (uAh/uA) totals.
    uint32_t c_count;
    uint32_t c_design_count;
    bool     any_current;
    uint64_t c_now, c_full, c_design, current_now;
    // Mixed energy_* + voltage-converted charge_* totals (uWh/uW).
    uint32_t m_count;
    uint32_t m_design_count;
    bool     any_m_power;
    uint64_t m_now, m_full, m_design, m_power;
    // Fallback per-battery percentage average when counters cannot be combined.
    uint32_t pct_count;
    uint64_t pct_sum;
} SysmonLinBatAcc;

static void sysmon_lin_bat_accum(SysmonLinBatAcc *a, const char *dir) {
    a->count++;
    char val[64];
    if (sysmon_lin_bat_read(dir, "status", val, sizeof(val))) {
        a->status_count++;
        if (strcmp(val, "Charging") == 0) a->any_charging = true;
        else if (strcmp(val, "Discharging") == 0) a->any_discharging = true;
        else if (strcmp(val, "Full") == 0) a->full_count++;
        else if (strcmp(val, "Not charging") == 0) a->any_not_charging = true;
    }

    uint64_t en = 0u, ef = 0u, ed = 0u, pw = 0u;
    bool has_e = sysmon_lin_bat_read_u64(dir, "energy_now", &en) &&
                 sysmon_lin_bat_read_u64(dir, "energy_full", &ef) && ef > 0u;
    bool has_ed = has_e && sysmon_lin_bat_read_u64(dir, "energy_full_design", &ed) && ed > 0u;
    bool has_pw = sysmon_lin_bat_read_abs_u64(dir, "power_now", &pw);
    if (has_e) {
        a->e_count++;
        a->e_now = sysmon_lin_sat_add(a->e_now, en);
        a->e_full = sysmon_lin_sat_add(a->e_full, ef);
        if (has_ed) { a->e_design_count++; a->e_design = sysmon_lin_sat_add(a->e_design, ed); }
        if (has_pw) { a->any_power = true; a->power_now = sysmon_lin_sat_add(a->power_now, pw); }
    }

    uint64_t cn = 0u, cf = 0u, cd = 0u, cur = 0u;
    bool has_c = sysmon_lin_bat_read_u64(dir, "charge_now", &cn) &&
                 sysmon_lin_bat_read_u64(dir, "charge_full", &cf) && cf > 0u;
    bool has_cd = has_c && sysmon_lin_bat_read_u64(dir, "charge_full_design", &cd) && cd > 0u;
    bool has_cur = sysmon_lin_bat_read_abs_u64(dir, "current_now", &cur);
    if (has_c) {
        a->c_count++;
        a->c_now = sysmon_lin_sat_add(a->c_now, cn);
        a->c_full = sysmon_lin_sat_add(a->c_full, cf);
        if (has_cd) { a->c_design_count++; a->c_design = sysmon_lin_sat_add(a->c_design, cd); }
        if (has_cur) { a->any_current = true; a->current_now = sysmon_lin_sat_add(a->current_now, cur); }
    }

    if (has_e) {
        a->m_count++;
        a->m_now = sysmon_lin_sat_add(a->m_now, en);
        a->m_full = sysmon_lin_sat_add(a->m_full, ef);
        if (has_ed) { a->m_design_count++; a->m_design = sysmon_lin_sat_add(a->m_design, ed); }
        if (has_pw) { a->any_m_power = true; a->m_power = sysmon_lin_sat_add(a->m_power, pw); }
    } else if (has_c) {
        uint64_t uv = 0u, mn = 0u, mf = 0u, md = 0u, mp = 0u;
        bool has_v = (sysmon_lin_bat_read_u64(dir, "voltage_now", &uv) && uv > 0u) ||
                     (sysmon_lin_bat_read_u64(dir, "voltage_min_design", &uv) && uv > 0u);
        if (has_v && sysmon_lin_ua_to_uw(cn, uv, &mn) && sysmon_lin_ua_to_uw(cf, uv, &mf) && mf > 0u) {
            a->m_count++;
            a->m_now = sysmon_lin_sat_add(a->m_now, mn);
            a->m_full = sysmon_lin_sat_add(a->m_full, mf);
            if (has_cd && sysmon_lin_ua_to_uw(cd, uv, &md) && md > 0u) {
                a->m_design_count++;
                a->m_design = sysmon_lin_sat_add(a->m_design, md);
            }
            if (has_cur && sysmon_lin_ua_to_uw(cur, uv, &mp)) {
                a->any_m_power = true;
                a->m_power = sysmon_lin_sat_add(a->m_power, mp);
            }
        }
    }

    uint64_t cap = 0u;
    if (sysmon_lin_bat_read_u64(dir, "capacity", &cap)) {
        a->pct_count++;
        a->pct_sum += (cap > 100u ? 100u : cap);
    } else if (has_e) {
        a->pct_count++;
        a->pct_sum += sysmon_lin_ratio_pct_round(en, ef);
    } else if (has_c) {
        a->pct_count++;
        a->pct_sum += sysmon_lin_ratio_pct_round(cn, cf);
    }
}

static void sysmon_lin_bat_emit_single(SysmonLinOut *o, const char *bat_dir) {
    static const char *const files[] = {
        "status", "capacity", "cycle_count", "energy_now", "energy_full", "energy_full_design", "power_now",
        "charge_now", "charge_full", "charge_full_design", "current_now",
    };
    bool has_cap = false, has_e_now = false, has_e_full = false, has_c_now = false, has_c_full = false;
    uint64_t e_now = 0u, e_full = 0u, c_now = 0u, c_full = 0u;
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        char val[64];
        if (!sysmon_lin_bat_read(bat_dir, files[i], val, sizeof(val))) continue;
        sysmon_lin_put(o, "PSU\t%s\t%s\n", files[i], val);
        uint64_t v = 0u;
        if (strcmp(files[i], "capacity") == 0) has_cap = sysmon_lin_parse_u64(val, &v);
        else if (strcmp(files[i], "energy_now") == 0) has_e_now = sysmon_lin_parse_u64(val, &e_now);
        else if (strcmp(files[i], "energy_full") == 0) has_e_full = sysmon_lin_parse_u64(val, &e_full);
        else if (strcmp(files[i], "charge_now") == 0) has_c_now = sysmon_lin_parse_u64(val, &c_now);
        else if (strcmp(files[i], "charge_full") == 0) has_c_full = sysmon_lin_parse_u64(val, &c_full);
    }
    // Some power_supply drivers omit `capacity` while exposing energy_* or charge_* counters.
    // Derive it only when a valid pair is readable; otherwise omit it so unknown stays distinct
    // from a measured 0%.
    if (!has_cap) {
        if (has_e_now && has_e_full && e_full > 0u) {
            sysmon_lin_put(o, "PSU\tcapacity\t%u\n", sysmon_lin_ratio_pct(e_now, e_full));
        } else if (has_c_now && has_c_full && c_full > 0u) {
            sysmon_lin_put(o, "PSU\tcapacity\t%u\n", sysmon_lin_ratio_pct(c_now, c_full));
        }
    }
}

static void sysmon_lin_bat_emit_composite(SysmonLinOut *o, const SysmonLinBatAcc *a, bool ac_online) {
    if (a->status_count > 0u) {
        const char *st = "Unknown";
        if (a->any_charging && a->any_discharging) st = ac_online ? "Charging" : "Discharging";
        else if (a->any_discharging) st = "Discharging";
        else if (a->any_charging) st = "Charging";
        else if (a->full_count == a->count) st = "Full";
        else if (a->any_not_charging) st = "Not charging";
        sysmon_lin_put(o, "PSU\tstatus\t%s\n", st);
    }
    if (a->e_count == a->count && a->e_full > 0u) {
        sysmon_lin_put(o, "PSU\tcapacity\t%u\n", sysmon_lin_ratio_pct_round(a->e_now, a->e_full));
        sysmon_lin_put(o, "PSU\tenergy_now\t%llu\n", (unsigned long long)a->e_now);
        sysmon_lin_put(o, "PSU\tenergy_full\t%llu\n", (unsigned long long)a->e_full);
        if (a->e_design_count == a->count) {
            sysmon_lin_put(o, "PSU\tenergy_full_design\t%llu\n", (unsigned long long)a->e_design);
        }
        if (a->any_power) sysmon_lin_put(o, "PSU\tpower_now\t%llu\n", (unsigned long long)a->power_now);
    } else if (a->c_count == a->count && a->c_full > 0u) {
        sysmon_lin_put(o, "PSU\tcapacity\t%u\n", sysmon_lin_ratio_pct_round(a->c_now, a->c_full));
        sysmon_lin_put(o, "PSU\tcharge_now\t%llu\n", (unsigned long long)a->c_now);
        sysmon_lin_put(o, "PSU\tcharge_full\t%llu\n", (unsigned long long)a->c_full);
        if (a->c_design_count == a->count) {
            sysmon_lin_put(o, "PSU\tcharge_full_design\t%llu\n", (unsigned long long)a->c_design);
        }
        if (a->any_current) sysmon_lin_put(o, "PSU\tcurrent_now\t%llu\n", (unsigned long long)a->current_now);
    } else if (a->m_count == a->count && a->m_full > 0u) {
        sysmon_lin_put(o, "PSU\tcapacity\t%u\n", sysmon_lin_ratio_pct_round(a->m_now, a->m_full));
        sysmon_lin_put(o, "PSU\tenergy_now\t%llu\n", (unsigned long long)a->m_now);
        sysmon_lin_put(o, "PSU\tenergy_full\t%llu\n", (unsigned long long)a->m_full);
        if (a->m_design_count == a->count) {
            sysmon_lin_put(o, "PSU\tenergy_full_design\t%llu\n", (unsigned long long)a->m_design);
        }
        if (a->any_m_power) sysmon_lin_put(o, "PSU\tpower_now\t%llu\n", (unsigned long long)a->m_power);
    } else if (a->pct_count > 0u) {
        uint64_t avg = (a->pct_sum + a->pct_count / 2u) / a->pct_count;
        sysmon_lin_put(o, "PSU\tcapacity\t%u\n", (unsigned)(avg > 100u ? 100u : avg));
    }
}

static void sysmon_lin_battery_from(SysmonLinOut *o, const char *root) {
    DIR *d = opendir(root);
    if (!d) return;
    char first_dir[512] = { 0 };
    SysmonLinBatAcc acc = { 0 };
    bool ac_online = false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char dir[512], val[64];
        int dn = snprintf(dir, sizeof(dir), "%s/%s", root, de->d_name);
        if (dn <= 0 || (size_t)dn >= sizeof(dir)) continue;
        if (!sysmon_lin_bat_read(dir, "type", val, sizeof(val))) continue;
        if (strcmp(val, "Mains") == 0) {
            if (sysmon_lin_bat_read(dir, "online", val, sizeof(val)) && strcmp(val, "1") == 0) {
                ac_online = true;
            }
        } else if (strcmp(val, "Battery") == 0) {
            if (sysmon_lin_bat_read(dir, "scope", val, sizeof(val)) && strcmp(val, "Device") == 0) continue;
            if (sysmon_lin_bat_read(dir, "present", val, sizeof(val)) && strcmp(val, "0") == 0) continue;
            if (acc.count == 0u) memcpy(first_dir, dir, (size_t)dn + 1u);
            sysmon_lin_bat_accum(&acc, dir);
        }
    }
    closedir(d);
    if (ac_online) sysmon_lin_put(o, "PSU\tac_online\t1\n");
    if (acc.count == 1u) sysmon_lin_bat_emit_single(o, first_dir);
    else if (acc.count > 1u) sysmon_lin_bat_emit_composite(o, &acc, ac_online);
}
