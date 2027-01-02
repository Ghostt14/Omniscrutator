// Shared async HTTP client and async 0600 image-to-PNG helper for Switchblade (macOS).
// Ephemeral NSURLSession (no cookies/cache/credentials), strict spec validation, SSRF pre-connect
// DNS + post-connect peer-IP enforcement for SWITCHBLADE_HTTP_PUBLIC_ONLY, bounded binary frame
// queue (20-byte LE header + meta + body), and coalesced SWITCHBLADE_MENU_HTTP_READY wakeups.
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif

#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <ctype.h>
#include <stdatomic.h>
#include <strings.h>
#include "net_public_ip.h"
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

enum {
    SB_HTTP_MAX_URL = 8192u, SB_HTTP_MAX_SPEC = 64u * 1024u, SB_HTTP_MAX_HEADERS = 32u,
    SB_HTTP_DEFAULT_MAX_BYTES = 1024u * 1024u, SB_HTTP_HARD_MAX_BYTES = 16u * 1024u * 1024u,
    SB_HTTP_CHUNK_MAX = 65536u, SB_HTTP_QUEUE_MAX_FRAMES = 512u, SB_HTTP_QUEUE_ERR_SLACK = 64u,
    SB_HTTP_QUEUE_MAX_BYTES = 32u * 1024u * 1024u, SB_HTTP_HDR_LEN = 20u, SB_HTTP_MAX_REDIRECTS = 5,
    SB_IMG_MAX_BYTES = 16u * 1024u * 1024u, SB_IMG_MAX_INFLIGHT = 8u,
};
static const uint64_t SB_HTTP_DEFAULT_TIMEOUT_MS = 10000uLL, SB_HTTP_MAX_TIMEOUT_MS = 300000uLL;
static const uint64_t SB_IMG_MAX_DIM = 4096uLL, SB_IMG_MAX_PIXELS = 16777216uLL;
static const double SB_HTTP_STREAM_IDLE_SEC = 3600.0;
#define SB_HTTP_VALID_FLAGS (SWITCHBLADE_HTTP_NO_REDIRECT | SWITCHBLADE_HTTP_STREAM | \
    SWITCHBLADE_HTTP_STOP_HEAD | SWITCHBLADE_HTTP_PUBLIC_ONLY | SWITCHBLADE_HTTP_RETAIN_METRICS)

typedef struct SbHttpFrame { uint64_t host; uint8_t *data; size_t len; struct SbHttpFrame *next; } SbHttpFrame;
typedef struct SbImgJob { uint64_t host; uint64_t req_id; bool cancelled; struct SbImgJob *next; } SbImgJob;

@interface SbHttpReq : NSObject {
@public
    uint64_t reqId, host, flags, timeoutMs;
    size_t maxBytes;
    NSUInteger peersCount;
    int redirects;
    uint16_t statusCode;
    BOOL isStream, cancelled, expectedCancel, truncated, ssrfBlocked, done;
    BOOL metricsPresent, fromCache, peersAllPublic;
    NSURLSessionDataTask *task;
    dispatch_source_t timer;
    NSMutableData *buf;
    NSString *location, *contentType, *etag, *peersStr;
}
@end
@implementation SbHttpReq @end
@interface SbHttpDelegate : NSObject <NSURLSessionDataDelegate> @end

static pthread_mutex_t g_http_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic bool g_http_wake_pending = false;
static uint64_t g_http_wake_host = 0uLL;
static SbHttpFrame *g_q_head = NULL, *g_q_tail = NULL;
static size_t g_q_count = 0, g_q_bytes = 0;
static NSMutableDictionary<NSNumber *, SbHttpReq *> *g_reqs = nil;
static NSURLSession *g_buf_session = nil, *g_public_session = nil, *g_stream_session = nil;
static SbHttpDelegate *g_delegate = nil;
static dispatch_queue_t g_dns_queue = nil;
static SbImgJob *g_img_jobs = NULL;
static size_t g_img_count = 0;

static _Atomic bool g_img_q_init = false;

static dispatch_queue_t sb_img_queue(void) {
    static dispatch_queue_t q = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
        q = dispatch_queue_create("switchblade.http.img", attr);
        atomic_store_explicit(&g_img_q_init, true, memory_order_release);
    });
    return q;
}

static bool sb_img_has_req_locked(uint64_t req_id) {
    for (SbImgJob *j = g_img_jobs; j; j = j->next) if (!j->cancelled && j->req_id == req_id) return true;
    return false;
}

static void sb_img_unlink_locked(SbImgJob *job) {
    SbImgJob **pp = &g_img_jobs;
    while (*pp && *pp != job) pp = &(*pp)->next;
    if (*pp == job) { *pp = job->next; g_img_count--; }
}

static inline void sb_put_le(uint8_t *p, uint64_t v, size_t n) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(v >> (i * 8u)); }

static bool sb_parse_u64(const uint8_t *p, size_t n, uint64_t *out) {
    if (!p || n == 0u) return false;
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) {
        if (p[i] < '0' || p[i] > '9') return false;
        uint64_t d = (uint64_t)(p[i] - '0');
        if (v > (UINT64_MAX - d) / 10uLL) return false;
        v = v * 10uLL + d;
    }
    *out = v;
    return true;
}

static bool sb_public_url_host(NSURL *nsu, const char *url, char out[256]) {
    if (!nsu || !url || strncmp(url, "https://", 8) != 0 || strchr(url, '\\')) return false;
    const char *p = url + 8, *end = p;
    while (*end && *end != '/' && *end != '?' && *end != '#') end++;
    if (end <= p) return false;
    const char *hs = p, *he = end;
    if (*p == '[') {
        const char *rb = (const char *)memchr(p + 1, ']', (size_t)(end - p - 1));
        if (!rb || rb == p + 1) return false;
        hs = p + 1; he = rb;
        if (rb + 1 < end && (rb[1] != ':' || (size_t)(end - rb - 2) != 3u || memcmp(rb + 2, "443", 3) != 0)) return false;
    } else {
        const char *col = (const char *)memchr(p, ':', (size_t)(end - p));
        if (col) {
            if ((size_t)(end - col - 1) != 3u || memcmp(col + 1, "443", 3) != 0) return false;
            he = col;
        }
        if (memchr(p, ']', (size_t)(end - p))) return false;
    }
    for (const char *q = hs; q < he; q++) if (*q == '@' || *q == '%' || *q == '[') return false;
    size_t hlen = (size_t)(he - hs);
    if (hlen == 0u || hlen >= 256u) return false;
    for (size_t i = 0; i < hlen; i++) out[i] = (char)tolower((unsigned char)hs[i]);
    out[hlen] = '\0';
    return nsu.scheme && [nsu.scheme caseInsensitiveCompare:@"https"] == NSOrderedSame &&
           !nsu.user && !nsu.password && (!nsu.port || nsu.port.intValue == 443) &&
           nsu.host.length > 0 && strcasecmp(nsu.host.UTF8String, out) == 0;
}

static NSString *sb_clean_hdr(NSString *v, NSUInteger cap) {
    if (v.length == 0) return nil;
    NSString *s = v.length > cap ? [v substringToIndex:cap] : v;
    s = [[[s stringByReplacingOccurrencesOfString:@"\r" withString:@""]
             stringByReplacingOccurrencesOfString:@"\n" withString:@""]
             stringByReplacingOccurrencesOfString:@"\0" withString:@""];
    return s.length > 0 ? s : nil;
}

static NSString *sb_clean_location(NSString *v) {
    if (v.length == 0 || v.length > 2048u) return nil;
    NSUInteger ulen = [v lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    if (ulen == 0u || ulen > 2048u) return nil;
    return sb_clean_hdr(v, 2048u);
}

static int sb_url_eff_port(NSURL *u) {
    if (!u || !u.scheme) return -1;
    if (u.port) return u.port.intValue;
    if ([u.scheme caseInsensitiveCompare:@"https"] == NSOrderedSame) return 443;
    if ([u.scheme caseInsensitiveCompare:@"http"] == NSOrderedSame) return 80;
    return -1;
}

static bool sb_url_same_origin(NSURL *a, NSURL *b) {
    if (!a || !b || !a.scheme || !b.scheme || a.host.length == 0 || b.host.length == 0) return false;
    int pa = sb_url_eff_port(a), pb = sb_url_eff_port(b);
    if (pa <= 0 || pa > 65535 || pb <= 0 || pb > 65535 || pa != pb) return false;
    return [a.scheme caseInsensitiveCompare:b.scheme] == NSOrderedSame &&
           [a.host caseInsensitiveCompare:b.host] == NSOrderedSame;
}

static bool sb_hdr_redirect_safe(NSString *name) {
    return [name caseInsensitiveCompare:@"Accept"] == NSOrderedSame ||
           [name caseInsensitiveCompare:@"Accept-Language"] == NSOrderedSame ||
           [name caseInsensitiveCompare:@"Accept-Encoding"] == NSOrderedSame ||
           [name caseInsensitiveCompare:@"User-Agent"] == NSOrderedSame;
}

static void sb_http_init_locked(void) {
    if (g_reqs) return;
    g_reqs = [NSMutableDictionary dictionary];
    g_delegate = [[SbHttpDelegate alloc] init];
    g_dns_queue = dispatch_queue_create("com.anomaly.switchblade.http.dns", DISPATCH_QUEUE_CONCURRENT);
    NSOperationQueue *oq = [[NSOperationQueue alloc] init];
    oq.maxConcurrentOperationCount = 1;
    NSURLSessionConfiguration *bc = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    bc.HTTPShouldSetCookies = NO; bc.HTTPCookieAcceptPolicy = NSHTTPCookieAcceptPolicyNever;
    bc.HTTPCookieStorage = nil; bc.URLCache = nil; bc.URLCredentialStorage = nil;
    bc.requestCachePolicy = NSURLRequestReloadIgnoringLocalAndRemoteCacheData; bc.timeoutIntervalForResource = (double)SB_HTTP_MAX_TIMEOUT_MS / 1000.0;
    g_buf_session = [NSURLSession sessionWithConfiguration:bc delegate:g_delegate delegateQueue:oq];
    NSURLSessionConfiguration *pc = [bc copy];
    pc.connectionProxyDictionary = @{};
    g_public_session = [NSURLSession sessionWithConfiguration:pc delegate:g_delegate delegateQueue:oq];
    NSURLSessionConfiguration *sc = [bc copy];
    sc.timeoutIntervalForRequest = SB_HTTP_STREAM_IDLE_SEC;
    sc.timeoutIntervalForResource = 0;
    g_stream_session = [NSURLSession sessionWithConfiguration:sc delegate:g_delegate delegateQueue:oq];
}

static void sb_http_finish_locked(SbHttpReq *r) {
    if (r->timer) { dispatch_source_cancel(r->timer); r->timer = nil; }
    r->done = YES; r->buf = nil;
    [g_reqs removeObjectForKey:@(r->reqId)];
}

static bool sb_http_push_locked(uint64_t host, uint8_t kind, uint8_t rf, uint16_t st, uint64_t rid,
    const uint8_t *meta, size_t ml, const uint8_t *body, size_t bl, bool slack, uint64_t *wake) {
    if (ml > UINT32_MAX || bl > UINT32_MAX || ml > SIZE_MAX - SB_HTTP_HDR_LEN || bl > SIZE_MAX - SB_HTTP_HDR_LEN - ml) return false;
    size_t tot = SB_HTTP_HDR_LEN + ml + bl;
    if (g_q_count >= SB_HTTP_QUEUE_MAX_FRAMES + (slack ? SB_HTTP_QUEUE_ERR_SLACK : 0u)) return false;
    if (!slack && (tot > SB_HTTP_QUEUE_MAX_BYTES || g_q_bytes > SB_HTTP_QUEUE_MAX_BYTES - tot)) return false;
    SbHttpFrame *f = (SbHttpFrame *)malloc(sizeof(SbHttpFrame));
    uint8_t *buf = (uint8_t *)malloc(tot);
    if (!f || !buf) { free(f); free(buf); return false; }
    buf[0] = kind; buf[1] = rf;
    sb_put_le(buf + 2, st, 2u); sb_put_le(buf + 4, rid, 8u);
    sb_put_le(buf + 12, ml, 4u); sb_put_le(buf + 16, bl, 4u);
    if (ml > 0u && meta) memcpy(buf + SB_HTTP_HDR_LEN, meta, ml);
    if (bl > 0u && body) memcpy(buf + SB_HTTP_HDR_LEN + ml, body, bl);
    f->host = host; f->data = buf; f->len = tot; f->next = NULL;
    if (g_q_tail) g_q_tail->next = f; else g_q_head = f;
    g_q_tail = f; g_q_count++; g_q_bytes += tot;
    if (host != 0uLL && (!atomic_load_explicit(&g_http_wake_pending, memory_order_acquire) || g_http_wake_host != host)) {
        atomic_store_explicit(&g_http_wake_pending, true, memory_order_release);
        g_http_wake_host = host;
        *wake = host;
    }
    return true;
}

static uint64_t sb_http_rearm_wake_locked(uint64_t cleared_host) {
    if (g_q_head && atomic_load_explicit(&g_http_wake_pending, memory_order_acquire) && g_http_wake_host != cleared_host) {
        return 0uLL;
    }
    atomic_store_explicit(&g_http_wake_pending, false, memory_order_release);
    g_http_wake_host = 0uLL;
    for (SbHttpFrame *q = g_q_head; q; q = q->next) {
        if (q->host != 0uLL && q->host != cleared_host) {
            atomic_store_explicit(&g_http_wake_pending, true, memory_order_release);
            g_http_wake_host = q->host;
            return q->host;
        }
    }
    return 0uLL;
}

static void sb_http_err_locked(SbHttpReq *r, const char *c, bool slack, uint64_t *w) { (void)slack; (void)sb_http_push_locked(r->host, 'E', 0u, 0u, r->reqId, (const uint8_t *)c, strlen(c), NULL, 0u, true, w); }
static void sb_http_wake(uint64_t h) { if (h != 0uLL && switchblade_desktop_live_host(h) != 0uLL) switchblade_desktop_notify_host(h, SWITCHBLADE_MENU_HTTP_READY); }

static SbHttpReq *sb_http_lookup_locked(NSURLSessionTask *task) {
    const char *cs = task.taskDescription.UTF8String;
    uint64_t rid = 0;
    if (!cs || !g_reqs || !sb_parse_u64((const uint8_t *)cs, strlen(cs), &rid)) return nil;
    SbHttpReq *r = g_reqs[@(rid)];
    return (r && r->task == task) ? r : nil;
}

static NSData *sb_http_meta(SbHttpReq *r, BOOL hdrs, BOOL peers) {
    NSMutableString *ms = [NSMutableString string];
    if (hdrs) {
        if (r->location) [ms appendFormat:@"location=%@\n", r->location];
        if (r->contentType) [ms appendFormat:@"content-type=%@\n", r->contentType];
        if (r->etag) [ms appendFormat:@"etag=%@\n", r->etag];
    }
    if (peers && r->peersStr.length > 0) [ms appendFormat:@"peers=%@\n", r->peersStr];
    return ms.length > 0 ? [ms dataUsingEncoding:NSUTF8StringEncoding] : nil;
}

static void sb_http_arm_timer_locked(SbHttpReq *r) {
    if (r->isStream || r->timer) return;
    dispatch_source_t tm = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    if (!tm) return;
    dispatch_source_set_timer(tm, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(r->timeoutMs * 1000000uLL)), DISPATCH_TIME_FOREVER, 50000000uLL);
    dispatch_source_set_event_handler(tm, ^{
        uint64_t wake = 0; NSURLSessionDataTask *tc = nil;
        pthread_mutex_lock(&g_http_mu);
        if (!r->cancelled && !r->done) { tc = r->task; r->task = nil; sb_http_finish_locked(r); sb_http_err_locked(r, "timeout", false, &wake); }
        pthread_mutex_unlock(&g_http_mu);
        [tc cancel]; sb_http_wake(wake);
    });
    r->timer = tm; dispatch_resume(tm);
}

static NSURLSessionDataTask *sb_http_launch_locked(SbHttpReq *r, NSURLRequest *req) {
    if (r->cancelled || r->done) return nil;
    sb_http_init_locked();
    NSURLSession *sess = (r->flags & SWITCHBLADE_HTTP_PUBLIC_ONLY) ? g_public_session : (r->isStream ? g_stream_session : g_buf_session);
    NSURLSessionDataTask *task = [sess dataTaskWithRequest:req];
    if (!task) return nil;
    task.taskDescription = [NSString stringWithFormat:@"%llu", (unsigned long long)r->reqId];
    r->task = task;
    sb_http_arm_timer_locked(r);
    return task;
}

@implementation SbHttpDelegate
- (void)URLSession:(NSURLSession *)s task:(NSURLSessionTask *)task willPerformHTTPRedirection:(NSHTTPURLResponse *)resp
        newRequest:(NSURLRequest *)req completionHandler:(void (^)(NSURLRequest * _Nullable))done {
    (void)s; (void)resp;
    uint64_t flags = 0; BOOL bad_ssrf = NO; char nhost[256] = {0}; dispatch_queue_t dns_q = nil;
    pthread_mutex_lock(&g_http_mu);
    SbHttpReq *r = sb_http_lookup_locked(task);
    if (!r || r->cancelled || r->done || (r->flags & SWITCHBLADE_HTTP_NO_REDIRECT) || r->redirects >= SB_HTTP_MAX_REDIRECTS) {
        pthread_mutex_unlock(&g_http_mu); done(nil); return;
    }
    flags = r->flags; r->redirects++; dns_q = g_dns_queue;
    if ((flags & SWITCHBLADE_HTTP_PUBLIC_ONLY) && !sb_public_url_host(req.URL, req.URL.absoluteString.UTF8String, nhost)) {
        r->ssrfBlocked = YES; bad_ssrf = YES;
    }
    pthread_mutex_unlock(&g_http_mu);
    if (bad_ssrf) { done(nil); [task cancel]; return; }
    NSMutableURLRequest *mr = [req mutableCopy];
    [mr setValue:nil forHTTPHeaderField:@"Referer"]; [mr setValue:nil forHTTPHeaderField:@"Cookie"];
    NSURL *orig_url = task.originalRequest.URL, *cur_url = task.currentRequest.URL, *resp_url = resp.URL;
    bool same_origin = sb_url_same_origin(orig_url, req.URL) &&
        (!cur_url || sb_url_same_origin(cur_url, req.URL)) &&
        (!resp_url || sb_url_same_origin(resp_url, req.URL));
    if (!same_origin) {
        for (NSString *k in [mr.allHTTPHeaderFields allKeys]) {
            if (!sb_hdr_redirect_safe(k)) [mr setValue:nil forHTTPHeaderField:k];
        }
        [mr setValue:nil forHTTPHeaderField:@"Authorization"];
        [mr setValue:nil forHTTPHeaderField:@"Proxy-Authorization"];
    }
    if (!(flags & SWITCHBLADE_HTTP_PUBLIC_ONLY)) { done(mr); return; }
    NSString *hc = [NSString stringWithUTF8String:nhost];
    dispatch_async(dns_q, ^{
        bool ok = hc && sb_host_all_ips_public(hc.UTF8String, NULL, 0u);
        BOOL cancel = NO;
        pthread_mutex_lock(&g_http_mu);
        SbHttpReq *cur = sb_http_lookup_locked(task);
        if (!cur || cur->cancelled || cur->done) ok = false;
        else if (!ok) { cur->ssrfBlocked = YES; cancel = YES; }
        pthread_mutex_unlock(&g_http_mu);
        done(ok ? mr : nil); if (cancel) [task cancel];
    });
}

- (void)URLSession:(NSURLSession *)s dataTask:(NSURLSessionDataTask *)dt didReceiveResponse:(NSURLResponse *)resp
 completionHandler:(void (^)(NSURLSessionResponseDisposition))done {
    (void)s; uint64_t wake = 0; BOOL allow = NO;
    pthread_mutex_lock(&g_http_mu);
    SbHttpReq *r = sb_http_lookup_locked(dt);
    if (r && !r->cancelled && !r->done) {
        if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
            NSHTTPURLResponse *hr = (NSHTTPURLResponse *)resp;
            r->statusCode = (hr.statusCode >= 0 && hr.statusCode <= 65535) ? (uint16_t)hr.statusCode : 0u;
            r->location = sb_clean_location([hr valueForHTTPHeaderField:@"Location"]);
            r->contentType = sb_clean_hdr([hr valueForHTTPHeaderField:@"Content-Type"], 256u);
            r->etag = sb_clean_hdr([hr valueForHTTPHeaderField:@"ETag"], 256u);
        }
        allow = YES;
        if (r->isStream) {
            NSData *meta = sb_http_meta(r, YES, NO);
            if (!sb_http_push_locked(r->host, 'H', 0u, r->statusCode, r->reqId, (const uint8_t *)meta.bytes, (size_t)meta.length, NULL, 0u, false, &wake)) {
                sb_http_finish_locked(r); sb_http_err_locked(r, "queue_overflow", true, &wake); allow = NO;
            }
        }
    }
    pthread_mutex_unlock(&g_http_mu);
    sb_http_wake(wake); done(allow ? NSURLSessionResponseAllow : NSURLSessionResponseCancel);
}

- (void)URLSession:(NSURLSession *)s dataTask:(NSURLSessionDataTask *)dt didReceiveData:(NSData *)data {
    (void)s; uint64_t wake = 0; BOOL cancel = NO;
    pthread_mutex_lock(&g_http_mu);
    SbHttpReq *r = sb_http_lookup_locked(dt);
    if (r && !r->cancelled && !r->done && data.length > 0) {
        if (r->isStream) {
            const uint8_t *bp = (const uint8_t *)data.bytes;
            for (size_t off = 0, tot = (size_t)data.length; off < tot; ) {
                size_t ch = tot - off > SB_HTTP_CHUNK_MAX ? SB_HTTP_CHUNK_MAX : (tot - off);
                if (!sb_http_push_locked(r->host, 'C', 0u, r->statusCode, r->reqId, NULL, 0u, bp + off, ch, false, &wake)) {
                    sb_http_finish_locked(r); sb_http_err_locked(r, "queue_overflow", true, &wake); cancel = YES; break;
                }
                off += ch;
            }
        } else {
            if (!r->buf) r->buf = [NSMutableData dataWithCapacity:(r->maxBytes < 16384u ? r->maxBytes : 16384u)];
            size_t prev = (size_t)r->buf.length, rem = prev < r->maxBytes ? (r->maxBytes - prev) : 0u;
            size_t dlen = (size_t)data.length, take = dlen < rem ? dlen : rem;
            if (take > 0u) [r->buf appendBytes:data.bytes length:take];
            bool hit_head = false;
            if ((r->flags & SWITCHBLADE_HTTP_STOP_HEAD) && r->buf.length >= 7u) {
                const uint8_t *b = (const uint8_t *)r->buf.bytes;
                for (size_t i = prev >= 6u ? prev - 6u : 0u, n = (size_t)r->buf.length; i + 7u <= n; i++) {
                    if (b[i] == '<' && b[i + 1] == '/' && strncasecmp((const char *)(b + i), "</head>", 7) == 0) { hit_head = true; break; }
                }
            }
            if (dlen > rem || hit_head) { r->truncated = YES; r->expectedCancel = YES; cancel = YES; }
        }
    }
    pthread_mutex_unlock(&g_http_mu);
    if (cancel) [dt cancel];
    sb_http_wake(wake);
}

- (void)URLSession:(NSURLSession *)s task:(NSURLSessionTask *)task didFinishCollectingMetrics:(NSURLSessionTaskMetrics *)metrics {
    (void)s; BOOL present = (metrics != nil), cached = NO, all_pub = YES; NSUInteger count = 0; NSMutableString *peers = nil;
    for (NSURLSessionTaskTransactionMetrics *tm in metrics.transactionMetrics) {
        if (tm.resourceFetchType == NSURLSessionTaskMetricsResourceFetchTypeLocalCache) { cached = YES; all_pub = NO; }
        NSString *rem = tm.remoteAddress;
        if (rem.length == 0) { all_pub = NO; continue; }
        count++;
        if (!sb_ip_str_is_public(rem.UTF8String)) all_pub = NO;
        NSString *c = sb_clean_hdr(rem, 64u);
        if (c && (!peers || peers.length < 448u)) {
            if (!peers) peers = [NSMutableString stringWithString:c]; else [peers appendFormat:@",%@", c];
        }
    }
    pthread_mutex_lock(&g_http_mu);
    SbHttpReq *r = sb_http_lookup_locked(task);
    if (r && !r->cancelled && !r->done) {
        r->metricsPresent = present; r->fromCache = cached; r->peersCount = count;
        r->peersAllPublic = (present && count > 0u && !cached && all_pub);
        if (r->flags & SWITCHBLADE_HTTP_RETAIN_METRICS) r->peersStr = peers;
    }
    pthread_mutex_unlock(&g_http_mu);
}

- (void)URLSession:(NSURLSession *)s task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error {
    (void)s; uint64_t wake = 0;
    pthread_mutex_lock(&g_http_mu);
    SbHttpReq *r = sb_http_lookup_locked(task);
    if (!r || r->cancelled || r->done) { if (r) sb_http_finish_locked(r); pthread_mutex_unlock(&g_http_mu); return; }
    NSData *body = r->isStream ? nil : r->buf;
    sb_http_finish_locked(r);
    BOOL exp = r->expectedCancel && error && [error.domain isEqualToString:NSURLErrorDomain] && error.code == NSURLErrorCancelled;
    if (r->ssrfBlocked) {
        sb_http_err_locked(r, "ssrf_blocked", false, &wake);
    } else if (error && !exp) {
        const char *code = "network_error";
        if ([error.domain isEqualToString:NSURLErrorDomain]) {
            if (error.code == NSURLErrorTimedOut) code = "timeout";
            else if (error.code == NSURLErrorCancelled) code = "cancelled";
            else if (error.code == NSURLErrorCannotFindHost || error.code == NSURLErrorDNSLookupFailed) code = "dns_error";
            else if (error.code <= NSURLErrorSecureConnectionFailed && error.code >= NSURLErrorClientCertificateRequired) code = "tls_error";
        }
        sb_http_err_locked(r, code, false, &wake);
    } else if ((r->flags & SWITCHBLADE_HTTP_PUBLIC_ONLY) && !(r->metricsPresent && !r->fromCache && r->peersCount > 0u && r->peersAllPublic)) {
        sb_http_err_locked(r, "ssrf_blocked", false, &wake);
    } else {
        BOOL retain = (r->flags & SWITCHBLADE_HTTP_RETAIN_METRICS) != 0uLL;
        uint8_t rf = (r->truncated ? 1u : 0u) | (retain && r->fromCache ? 2u : 0u) | (retain && r->metricsPresent ? 4u : 0u);
        NSData *meta = sb_http_meta(r, !r->isStream, retain);
        if (!sb_http_push_locked(r->host, r->isStream ? 'D' : 'R', rf, r->statusCode, r->reqId,
                (const uint8_t *)meta.bytes, (size_t)meta.length, (const uint8_t *)body.bytes, (size_t)body.length, false, &wake)) {
            sb_http_err_locked(r, "queue_overflow", true, &wake);
        }
    }
    pthread_mutex_unlock(&g_http_mu);
    sb_http_wake(wake);
}
@end

static NSMutableURLRequest *sb_parse_spec_req(const uint8_t *spec, uint64_t spec_len, const uint8_t *body,
    uint64_t body_len, uint64_t *flags_out, uint64_t *to_out, size_t *max_out, char pub_host[256]) {
    if (!spec || spec_len == 0uLL || spec_len > SB_HTTP_MAX_SPEC || (body_len > 0uLL && !body)) return nil;
    if (memchr(spec, 0, (size_t)spec_len) || memchr(spec, '\r', (size_t)spec_len)) return nil;
    const uint8_t *end = spec + spec_len, *nl = (const uint8_t *)memchr(spec, '\n', (size_t)spec_len);
    if (!nl) return nil;
    const uint8_t *f[5], *cur = spec; size_t fl[5];
    for (int i = 0; i < 4; i++) {
        const uint8_t *t = (const uint8_t *)memchr(cur, '\t', (size_t)(nl - cur));
        if (!t) return nil;
        f[i] = cur; fl[i] = (size_t)(t - cur); cur = t + 1;
    }
    if (memchr(cur, '\t', (size_t)(nl - cur))) return nil;
    f[4] = cur; fl[4] = (size_t)(nl - cur);
    bool mok = (fl[0] == 3u && (!memcmp(f[0], "GET", 3) || !memcmp(f[0], "PUT", 3))) ||
               (fl[0] == 4u && (!memcmp(f[0], "POST", 4) || !memcmp(f[0], "HEAD", 4))) ||
               (fl[0] == 5u && !memcmp(f[0], "PATCH", 5)) || (fl[0] == 6u && !memcmp(f[0], "DELETE", 6));
    bool is_https = fl[1] >= 8u && memcmp(f[1], "https://", 8) == 0;
    if (!mok || fl[1] < 8u || fl[1] > SB_HTTP_MAX_URL || (!is_https && memcmp(f[1], "http://", 7) != 0)) return nil;
    for (size_t i = 0; i < fl[1]; i++) if (f[1][i] <= 0x20u || f[1][i] == 0x7Fu) return nil;
    uint64_t flags = 0, to_ms = 0, max_b = 0;
    if (!sb_parse_u64(f[2], fl[2], &flags) || (flags & ~SB_HTTP_VALID_FLAGS) ||
        (flags & (SWITCHBLADE_HTTP_STREAM | SWITCHBLADE_HTTP_PUBLIC_ONLY)) == (SWITCHBLADE_HTTP_STREAM | SWITCHBLADE_HTTP_PUBLIC_ONLY) ||
        !sb_parse_u64(f[3], fl[3], &to_ms) || !sb_parse_u64(f[4], fl[4], &max_b)) return nil;
    NSString *ms = g2_ns_from_utf8(f[0], fl[0]), *us = g2_ns_from_utf8(f[1], fl[1]);
    NSURL *nsu = us ? [NSURL URLWithString:us] : nil;
    if (!ms || !us || !nsu) return nil;
    pub_host[0] = '\0';
    if ((flags & SWITCHBLADE_HTTP_PUBLIC_ONLY) && (!is_https || !sb_public_url_host(nsu, us.UTF8String, pub_host))) return nil;
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsu cachePolicy:NSURLRequestReloadIgnoringLocalAndRemoteCacheData timeoutInterval:0];
    req.HTTPMethod = ms;
    const uint8_t *p = nl + 1;
    for (size_t hc = 0; p < end; hc++) {
        const uint8_t *le = (const uint8_t *)memchr(p, '\n', (size_t)(end - p));
        if (hc >= SB_HTTP_MAX_HEADERS || !le || le == p) return nil;
        const uint8_t *col = (const uint8_t *)memchr(p, ':', (size_t)(le - p));
        if (!col || col == p) return nil;
        for (const uint8_t *q = p; q < col; q++) if (!isalnum(*q) && *q != '-') return nil;
        const uint8_t *vp = (col + 1 < le && col[1] == ' ') ? col + 2 : col + 1;
        NSString *hn = g2_ns_from_utf8(p, (uint64_t)(col - p)), *hv = vp < le ? g2_ns_from_utf8(vp, (uint64_t)(le - vp)) : @"";
        if (!hn || !hv) return nil;
        [req setValue:hv forHTTPHeaderField:hn];
        p = le + 1;
    }
    if (body_len > 0uLL) req.HTTPBody = [NSData dataWithBytes:body length:(NSUInteger)body_len];
    if (flags & SWITCHBLADE_HTTP_STREAM) req.timeoutInterval = to_ms > 0uLL ? ((double)to_ms / 1000.0) : SB_HTTP_STREAM_IDLE_SEC;
    else {
        if (to_ms == 0uLL) to_ms = SB_HTTP_DEFAULT_TIMEOUT_MS;
        if (to_ms > SB_HTTP_MAX_TIMEOUT_MS) to_ms = SB_HTTP_MAX_TIMEOUT_MS;
        req.timeoutInterval = (double)to_ms / 1000.0;
    }
    *flags_out = flags; *to_out = to_ms;
    *max_out = max_b == 0uLL ? SB_HTTP_DEFAULT_MAX_BYTES : (max_b > SB_HTTP_HARD_MAX_BYTES ? SB_HTTP_HARD_MAX_BYTES : (size_t)max_b);
    return req;
}

uint64_t switchblade_mac_http_send(uint64_t host, uint64_t req_id, const uint8_t *spec, uint64_t spec_len, const uint8_t *body, uint64_t body_len) {
    if (host == 0uLL || req_id == 0uLL) return 0uLL;
    uint64_t h = switchblade_desktop_live_host(host);
    if (h == 0uLL) return 0uLL;
    @autoreleasepool {
        uint64_t flags = 0, to_ms = 0; size_t cap_b = 0; char pub_host[256] = {0};
        NSMutableURLRequest *req = sb_parse_spec_req(spec, spec_len, body, body_len, &flags, &to_ms, &cap_b, pub_host);
        if (!req) return 0uLL;
        SbHttpReq *r = [[SbHttpReq alloc] init];
        r->reqId = req_id; r->host = h; r->flags = flags; r->timeoutMs = to_ms;
        r->maxBytes = cap_b; r->isStream = (flags & SWITCHBLADE_HTTP_STREAM) != 0uLL;
        pthread_mutex_lock(&g_http_mu);
        sb_http_init_locked();
        if (g_reqs[@(req_id)] || sb_img_has_req_locked(req_id)) { pthread_mutex_unlock(&g_http_mu); return 0uLL; }
        g_reqs[@(req_id)] = r;
        if (!(flags & SWITCHBLADE_HTTP_PUBLIC_ONLY)) {
            NSURLSessionDataTask *task = sb_http_launch_locked(r, req);
            if (!task) [g_reqs removeObjectForKey:@(req_id)];
            pthread_mutex_unlock(&g_http_mu);
            [task resume];
            return task ? 1uLL : 0uLL;
        }
        sb_http_arm_timer_locked(r);
        dispatch_queue_t dns_q = g_dns_queue;
        pthread_mutex_unlock(&g_http_mu);
        NSString *hc = [NSString stringWithUTF8String:pub_host];
        dispatch_async(dns_q, ^{ @autoreleasepool {
            bool ok = hc && sb_host_all_ips_public(hc.UTF8String, NULL, 0u);
            NSURLSessionDataTask *task = nil; uint64_t wake = 0;
            pthread_mutex_lock(&g_http_mu);
            if (!r->cancelled && !r->done) {
                if (ok) {
                    task = sb_http_launch_locked(r, req);
                    if (!task) { sb_http_finish_locked(r); sb_http_err_locked(r, "network_error", false, &wake); }
                } else {
                    sb_http_finish_locked(r); sb_http_err_locked(r, "ssrf_blocked", false, &wake);
                }
            }
            pthread_mutex_unlock(&g_http_mu);
            [task resume]; sb_http_wake(wake);
        }});
        return 1uLL;
    }
}

uint64_t switchblade_mac_http_cancel(uint64_t host, uint64_t req_id) {
    if (host == 0uLL || req_id == 0uLL) return 0uLL;
    uint64_t h = switchblade_desktop_live_host(host);
    if (h == 0uLL) return 0uLL;
    NSURLSessionDataTask *tc = nil; uint64_t found = 0uLL;
    pthread_mutex_lock(&g_http_mu);
    SbHttpReq *r = g_reqs ? g_reqs[@(req_id)] : nil;
    if (r && r->host == h) { r->cancelled = YES; tc = r->task; r->task = nil; sb_http_finish_locked(r); found = 1uLL; }
    for (SbImgJob *j = g_img_jobs; j; j = j->next) {
        if (j->host == h && j->req_id == req_id && !j->cancelled) { j->cancelled = true; found = 1uLL; }
    }
    pthread_mutex_unlock(&g_http_mu);
    [tc cancel];
    return found;
}

uint64_t switchblade_mac_http_drain(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (host == 0uLL) return 0uLL;
    uint64_t h = switchblade_desktop_live_host(host);
    if (h == 0uLL) return 0uLL;
    pthread_mutex_lock(&g_http_mu);
    SbHttpFrame *prev = NULL, *cur = g_q_head;
    while (cur && cur->host != h) { prev = cur; cur = cur->next; }
    if (!cur) {
        uint64_t wake = sb_http_rearm_wake_locked(h);
        pthread_mutex_unlock(&g_http_mu);
        sb_http_wake(wake);
        return 0uLL;
    }
    size_t needed = cur->len;
    if (!buf || cap < (uint64_t)needed) { pthread_mutex_unlock(&g_http_mu); return (uint64_t)needed; }
    if (prev) prev->next = cur->next; else g_q_head = cur->next;
    if (g_q_tail == cur) g_q_tail = prev;
    g_q_count--; g_q_bytes -= needed;
    uint64_t wake = sb_http_rearm_wake_locked(h);
    pthread_mutex_unlock(&g_http_mu);
    memcpy(buf, cur->data, needed); free(cur->data); free(cur);
    sb_http_wake(wake);
    return (uint64_t)needed;
}

void switchblade_http_shutdown(uint64_t host) {
    NSMutableArray<NSURLSessionDataTask *> *tasks = nil;
    pthread_mutex_lock(&g_http_mu);
    if (g_reqs.count > 0) {
        tasks = [NSMutableArray array];
        for (NSNumber *k in [g_reqs allKeys]) {
            SbHttpReq *r = g_reqs[k];
            if (host == 0uLL || r->host == host) {
                r->cancelled = YES;
                if (r->task) { [tasks addObject:r->task]; r->task = nil; }
                sb_http_finish_locked(r);
            }
        }
    }
    for (SbImgJob *j = g_img_jobs; j; j = j->next) if (host == 0uLL || j->host == host) j->cancelled = true;
    SbHttpFrame *drop = NULL, *prev = NULL, *cur = g_q_head;
    while (cur) {
        SbHttpFrame *nx = cur->next;
        if (host == 0uLL || cur->host == host) {
            if (prev) prev->next = nx; else g_q_head = nx;
            if (g_q_tail == cur) g_q_tail = prev;
            g_q_count--; g_q_bytes -= cur->len;
            cur->next = drop; drop = cur;
        } else {
            prev = cur;
        }
        cur = nx;
    }
    uint64_t wake = sb_http_rearm_wake_locked(host);
    pthread_mutex_unlock(&g_http_mu);
    for (NSURLSessionDataTask *t in tasks) [t cancel];
    while (drop) { SbHttpFrame *nx = drop->next; free(drop->data); free(drop); drop = nx; }
    if (atomic_load_explicit(&g_img_q_init, memory_order_acquire)) dispatch_sync(sb_img_queue(), ^{});
    sb_http_wake(wake);
}

static NSData *sb_image_encode_png_sync(const uint8_t *data, uint64_t data_len, uint64_t max_w, uint64_t max_h) {
    if (!data || data_len == 0uLL || data_len > SB_IMG_MAX_BYTES) return nil;
    uint64_t lead = 0;
    while (lead < data_len && (data[lead] == ' ' || data[lead] == '\t' || data[lead] == '\r' || data[lead] == '\n')) lead++;
    if (lead >= data_len || data[lead] == '<' || (data_len - lead >= 5uLL && memcmp(data + lead, "%PDF-", 5) == 0)) return nil;
    @autoreleasepool {
        NSData *raw = [NSData dataWithBytesNoCopy:(void *)data length:(NSUInteger)data_len freeWhenDone:NO];
        CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)raw, (__bridge CFDictionaryRef)@{ (__bridge NSString *)kCGImageSourceShouldCache: @NO, (__bridge NSString *)kCGImageSourceShouldCacheImmediately: @NO });
        if (!src) return nil;
        CFStringRef uti = CGImageSourceGetType(src);
        UTType *ut = uti ? [UTType typeWithIdentifier:(__bridge NSString *)uti] : nil;
        if (!ut || ![ut conformsToType:UTTypeImage] || [ut conformsToType:UTTypeSVG] || [ut conformsToType:UTTypePDF] ||
            [ut conformsToType:UTTypeHTML] || [ut conformsToType:UTTypeXML] || CGImageSourceGetCount(src) == 0) { CFRelease(src); return nil; }
        NSDictionary *pd = (__bridge_transfer NSDictionary *)CGImageSourceCopyPropertiesAtIndex(src, 0, NULL);
        long long pw = [pd[(__bridge NSString *)kCGImagePropertyPixelWidth] longLongValue];
        long long ph = [pd[(__bridge NSString *)kCGImagePropertyPixelHeight] longLongValue];
        int orient = [pd[(__bridge NSString *)kCGImagePropertyOrientation] intValue];
        if (pw < 1 || ph < 1 || (uint64_t)pw > SB_IMG_MAX_DIM || (uint64_t)ph > SB_IMG_MAX_DIM ||
            (uint64_t)pw * (uint64_t)ph > SB_IMG_MAX_PIXELS) { CFRelease(src); return nil; }
        double ew = (orient >= 5 && orient <= 8) ? (double)ph : (double)pw, eh = (orient >= 5 && orient <= 8) ? (double)pw : (double)ph;
        double sx = (max_w > 0uLL && ew > (double)max_w) ? ((double)max_w / ew) : 1.0;
        double sy = (max_h > 0uLL && eh > (double)max_h) ? ((double)max_h / eh) : 1.0;
        int max_px = (int)floor((ew > eh ? ew : eh) * (sx < sy ? sx : sy));
        if (max_px < 1) max_px = 1;
        NSDictionary *topts = @{ (__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
            (__bridge NSString *)kCGImageSourceCreateThumbnailWithTransform: @YES,
            (__bridge NSString *)kCGImageSourceShouldCache: @NO,
            (__bridge NSString *)kCGImageSourceShouldCacheImmediately: @NO,
            (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize: @(max_px) };
        CGImageRef cg = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)topts);
        if (!cg) { CFRelease(src); return nil; }
        size_t iw = CGImageGetWidth(cg), ih = CGImageGetHeight(cg);
        NSData *png = nil;
        if (iw >= 1u && ih >= 1u && (uint64_t)iw <= SB_IMG_MAX_DIM && (uint64_t)ih <= SB_IMG_MAX_DIM && (uint64_t)iw * (uint64_t)ih <= SB_IMG_MAX_PIXELS) {
            png = g2_encode_cgimage(cg, (__bridge CFStringRef)UTTypePNG.identifier);
            if (png.length == 0) png = nil;
        }
        CGImageRelease(cg);
        CFRelease(src);
        return png;
    }
}

uint64_t switchblade_mac_image_to_png(uint64_t host, uint64_t req_id, const uint8_t *data, uint64_t data_len,
    uint64_t max_w, uint64_t max_h, const uint8_t *dest_path, uint64_t dest_len) {
    if (host == 0uLL || req_id == 0uLL) return 0uLL;
    uint64_t h = switchblade_desktop_live_host(host);
    if (h == 0uLL) return 0uLL;
    if (!data || data_len == 0uLL || data_len > SB_IMG_MAX_BYTES) return 0uLL;
    if (!dest_path || dest_len == 0uLL || dest_len >= 1024uLL || memchr(dest_path, '\0', (size_t)dest_len) != NULL) return 0uLL;
    @autoreleasepool {
        NSData *copy = [NSData dataWithBytes:data length:(NSUInteger)data_len];
        NSData *destCopy = [NSData dataWithBytes:dest_path length:(NSUInteger)dest_len];
        if (!copy || !destCopy) return 0uLL;
        SbImgJob *job = (SbImgJob *)malloc(sizeof(SbImgJob));
        if (!job) return 0uLL;
        job->host = h; job->req_id = req_id; job->cancelled = false; job->next = NULL;
        pthread_mutex_lock(&g_http_mu);
        if (g_img_count >= SB_IMG_MAX_INFLIGHT || (g_reqs && g_reqs[@(req_id)]) || sb_img_has_req_locked(req_id)) {
            pthread_mutex_unlock(&g_http_mu);
            free(job);
            return 0uLL;
        }
        job->next = g_img_jobs; g_img_jobs = job; g_img_count++;
        pthread_mutex_unlock(&g_http_mu);
        dispatch_async(sb_img_queue(), ^{
            @autoreleasepool {
                pthread_mutex_lock(&g_http_mu);
                if (job->cancelled) { sb_img_unlink_locked(job); pthread_mutex_unlock(&g_http_mu); free(job); return; }
                pthread_mutex_unlock(&g_http_mu);
                NSData *png = sb_image_encode_png_sync((const uint8_t *)copy.bytes, (uint64_t)copy.length, max_w, max_h);
                pthread_mutex_lock(&g_http_mu);
                if (job->cancelled) { sb_img_unlink_locked(job); pthread_mutex_unlock(&g_http_mu); free(job); return; }
                pthread_mutex_unlock(&g_http_mu);
                bool ok = png.length > 0 && switchblade_mac_write_private_file(
                    (const uint8_t *)destCopy.bytes, (uint64_t)destCopy.length,
                    (const uint8_t *)png.bytes, (uint64_t)png.length) != 0uLL;
                uint64_t wake = 0uLL;
                pthread_mutex_lock(&g_http_mu);
                bool was_cancelled = job->cancelled;
                sb_img_unlink_locked(job);
                if (!was_cancelled) {
                    if (ok) {
                        if (!sb_http_push_locked(h, 'R', 0u, 200u, req_id, NULL, 0u, NULL, 0u, false, &wake)) {
                            (void)sb_http_push_locked(h, 'E', 0u, 0u, req_id,
                                (const uint8_t *)"queue_overflow", 14u, NULL, 0u, true, &wake);
                        }
                    } else {
                        (void)sb_http_push_locked(h, 'E', 0u, 0u, req_id,
                            NULL, 0u, (const uint8_t *)"image_decode", 12u, true, &wake);
                    }
                }
                pthread_mutex_unlock(&g_http_mu);
                sb_http_wake(wake);
                free(job);
            }
        });
        return 1uLL;
    }
}
