// Linux shared async HTTP queue, worker lifecycle, and async PNG transcode queue.
#define _GNU_SOURCE
#include "os_linux_http.h"
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include "net_public_ip.h"

typedef struct SbHttpFrame {
    struct SbHttpFrame *next;
    uint64_t            host;
    uint64_t            req_id;
    size_t              total_len;
    uint8_t             data[];
} SbHttpFrame;

typedef struct SbImgJob {
    struct SbImgJob *next;
    uint64_t         host;
    uint64_t         req_id;
    uint64_t         max_w;
    uint64_t         max_h;
    uint8_t         *data;
    size_t           data_len;
    char             dest[1024];
    bool             cancelled;
} SbImgJob;

pthread_mutex_t        g_http_mu = PTHREAD_MUTEX_INITIALIZER;
SbHttpSlot             g_http_slots[SB_HTTP_MAX_INFLIGHT];
static SbHttpFrame    *g_http_q_head = NULL;
static SbHttpFrame    *g_http_q_tail = NULL;
static size_t          g_http_q_count = 0u;
static size_t          g_http_q_bytes = 0u;
static _Atomic bool    g_http_wake_pending = false;
static uint64_t        g_http_wake_host = 0uLL;

static pthread_cond_t  g_img_cv = PTHREAD_COND_INITIALIZER;
static SbImgJob       *g_img_head = NULL;
static SbImgJob       *g_img_tail = NULL;
static SbImgJob       *g_img_running = NULL;
static size_t          g_img_inflight = 0u;
static bool            g_img_thread_started = false;
static bool            g_img_stopping = false;
static pthread_t       g_img_thread;

static void sb_http_wake_host_locked(uint64_t host, bool *do_wake_out) {
    bool prev = atomic_exchange(&g_http_wake_pending, true);
    bool do_wake = !prev || g_http_wake_host != host;
    g_http_wake_host = host;
    *do_wake_out = do_wake;
}

static uint64_t sb_http_find_other_host_locked(uint64_t exclude_host) {
    for (const SbHttpFrame *f = g_http_q_head; f != NULL; f = f->next) {
        if (f->host != 0uLL && f->host != exclude_host) return f->host;
    }
    return 0uLL;
}

static void sb_http_notify_host(uint64_t host) {
    if (host != 0uLL && !gui2_linux_shell_is_headless(host)) {
        gui2_linux_shell_post_menu(host, SWITCHBLADE_MENU_HTTP_READY, 0);
    }
}

static void sb_img_free_list(SbImgJob *list) {
    while (list) {
        SbImgJob *nx = list->next;
        free(list->data);
        free(list);
        list = nx;
    }
}

static size_t sb_img_cancel_locked(uint64_t host, uint64_t req_id, SbImgJob **dropped_out) {
    size_t hits = 0u;
    bool all_reqs = (req_id == 0uLL);
    if (g_img_running && !g_img_running->cancelled &&
        (host == 0uLL || g_img_running->host == host) &&
        (all_reqs || g_img_running->req_id == req_id)) {
        g_img_running->cancelled = true;
        hits++;
        if (!all_reqs) return hits;
    }
    SbImgJob **ipp = &g_img_head;
    SbImgJob *iprev = NULL;
    while (*ipp) {
        SbImgJob *cur = *ipp;
        if ((host == 0uLL || cur->host == host) && (all_reqs || cur->req_id == req_id)) {
            *ipp = cur->next;
            if (g_img_tail == cur) g_img_tail = iprev;
            g_img_inflight--;
            cur->next = *dropped_out;
            *dropped_out = cur;
            hits++;
            if (!all_reqs) break;
        } else {
            iprev = cur;
            ipp = &cur->next;
        }
    }
    return hits;
}

static size_t sb_http_drop_frames_locked(uint64_t host, uint64_t req_id) {
    size_t dropped = 0u;
    SbHttpFrame **pp = &g_http_q_head;
    SbHttpFrame *prev = NULL;
    while (*pp) {
        SbHttpFrame *cur = *pp;
        if ((host == 0uLL || cur->host == host) && (req_id == 0uLL || cur->req_id == req_id)) {
            *pp = cur->next;
            if (g_http_q_tail == cur) g_http_q_tail = prev;
            g_http_q_count--;
            g_http_q_bytes -= cur->total_len;
            free(cur);
            dropped++;
        } else {
            prev = cur;
            pp = &cur->next;
        }
    }
    return dropped;
}

static bool sb_img_req_active_locked(uint64_t host, uint64_t req_id) {
    if (g_img_running && g_img_running->host == host && g_img_running->req_id == req_id) {
        return true;
    }
    for (const SbImgJob *q = g_img_head; q != NULL; q = q->next) {
        if (q->host == host && q->req_id == req_id) return true;
    }
    return false;
}

static bool sb_http_req_active_locked(uint64_t host, uint64_t req_id) {
    for (int i = 0; i < SB_HTTP_MAX_INFLIGHT; i++) {
        if (g_http_slots[i].active && g_http_slots[i].host == host && g_http_slots[i].req_id == req_id) {
            return true;
        }
    }
    return sb_img_req_active_locked(host, req_id);
}

static SbHttpFrame *sb_http_alloc_frame(
    uint64_t host,
    uint64_t req_id,
    uint8_t kind,
    uint8_t rflags,
    uint16_t status,
    const uint8_t *meta,
    size_t meta_len,
    const uint8_t *body,
    size_t body_len
) {
    if (meta_len > UINT32_MAX || body_len > UINT32_MAX) return NULL;
    if (meta_len > SIZE_MAX - 20u || body_len > SIZE_MAX - 20u - meta_len) return NULL;
    size_t total = 20u + meta_len + body_len;
    if (total > SIZE_MAX - sizeof(SbHttpFrame)) return NULL;

    SbHttpFrame *f = (SbHttpFrame *)malloc(sizeof(SbHttpFrame) + total);
    if (!f) return NULL;
    f->next = NULL;
    f->host = host;
    f->req_id = req_id;
    f->total_len = total;
    f->data[0] = kind;
    f->data[1] = rflags;
    f->data[2] = (uint8_t)(status & 0xFFu);
    f->data[3] = (uint8_t)((status >> 8) & 0xFFu);
    for (int i = 0; i < 8; i++) f->data[4 + i] = (uint8_t)((req_id >> (i * 8)) & 0xFFuLL);
    uint32_t ml = (uint32_t)meta_len;
    uint32_t bl = (uint32_t)body_len;
    for (int i = 0; i < 4; i++) f->data[12 + i] = (uint8_t)((ml >> (i * 8)) & 0xFFu);
    for (int i = 0; i < 4; i++) f->data[16 + i] = (uint8_t)((bl >> (i * 8)) & 0xFFu);
    if (meta_len > 0u && meta) memcpy(f->data + 20u, meta, meta_len);
    if (body_len > 0u && body) memcpy(f->data + 20u + meta_len, body, body_len);
    return f;
}

static bool sb_http_enqueue_locked(
    uint64_t host,
    uint64_t req_id,
    uint8_t kind,
    size_t total,
    SbHttpFrame **f_io,
    SbHttpSlot *slot,
    bool *do_wake_out,
    pid_t *kill_pid_out
) {
    bool is_err = (kind == (uint8_t)'E');
    size_t max_frames = SB_HTTP_Q_MAX_FRAMES + (is_err ? SB_HTTP_Q_ERR_SLACK : 0u);
    size_t max_bytes = SB_HTTP_Q_MAX_BYTES + (is_err ? SB_HTTP_Q_ERR_SLACK_BYTES : 0u);
    if (g_http_q_count >= max_frames || total > max_bytes || g_http_q_bytes > max_bytes - total) {
        if (!is_err) {
            if (slot) {
                atomic_store(&slot->cancelled, true);
                if (kill_pid_out) *kill_pid_out = slot->child_pid;
            }
            static const char kOverflow[] = "queue_overflow";
            size_t err_ml = sizeof(kOverflow) - 1u;
            size_t err_total = 20u + err_ml;
            size_t slack_frames = SB_HTTP_Q_MAX_FRAMES + SB_HTTP_Q_ERR_SLACK;
            size_t slack_bytes = SB_HTTP_Q_MAX_BYTES + SB_HTTP_Q_ERR_SLACK_BYTES;
            if (g_http_q_count < slack_frames &&
                err_total <= slack_bytes &&
                g_http_q_bytes <= slack_bytes - err_total) {
                SbHttpFrame *ef = sb_http_alloc_frame(
                    host, req_id, (uint8_t)'E', 0u, 0u,
                    (const uint8_t *)kOverflow, err_ml, NULL, 0u
                );
                if (ef) {
                    if (g_http_q_tail) g_http_q_tail->next = ef;
                    else g_http_q_head = ef;
                    g_http_q_tail = ef;
                    g_http_q_count++;
                    g_http_q_bytes += err_total;
                    sb_http_wake_host_locked(host, do_wake_out);
                }
            }
        }
        return false;
    }

    SbHttpFrame *f = *f_io;
    if (!f) return false;
    *f_io = NULL;
    if (g_http_q_tail) g_http_q_tail->next = f;
    else g_http_q_head = f;
    g_http_q_tail = f;
    g_http_q_count++;
    g_http_q_bytes += total;
    sb_http_wake_host_locked(host, do_wake_out);
    return true;
}

bool sb_http_push_frame(
    const SbHttpJob *j,
    uint8_t kind,
    uint8_t rflags,
    uint16_t status,
    const uint8_t *meta,
    size_t meta_len,
    const uint8_t *body,
    size_t body_len
) {
    if (meta_len > UINT32_MAX || body_len > UINT32_MAX) return false;
    if (meta_len > SIZE_MAX - 20u || body_len > SIZE_MAX - 20u - meta_len) return false;
    size_t total = 20u + meta_len + body_len;

    bool is_err = (kind == (uint8_t)'E');
    size_t max_bytes = SB_HTTP_Q_MAX_BYTES + (is_err ? SB_HTTP_Q_ERR_SLACK_BYTES : 0u);

    SbHttpFrame *f = NULL;
    if (total <= max_bytes) {
        f = sb_http_alloc_frame(j->host, j->req_id, kind, rflags, status, meta, meta_len, body, body_len);
        if (!f) return false;
    }

    SbHttpSlot *slot = &g_http_slots[j->slot_idx];
    bool do_wake = false;
    pid_t kill_pid = 0;

    pthread_mutex_lock(&g_http_mu);
    if (atomic_load(&slot->cancelled)) {
        pthread_mutex_unlock(&g_http_mu);
        free(f);
        return false;
    }
    bool pushed = sb_http_enqueue_locked(j->host, j->req_id, kind, total, &f, slot, &do_wake, &kill_pid);
    pthread_mutex_unlock(&g_http_mu);

    free(f);
    if (kill_pid > 0) (void)kill(kill_pid, SIGKILL);
    if (do_wake) sb_http_notify_host(j->host);
    return pushed;
}

void sb_http_push_err(const SbHttpJob *j, const char *code) {
    if (!code) code = "network_error";
    (void)sb_http_push_frame(j, (uint8_t)'E', 0u, 0u, (const uint8_t *)code, strlen(code), NULL, 0u);
}

static void *sb_http_worker(void *arg) {
    SbHttpJob *j = (SbHttpJob *)arg;
    SbHttpSlot *slot = &g_http_slots[j->slot_idx];
    bool is_stream = (j->flags & SWITCHBLADE_HTTP_STREAM) != 0uLL;
    bool public_only = (j->flags & SWITCHBLADE_HTTP_PUBLIC_ONLY) != 0uLL;

    uint64_t deadline_ns = 0uLL;
    if (!is_stream) {
        uint64_t tms = j->timeout_ms;
        if (tms == 0uLL) tms = SB_HTTP_DEF_TIMEOUT_MS;
        if (tms > SB_HTTP_CAP_TIMEOUT_MS) tms = SB_HTTP_CAP_TIMEOUT_MS;
        deadline_ns = os_lin_mono_ns() + tms * 1000000uLL;
    }

    if (!os_lin_has_cmd("curl")) {
        sb_http_push_err(j, "no_curl");
        goto finish;
    }

    for (int hop = 0; hop <= SB_HTTP_MAX_REDIRS; hop++) {
        if (atomic_load(&slot->cancelled)) break;
        char resolve_arg[384] = {0};
        if (public_only) {
            char host[256] = {0};
            char ip[INET6_ADDRSTRLEN + 4] = {0};
            if (!sb_http_validate_public_url(j->url, host, sizeof(host))) {
                sb_http_push_err(j, "ssrf_blocked");
                break;
            }
            if (!sb_host_all_ips_public(host, ip, sizeof(ip)) || !ip[0] || !sb_ip_str_is_public(ip)) {
                sb_http_push_err(j, "ssrf_blocked");
                break;
            }
            const char *clean_ip = ip;
            char unwrapped[INET6_ADDRSTRLEN] = {0};
            size_t ilen = strlen(ip);
            if (ilen >= 2u && ip[0] == '[' && ip[ilen - 1u] == ']' && ilen - 2u < sizeof(unwrapped)) {
                memcpy(unwrapped, ip + 1, ilen - 2u);
                clean_ip = unwrapped;
            }
            sb_http_append_peer(j->peers, sizeof(j->peers), clean_ip);
            int rw;
            if (strchr(clean_ip, ':') != NULL) {
                rw = snprintf(resolve_arg, sizeof(resolve_arg), "%s:443:[%s]", host, clean_ip);
            } else {
                rw = snprintf(resolve_arg, sizeof(resolve_arg), "%s:443:%s", host, clean_ip);
            }
            if (rw <= 0 || (size_t)rw >= sizeof(resolve_arg)) {
                sb_http_push_err(j, "ssrf_blocked");
                break;
            }
            if (atomic_load(&slot->cancelled)) break;
        }

        uint16_t rstatus = 0u;
        SbHttpHopResult hr = sb_http_run_hop(j, resolve_arg, deadline_ns, &rstatus);
        if (hr != SB_HOP_REDIRECT) break;
        if (hop == SB_HTTP_MAX_REDIRS) {
            sb_http_push_err(j, "too_many_redirects");
            break;
        }

        char next_url[SB_HTTP_MAX_URL + 1u];
        if (!sb_http_resolve_redirect(j->url, j->resp_location, next_url, sizeof(next_url))) {
            sb_http_push_err(j, public_only ? "ssrf_blocked" : "network_error");
            break;
        }
        SbHttpOrigin cur_orig, next_orig;
        if (!sb_http_parse_origin(j->url, &cur_orig) || !sb_http_parse_origin(next_url, &next_orig)) {
            sb_http_push_err(j, public_only ? "ssrf_blocked" : "network_error");
            break;
        }
        if (public_only) {
            char next_host[256];
            if (!sb_http_validate_public_url(next_url, next_host, sizeof(next_host))) {
                sb_http_push_err(j, "ssrf_blocked");
                break;
            }
        }
        bool same_orig = sb_http_same_origin(&cur_orig, &next_orig);
        for (size_t i = 0u; i < j->header_count; i++) {
            if (strcasecmp(j->headers[i].name, "Cookie") == 0 ||
                strcasecmp(j->headers[i].name, "Referer") == 0 ||
                (!same_orig && (strcasecmp(j->headers[i].name, "Authorization") == 0 ||
                                strcasecmp(j->headers[i].name, "Proxy-Authorization") == 0 ||
                                strcasecmp(j->headers[i].name, "Host") == 0))) {
                sb_http_drop_header(&j->headers[i]);
            }
        }
        bool drop_body = (rstatus == 303u && strcmp(j->method, "GET") != 0 && strcmp(j->method, "HEAD") != 0) ||
                         ((rstatus == 301u || rstatus == 302u) && strcmp(j->method, "POST") == 0);
        if (drop_body) {
            memcpy(j->method, "GET", 4u);
            if (j->body) {
                sb_http_memzero(j->body, j->body_len);
                free(j->body);
                j->body = NULL;
                j->body_len = 0u;
            }
            for (size_t i = 0u; i < j->header_count; i++) {
                if (strcasecmp(j->headers[i].name, "Content-Length") == 0 ||
                    strcasecmp(j->headers[i].name, "Content-Type") == 0 ||
                    strcasecmp(j->headers[i].name, "Transfer-Encoding") == 0) {
                    sb_http_drop_header(&j->headers[i]);
                }
            }
        }
        sb_http_memzero(j->url, sizeof(j->url));
        memcpy(j->url, next_url, strlen(next_url) + 1u);
        sb_http_memzero(next_url, sizeof(next_url));
    }

finish:
    pthread_mutex_lock(&g_http_mu);
    slot->child_pid = 0;
    atomic_store(&slot->cancelled, false);
    slot->active = false;
    pthread_mutex_unlock(&g_http_mu);
    sb_http_job_free(j);
    return NULL;
}

static void *sb_img_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_http_mu);
        while (!g_img_head && !g_img_stopping) {
            pthread_cond_wait(&g_img_cv, &g_http_mu);
        }
        if (!g_img_head && g_img_stopping) {
            pthread_mutex_unlock(&g_http_mu);
            return NULL;
        }
        SbImgJob *job = g_img_head;
        g_img_head = job->next;
        if (!g_img_head) g_img_tail = NULL;
        job->next = NULL;
        if (job->cancelled || g_img_stopping) {
            g_img_inflight--;
            pthread_mutex_unlock(&g_http_mu);
            free(job->data);
            free(job);
            continue;
        }
        g_img_running = job;
        pthread_mutex_unlock(&g_http_mu);

        uint8_t *out_buf = NULL;
        size_t out_len = 0u;
        bool ok = sb_linux_image_encode_png(
            job->data, job->data_len, job->max_w, job->max_h, &out_buf, &out_len
        );
        free(job->data);
        job->data = NULL;
        job->data_len = 0u;

        pthread_mutex_lock(&g_http_mu);
        if (job->cancelled || g_img_stopping) {
            g_img_running = NULL;
            g_img_inflight--;
            pthread_mutex_unlock(&g_http_mu);
            free(out_buf);
            free(job);
            continue;
        }
        pthread_mutex_unlock(&g_http_mu);

        if (ok) {
            struct stat lst;
            if (lstat(job->dest, &lst) == 0 && S_ISLNK(lst.st_mode)) {
                ok = false;
            } else {
                ok = gui2_linux_write_private_bytes(job->dest, out_buf, out_len);
            }
        }
        free(out_buf);

        static const char kImgErr[] = "image_decode";
        uint8_t kind = ok ? (uint8_t)'R' : (uint8_t)'E';
        uint16_t status = ok ? 200u : 0u;
        const uint8_t *body = ok ? NULL : (const uint8_t *)kImgErr;
        size_t body_len = ok ? 0u : (sizeof(kImgErr) - 1u);
        SbHttpFrame *f = sb_http_alloc_frame(
            job->host, job->req_id, kind, 0u, status, NULL, 0u, body, body_len
        );

        uint64_t host = job->host;
        uint64_t req_id = job->req_id;
        bool do_wake = false;

        pthread_mutex_lock(&g_http_mu);
        bool cancelled = job->cancelled || g_img_stopping;
        g_img_running = NULL;
        g_img_inflight--;
        if (!cancelled && f) {
            (void)sb_http_enqueue_locked(host, req_id, kind, f->total_len, &f, NULL, &do_wake, NULL);
        }
        pthread_mutex_unlock(&g_http_mu);

        free(f);
        free(job);
        if (do_wake) sb_http_notify_host(host);
    }
}

void switchblade_http_shutdown(uint64_t host) {
    SbImgJob *drop_img = NULL;
    bool join_img = false;
    pthread_t img_th;
    memset(&img_th, 0, sizeof(img_th));

    pthread_mutex_lock(&g_http_mu);
    for (int i = 0; i < SB_HTTP_MAX_INFLIGHT; i++) {
        if (g_http_slots[i].active && (host == 0uLL || g_http_slots[i].host == host)) {
            atomic_store(&g_http_slots[i].cancelled, true);
            if (g_http_slots[i].child_pid > 0) (void)kill(g_http_slots[i].child_pid, SIGKILL);
        }
    }
    (void)sb_img_cancel_locked(host, 0uLL, &drop_img);
    if (host == 0uLL && g_img_thread_started && !g_img_stopping) {
        g_img_stopping = true;
        join_img = true;
        img_th = g_img_thread;
        pthread_cond_signal(&g_img_cv);
    }
    (void)sb_http_drop_frames_locked(host, 0uLL);
    uint64_t wake_host = 0uLL;
    if (host == 0uLL || g_http_q_head == NULL) {
        atomic_store(&g_http_wake_pending, false);
        g_http_wake_host = 0uLL;
    } else if (g_http_wake_host == host) {
        uint64_t other = sb_http_find_other_host_locked(host);
        if (other != 0uLL) {
            atomic_store(&g_http_wake_pending, true);
            g_http_wake_host = other;
            wake_host = other;
        } else {
            atomic_store(&g_http_wake_pending, false);
            g_http_wake_host = 0uLL;
        }
    }
    pthread_mutex_unlock(&g_http_mu);

    sb_img_free_list(drop_img);
    if (join_img) {
        (void)pthread_join(img_th, NULL);
        pthread_mutex_lock(&g_http_mu);
        g_img_thread_started = false;
        g_img_stopping = false;
        pthread_mutex_unlock(&g_http_mu);
    }
    sb_http_notify_host(wake_host);
}

uint64_t switchblade_mac_http_send(
    uint64_t host,
    uint64_t req_id,
    const uint8_t *spec,
    uint64_t spec_len,
    const uint8_t *body,
    uint64_t body_len
) {
    if (host == 0uLL || req_id == 0uLL || gui2_linux_shell_is_headless(host)) return 0uLL;
    if (body_len > 0uLL && (!body || body_len > SB_HTTP_MAX_REQ_BODY)) return 0uLL;

    SbHttpJob *j = (SbHttpJob *)calloc(1u, sizeof(SbHttpJob));
    if (!j) return 0uLL;
    j->host = host;
    j->req_id = req_id;
    j->slot_idx = -1;

    if (!sb_http_parse_spec(spec, spec_len, j)) {
        sb_http_job_free(j);
        return 0uLL;
    }
    if (body_len > 0uLL) {
        j->body = (uint8_t *)malloc((size_t)body_len);
        if (!j->body) {
            sb_http_job_free(j);
            return 0uLL;
        }
        memcpy(j->body, body, (size_t)body_len);
        j->body_len = (size_t)body_len;
    }

    pthread_mutex_lock(&g_http_mu);
    int free_idx = -1;
    for (int i = 0; i < SB_HTTP_MAX_INFLIGHT; i++) {
        if (g_http_slots[i].active) {
            if (g_http_slots[i].host == host && g_http_slots[i].req_id == req_id) {
                pthread_mutex_unlock(&g_http_mu);
                sb_http_job_free(j);
                return 0uLL;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }
    if (free_idx < 0 || sb_img_req_active_locked(host, req_id)) {
        pthread_mutex_unlock(&g_http_mu);
        sb_http_job_free(j);
        return 0uLL;
    }
    g_http_slots[free_idx].active = true;
    atomic_store(&g_http_slots[free_idx].cancelled, false);
    g_http_slots[free_idx].host = host;
    g_http_slots[free_idx].req_id = req_id;
    g_http_slots[free_idx].child_pid = 0;
    j->slot_idx = free_idx;
    pthread_mutex_unlock(&g_http_mu);

    pthread_t th;
    if (pthread_create(&th, NULL, sb_http_worker, j) != 0) {
        pthread_mutex_lock(&g_http_mu);
        g_http_slots[free_idx].active = false;
        pthread_mutex_unlock(&g_http_mu);
        sb_http_job_free(j);
        return 0uLL;
    }
    pthread_detach(th);
    return 1uLL;
}

uint64_t switchblade_mac_http_cancel(uint64_t host, uint64_t req_id) {
    if (host == 0uLL || req_id == 0uLL || gui2_linux_shell_is_headless(host)) return 0uLL;
    bool found = false;
    SbImgJob *drop_img = NULL;

    pthread_mutex_lock(&g_http_mu);
    for (int i = 0; i < SB_HTTP_MAX_INFLIGHT; i++) {
        if (g_http_slots[i].active && g_http_slots[i].host == host && g_http_slots[i].req_id == req_id) {
            atomic_store(&g_http_slots[i].cancelled, true);
            if (g_http_slots[i].child_pid > 0) (void)kill(g_http_slots[i].child_pid, SIGKILL);
            found = true;
            break;
        }
    }
    if (!found && sb_img_cancel_locked(host, req_id, &drop_img) > 0u) {
        found = true;
    }
    if (sb_http_drop_frames_locked(host, req_id) > 0u) {
        found = true;
    }
    pthread_mutex_unlock(&g_http_mu);

    sb_img_free_list(drop_img);
    return found ? 1uLL : 0uLL;
}

uint64_t switchblade_mac_http_drain(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (host == 0uLL || gui2_linux_shell_is_headless(host)) return 0uLL;
    uint64_t wake_host = 0uLL;
    uint64_t ret = 0uLL;
    SbHttpFrame *popped = NULL;

    pthread_mutex_lock(&g_http_mu);
    bool was_pending = atomic_exchange(&g_http_wake_pending, false);
    uint64_t prev_wake_host = g_http_wake_host;
    g_http_wake_host = 0uLL;

    SbHttpFrame *prev = NULL;
    SbHttpFrame *cur = g_http_q_head;
    while (cur && cur->host != host) {
        prev = cur;
        cur = cur->next;
    }
    if (cur) {
        uint64_t needed = (uint64_t)cur->total_len;
        ret = needed;
        if (buf && cap >= needed) {
            if (prev) prev->next = cur->next;
            else g_http_q_head = cur->next;
            if (g_http_q_tail == cur) g_http_q_tail = prev;
            g_http_q_count--;
            g_http_q_bytes -= cur->total_len;
            popped = cur;
        }
    }

    uint64_t other = sb_http_find_other_host_locked(host);
    if (other != 0uLL) {
        atomic_store(&g_http_wake_pending, true);
        g_http_wake_host = other;
        if (!was_pending || prev_wake_host != other) {
            wake_host = other;
        }
    }
    pthread_mutex_unlock(&g_http_mu);

    if (popped) {
        memcpy(buf, popped->data, popped->total_len);
        free(popped);
    }
    sb_http_notify_host(wake_host);
    return ret;
}

uint64_t switchblade_mac_image_to_png(
    uint64_t host,
    uint64_t req_id,
    const uint8_t *data,
    uint64_t data_len,
    uint64_t max_w,
    uint64_t max_h,
    const uint8_t *dest_path,
    uint64_t dest_len
) {
    if (host == 0uLL || req_id == 0uLL || gui2_linux_shell_is_headless(host)) return 0uLL;
    if (!data || data_len < 33uLL || data_len > SB_HTTP_IMG_MAX_IN) return 0uLL;
    if (!dest_path || dest_len == 0uLL || dest_len >= 1024uLL) return 0uLL;
    if (memchr(dest_path, '\0', (size_t)dest_len) != NULL) return 0uLL;

    SbImgJob *job = (SbImgJob *)calloc(1u, sizeof(SbImgJob));
    uint8_t *copy = (uint8_t *)malloc((size_t)data_len);
    if (!job || !copy) {
        free(copy);
        free(job);
        return 0uLL;
    }
    memcpy(copy, data, (size_t)data_len);
    job->host = host;
    job->req_id = req_id;
    job->max_w = max_w;
    job->max_h = max_h;
    job->data = copy;
    job->data_len = (size_t)data_len;
    memcpy(job->dest, dest_path, (size_t)dest_len);
    job->dest[dest_len] = '\0';

    pthread_mutex_lock(&g_http_mu);
    if (g_img_stopping || g_img_inflight >= SB_IMG_MAX_INFLIGHT || sb_http_req_active_locked(host, req_id)) {
        pthread_mutex_unlock(&g_http_mu);
        free(copy);
        free(job);
        return 0uLL;
    }
    if (!g_img_thread_started) {
        if (pthread_create(&g_img_thread, NULL, sb_img_worker, NULL) != 0) {
            pthread_mutex_unlock(&g_http_mu);
            free(copy);
            free(job);
            return 0uLL;
        }
        g_img_thread_started = true;
    }
    if (g_img_tail) g_img_tail->next = job;
    else g_img_head = job;
    g_img_tail = job;
    g_img_inflight++;
    pthread_cond_signal(&g_img_cv);
    pthread_mutex_unlock(&g_http_mu);
    return 1uLL;
}
