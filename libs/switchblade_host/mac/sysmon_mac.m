// System Monitor sampler (libs/switchblade_host/mac/sysmon_mac.m):
// One synchronous read of raw counters for the System Monitor view, called once a second only while
// that view is open: per-core CPU ticks (host_processor_info), memory used / swap / pressure level
// (host_statistics64 + sysctl), free space on the boot volume, the internal battery (IOPowerSources +
// AppleSmartBattery), and 64-bit per-interface byte counters (NET_RT_IFLIST2). Rates and percentages
// are computed in Blood (src/system_monitor.blood); this file only reports cumulative values.
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/ps/IOPowerSources.h>
#include <IOKit/ps/IOPSKeys.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <mach/processor_info.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_types.h>
#include <net/route.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/sysctl.h>

#include "switchblade_abi.h"
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

#define SYSMON_MAX_CORES 64u
// Disk and battery change slowly and cost IOKit / file-system round trips; refresh them every 5 s.
#define SYSMON_SLOW_TTL_NS (5uLL * 1000uLL * 1000uLL * 1000uLL)

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    bool full;
} SysmonOut;

static void sysmon_put(SysmonOut *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sysmon_put(SysmonOut *o, const char *fmt, ...) {
    if (o->full) return;
    char line[256];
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

static void sysmon_cpu(SysmonOut *o) {
    natural_t ncpu = 0;
    processor_info_array_t info = NULL;
    mach_msg_type_number_t info_cnt = 0;
    if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &ncpu, &info, &info_cnt) != KERN_SUCCESS || !info) return;
    processor_cpu_load_info_t loads = (processor_cpu_load_info_t)info;
    for (natural_t i = 0; i < ncpu && i < SYSMON_MAX_CORES; i++) {
        uint64_t busy = (uint64_t)loads[i].cpu_ticks[CPU_STATE_USER] + (uint64_t)loads[i].cpu_ticks[CPU_STATE_SYSTEM] + (uint64_t)loads[i].cpu_ticks[CPU_STATE_NICE];
        uint64_t total = busy + (uint64_t)loads[i].cpu_ticks[CPU_STATE_IDLE];
        sysmon_put(o, "CORE\t%llu\t%llu\n", (unsigned long long)busy, (unsigned long long)total);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)info, (vm_size_t)info_cnt * sizeof(integer_t));
}

static void sysmon_mem(SysmonOut *o) {
    uint64_t total = (uint64_t)[NSProcessInfo processInfo].physicalMemory;
    vm_size_t page = 0;
    if (host_page_size(mach_host_self(), &page) != KERN_SUCCESS || page == 0) page = 16384;
    vm_statistics64_data_t vm;
    mach_msg_type_number_t cnt = HOST_VM_INFO64_COUNT;
    uint64_t used = 0;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vm, &cnt) == KERN_SUCCESS) {
        // Activity Monitor's Memory Used: app memory (internal less purgeable) + wired + compressed.
        uint64_t internal = (uint64_t)vm.internal_page_count;
        uint64_t purgeable = (uint64_t)vm.purgeable_count;
        uint64_t app = internal > purgeable ? internal - purgeable : 0;
        used = (app + (uint64_t)vm.wire_count + (uint64_t)vm.compressor_page_count) * (uint64_t)page;
    }
    if (total > 0 && used > total) used = total;
    struct xsw_usage swap;
    size_t swap_sz = sizeof(swap);
    uint64_t swap_used = 0;
    if (sysctlbyname("vm.swapusage", &swap, &swap_sz, NULL, 0) == 0) swap_used = (uint64_t)swap.xsu_used;
    int level = 1;
    size_t level_sz = sizeof(level);
    if (sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &level_sz, NULL, 0) != 0) level = 1;
    sysmon_put(o, "MEM\t%llu\t%llu\t%llu\t%d\n", (unsigned long long)used, (unsigned long long)total, (unsigned long long)swap_used, level);
}

static uint64_t g_disk_at_ns = 0;
static uint64_t g_disk_free = 0;
static uint64_t g_disk_total = 0;

static void sysmon_disk(SysmonOut *o, uint64_t now) {
    if (g_disk_at_ns == 0 || now - g_disk_at_ns >= SYSMON_SLOW_TTL_NS) {
        g_disk_at_ns = now;
        @autoreleasepool {
            NSURL *root = [NSURL fileURLWithPath:@"/" isDirectory:YES];
            NSDictionary<NSURLResourceKey, id> *vals = [root resourceValuesForKeys:@[NSURLVolumeAvailableCapacityForImportantUsageKey, NSURLVolumeTotalCapacityKey] error:nil];
            NSNumber *avail = vals[NSURLVolumeAvailableCapacityForImportantUsageKey];
            NSNumber *total = vals[NSURLVolumeTotalCapacityKey];
            struct statfs sfs;
            bool have_sfs = statfs("/", &sfs) == 0;
            g_disk_free = avail ? avail.unsignedLongLongValue : (have_sfs ? (uint64_t)sfs.f_bavail * (uint64_t)sfs.f_bsize : 0);
            g_disk_total = total ? total.unsignedLongLongValue : (have_sfs ? (uint64_t)sfs.f_blocks * (uint64_t)sfs.f_bsize : 0);
        }
    }
    sysmon_put(o, "DISK\t%llu\t%llu\n", (unsigned long long)g_disk_free, (unsigned long long)g_disk_total);
}

typedef struct {
    int state;
    int pct;
    int health;
    int cycles;
    int minutes;
} SysmonBattery;

static uint64_t g_bat_at_ns = 0;
static SysmonBattery g_bat = { 0, 0, -1, -1, -1 };

static int sysmon_dict_int(CFDictionaryRef d, CFStringRef key, int fallback) {
    CFTypeRef v = CFDictionaryGetValue(d, key);
    int out = fallback;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &out)) return out;
    return fallback;
}

static bool sysmon_dict_true(CFDictionaryRef d, CFStringRef key) {
    CFTypeRef v = CFDictionaryGetValue(d, key);
    return v && CFGetTypeID(v) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)v);
}

// Cycle count and health (full-charge capacity over design capacity) from the smart battery driver.
static void sysmon_smart_battery(SysmonBattery *b) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
    if (!svc) return;
    CFMutableDictionaryRef props = NULL;
    if (IORegistryEntryCreateCFProperties(svc, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
        int cycles = sysmon_dict_int(props, CFSTR("CycleCount"), -1);
        int design = sysmon_dict_int(props, CFSTR("DesignCapacity"), 0);
        int full = sysmon_dict_int(props, CFSTR("NominalChargeCapacity"), 0);
        if (full <= 0) full = sysmon_dict_int(props, CFSTR("AppleRawMaxCapacity"), 0);
        b->cycles = cycles >= 0 ? cycles : -1;
        if (design > 0 && full > 0) {
            int h = (int)(((int64_t)full * 100) / design);
            b->health = h > 100 ? 100 : h;
        }
        CFRelease(props);
    }
    IOObjectRelease(svc);
}

static SysmonBattery sysmon_read_battery(void) {
    SysmonBattery b = { 0, 0, -1, -1, -1 };
    CFTypeRef blob = IOPSCopyPowerSourcesInfo();
    if (!blob) return b;
    CFArrayRef list = IOPSCopyPowerSourcesList(blob);
    if (list) {
        CFIndex n = CFArrayGetCount(list);
        for (CFIndex i = 0; i < n; i++) {
            CFDictionaryRef d = IOPSGetPowerSourceDescription(blob, CFArrayGetValueAtIndex(list, i));
            if (!d) continue;
            CFTypeRef type = CFDictionaryGetValue(d, CFSTR(kIOPSTypeKey));
            if (!type || CFGetTypeID(type) != CFStringGetTypeID() || CFStringCompare((CFStringRef)type, CFSTR(kIOPSInternalBatteryType), 0) != kCFCompareEqualTo) continue;
            if (!sysmon_dict_true(d, CFSTR(kIOPSIsPresentKey))) continue;
            int cur = sysmon_dict_int(d, CFSTR(kIOPSCurrentCapacityKey), 0);
            int max = sysmon_dict_int(d, CFSTR(kIOPSMaxCapacityKey), 100);
            b.pct = max > 0 ? (int)(((int64_t)cur * 100) / max) : cur;
            if (b.pct > 100) b.pct = 100;
            if (b.pct < 0) b.pct = 0;
            bool charging = sysmon_dict_true(d, CFSTR(kIOPSIsChargingKey));
            bool charged = sysmon_dict_true(d, CFSTR(kIOPSIsChargedKey));
            CFTypeRef src = CFDictionaryGetValue(d, CFSTR(kIOPSPowerSourceStateKey));
            bool on_ac = src && CFGetTypeID(src) == CFStringGetTypeID() && CFStringCompare((CFStringRef)src, CFSTR(kIOPSACPowerValue), 0) == kCFCompareEqualTo;
            b.state = charging ? 2 : (charged ? 3 : (on_ac ? 4 : 1));
            int mins = -1;
            if (charging) mins = sysmon_dict_int(d, CFSTR(kIOPSTimeToFullChargeKey), -1);
            else if (!on_ac) mins = sysmon_dict_int(d, CFSTR(kIOPSTimeToEmptyKey), -1);
            if (!charging && !on_ac && mins < 0) {
                CFTimeInterval est = IOPSGetTimeRemainingEstimate();
                if (est > 0.0) mins = (int)(est / 60.0);
            }
            b.minutes = mins >= 0 ? mins : -1;
            sysmon_smart_battery(&b);
            break;
        }
        CFRelease(list);
    }
    CFRelease(blob);
    return b;
}

static void sysmon_battery(SysmonOut *o, uint64_t now) {
    if (g_bat_at_ns == 0 || now - g_bat_at_ns >= SYSMON_SLOW_TTL_NS) {
        g_bat_at_ns = now;
        g_bat = sysmon_read_battery();
    }
    sysmon_put(o, "BAT\t%d\t%d\t%d\t%d\t%d\n", g_bat.state, g_bat.pct, g_bat.health, g_bat.cycles, g_bat.minutes);
}

// 64-bit byte counters per up, non-loopback interface (getifaddrs' if_data is 32-bit and wraps at 4 GB).
static void sysmon_net(SysmonOut *o) {
    int mib[6] = { CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST2, 0 };
    size_t len = 0;
    if (sysctl(mib, 6, NULL, &len, NULL, 0) != 0 || len == 0) return;
    char *raw = (char *)malloc(len);
    if (!raw) return;
    if (sysctl(mib, 6, raw, &len, NULL, 0) == 0) {
        char *end = raw + len;
        for (char *p = raw; p + sizeof(struct if_msghdr) <= end;) {
            struct if_msghdr *ifm = (struct if_msghdr *)(void *)p;
            if (ifm->ifm_msglen == 0) break;
            if (ifm->ifm_type == RTM_IFINFO2 && p + sizeof(struct if_msghdr2) <= end) {
                struct if_msghdr2 *if2 = (struct if_msghdr2 *)(void *)p;
                char name[IF_NAMESIZE] = { 0 };
                // Skip L2 VLAN interfaces: their counters duplicate the parent interface's bytes.
                if ((if2->ifm_flags & IFF_UP) && !(if2->ifm_flags & IFF_LOOPBACK) &&
                    if2->ifm_data.ifi_type != IFT_L2VLAN && if_indextoname(if2->ifm_index, name)) {
                    sysmon_put(o, "NET\t%s\t%llu\t%llu\n", name, (unsigned long long)if2->ifm_data.ifi_ibytes, (unsigned long long)if2->ifm_data.ifi_obytes);
                }
            }
            p += ifm->ifm_msglen;
        }
    }
    free(raw);
}

uint64_t switchblade_mac_sysmon_read(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0 || !switchblade_desktop_live_host(host)) return 0;
    uint64_t now = g2_mono_ns();
    SysmonOut o = { (char *)buf, (size_t)cap, 0, false };
    sysmon_put(&o, "SYSMON_V1\t%llu\n", (unsigned long long)now);
    sysmon_cpu(&o);
    sysmon_mem(&o);
    sysmon_disk(&o, now);
    sysmon_battery(&o, now);
    sysmon_net(&o);
    return (uint64_t)o.len;
}
