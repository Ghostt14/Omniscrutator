// System Monitor sampler for Linux (libs/gui2/linux/os_linux_sysmon.c): streams the raw /proc and /sys
// lines the System Monitor needs (SYSMON_LINUX_V1); src/system_monitor_parse.blood parses them, so the
// rate math and the parsers are shared and unit-tested in Blood. Also tracks per-process CPU time for
// the Processes list (os_lin_proc_cpu_x10).
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include <linux/if_bridge.h>
#include <net/if_arp.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/statvfs.h>

#define SYSMON_LIN_MAX_CORES 64

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    bool full;
} SysmonLinOut;

static void sysmon_lin_put(SysmonLinOut *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sysmon_lin_put(SysmonLinOut *o, const char *fmt, ...) {
    if (o->full) return;
    char line[640];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= sizeof(line) || o->len + (size_t)n > o->cap) {
        o->full = true;
        return;
    }
    memcpy(o->buf + o->len, line, (size_t)n);
    o->len += (size_t)n;
}

static void sysmon_lin_chomp(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ')) s[--n] = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\t') s[i] = ' ';
    }
}

static bool sysmon_lin_read_line(const char *path, char *out, size_t cap) {
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool ok = fgets(out, (int)cap, f) != NULL;
    fclose(f);
    if (ok) sysmon_lin_chomp(out);
    return ok && out[0];
}

// Parse the first 8 numeric tick columns (user, nice, system, idle, iowait, irq, softirq, steal)
// of a chomped `/proc/stat` `cpuN ...` line, matching sysmon_parse_proc_stat_line in Blood.
static bool sysmon_lin_parse_cpu_cols(const char *line, uint64_t out[8]) {
    if (strncmp(line, "cpu", 3) != 0 || line[3] < '0' || line[3] > '9') return false;
    const char *p = line + 4;
    while (*p >= '0' && *p <= '9') p++;
    if (*p != ' ' && *p != '\t') return false;
    uint64_t cols[8] = { 0 };
    size_t n = 0;
    while (n < 8u) {
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0') break;
        if (*p < '0' || *p > '9') return false;
        const char *end = NULL;
        uint64_t v = gui2_parse_u64(p, &end);
        if (end == p || (*end != '\0' && *end != ' ' && *end != '\t')) return false;
        cols[n++] = v;
        p = end;
    }
    if (n < 4u) return false;
    memcpy(out, cols, sizeof(cols));
    return true;
}

// Emit up to SYSMON_LIN_MAX_CORES `STAT` rows (matching SYSMON_MAX_CORES in
// src/system/system_monitor.blood and sysmon_win.c). Beyond the cap, fold every
// remaining `cpuN` row into the final row so total CPU usage covers all CPUs
// without overflowing the 32 KiB snapshot buffer.
static void sysmon_lin_stat_file(SysmonLinOut *o, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    char tail_line[512] = { 0 };
    uint64_t tail[8] = { 0 };
    bool have_tail = false;
    bool have_tail_vals = false;
    bool folded = false;
    int cores = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strchr(line, '\n') == NULL && !feof(f)) {
            int ch;
            while ((ch = fgetc(f)) != EOF && ch != '\n') {}
        }
        if (strncmp(line, "cpu", 3) != 0) break;
        if (line[3] < '0' || line[3] > '9') continue;
        sysmon_lin_chomp(line);
        cores++;
        if (cores < SYSMON_LIN_MAX_CORES) {
            sysmon_lin_put(o, "STAT\t%s\n", line);
        } else if (cores == SYSMON_LIN_MAX_CORES) {
            snprintf(tail_line, sizeof(tail_line), "%s", line);
            have_tail = true;
            have_tail_vals = sysmon_lin_parse_cpu_cols(line, tail);
        } else {
            uint64_t cols[8];
            if (sysmon_lin_parse_cpu_cols(line, cols)) {
                for (size_t i = 0; i < 8u; i++) tail[i] += cols[i];
                have_tail_vals = true;
                folded = true;
            }
        }
    }
    fclose(f);
    if (folded && have_tail_vals) {
        sysmon_lin_put(o, "STAT\tcpu%d %llu %llu %llu %llu %llu %llu %llu %llu\n",
                       SYSMON_LIN_MAX_CORES - 1,
                       (unsigned long long)tail[0], (unsigned long long)tail[1],
                       (unsigned long long)tail[2], (unsigned long long)tail[3],
                       (unsigned long long)tail[4], (unsigned long long)tail[5],
                       (unsigned long long)tail[6], (unsigned long long)tail[7]);
    } else if (have_tail) {
        sysmon_lin_put(o, "STAT\t%s\n", tail_line);
    }
}

static void sysmon_lin_stat(SysmonLinOut *o) {
    sysmon_lin_stat_file(o, "/proc/stat");
}

size_t os_lin_sysmon_stat_from(const char *path, char *buf, size_t cap) {
    if (!path || !buf || cap == 0) return 0;
    SysmonLinOut o = { buf, cap, 0, false };
    sysmon_lin_stat_file(&o, path);
    return o.len;
}

static void sysmon_lin_meminfo(SysmonLinOut *o) {
    static const char *const keys[] = { "MemTotal:", "MemFree:", "MemAvailable:", "Buffers:", "Cached:", "SReclaimable:", "SwapTotal:", "SwapFree:" };
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
                if (strncmp(line, keys[k], strlen(keys[k])) == 0) {
                    sysmon_lin_chomp(line);
                    sysmon_lin_put(o, "MEMINFO\t%s\n", line);
                    break;
                }
            }
        }
        fclose(f);
    }
    FILE *p = fopen("/proc/pressure/memory", "r");
    if (p) {
        char line[256];
        while (fgets(line, sizeof(line), p)) {
            sysmon_lin_chomp(line);
            sysmon_lin_put(o, "PSI\t%s\n", line);
        }
        fclose(p);
    }
}

static bool sysmon_lin_statvfs_ok(const char *path, uint64_t *free_out, uint64_t *total_out) {
    if (!path || path[0] != '/') return false;
    struct statvfs vfs;
    if (statvfs(path, &vfs) != 0 || vfs.f_blocks == 0) return false;
    uint64_t frag = vfs.f_frsize ? (uint64_t)vfs.f_frsize : (uint64_t)vfs.f_bsize;
    if (frag == 0) return false;
    *free_out = (uint64_t)vfs.f_bavail * frag;
    *total_out = (uint64_t)vfs.f_blocks * frag;
    return true;
}

static void sysmon_lin_disk(SysmonLinOut *o) {
    uint64_t free_b = 0, total_b = 0;
    const char *home = getenv("HOME");
    // Prefer the filesystem holding $HOME so a separate /home partition or subvolume
    // is reported instead of a small system-only / (without double-counting shared pools).
    if (!sysmon_lin_statvfs_ok(home, &free_b, &total_b) &&
        !sysmon_lin_statvfs_ok("/", &free_b, &total_b)) {
        return;
    }
    sysmon_lin_put(o, "DISK\t%llu\t%llu\n", (unsigned long long)free_b, (unsigned long long)total_b);
}

typedef struct {
    bool loaded;
    int  count;
    int  ifindex[256];
} SysmonLinBridges;

static bool sysmon_lin_uevent_is_stacked(const char *path, bool *opened) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    if (opened) *opened = true;
    char line[128];
    bool stacked = false;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "DEVTYPE=", 8) != 0) continue;
        sysmon_lin_chomp(line);
        const char *dt = line + 8;
        stacked = strcmp(dt, "bond") == 0 || strcmp(dt, "bridge") == 0 ||
                  strcmp(dt, "vlan") == 0 || strcmp(dt, "wireguard") == 0;
        break;
    }
    fclose(f);
    return stacked;
}

static bool sysmon_lin_netns_is_bridge(SysmonLinBridges *br, const char *iface, size_t len) {
    if (len >= IFNAMSIZ) return false;
    if (!br->loaded) {
        br->loaded = true;
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd >= 0) {
            unsigned long args[3] = {
                BRCTL_GET_BRIDGES, (unsigned long)br->ifindex,
                (unsigned long)(sizeof(br->ifindex) / sizeof(br->ifindex[0])),
            };
            int n = ioctl(fd, SIOCGIFBR, args);
            if (n > 0) br->count = n;
            close(fd);
        }
    }
    if (br->count <= 0) return false;
    char name[IFNAMSIZ];
    memcpy(name, iface, len);
    name[len] = '\0';
    unsigned int idx = if_nametoindex(name);
    if (idx == 0u) return false;
    for (int i = 0; i < br->count; i++) {
        if (br->ifindex[i] > 0 && (unsigned int)br->ifindex[i] == idx) return true;
    }
    return false;
}

static bool sysmon_lin_read_iface_type(const char *sys_net_root, const char *iface, size_t len,
                                       unsigned long *type_out) {
    char path[640];
    int pn = snprintf(path, sizeof(path), "%s/%.*s/type", sys_net_root, (int)len, iface);
    if (pn <= 0 || (size_t)pn >= sizeof(path)) return false;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[32] = { 0 };
    bool got = fgets(line, sizeof(line), f) != NULL;
    fclose(f);
    if (!got) return false;
    sysmon_lin_chomp(line);
    char *endp = NULL;
    unsigned long t = strtoul(line, &endp, 10);
    if (endp == line || *endp != '\0') return false;
    *type_out = t;
    return true;
}

static bool sysmon_lin_has_device(const char *sys_net_root, const char *iface, size_t len) {
    char path[640];
    int pn = snprintf(path, sizeof(path), "%s/%.*s/device", sys_net_root, (int)len, iface);
    struct stat st;
    return pn > 0 && (size_t)pn < sizeof(path) && lstat(path, &st) == 0;
}

// True for a virtual layer-3 tunnel (ARPHRD_NONE, 65534) with no backing physical device/.
// Keeps raw-IP WWAN modems (which expose a parent device/ symlink) and virtual Ethernet (type 1).
static bool sysmon_lin_is_virtual_l3_tunnel(const char *sys_net_root, const char *iface, size_t len) {
    unsigned long t = 0;
    return sysmon_lin_read_iface_type(sys_net_root, iface, len, &t) &&
           t == (unsigned long)ARPHRD_NONE &&
           !sysmon_lin_has_device(sys_net_root, iface, len);
}

static bool sysmon_lin_netns_hwtype(const char *iface, size_t len, unsigned short *fam_out) {
    if (len >= IFNAMSIZ) return false;
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    memcpy(ifr.ifr_name, iface, len);
    bool ok = ioctl(fd, SIOCGIFHWADDR, &ifr) == 0;
    if (ok) *fam_out = (unsigned short)ifr.ifr_hwaddr.sa_family;
    close(fd);
    return ok;
}

static bool sysmon_lin_netns_is_tunnel(const char *iface, size_t len) {
    unsigned short fam = 0;
    return sysmon_lin_netns_hwtype(iface, len, &fam) && fam == (unsigned short)ARPHRD_NONE;
}

// True for a virtual PPP interface (ARPHRD_PPP, 512) with no backing device/ symlink.
// Deferred in sysmon_lin_net_from so PPPoE/L2TP over an active NIC is skipped while a
// standalone dial-up or serial mobile modem with no active underlay stays counted.
static bool sysmon_lin_is_virtual_ppp(const char *sys_net_root, bool live_netns,
                                      const char *iface, size_t len) {
    if (!iface || len == 0u || len >= 64u || memchr(iface, '/', len) != NULL) return false;
    if (sys_net_root && sys_net_root[0]) {
        unsigned long t = 0;
        if (sysmon_lin_read_iface_type(sys_net_root, iface, len, &t)) {
            return t == (unsigned long)ARPHRD_PPP && !sysmon_lin_has_device(sys_net_root, iface, len);
        }
    }
    unsigned short fam = 0;
    return live_netns && sysmon_lin_netns_hwtype(iface, len, &fam) && fam == (unsigned short)ARPHRD_PPP;
}

static bool sysmon_lin_is_active_underlay(const char *sys_net_root, const char *iface, size_t len,
                                          const char *stats) {
    if (len >= 2u && iface[0] == 'l' && iface[1] == 'o') {
        bool all_digits = true;
        for (size_t i = 2u; i < len; i++) {
            if (iface[i] < '0' || iface[i] > '9') { all_digits = false; break; }
        }
        if (all_digits) return false;
    }
    if (len >= 4u && memcmp(iface, "veth", 4u) == 0) return false;
    if (sys_net_root && sys_net_root[0]) {
        unsigned long t = 0;
        if (sysmon_lin_read_iface_type(sys_net_root, iface, len, &t) && t == (unsigned long)ARPHRD_LOOPBACK) {
            return false;
        }
        char path[640];
        int pn = snprintf(path, sizeof(path), "%s/%.*s/operstate", sys_net_root, (int)len, iface);
        if (pn > 0 && (size_t)pn < sizeof(path)) {
            FILE *f = fopen(path, "r");
            if (f) {
                char st[32] = { 0 };
                bool got = fgets(st, sizeof(st), f) != NULL;
                fclose(f);
                if (got) {
                    sysmon_lin_chomp(st);
                    if (strcmp(st, "down") == 0) return false;
                }
            }
        }
    }
    unsigned long long rx = 0, tx = 0, skip = 0;
    int got = sscanf(stats, " %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                     &rx, &skip, &skip, &skip, &skip, &skip, &skip, &skip, &tx);
    return (got >= 1 && rx > 0uLL) || (got >= 9 && tx > 0uLL);
}

// True when `iface` is a Linux bond master, bridge, 802.1Q VLAN, or VPN tunnel
// (WireGuard, TUN/TAP such as tailscale0, or virtual ARPHRD_NONE). Their counters
// duplicate the underlying interface's bytes, so skipping them avoids double-counting
// regardless of name. Also checks `<proc_net_dir>/vlan/<iface>` and (for live
// `/sys/class/net` when absent from sysfs, e.g. a netns without remounted /sys)
// SIOCGIFBR and SIOCGIFHWADDR.
static bool sysmon_lin_is_stacked_iface(const char *sys_net_root, const char *proc_net_dir,
                                        size_t proc_dir_len, bool live_netns,
                                        SysmonLinBridges *br, const char *iface, size_t len) {
    if (!iface || len == 0u || len >= 64u) return false;
    if (memchr(iface, '/', len) != NULL) return false;
    if ((len == 1u && iface[0] == '.') || (len == 2u && iface[0] == '.' && iface[1] == '.')) return false;
    char path[640];
    struct stat st;
    bool in_sysfs = false;
    if (sys_net_root && sys_net_root[0]) {
        int pn = snprintf(path, sizeof(path), "%s/%.*s/bonding", sys_net_root, (int)len, iface);
        if (pn > 0 && (size_t)pn < sizeof(path) && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return true;
        pn = snprintf(path, sizeof(path), "%s/%.*s/bridge", sys_net_root, (int)len, iface);
        if (pn > 0 && (size_t)pn < sizeof(path) && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return true;
        pn = snprintf(path, sizeof(path), "%s/%.*s/tun_flags", sys_net_root, (int)len, iface);
        if (pn > 0 && (size_t)pn < sizeof(path) && stat(path, &st) == 0 && S_ISREG(st.st_mode)) return true;
        pn = snprintf(path, sizeof(path), "%s/%.*s/uevent", sys_net_root, (int)len, iface);
        if (pn > 0 && (size_t)pn < sizeof(path) && sysmon_lin_uevent_is_stacked(path, &in_sysfs)) return true;
        if (sysmon_lin_is_virtual_l3_tunnel(sys_net_root, iface, len)) return true;
    }
    if (proc_net_dir && proc_dir_len > 0u && !(len == 6u && memcmp(iface, "config", 6u) == 0)) {
        int pn = snprintf(path, sizeof(path), "%.*s/vlan/%.*s",
                          (int)proc_dir_len, proc_net_dir, (int)len, iface);
        if (pn > 0 && (size_t)pn < sizeof(path) && stat(path, &st) == 0 && S_ISREG(st.st_mode)) return true;
    }
    if (live_netns && !in_sysfs) {
        if (sysmon_lin_netns_is_bridge(br, iface, len)) return true;
        if (sysmon_lin_netns_is_tunnel(iface, len)) return true;
    }
    return false;
}

static void sysmon_lin_net_from(SysmonLinOut *o, const char *proc_net_dev, const char *sys_net_root) {
    FILE *f = fopen(proc_net_dev, "r");
    if (!f) return;
    const char *sl = strrchr(proc_net_dev, '/');
    size_t proc_dir_len = sl ? (size_t)(sl - proc_net_dev) : 0u;
    bool live_netns = sys_net_root && strcmp(sys_net_root, "/sys/class/net") == 0;
    SysmonLinBridges br = { 0 };
    char ppp_buf[4096];
    SysmonLinOut ppp_out = { ppp_buf, sizeof(ppp_buf), 0u, false };
    bool has_underlay = false;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        const char *colon = strchr(line, ':');
        if (!colon || strchr(line, '|')) continue;
        const char *name = line;
        while (name < colon && (*name == ' ' || *name == '\t')) name++;
        const char *end = colon;
        while (end > name && (end[-1] == ' ' || end[-1] == '\t')) end--;
        size_t nlen = (size_t)(end - name);
        if (sysmon_lin_is_stacked_iface(sys_net_root, proc_net_dev, proc_dir_len,
                                        live_netns, &br, name, nlen)) continue;
        sysmon_lin_chomp(line);
        if (sysmon_lin_is_virtual_ppp(sys_net_root, live_netns, name, nlen)) {
            sysmon_lin_put(&ppp_out, "NETDEV\t%s\n", line);
            continue;
        }
        if (!has_underlay && sysmon_lin_is_active_underlay(sys_net_root, name, nlen, colon + 1)) {
            has_underlay = true;
        }
        sysmon_lin_put(o, "NETDEV\t%s\n", line);
    }
    fclose(f);
    if (!has_underlay && ppp_out.len > 0u && !o->full) {
        if (o->len + ppp_out.len <= o->cap) {
            memcpy(o->buf + o->len, ppp_out.buf, ppp_out.len);
            o->len += ppp_out.len;
        } else {
            o->full = true;
        }
    }
}

static void sysmon_lin_net(SysmonLinOut *o) {
    sysmon_lin_net_from(o, "/proc/net/dev", "/sys/class/net");
}

size_t os_lin_sysmon_net_from(const char *proc_net_dev, const char *sys_net_root, char *buf, size_t cap) {
    if (!proc_net_dev || !buf || cap == 0u) return 0u;
    SysmonLinOut o = { buf, cap, 0u, false };
    sysmon_lin_net_from(&o, proc_net_dev, sys_net_root);
    return o.len;
}

#include "os_linux_sysmon_bat.h"

static void sysmon_lin_battery(SysmonLinOut *o) {
    sysmon_lin_battery_from(o, "/sys/class/power_supply");
}

size_t os_lin_sysmon_battery_from(const char *root, char *buf, size_t cap) {
    if (!root || !buf || cap == 0u) return 0u;
    SysmonLinOut o = { buf, cap, 0u, false };
    sysmon_lin_battery_from(&o, root);
    return o.len;
}

uint64_t switchblade_mac_sysmon_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0) return 0;
    SysmonLinOut o = { (char *)buf, (size_t)cap, 0, false };
    sysmon_lin_put(&o, "SYSMON_LINUX_V1\t%llu\n", (unsigned long long)os_lin_mono_ns());
    sysmon_lin_stat(&o);
    sysmon_lin_meminfo(&o);
    sysmon_lin_disk(&o);
    sysmon_lin_battery(&o);
    sysmon_lin_net(&o);
    return (uint64_t)o.len;
}

// Per-process CPU share between two Processes reads, from /proc/<pid>/stat utime + stime.
// Open-addressed table with bounded linear probing and oldest-sample eviction so colliding
// PIDs (e.g. differing by 2048) do not evict each other across scans; starttime (field 22)
// guards against computing a delta across PID reuse.
#define PROC_CPU_SLOTS 4096u
#define PROC_CPU_PROBE 64u
typedef struct {
    uint64_t pid;
    uint64_t starttime;
    uint64_t cpu_ns;
    uint64_t wall_ns;
} ProcCpuSlot;
static ProcCpuSlot g_proc_cpu[PROC_CPU_SLOTS];

static const char *proc_stat_skip_fields(const char *p, int count) {
    for (int field = 0; field < count && *p; field++) {
        while (*p == ' ') p++;
        while (*p && *p != ' ') p++;
    }
    return p;
}

static ProcCpuSlot *proc_cpu_slot(uint64_t pid) {
    uint64_t h = pid * 11400714819323198485uLL;
    uint32_t base = (uint32_t)((h ^ (h >> 32)) & (PROC_CPU_SLOTS - 1u));
    ProcCpuSlot *oldest = NULL;
    for (uint32_t i = 0; i < PROC_CPU_PROBE; i++) {
        ProcCpuSlot *c = &g_proc_cpu[(base + i) & (PROC_CPU_SLOTS - 1u)];
        if (c->pid == pid || c->pid == 0) return c;
        if (!oldest || c->wall_ns < oldest->wall_ns) oldest = c;
    }
    return oldest;
}

uint32_t os_lin_proc_cpu_x10_from(const char *proc_root, uint64_t pid, uint64_t now_ns) {
    if (!proc_root || !proc_root[0] || pid == 0) return 0;
    char path[1024], sbuf[640];
    int pn = snprintf(path, sizeof(path), "%s/%llu/stat", proc_root, (unsigned long long)pid);
    if (pn <= 0 || (size_t)pn >= sizeof(path)) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t n = fread(sbuf, 1, sizeof(sbuf) - 1, f);
    fclose(f);
    sbuf[n] = 0;
    const char *p = strrchr(sbuf, ')');
    if (!p) return 0;
    p = proc_stat_skip_fields(p + 1, 11); // fields 3..13 -> field 14 (utime)
    const char *after = p;
    uint64_t utime = gui2_parse_u64(p, &after);
    uint64_t stime = gui2_parse_u64(after, &after);
    p = proc_stat_skip_fields(after, 6);  // fields 16..21 -> field 22 (starttime)
    uint64_t starttime = gui2_parse_u64(p, NULL);
    long tck = sysconf(_SC_CLK_TCK);
    if (tck <= 0) tck = 100;
    uint64_t cpu_ns = (utime + stime) * (1000000000uLL / (uint64_t)tck);
    ProcCpuSlot *s = proc_cpu_slot(pid);
    uint32_t out = 0;
    if (s->pid == pid && s->starttime == starttime && now_ns > s->wall_ns && cpu_ns >= s->cpu_ns) {
        uint64_t dw = now_ns - s->wall_ns;
        if (dw < 50000000uLL) return 0;
        uint64_t pct = ((cpu_ns - s->cpu_ns) * 1000uLL) / dw;
        out = pct > 9999uLL ? 9999u : (uint32_t)pct;
    }
    s->pid = pid;
    s->starttime = starttime;
    s->cpu_ns = cpu_ns;
    s->wall_ns = now_ns;
    return out;
}

uint32_t os_lin_proc_cpu_x10(uint64_t pid, uint64_t now_ns) {
    return os_lin_proc_cpu_x10_from("/proc", pid, now_ns);
}

// ============================================================================
// /proc/net/tcp{,6} LISTEN (state 0A) -> socket inode -> /proc/<pid>/fd/*
// ============================================================================
#define OS_LIN_MAX_LISTEN_SOCKS  1024u
#define OS_LIN_OPENCODE_PORT_V1  4096u
#define OS_LIN_OPENCODE_PORT_V2  49374u

static bool sysmon_parse_pid_dir(const char *name, uint64_t *pid_out) {
    if (!name || name[0] < '0' || name[0] > '9') return false;
    const char *end = NULL;
    uint64_t p = gui2_parse_u64(name, &end);
    if (!end || *end != '\0') return false;
    *pid_out = p;
    return true;
}

static void sysmon_sanitize_tsv(char *s) {
    for (; *s; s++) {
        if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' ';
    }
}

static void sysmon_read_comm(uint64_t pid, char *out, size_t out_sz) {
    out[0] = 0;
    char cpath[128];
    snprintf(cpath, sizeof(cpath), "/proc/%llu/comm", (unsigned long long)pid);
    FILE *cf = fopen(cpath, "r");
    if (!cf) return;
    if (fgets(out, (int)out_sz, cf)) {
        size_t cl = strlen(out);
        while (cl > 0 && (out[cl - 1] == '\n' || out[cl - 1] == '\r')) out[--cl] = 0;
    }
    fclose(cf);
}
static bool parse_hex_port(const char *s, size_t len, uint16_t *port_out) {
    if (len == 0 || len > 4u) return false;
    uint32_t v = 0;
    for (size_t i = 0; i < len; i++) {
        int hv = os_lin_hex_val(s[i]);
        if (hv < 0) return false;
        v = (v << 4) | (uint32_t)hv;
    }
    if (v == 0u || v > 65535u) return false;
    *port_out = (uint16_t)v;
    return true;
}

// Pure C11 parser (no sscanf/strtoul to stay compatible with GLIBC 2.35+).
size_t os_lin_parse_proc_net_tcp(const char *path, OsLinListenSock *out, size_t count, size_t cap) {
    if (!path || !out || count >= cap) return count;
    FILE *f = fopen(path, "r");
    if (!f) return count;
    char line[512];
    while (count < cap && fgets(line, sizeof(line), f)) {
        size_t ll = strlen(line);
        if (ll > 0 && line[ll - 1] != '\n' && !feof(f)) {
            int ch;
            while ((ch = fgetc(f)) != EOF && ch != '\n') {}
        }
        const char *p = line;
        const char *local = NULL, *state = NULL, *inode_s = NULL;
        size_t local_len = 0, state_len = 0, inode_len = 0;
        for (int field = 0; field <= 9; field++) {
            while (*p == ' ' || *p == '\t') p++;
            if (!*p || *p == '\n' || *p == '\r') break;
            const char *start = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
            size_t flen = (size_t)(p - start);
            if (field == 1) { local = start; local_len = flen; }
            else if (field == 3) { state = start; state_len = flen; }
            else if (field == 9) { inode_s = start; inode_len = flen; }
        }
        if (!local || !state || !inode_s || inode_len == 0) continue;
        if (state_len != 2u || state[0] != '0' || (state[1] != 'A' && state[1] != 'a')) continue;
        const char *colon = (const char *)memchr(local, ':', local_len);
        if (!colon) continue;
        size_t port_len = local_len - (size_t)(colon + 1 - local);
        uint16_t port = 0;
        if (!parse_hex_port(colon + 1, port_len, &port)) continue;
        const char *end = NULL;
        uint64_t inode = gui2_parse_u64(inode_s, &end);
        if (inode == 0uLL || end != inode_s + inode_len) continue;
        out[count++] = (OsLinListenSock){ .inode = inode, .port = port };
    }
    fclose(f);
    return count;
}

static int cmp_listen_sock(const void *a, const void *b) {
    const OsLinListenSock *sa = (const OsLinListenSock *)a;
    const OsLinListenSock *sb = (const OsLinListenSock *)b;
    if (sa->inode < sb->inode) return -1;
    if (sa->inode > sb->inode) return 1;
    return (int)sa->port - (int)sb->port;
}

void os_lin_sort_listen_socks(OsLinListenSock *socks, size_t count) {
    if (socks && count > 1u) qsort(socks, count, sizeof(OsLinListenSock), cmp_listen_sock);
}

static uint16_t lookup_listen_port(const OsLinListenSock *socks, size_t nsocks, uint64_t inode) {
    size_t lo = 0, hi = nsocks;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (socks[mid].inode < inode) lo = mid + 1u;
        else if (socks[mid].inode > inode) hi = mid;
        else return socks[mid].port;
    }
    return 0;
}

static bool is_opencode_port(uint16_t port) {
    return port == OS_LIN_OPENCODE_PORT_V1 || port == OS_LIN_OPENCODE_PORT_V2;
}

static bool listen_port_before(uint16_t a, uint16_t b, bool is_oc) {
    if (is_oc && is_opencode_port(a) != is_opencode_port(b)) return is_opencode_port(a);
    return a < b;
}

size_t os_lin_find_pid_listen_ports(const char *proc_root, uint64_t pid, const char *comm,
                                    const OsLinListenSock *socks, size_t nsocks,
                                    uint16_t *out, size_t out_cap) {
    if (!proc_root || !socks || nsocks == 0 || !out || out_cap == 0) return 0;
    char fd_path[1024];
    int n = snprintf(fd_path, sizeof(fd_path), "%s/%llu/fd", proc_root, (unsigned long long)pid);
    if (n <= 0 || (size_t)n >= sizeof(fd_path)) return 0;
    DIR *d = opendir(fd_path);
    if (!d) return 0;
    int dfd = dirfd(d);
    bool is_oc = comm && strncasecmp(comm, "opencode", 8) == 0;
    size_t count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        char link[64];
        ssize_t rl = readlinkat(dfd, de->d_name, link, sizeof(link) - 1u);
        if (rl <= 9 || rl >= (ssize_t)(sizeof(link) - 1u)) continue;
        link[rl] = 0;
        if (memcmp(link, "socket:[", 8) != 0) continue;
        const char *end = NULL;
        uint64_t inode = gui2_parse_u64(link + 8, &end);
        if (inode == 0uLL || !end || end[0] != ']' || end[1] != '\0') continue;
        uint16_t port = lookup_listen_port(socks, nsocks, inode);
        if (port == 0) continue;
        size_t pos = 0;
        while (pos < count && listen_port_before(out[pos], port, is_oc)) pos++;
        if (pos < count && out[pos] == port) continue;
        if (pos >= out_cap) continue;
        if (count < out_cap) count++;
        for (size_t i = count - 1u; i > pos; i--) out[i] = out[i - 1u];
        out[pos] = port;
    }
    closedir(d);
    return count;
}

uint16_t os_lin_find_pid_listen_port(const char *proc_root, uint64_t pid, const char *comm,
                                     const OsLinListenSock *socks, size_t nsocks) {
    uint16_t best = 0;
    return os_lin_find_pid_listen_ports(proc_root, pid, comm, socks, nsocks, &best, 1u) > 0 ? best : 0u;
}

uint64_t switchblade_mac_list_processes(uint64_t host, uint8_t *buf, uint64_t cap) {
    (void)host;
    if (!buf || cap == 0) return 0;
    DIR *d = opendir("/proc");
    if (!d) return 0;

    OsLinListenSock *socks = (OsLinListenSock *)malloc(OS_LIN_MAX_LISTEN_SOCKS * sizeof(OsLinListenSock));
    size_t nsocks = 0;
    if (socks) {
        nsocks = os_lin_parse_proc_net_tcp("/proc/net/tcp", socks, nsocks, OS_LIN_MAX_LISTEN_SOCKS);
        nsocks = os_lin_parse_proc_net_tcp("/proc/net/tcp6", socks, nsocks, OS_LIN_MAX_LISTEN_SOCKS);
        os_lin_sort_listen_socks(socks, nsocks);
    }

    size_t off = 0;
    long page_kb = sysconf(_SC_PAGESIZE) / 1024;
    if (page_kb <= 0) page_kb = 4;
    uint64_t now_ns = os_lin_mono_ns();
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        uint64_t pid = 0;
        if (!sysmon_parse_pid_dir(de->d_name, &pid) || pid <= 1uLL) continue;
        char comm[128] = { 0 };
        sysmon_read_comm(pid, comm, sizeof(comm));
        if (!comm[0]) continue;
        sysmon_sanitize_tsv(comm);
        uint64_t rss_pages = 0;
        char spath[128];
        snprintf(spath, sizeof(spath), "/proc/%llu/statm", (unsigned long long)pid);
        FILE *sf = fopen(spath, "r");
        if (sf) {
            char sb[128];
            if (fgets(sb, sizeof(sb), sf)) {
                const char *after = sb;
                (void)gui2_parse_u64(sb, &after);
                rss_pages = gui2_parse_u64(after, NULL);
            }
            fclose(sf);
        }
        uint64_t mem_mb = (rss_pages * (uint64_t)page_kb) / 1024uLL;
        char epath[128], exe[256] = { 0 };
        snprintf(epath, sizeof(epath), "/proc/%llu/exe", (unsigned long long)pid);
        ssize_t el = readlink(epath, exe, sizeof(exe) - 1);
        if (el > 0) { exe[el] = 0; sysmon_sanitize_tsv(exe); }
        uint32_t cpu_x10 = os_lin_proc_cpu_x10(pid, now_ns);
        uint16_t ports[32];
        size_t nports = (nsocks > 0) ? os_lin_find_pid_listen_ports("/proc", pid, comm, socks, nsocks, ports, 32u) : 0u;
        char ports_buf[32 * 6 + 1] = "0";
        size_t poff = 0;
        for (size_t pi = 0; pi < nports && poff + 1u < sizeof(ports_buf); pi++) {
            int pw = snprintf(ports_buf + poff, sizeof(ports_buf) - poff, pi == 0 ? "%u" : ",%u", (unsigned)ports[pi]);
            if (pw <= 0 || poff + (size_t)pw >= sizeof(ports_buf)) { ports_buf[poff] = '\0'; break; }
            poff += (size_t)pw;
        }
        int w = snprintf((char *)buf + off, (size_t)cap - off, "%llu\t%u\t%llu\t%s\t%s\t%s\n",
                         (unsigned long long)pid, cpu_x10, (unsigned long long)mem_mb, ports_buf, comm, exe);
        if (w > 0 && off + (size_t)w < cap) off += (size_t)w;
        else break;
    }
    free(socks);
    closedir(d);
    return (uint64_t)off;
}
