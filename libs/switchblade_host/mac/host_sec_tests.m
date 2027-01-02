// Executable C/ObjC security test harness for Switchblade's macOS host modules
// (libs/switchblade_host/mac/host_sec_tests.m). Zero network, zero GUI windows. Includes the real production Objective-C/C translation units
// directly so static helpers (upd_verify_zip_bounds, upd_verify_unpacked_tree, upd_swap_bundles,
// sb_ip_str_is_public, SbHttpDelegate, subtask_should_strip_env,
// subtask_build_env_from, gui2_scripts_run_async, ext_timeout_for_exe, sys_probe_safe_image_dims) are exercised
// against adversarial inputs under -fobjc-arc -Wall -Wextra -Werror.
//
// Compile & run:
//   xcrun clang -fobjc-arc -Wall -Wextra -Werror \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework Security -framework IOKit -framework ImageIO \
//     -framework UniformTypeIdentifiers -framework Quartz -framework AVFoundation \
//     -framework CoreAudio -framework Contacts \
//     -framework EventKit -framework Vision \
//     libs/switchblade_host/mac/host_sec_tests.m -o /tmp/switchblade_host_sec_tests && \
//   /tmp/switchblade_host_sec_tests
#if !__has_feature(objc_arc)
#error "host_sec_tests.m requires -fobjc-arc"
#endif

// Clang treats #included files as headers for -Wnullability-completeness if any parameter carries
// _Nullable; disable that header-only heuristic around included .m implementation units while
// keeping every other -Wall -Wextra -Werror diagnostic active.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "scripts_mac.m"
#include "update_mac.m"
#include "http_mac.m"
#include "sys_mac.m"
#include "clip_blob_mem.c"
#include "sys_media_mac.m"
#include "sys_schedule_mac.m"
#include "contacts_mac.m"
#include "audio_mac.m"
#include "tabs_mac.m"
#include "media_mac.m"
#include "uninstall_mac.m"
#include "ext_mac.m"
#pragma clang diagnostic pop

static uint32_t test_crc32(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        c ^= (uint32_t)p[i];
        for (int b = 0; b < 8; b++) {
            c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
        }
    }
    return ~c;
}

uint64_t switchblade_mac_ax_is_trusted(void) { return 0; }
_Atomic(SwitchbladeDesktop *) g_desktop = NULL;
bool switchblade_desktop_is_headless(void) { return true; }
uint64_t switchblade_desktop_attached_host(uint64_t host) { (void)host; return 0uLL; }
uint64_t switchblade_mac_ctl_stop(uint64_t host) { (void)host; return 1uLL; }
static uint64_t g_test_live_host = 0uLL;
uint64_t switchblade_desktop_live_host(uint64_t host) {
    return (g_test_live_host != 0uLL && host == g_test_live_host) ? host : 0uLL;
}
void switchblade_desktop_notify_host(uint64_t host, int32_t menu_a) {
    (void)host;
    (void)menu_a;
}
uint64_t switchblade_mac_apps_request_rescan(uint64_t host, uint64_t discard_cache) {
    (void)host;
    (void)discard_cache;
    return 0uLL;
}
void switchblade_desktop_notify_b(uint64_t host, int32_t menu_a, int32_t b) {
    (void)host;
    (void)menu_a;
    (void)b;
}
// No UI loop is linked here. A rejected headless screenshot query must never post a tick.
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    (void)host; (void)kind; (void)mods; (void)a; (void)b;
    abort();
}
uint64_t desktop_open_pref_pane(NSString *spec) {
    (void)spec;
    return 0uLL;
}

static unsigned g_checks_total = 0u;
static unsigned g_checks_passed = 0u;

#define SEC_CHECK(cond) do { \
    g_checks_total++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
    g_checks_passed++; \
} while (0)

typedef struct {
    const char *name;
    size_t      name_len; // 0 => strlen(name); explicit >0 allows embedded NUL tests
    uint8_t     host_os;
    uint32_t    ext_attr;
    uint32_t    uncomp_sz;
    const void *body;
    size_t      body_len;
} TestZipSpec;

static void put_le16(NSMutableData *d, uint16_t v) {
    uint8_t b[2] = { (uint8_t)(v & 0xFFu), (uint8_t)((v >> 8) & 0xFFu) };
    [d appendBytes:b length:2];
}

static void put_le32(NSMutableData *d, uint32_t v) {
    uint8_t b[4] = {
        (uint8_t)(v & 0xFFu),
        (uint8_t)((v >> 8) & 0xFFu),
        (uint8_t)((v >> 16) & 0xFFu),
        (uint8_t)((v >> 24) & 0xFFu),
    };
    [d appendBytes:b length:4];
}

static NSData *build_test_zip(const TestZipSpec *specs, size_t count, int64_t cd_entries_override) {
    NSMutableData *local = [NSMutableData data];
    NSMutableData *cd = [NSMutableData data];
    for (size_t i = 0; i < count; i++) {
        const TestZipSpec *s = &specs[i];
        size_t nlen = s->name_len > 0 ? s->name_len : strlen(s->name);
        uint32_t lhoff = (uint32_t)local.length;
        uint32_t crc = test_crc32(s->body ? s->body : "", s->body_len);
        uint32_t csz = (uint32_t)s->body_len;
        uint32_t usz = s->uncomp_sz ? s->uncomp_sz : csz;

        // Local file header (30 bytes + filename + body).
        put_le32(local, 0x04034b50u);
        put_le16(local, 20u);
        put_le16(local, 0u);
        put_le16(local, 0u);
        put_le16(local, 0u);
        put_le16(local, 0u);
        put_le32(local, crc);
        put_le32(local, csz);
        put_le32(local, usz);
        put_le16(local, (uint16_t)nlen);
        put_le16(local, 0u);
        [local appendBytes:s->name length:nlen];
        if (s->body && s->body_len > 0) [local appendBytes:s->body length:s->body_len];

        // Central directory header (46 bytes + filename).
        put_le32(cd, 0x02014b50u);
        put_le16(cd, (uint16_t)(((uint16_t)s->host_os << 8) | 20u));
        put_le16(cd, 20u);
        put_le16(cd, 0u);
        put_le16(cd, 0u);
        put_le16(cd, 0u);
        put_le16(cd, 0u);
        put_le32(cd, crc);
        put_le32(cd, csz);
        put_le32(cd, usz);
        put_le16(cd, (uint16_t)nlen);
        put_le16(cd, 0u);
        put_le16(cd, 0u);
        put_le16(cd, 0u);
        put_le16(cd, 0u);
        put_le32(cd, s->ext_attr);
        put_le32(cd, lhoff);
        [cd appendBytes:s->name length:nlen];
    }

    uint32_t cd_off = (uint32_t)local.length;
    uint32_t cd_sz = (uint32_t)cd.length;
    uint16_t n_ent = (cd_entries_override >= 0) ? (uint16_t)cd_entries_override : (uint16_t)count;

    NSMutableData *zip = [NSMutableData dataWithData:local];
    [zip appendData:cd];
    put_le32(zip, 0x06054b50u);
    put_le16(zip, 0u);
    put_le16(zip, 0u);
    put_le16(zip, n_ent);
    put_le16(zip, n_ent);
    put_le32(zip, cd_sz);
    put_le32(zip, cd_off);
    put_le16(zip, 0u);
    return zip;
}

static NSString *write_temp_bytes(NSString *dir, NSString *name, NSData *data) {
    NSString *p = [dir stringByAppendingPathComponent:name];
    SEC_CHECK([data writeToFile:p atomically:YES]);
    return p;
}

static void test_updater_zip_and_tree_hardening(NSString *tmp_root) {
    const char *hello = "mach-o-stub";
    TestZipSpec valid_specs[] = {
        { "Switchblade.app/", 0, 3u, ((uint32_t)(S_IFDIR | 0755) << 16), 0u, NULL, 0u },
        { "Switchblade.app/Contents/MacOS/switchblade", 0, 3u, ((uint32_t)(S_IFREG | 0755) << 16), 0u, hello, strlen(hello) },
        { "Switchblade.app/Contents/Info.plist", 0, 0u, 0u, 0u, "<plist/>", 8u },
    };
    NSString *valid_zip = write_temp_bytes(tmp_root, @"valid.zip", build_test_zip(valid_specs, 3u, -1));
    NSString *err = nil;
    SEC_CHECK(upd_verify_zip_bounds(valid_zip.fileSystemRepresentation, &err) == YES);

    // Reject ".." traversal components anywhere in path.
    TestZipSpec trav1 = { "Switchblade.app/../../evil", 0, 3u, ((uint32_t)(S_IFREG | 0644) << 16), 0u, "x", 1u };
    NSString *z_trav1 = write_temp_bytes(tmp_root, @"trav1.zip", build_test_zip(&trav1, 1u, -1));
    err = nil;
    SEC_CHECK(upd_verify_zip_bounds(z_trav1.fileSystemRepresentation, &err) == NO);
    SEC_CHECK([err containsString:@"unsafe path"]);

    TestZipSpec trav2 = { "../Switchblade.app/Info.plist", 0, 3u, ((uint32_t)(S_IFREG | 0644) << 16), 0u, "x", 1u };
    NSString *z_trav2 = write_temp_bytes(tmp_root, @"trav2.zip", build_test_zip(&trav2, 1u, -1));
    SEC_CHECK(upd_verify_zip_bounds(z_trav2.fileSystemRepresentation, NULL) == NO);

    // Reject leading "/" and embedded NUL.
    TestZipSpec abs_spec = { "/Applications/Switchblade.app/x", 0, 3u, ((uint32_t)(S_IFREG | 0644) << 16), 0u, "x", 1u };
    NSString *z_abs = write_temp_bytes(tmp_root, @"abs.zip", build_test_zip(&abs_spec, 1u, -1));
    SEC_CHECK(upd_verify_zip_bounds(z_abs.fileSystemRepresentation, NULL) == NO);

    TestZipSpec nul_spec = { "Switchblade.app/\0evil", 21u, 3u, ((uint32_t)(S_IFREG | 0644) << 16), 0u, "x", 1u };
    NSString *z_nul = write_temp_bytes(tmp_root, @"nul.zip", build_test_zip(&nul_spec, 1u, -1));
    SEC_CHECK(upd_verify_zip_bounds(z_nul.fileSystemRepresentation, NULL) == NO);

    // Hard-reject Unix S_IFLNK symlink entries (both Unix host_os == 3 and spoofed host_os == 0).
    TestZipSpec lnk_unix = { "Switchblade.app/Contents/Resources", 0, 3u, ((uint32_t)(S_IFLNK | 0777) << 16), 4u, "/tmp", 4u };
    NSString *z_lnk = write_temp_bytes(tmp_root, @"symlink.zip", build_test_zip(&lnk_unix, 1u, -1));
    err = nil;
    SEC_CHECK(upd_verify_zip_bounds(z_lnk.fileSystemRepresentation, &err) == NO);
    SEC_CHECK([err containsString:@"symlink"]);

    TestZipSpec lnk_spoof = { "Switchblade.app/Contents/Resources", 0, 0u, ((uint32_t)(S_IFLNK | 0777) << 16), 4u, "/tmp", 4u };
    NSString *z_lnk_spoof = write_temp_bytes(tmp_root, @"symlink_spoof.zip", build_test_zip(&lnk_spoof, 1u, -1));
    SEC_CHECK(upd_verify_zip_bounds(z_lnk_spoof.fileSystemRepresentation, NULL) == NO);

    // Hard-reject S_IFIFO, S_IFCHR, S_IFBLK, S_IFSOCK entries.
    mode_t bad_modes[] = { S_IFIFO, S_IFCHR, S_IFBLK, S_IFSOCK };
    for (size_t i = 0; i < sizeof(bad_modes) / sizeof(bad_modes[0]); i++) {
        TestZipSpec sp = { "Switchblade.app/Contents/devnode", 0, 3u, ((uint32_t)(bad_modes[i] | 0600) << 16), 0u, NULL, 0u };
        NSString *zp = write_temp_bytes(tmp_root, [NSString stringWithFormat:@"special_%zu.zip", i], build_test_zip(&sp, 1u, -1));
        err = nil;
        SEC_CHECK(upd_verify_zip_bounds(zp.fileSystemRepresentation, &err) == NO);
        SEC_CHECK([err containsString:@"special file"]);
    }

    // Reject truncated EOCD, truncated central dir, entry count mismatch, and oversized uncompressed bomb.
    NSData *full_valid = [NSData dataWithContentsOfFile:valid_zip];
    SEC_CHECK(full_valid.length > 30u);
    NSString *z_trunc_eocd = write_temp_bytes(tmp_root, @"trunc_eocd.zip", [full_valid subdataWithRange:NSMakeRange(0, full_valid.length - 7u)]);
    SEC_CHECK(upd_verify_zip_bounds(z_trunc_eocd.fileSystemRepresentation, NULL) == NO);

    NSString *z_tiny = write_temp_bytes(tmp_root, @"tiny.zip", [NSData dataWithBytes:"PK\x05\x06" length:4]);
    SEC_CHECK(upd_verify_zip_bounds(z_tiny.fileSystemRepresentation, NULL) == NO);

    NSString *z_mismatch = write_temp_bytes(tmp_root, @"mismatch.zip", build_test_zip(valid_specs, 3u, 2));
    SEC_CHECK(upd_verify_zip_bounds(z_mismatch.fileSystemRepresentation, NULL) == NO);

    NSMutableData *corrupt_cd = [full_valid mutableCopy];
    uint8_t *cb = (uint8_t *)corrupt_cd.mutableBytes;
    // Corrupt the EOCD cd_size field (offset full_valid.length - 10) to truncate central dir mid-entry.
    cb[corrupt_cd.length - 10u] = 20u;
    cb[corrupt_cd.length - 9u]  = 0u;
    cb[corrupt_cd.length - 8u]  = 0u;
    cb[corrupt_cd.length - 7u]  = 0u;
    NSString *z_trunc_cd = write_temp_bytes(tmp_root, @"trunc_cd.zip", corrupt_cd);
    SEC_CHECK(upd_verify_zip_bounds(z_trunc_cd.fileSystemRepresentation, NULL) == NO);

    TestZipSpec bomb_specs[] = {
        { "Switchblade.app/a.bin", 0, 3u, ((uint32_t)(S_IFREG | 0644) << 16), 200u * 1024u * 1024u, "a", 1u },
        { "Switchblade.app/b.bin", 0, 3u, ((uint32_t)(S_IFREG | 0644) << 16), 100u * 1024u * 1024u, "b", 1u },
    };
    NSString *z_bomb = write_temp_bytes(tmp_root, @"bomb.zip", build_test_zip(bomb_specs, 2u, -1));
    SEC_CHECK(upd_verify_zip_bounds(z_bomb.fileSystemRepresentation, NULL) == NO);

    // Post-unpack realpath & symlink containment tests.
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *stage = [tmp_root stringByAppendingPathComponent:@"stage1"];
    NSString *unpacked = [stage stringByAppendingPathComponent:@"unpacked"];
    NSString *app = [unpacked stringByAppendingPathComponent:@"Switchblade.app"];
    NSString *fw_ver_a = [app stringByAppendingPathComponent:@"Contents/Frameworks/Demo.framework/Versions/A"];
    SEC_CHECK([fm createDirectoryAtPath:fw_ver_a withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([@"ok" writeToFile:[fw_ver_a stringByAppendingPathComponent:@"Demo"] atomically:YES encoding:NSUTF8StringEncoding error:nil]);

    // Valid internal relative bundle symlink (Versions/Current -> A) passes containment.
    NSString *fw_cur = [app stringByAppendingPathComponent:@"Contents/Frameworks/Demo.framework/Versions/Current"];
    SEC_CHECK(symlink("A", fw_cur.fileSystemRepresentation) == 0);
    SEC_CHECK(upd_verify_unpacked_tree(stage, unpacked, app, &err) == YES);

    // Relative symlink escaping outside .app into stageDir must be rejected.
    NSString *outside_in_stage = [stage stringByAppendingPathComponent:@"secret.txt"];
    SEC_CHECK([@"s" writeToFile:outside_in_stage atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    NSString *esc_link = [app stringByAppendingPathComponent:@"Contents/escape_stage"];
    SEC_CHECK(symlink("../../../secret.txt", esc_link.fileSystemRepresentation) == 0);
    err = nil;
    SEC_CHECK(upd_verify_unpacked_tree(stage, unpacked, app, &err) == NO);
    SEC_CHECK([err containsString:@"escapes"]);
    unlink(esc_link.fileSystemRepresentation);

    // Absolute symlink (even pointing to an existing target inside app!) must be rejected.
    NSString *abs_link = [app stringByAppendingPathComponent:@"Contents/abs_link"];
    SEC_CHECK(symlink(fw_ver_a.fileSystemRepresentation, abs_link.fileSystemRepresentation) == 0);
    err = nil;
    SEC_CHECK(upd_verify_unpacked_tree(stage, unpacked, app, &err) == NO);
    SEC_CHECK([err containsString:@"absolute symlink"]);
    unlink(abs_link.fileSystemRepresentation);

    // Dangling relative symlink must be rejected.
    NSString *dangling = [app stringByAppendingPathComponent:@"Contents/dangling"];
    SEC_CHECK(symlink("missing_target", dangling.fileSystemRepresentation) == 0);
    SEC_CHECK(upd_verify_unpacked_tree(stage, unpacked, app, NULL) == NO);
    unlink(dangling.fileSystemRepresentation);

    // FIFO inside unpacked tree must be rejected.
    NSString *fifo_p = [app stringByAppendingPathComponent:@"Contents/evil.fifo"];
    SEC_CHECK(mkfifo(fifo_p.fileSystemRepresentation, 0600) == 0);
    SEC_CHECK(upd_verify_unpacked_tree(stage, unpacked, app, NULL) == NO);
    unlink(fifo_p.fileSystemRepresentation);

    // Atomic bundle swap + rollback test.
    NSString *install_dir = [tmp_root stringByAppendingPathComponent:@"install"];
    NSString *dest_app = [install_dir stringByAppendingPathComponent:@"Switchblade.app"];
    NSString *staged_app = [tmp_root stringByAppendingPathComponent:@"staged_new.app"];
    SEC_CHECK([fm createDirectoryAtPath:dest_app withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([fm createDirectoryAtPath:staged_app withIntermediateDirectories:YES attributes:nil error:nil]);
    SEC_CHECK([@"v1" writeToFile:[dest_app stringByAppendingPathComponent:@"ver.txt"] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    SEC_CHECK([@"v2" writeToFile:[staged_app stringByAppendingPathComponent:@"ver.txt"] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    SEC_CHECK(upd_swap_bundles(staged_app, dest_app, &err) == YES);
    SEC_CHECK([[NSString stringWithContentsOfFile:[dest_app stringByAppendingPathComponent:@"ver.txt"] encoding:NSUTF8StringEncoding error:nil] isEqualToString:@"v2"]);
    SEC_CHECK(upd_restore_previous_bundle(dest_app) == YES);
    SEC_CHECK([[NSString stringWithContentsOfFile:[dest_app stringByAppendingPathComponent:@"ver.txt"] encoding:NSUTF8StringEncoding error:nil] isEqualToString:@"v1"]);
}

@interface MockHttpTxMetrics : NSObject
@property (nonatomic, copy) NSString *mockRemote;
@property (nonatomic, assign) NSURLSessionTaskMetricsResourceFetchType mockFetchType;
- (NSString *)remoteAddress;
- (NSURLSessionTaskMetricsResourceFetchType)resourceFetchType;
@end

@implementation MockHttpTxMetrics
- (NSString *)remoteAddress { return self.mockRemote; }
- (NSURLSessionTaskMetricsResourceFetchType)resourceFetchType { return self.mockFetchType; }
@end

@interface MockHttpTaskMetrics : NSObject
@property (nonatomic, copy) NSArray<NSURLSessionTaskTransactionMetrics *> *mockTxs;
- (NSArray<NSURLSessionTaskTransactionMetrics *> *)transactionMetrics;
@end

@implementation MockHttpTaskMetrics
- (NSArray<NSURLSessionTaskTransactionMetrics *> *)transactionMetrics { return self.mockTxs; }
@end

@interface MockHttpTask : NSObject
@property (nonatomic, copy) NSString *taskDescription;
@end

@implementation MockHttpTask
@end

static NSURLSessionTaskTransactionMetrics *make_mock_tx(NSString *ip, NSURLSessionTaskMetricsResourceFetchType ft) {
    MockHttpTxMetrics *m = [[MockHttpTxMetrics alloc] init];
    m.mockRemote = ip;
    m.mockFetchType = ft;
    return (NSURLSessionTaskTransactionMetrics *)(id)m;
}

static SbHttpReq *register_mock_http_req(uint64_t rid, const char *body, size_t blen, NSURLSessionTask **out_task) {
    MockHttpTask *mt = [[MockHttpTask alloc] init];
    mt.taskDescription = [NSString stringWithFormat:@"%llu", (unsigned long long)rid];
    SbHttpReq *r = [[SbHttpReq alloc] init];
    r->reqId = rid;
    r->host = 0uLL;
    r->flags = SWITCHBLADE_HTTP_PUBLIC_ONLY | SWITCHBLADE_HTTP_RETAIN_METRICS;
    r->statusCode = 200u;
    r->task = (NSURLSessionDataTask *)(id)mt;
    if (body && blen > 0u) r->buf = [NSMutableData dataWithBytes:body length:blen];
    pthread_mutex_lock(&g_http_mu);
    if (!g_reqs) g_reqs = [NSMutableDictionary dictionary];
    g_reqs[@(rid)] = r;
    pthread_mutex_unlock(&g_http_mu);
    *out_task = (NSURLSessionTask *)(id)mt;
    return r;
}

static void check_http_ssrf_blocked_frame(void) {
    pthread_mutex_lock(&g_http_mu);
    SEC_CHECK(g_q_count == 1u && g_q_head != NULL);
    SEC_CHECK(g_q_head->len == SB_HTTP_HDR_LEN + 12u);
    SEC_CHECK(g_q_head->data[0] == 'E');
    SEC_CHECK(memcmp(g_q_head->data + SB_HTTP_HDR_LEN, "ssrf_blocked", 12u) == 0);
    pthread_mutex_unlock(&g_http_mu);
    switchblade_http_shutdown(0uLL);
}

static void test_http_ssrf_gates(void) {
    const char *pub_ips[] = {
        "93.184.216.34", "1.1.1.1", "8.8.8.8", "172.15.255.255", "172.32.0.1",
        "100.63.255.255", "100.128.0.1", "2606:2800:220:1::1",
        "[2606:2800:220:1::1]", "2606:4700:4700::1111",
    };
    for (size_t i = 0; i < sizeof(pub_ips) / sizeof(pub_ips[0]); i++) {
        SEC_CHECK(sb_ip_str_is_public(pub_ips[i]) == true);
    }

    const char *bad_ips[] = {
        NULL, "", "   ", "localhost", "not-an-ip", "999.999.999.999", "93.184.216.34:443",
        "0.0.0.0", "0.255.255.255", "127.0.0.1", "127.255.255.254", "10.0.0.1", "10.255.255.255",
        "172.16.0.1", "172.24.10.5", "172.31.255.255", "192.168.0.1", "192.168.255.254",
        "169.254.169.254", "169.254.0.1", "100.64.0.1", "100.100.100.100", "100.127.255.255",
        "192.0.0.1", "192.0.2.1", "198.18.0.1", "198.19.255.255", "198.51.100.1", "203.0.113.1",
        "224.0.0.1", "239.255.255.250", "240.0.0.1", "255.255.255.255",
        "::", "::1", "[::1]", "::ffff:127.0.0.1", "::ffff:169.254.169.254",
        "::ffff:10.0.0.1", "::ffff:100.100.100.100", "64:ff9b::127.0.0.1", "64:ff9b::169.254.169.254",
        "fe80::1", "fe80::1%en0", "[2606:2800:220:1::1%en0]", "fc00::1", "fd12:3456:789a::1",
        "ff02::1", "2001:db8::1", "2002:7f00:0001::", "2001::1",
    };
    for (size_t i = 0; i < sizeof(bad_ips) / sizeof(bad_ips[0]); i++) {
        SEC_CHECK(sb_ip_str_is_public(bad_ips[i]) == false);
    }

    // Fail-closed delegate verification when remoteAddress is nil/empty, cached, empty list, or private hop.
    NSURLSession *dummy_sess = [NSURLSession sharedSession];
    SbHttpDelegate *del = [[SbHttpDelegate alloc] init];
    uint64_t next_rid = 100uLL;

    NSArray<NSArray *> *reject_cases = @[
        @[],
        @[ make_mock_tx(nil, NSURLSessionTaskMetricsResourceFetchTypeNetworkLoad) ],
        @[ make_mock_tx(@"", NSURLSessionTaskMetricsResourceFetchTypeNetworkLoad) ],
        @[ make_mock_tx(@"127.0.0.1", NSURLSessionTaskMetricsResourceFetchTypeNetworkLoad) ],
        @[ make_mock_tx(@"93.184.216.34", NSURLSessionTaskMetricsResourceFetchTypeLocalCache) ],
        @[
            make_mock_tx(@"93.184.216.34", NSURLSessionTaskMetricsResourceFetchTypeNetworkLoad),
            make_mock_tx(nil, NSURLSessionTaskMetricsResourceFetchTypeNetworkLoad),
        ],
        @[
            make_mock_tx(@"93.184.216.34", NSURLSessionTaskMetricsResourceFetchTypeNetworkLoad),
            make_mock_tx(@"169.254.169.254", NSURLSessionTaskMetricsResourceFetchTypeNetworkLoad),
        ],
    ];
    for (NSArray *txs in reject_cases) {
        NSURLSessionTask *task = nil;
        SbHttpReq *r = register_mock_http_req(next_rid++, "secret", 6u, &task);
        MockHttpTaskMetrics *m = [[MockHttpTaskMetrics alloc] init];
        m.mockTxs = txs;
        [del URLSession:dummy_sess task:task didFinishCollectingMetrics:(NSURLSessionTaskMetrics *)(id)m];
        SEC_CHECK(r->peersAllPublic == NO);
        [del URLSession:dummy_sess task:task didCompleteWithError:nil];
        check_http_ssrf_blocked_frame();
    }

    // Also fail closed when metrics object itself is nil.
    {
        NSURLSessionTask *task = nil;
        SbHttpReq *r = register_mock_http_req(next_rid++, "secret", 6u, &task);
        NSURLSessionTaskMetrics *nil_metrics = nil;
        [del URLSession:dummy_sess task:task didFinishCollectingMetrics:nil_metrics];
        SEC_CHECK(r->metricsPresent == NO && r->peersAllPublic == NO);
        [del URLSession:dummy_sess task:task didCompleteWithError:nil];
        check_http_ssrf_blocked_frame();
    }

    // Positive multi-hop public peer case emits 'R' with METRICS_PRESENT and !FROM_CACHE.
    {
        NSURLSessionTask *task = nil;
        SbHttpReq *r = register_mock_http_req(next_rid++, "<title>ok</title>", 17u, &task);
        MockHttpTaskMetrics *m = [[MockHttpTaskMetrics alloc] init];
        m.mockTxs = @[
            make_mock_tx(@"93.184.216.34", NSURLSessionTaskMetricsResourceFetchTypeNetworkLoad),
            make_mock_tx(@"2606:2800:220:1::1", NSURLSessionTaskMetricsResourceFetchTypeNetworkLoad),
        ];
        [del URLSession:dummy_sess task:task didFinishCollectingMetrics:(NSURLSessionTaskMetrics *)(id)m];
        SEC_CHECK(r->metricsPresent == YES && r->fromCache == NO && r->peersAllPublic == YES && r->peersCount == 2u);
        [del URLSession:dummy_sess task:task didCompleteWithError:nil];
        pthread_mutex_lock(&g_http_mu);
        SEC_CHECK(g_q_count == 1u && g_q_head != NULL && g_q_head->data[0] == 'R');
        SEC_CHECK((g_q_head->data[1] & 4u) != 0u && (g_q_head->data[1] & 2u) == 0u);
        SEC_CHECK(g_q_head->len >= SB_HTTP_HDR_LEN + 17u);
        pthread_mutex_unlock(&g_http_mu);
        switchblade_http_shutdown(0uLL);
    }
}

static void test_script_env_scrub_and_detached_spawn(NSString *tmp_root) {
    NSDictionary<NSString *, NSString *> *raw_env = @{
        @"PATH": @"/usr/bin:/bin",
        @"HOME": @"/Users/tester",
        @"USER": @"tester",
        @"LANG": @"en_US.UTF-8",
        @"TERM": @"xterm-256color",
        @"SSH_AUTH_SOCK": @"/tmp/ssh-agent.sock",
        @"SSH_AGENT_PID": @"4242",
        @"FOO_PASSWORD": @"hunter2",
        @"db_password": @"lower_pw",
        @"PG_PASSWD": @"pgsecret",
        @"BAR_TOKEN": @"ghp_123456",
        @"BAZ_API_KEY": @"sk-live-abc",
        @"SERVICE_APIKEY": @"ak-999",
        @"QUX_SECRET": @"top-secret",
        @"SIGNING_KEY": @"privkey",
        @"OPENCODE_SERVER_PASSWORD": @"oc-local-pw",
        @"SWITCHBLADE_ARG": @"stale-arg",
        @"SWITCHBLADE_SELECTION": @"stale-sel",
    };
    NSDictionary<NSString *, NSString *> *scrubbed =
        subtask_build_env_from(raw_env, @{ @"SWITCHBLADE_ARG": @"fresh-arg" });

    SEC_CHECK([scrubbed[@"PATH"] isEqualToString:@"/usr/bin:/bin"]);
    SEC_CHECK([scrubbed[@"HOME"] isEqualToString:@"/Users/tester"]);
    SEC_CHECK([scrubbed[@"USER"] isEqualToString:@"tester"]);
    SEC_CHECK([scrubbed[@"LANG"] isEqualToString:@"en_US.UTF-8"]);
    SEC_CHECK([scrubbed[@"TERM"] isEqualToString:@"xterm-256color"]);
    SEC_CHECK([scrubbed[@"SWITCHBLADE_ARG"] isEqualToString:@"fresh-arg"]);

    NSArray<NSString *> *must_strip = @[
        @"SSH_AUTH_SOCK",
        @"SSH_AGENT_PID",
        @"FOO_PASSWORD",
        @"db_password",
        @"PG_PASSWD",
        @"BAR_TOKEN",
        @"BAZ_API_KEY",
        @"SERVICE_APIKEY",
        @"QUX_SECRET",
        @"SIGNING_KEY",
        @"OPENCODE_SERVER_PASSWORD",
        @"SWITCHBLADE_SELECTION",
    ];
    for (NSString *k in must_strip) {
        SEC_CHECK(subtask_should_strip_env(k) == true);
        SEC_CHECK(scrubbed[k] == nil);
    }

    // Detached spawn (SCRIPT_DETACHED_BIT): new session (setsid), /dev/null stdin, env scrubbed, no result record.
    setenv("SSH_AUTH_SOCK", "/tmp/fake-ssh.sock", 1);
    setenv("FOO_PASSWORD", "super-secret-pw", 1);
    NSString *marker = [tmp_root stringByAppendingPathComponent:@"detached_done.txt"];
    NSString *script_p = [tmp_root stringByAppendingPathComponent:@"detached_probe.sh"];
    NSString *script_body = [NSString stringWithFormat:
        @"#!/bin/sh\n"
        @"in_bytes=$(wc -c | tr -d ' ')\n"
        @"printf '%%s|%%s|%%s|%%s' \"$in_bytes\" \"${SSH_AUTH_SOCK:-NONE}\" \"${FOO_PASSWORD:-NONE}\" \"$SWITCHBLADE_ARG\" > \"%@\"\n",
        marker];
    SEC_CHECK([script_body writeToFile:script_p atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    SEC_CHECK(chmod(script_p.fileSystemRepresentation, 0700) == 0);

    const char *sp_utf8 = script_p.UTF8String;
    const char *cwd_utf8 = tmp_root.UTF8String;
    const char *arg_utf8 = "hello-detached";
    uint64_t launched = gui2_scripts_run_async(
        NULL, NULL, false,
        (const uint8_t *)sp_utf8, strlen(sp_utf8),
        1uLL | SCRIPT_DETACHED_BIT,
        (const uint8_t *)arg_utf8, strlen(arg_utf8),
        (const uint8_t *)"ignored-stdin", 13u,
        (const uint8_t *)cwd_utf8, strlen(cwd_utf8),
        NULL, 0u
    );
    SEC_CHECK(launched == 1uLL);

    NSString *got = nil;
    for (int tries = 0; tries < 80; tries++) {
        got = [NSString stringWithContentsOfFile:marker encoding:NSUTF8StringEncoding error:nil];
        if (got.length > 0) break;
        usleep(10000);
    }
    SEC_CHECK([got isEqualToString:@"0|NONE|NONE|hello-detached"]);
    uint8_t drain_buf[256];
    SEC_CHECK(switchblade_mac_script_read(0, drain_buf, sizeof(drain_buf)) == 0uLL);
}

#include "host_sec_speedtest_tests.m"

// Direct-argv extension runs get a wall-clock budget picked by the resolved executable, and a run
// that outlives its budget is killed and reported as GUI2_SUBTASK_EXIT_TIMED_OUT.
static void test_ext_timeout_budgets(void) {
    SEC_CHECK(EXT_ARGV_TIMEOUT_S == 15.0 && EXT_NET_TIMEOUT_S == 120.0);
    SEC_CHECK(ext_timeout_for_exe(@"/usr/bin/networkQuality") == EXT_NET_TIMEOUT_S);
    SEC_CHECK(ext_timeout_for_exe(@"/opt/homebrew/bin/speedtest") == EXT_NET_TIMEOUT_S);
    SEC_CHECK(ext_timeout_for_exe(@"/opt/homebrew/bin/brew") == EXT_ARGV_TIMEOUT_S);
    SEC_CHECK(ext_timeout_for_exe(@"/usr/bin/osascript") == EXT_OSA_TIMEOUT_S);
    SEC_CHECK(ext_timeout_for_exe(@"/usr/local/bin/osascript") == EXT_ARGV_TIMEOUT_S);
    SEC_CHECK(ext_timeout_for_exe(@"/usr/local/bin/hex") == EXT_ARGV_TIMEOUT_S);

    test_speedtest_capture();
    int code = 0;
    double t0 = subtask_now_s();
    NSString *text = gui2_subtask_run_blocking(@"/bin/sleep", @[@"30"], nil, nil, nil, nil, 0.5, &code);
    SEC_CHECK(code == GUI2_SUBTASK_EXIT_TIMED_OUT);
    SEC_CHECK([text hasPrefix:@"Timed out after 0.5 s\n"]);
    SEC_CHECK(subtask_now_s() - t0 < 20.0);

    code = -1;
    text = gui2_subtask_run_blocking(@"/bin/echo", @[@"done"], nil, nil, nil, nil, EXT_ARGV_TIMEOUT_S, &code);
    SEC_CHECK(code == 0 && [text isEqualToString:@"done\n"]);
}

// Synthesizes a valid minimal PNG header (8-byte sig + IHDR + IEND) with arbitrary width/height
// so we test decompression-bomb rejection without allocating large pixel buffers.
static NSData *make_png_header_only(uint32_t width_px, uint32_t height_px) {
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    NSMutableData *d = [NSMutableData dataWithBytes:sig length:8];
    uint8_t ihdr[17] = {
        'I', 'H', 'D', 'R',
        (uint8_t)(width_px >> 24), (uint8_t)(width_px >> 16), (uint8_t)(width_px >> 8), (uint8_t)width_px,
        (uint8_t)(height_px >> 24), (uint8_t)(height_px >> 16), (uint8_t)(height_px >> 8), (uint8_t)height_px,
        8u, 6u, 0u, 0u, 0u
    };
    uint32_t len_be = htonl(13u);
    uint32_t crc_be = htonl(test_crc32(ihdr, sizeof(ihdr)));
    [d appendBytes:&len_be length:4];
    [d appendBytes:ihdr length:sizeof(ihdr)];
    [d appendBytes:&crc_be length:4];
    static const uint8_t iend[12] = { 0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82 };
    [d appendBytes:iend length:sizeof(iend)];
    return d;
}

static NSData *make_real_tiny_png(size_t w, size_t h) {
    uint8_t rgba[64] = { 255 };
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(rgba, w, h, 8, w * 4, cs,
                                             (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(cs);
    CGImageRef cg = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    NSMutableData *png = [NSMutableData data];
    CGImageDestinationRef dst = CGImageDestinationCreateWithData(
        (__bridge CFMutableDataRef)png, (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
    CGImageDestinationAddImage(dst, cg, NULL);
    CGImageDestinationFinalize(dst);
    CFRelease(dst);
    CGImageRelease(cg);
    return png;
}

static void test_clipboard_bitmap_bomb_cap(void) {
    NSData *tiny = make_real_tiny_png(4, 3);
    NSInteger w = 0, h = 0;
    bool is_png = false;
    SEC_CHECK(sys_probe_safe_image_dims(tiny, &w, &h, &is_png) == true);
    SEC_CHECK(w == 4 && h == 3 && is_png == true);

    // Reject > 8192 px on either side and > 33,554,432 total pixels (6000 * 6000 = 36,000,000).
    SEC_CHECK(sys_probe_safe_image_dims(make_png_header_only(16384u, 16384u), &w, &h, &is_png) == false);
    SEC_CHECK(sys_probe_safe_image_dims(make_png_header_only(8193u, 16u), &w, &h, &is_png) == false);
    SEC_CHECK(sys_probe_safe_image_dims(make_png_header_only(16u, 8193u), &w, &h, &is_png) == false);
    SEC_CHECK(sys_probe_safe_image_dims(make_png_header_only(6000u, 6000u), &w, &h, &is_png) == false);
    SEC_CHECK(sys_probe_safe_image_dims([NSData data], &w, &h, &is_png) == false);
    SEC_CHECK(sys_probe_safe_image_dims([NSData dataWithBytes:"not-an-image" length:12], &w, &h, &is_png) == false);
}

static void test_image_to_png_gates(NSString *tmp_root) {
    NSData *tiny = make_real_tiny_png(1, 1);
    const uint8_t *tb = (const uint8_t *)tiny.bytes;
    uint64_t tl = (uint64_t)tiny.length;
    NSString *out_p = [tmp_root stringByAppendingPathComponent:@"img_ok.png"];
    const uint8_t *op = (const uint8_t *)out_p.fileSystemRepresentation;
    uint64_t ol = (uint64_t)strlen((const char *)op);
    static const uint8_t kPngSig[8] = { 0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au };

    g_test_live_host = 42uLL;
    SEC_CHECK(switchblade_mac_image_to_png(0uLL, 1uLL, tb, tl, 64uLL, 64uLL, op, ol) == 0uLL);
    SEC_CHECK(switchblade_mac_image_to_png(99uLL, 1uLL, tb, tl, 64uLL, 64uLL, op, ol) == 0uLL);
    SEC_CHECK(switchblade_mac_image_to_png(42uLL, 0uLL, tb, tl, 64uLL, 64uLL, op, ol) == 0uLL);
    SEC_CHECK(switchblade_mac_image_to_png(42uLL, 1uLL, tb, tl, 64uLL, 64uLL, (const uint8_t *)"/tmp/a\0b.png", 12uLL) == 0uLL);
    SEC_CHECK(switchblade_mac_image_to_png(42uLL, 1uLL, tb, 0uLL, 64uLL, 64uLL, op, ol) == 0uLL);
    SEC_CHECK(switchblade_mac_image_to_png(42uLL, 1uLL, NULL, tl, 64uLL, 64uLL, op, ol) == 0uLL);
    SEC_CHECK(switchblade_mac_image_to_png(42uLL, 1uLL, tb, (uint64_t)SB_IMG_MAX_BYTES + 1uLL, 64uLL, 64uLL, op, ol) == 0uLL);
    SEC_CHECK(switchblade_mac_image_to_png(42uLL, 1uLL, tb, tl, 64uLL, 64uLL, (const uint8_t *)"", 0uLL) == 0uLL);
    SEC_CHECK(switchblade_mac_image_to_png(42uLL, 1uLL, tb, tl, 64uLL, 64uLL, op, 1024uLL) == 0uLL);

    const char *bad_imgs[] = { "<svg/>", " \n\t<svg/>", "%PDF-1.7", "<html></html>", "<?xml version=\"1.0\"?>", "not-an-image" };
    for (size_t i = 0; i < sizeof(bad_imgs) / sizeof(bad_imgs[0]); i++) {
        SEC_CHECK(sb_image_encode_png_sync((const uint8_t *)bad_imgs[i], strlen(bad_imgs[i]), 64uLL, 64uLL) == nil);
    }
    SEC_CHECK(sb_image_encode_png_sync(NULL, 0uLL, 64uLL, 64uLL) == nil);
    NSData *enc = sb_image_encode_png_sync(tb, tl, 64uLL, 64uLL);
    SEC_CHECK(enc.length >= 8u && memcmp(enc.bytes, kPngSig, 8u) == 0);

    // Async encode roundtrip ('R' 200), failure ('E' "image_decode"), dup req_id, and cancel.
    uint8_t fbuf[64];
    SEC_CHECK(switchblade_mac_image_to_png(42uLL, 700uLL, tb, tl, 64uLL, 64uLL, op, ol) == 1uLL);
    dispatch_sync(sb_img_queue(), ^{});
    SEC_CHECK(switchblade_mac_http_drain(42uLL, fbuf, sizeof(fbuf)) == SB_HTTP_HDR_LEN);
    SEC_CHECK(fbuf[0] == 'R' && fbuf[1] == 0u && ((uint16_t)fbuf[2] | ((uint16_t)fbuf[3] << 8)) == 200u);
    SEC_CHECK([[NSFileManager defaultManager] fileExistsAtPath:out_p]);

    SEC_CHECK(switchblade_mac_image_to_png(42uLL, 701uLL, (const uint8_t *)"garbage", 7uLL, 64uLL, 64uLL, op, ol) == 1uLL);
    dispatch_sync(sb_img_queue(), ^{});
    SEC_CHECK(switchblade_mac_http_drain(42uLL, fbuf, sizeof(fbuf)) == SB_HTTP_HDR_LEN + 12u);
    SEC_CHECK(fbuf[0] == 'E' && fbuf[2] == 0u && fbuf[3] == 0u && fbuf[12] == 0u && fbuf[13] == 0u && fbuf[14] == 0u && fbuf[15] == 0u);
    SEC_CHECK(fbuf[16] == 12u && memcmp(fbuf + SB_HTTP_HDR_LEN, "image_decode", 12u) == 0);

    dispatch_suspend(sb_img_queue());
    SEC_CHECK(switchblade_mac_image_to_png(42uLL, 702uLL, tb, tl, 64uLL, 64uLL, op, ol) == 1uLL);
    SEC_CHECK(switchblade_mac_image_to_png(42uLL, 702uLL, tb, tl, 64uLL, 64uLL, op, ol) == 0uLL);
    const char *dup_spec = "GET\thttp://127.0.0.1/\t0\t1000\t1024\n";
    SEC_CHECK(switchblade_mac_http_send(42uLL, 702uLL, (const uint8_t *)dup_spec, strlen(dup_spec), NULL, 0uLL) == 0uLL);
    SEC_CHECK(switchblade_mac_http_cancel(42uLL, 702uLL) == 1uLL);
    dispatch_resume(sb_img_queue());
    dispatch_sync(sb_img_queue(), ^{});
    SEC_CHECK(switchblade_mac_http_drain(42uLL, fbuf, sizeof(fbuf)) == 0uLL);

    switchblade_http_shutdown(42uLL);
    g_test_live_host = 0uLL;
}

#include "host_sec_uninstall_tests.m"

#include "host_sec_catalog_tests.m"
#include "host_sec_perm_tests.m"

// Simulate the CNContactStore preflight and completion statuses without consulting TCC.
static void test_contacts_access(void) {
    ContactsAccess first = contacts_access(CNAuthorizationStatusNotDetermined);
    SEC_CHECK(first == 0 && contacts_action(first, ContactsPassive) == ContactsRead);
    SEC_CHECK(!contacts_readable(first) && [contacts_failure_status(first) isEqual:@"STATUS\tprompt\n"]);
    SEC_CHECK(contacts_action(first, ContactsAllow) == ContactsPrompt);
    SEC_CHECK(contacts_action(first, ContactsManage) == ContactsPrompt);
    ContactsAccess granted = contacts_access(CNAuthorizationStatusAuthorized);
    ContactsAccess limited = contacts_access(4);
    SEC_CHECK(granted == 1 && contacts_readable(granted));
    SEC_CHECK(limited == 4 && contacts_readable(limited));
    SEC_CHECK(contacts_action(limited, ContactsAllow) == ContactsRead);
    SEC_CHECK([contacts_failure_status(granted) isEqual:@"STATUS\terror\n"]);
    ContactsAccess denied = contacts_access(CNAuthorizationStatusDenied);
    SEC_CHECK(denied == 2 && contacts_action(denied, ContactsAllow) == ContactsRead);
    SEC_CHECK(contacts_action(denied, ContactsManage) == ContactsSettings);
    SEC_CHECK([contacts_failure_status(denied) isEqual:@"STATUS\tdenied\n"]);
    ContactsAccess restricted = contacts_access(CNAuthorizationStatusRestricted);
    SEC_CHECK(restricted == 3 && contacts_action(restricted, ContactsManage) == ContactsRead);
    SEC_CHECK(!contacts_readable(restricted) && [contacts_failure_status(restricted) isEqual:@"STATUS\trestricted\n"]);
    SEC_CHECK(!contacts_readable(contacts_access(99)) && contacts_action(contacts_access(99), ContactsManage) == ContactsRead);
}

// Exercise the production CoreAudio wire encoder without enumerating or switching devices.
static void test_audio_names(void) {
    NSMutableString *out = [NSMutableString string];
    audio_append_dev(out, 71, false, 71, "bluetooth", @"Zoë’s AirPods · 東京");
    audio_append_dev(out, 71, true, 94, "bluetooth", @"Renée's\t耳機\n🎧");
    const char expected[] = "DEV\t71\tout\t1\tbluetooth\tZoë’s AirPods · 東京\n"
                            "DEV\t71\tin\t0\tbluetooth\tRenée's 耳機 🎧\n";
    uint8_t buf[256];
    SEC_CHECK(g2_copy_utf8_out(out, buf, sizeof(buf), true) == sizeof(expected) - 1);
    SEC_CHECK(memcmp(buf, expected, sizeof(expected) - 1) == 0);

    NSString *prefix = [@"" stringByPaddingToLength:AUDIO_NAME_MAX_BYTES - 1 withString:@"a" startingAtIndex:0];
    [out setString:@""];
    audio_append_dev(out, 2, true, 2, "usb", [prefix stringByAppendingString:@"🎧"]);
    NSString *row = [NSString stringWithFormat:@"DEV\t2\tin\t1\tusb\t%@\n", prefix];
    SEC_CHECK([out isEqualToString:row]);
}

int main(void) {
    @autoreleasepool {
        NSString *base = NSTemporaryDirectory() ?: @"/tmp";
        NSString *tmpl = [base stringByAppendingPathComponent:@"sb-host-sec-XXXXXX"];
        char dir_buf[PATH_MAX];
        if (![tmpl getFileSystemRepresentation:dir_buf maxLength:sizeof(dir_buf)] || !mkdtemp(dir_buf)) {
            fprintf(stderr, "FAIL: mkdtemp failed\n");
            return 1;
        }
        NSString *tmp_root = [[NSFileManager defaultManager]
            stringWithFileSystemRepresentation:dir_buf length:strlen(dir_buf)];

        dispatch_suspend(upd_queue());
        SEC_CHECK(upd_running_team() == nil);
        dispatch_resume(upd_queue());
        dispatch_sync(upd_queue(), ^{});
        SEC_CHECK(upd_running_team() != nil);
        test_updater_zip_and_tree_hardening(tmp_root);
        test_http_ssrf_gates();
        test_script_env_scrub_and_detached_spawn(tmp_root);
        test_ext_timeout_budgets();
        test_clipboard_bitmap_bomb_cap();
        test_image_to_png_gates(tmp_root);
        test_uninstall_safety_gates(tmp_root);
        test_finder_catalog(tmp_root);
        test_contacts_access();
        test_ae_permission_policy();
        SEC_CHECK(switchblade_mac_screenshots_search(0, 1, NULL, 0) == 0);
        test_audio_names();

        // Browser tab Apple Event worker concurrency cap (TABS_MAX_INFLIGHT == 4).
        for (uint32_t i = 0; i < TABS_MAX_INFLIGHT; i++) {
            SEC_CHECK(tabs_try_acquire_inflight() == true);
        }
        SEC_CHECK(tabs_try_acquire_inflight() == false);
        for (uint32_t i = 0; i < TABS_MAX_INFLIGHT; i++) {
            atomic_fetch_sub(&g_tabs_total_inflight, 1u);
        }
        SEC_CHECK(atomic_load(&g_tabs_total_inflight) == 0u);

        [[NSFileManager defaultManager] removeItemAtPath:tmp_root error:nil];
        printf("host_sec_tests: %u/%u checks PASSED\n", g_checks_passed, g_checks_total);
    }
    return 0;
}