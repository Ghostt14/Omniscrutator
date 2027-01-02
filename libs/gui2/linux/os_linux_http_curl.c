// Linux HTTP single-hop curl subprocess execution, pipe wiring, and poll/stream loop.
#define _GNU_SOURCE
#include "os_linux_http.h"

static const char *sb_http_curl_err_code(int exit_code) {
    switch (exit_code) {
        case 1:   return "unsupported_protocol";
        case 6:   return "dns_error";
        case 7:   return "network_error";
        case 28:  return "timeout";
        case 47:  return "too_many_redirects";
        case 127: return "no_curl";
        case 35: case 51: case 53: case 54: case 58: case 59:
        case 60: case 66: case 77: case 80: case 82: case 83:
        case 90: case 91:
            return "tls_error";
        default:
            return "network_error";
    }
}

static int sb_http_child_move_above_3(int fd) {
    if (fd < 0 || fd > 3) return fd;
    int moved = fcntl(fd, F_DUPFD_CLOEXEC, 4);
    if (moved < 0) _exit(127);
    close(fd);
    return moved;
}

static void sb_http_close_fd(int *fd) {
    if (fd && *fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

static void sb_http_format_sec(char *out, size_t cap, uint64_t ms) {
    if (ms == 0uLL) ms = 1uLL;
    snprintf(out, cap, "%llu.%03llu", (unsigned long long)(ms / 1000uLL), (unsigned long long)(ms % 1000uLL));
}

static void sb_http_drain_write_fd(int *fd, const uint8_t *buf, size_t len, size_t *off) {
    while (*fd >= 0 && *off < len) {
        size_t rem = len - *off;
        ssize_t w = write(*fd, buf + *off, rem > 16384u ? 16384u : rem);
        if (w > 0) {
            *off += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        } else {
            sb_http_close_fd(fd);
            return;
        }
    }
    if (*off >= len) sb_http_close_fd(fd);
}

SbHttpHopResult sb_http_run_hop(SbHttpJob *j, const char *resolve_arg, uint64_t deadline_ns, uint16_t *redir_status_out) {
    bool is_stream = (j->flags & SWITCHBLADE_HTTP_STREAM) != 0uLL;
    bool no_redirect = (j->flags & SWITCHBLADE_HTTP_NO_REDIRECT) != 0uLL;
    bool stop_head = !is_stream && (j->flags & SWITCHBLADE_HTTP_STOP_HEAD) != 0uLL;
    bool public_only = (j->flags & SWITCHBLADE_HTTP_PUBLIC_ONLY) != 0uLL;
    bool retain_metrics = (j->flags & SWITCHBLADE_HTTP_RETAIN_METRICS) != 0uLL;
    bool is_head = (strcmp(j->method, "HEAD") == 0);
    bool has_body = !is_head && j->body != NULL && j->body_len > 0u;
    bool want_remote_ip = !public_only && retain_metrics;

    size_t cfg_len = 0u;
    char *cfg_buf = sb_http_build_curl_cfg(j, has_body, &cfg_len);
    if (!cfg_buf) {
        sb_http_push_err(j, "oom");
        return SB_HOP_DONE;
    }

    char conn_to[32] = "15.000";
    char max_to[32] = {0};
    if (!is_stream && deadline_ns > 0uLL) {
        uint64_t now = os_lin_mono_ns();
        if (now >= deadline_ns) {
            sb_http_memzero(cfg_buf, cfg_len);
            free(cfg_buf);
            sb_http_push_err(j, "timeout");
            return SB_HOP_DONE;
        }
        uint64_t rem_ms = (deadline_ns - now + 999999uLL) / 1000000uLL;
        sb_http_format_sec(max_to, sizeof(max_to), rem_ms);
        sb_http_format_sec(conn_to, sizeof(conn_to), rem_ms < 10000uLL ? rem_ms : 10000uLL);
    } else if (is_stream && j->timeout_ms > 0uLL && j->timeout_ms < 15000uLL) {
        sb_http_format_sec(conn_to, sizeof(conn_to), j->timeout_ms);
    }

    int out_pfd[2] = { -1, -1 };
    int cfg_pfd[2] = { -1, -1 };
    int in_pfd[2] = { -1, -1 };
    int err_pfd[2] = { -1, -1 };
    if (pipe2(out_pfd, O_CLOEXEC) != 0 || pipe2(cfg_pfd, O_CLOEXEC) != 0 ||
        (has_body && pipe2(in_pfd, O_CLOEXEC) != 0) ||
        (want_remote_ip && pipe2(err_pfd, O_CLOEXEC) != 0)) {
        sb_http_close_fd(&out_pfd[0]); sb_http_close_fd(&out_pfd[1]);
        sb_http_close_fd(&cfg_pfd[0]); sb_http_close_fd(&cfg_pfd[1]);
        sb_http_close_fd(&in_pfd[0]);  sb_http_close_fd(&in_pfd[1]);
        sb_http_close_fd(&err_pfd[0]); sb_http_close_fd(&err_pfd[1]);
        sb_http_memzero(cfg_buf, cfg_len);
        free(cfg_buf);
        sb_http_push_err(j, "internal");
        return SB_HOP_DONE;
    }

    char *argv[36];
    int ac = 0;
    argv[ac++] = (char *)"curl";
    argv[ac++] = (char *)"-q";
    argv[ac++] = (char *)"--silent";
    argv[ac++] = (char *)"--globoff";
    argv[ac++] = (char *)"--max-redirs";
    argv[ac++] = (char *)"0";
    argv[ac++] = (char *)"--proto";
    argv[ac++] = (char *)(public_only ? "=https" : "=http,https");
    argv[ac++] = (char *)"--proto-redir";
    argv[ac++] = (char *)(public_only ? "=https" : "=http,https");
    argv[ac++] = (char *)"--connect-timeout";
    argv[ac++] = conn_to;
    if (!is_stream && max_to[0]) {
        argv[ac++] = (char *)"--max-time";
        argv[ac++] = max_to;
    }
    if (is_stream || stop_head) {
        argv[ac++] = (char *)"--no-buffer";
    }
    if (public_only) {
        argv[ac++] = (char *)"--noproxy";
        argv[ac++] = (char *)"*";
        if (resolve_arg && resolve_arg[0]) {
            argv[ac++] = (char *)"--resolve";
            argv[ac++] = (char *)resolve_arg;
        }
    }
    // Strip proxy CONNECT response blocks (any 2xx reason phrase, e.g. "200 OK").
    argv[ac++] = (char *)"--suppress-connect-headers";
    if (is_head) {
        argv[ac++] = (char *)"--head";
    } else {
        argv[ac++] = (char *)"--include";
        if (strcmp(j->method, "GET") != 0 || has_body) {
            argv[ac++] = (char *)"-X";
            argv[ac++] = j->method;
        }
    }
    if (has_body) {
        argv[ac++] = (char *)"--data-binary";
        argv[ac++] = (char *)"@-";
    }
    if (want_remote_ip) {
        argv[ac++] = (char *)"--write-out";
        argv[ac++] = (char *)"%{stderr}%{remote_ip}";
    }
    argv[ac++] = (char *)"-K";
    argv[ac++] = (char *)"/proc/self/fd/3";
    argv[ac] = NULL;

    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        int c_in = sb_http_child_move_above_3(has_body ? in_pfd[0] : -1);
        int c_out = sb_http_child_move_above_3(out_pfd[1]);
        int c_err = sb_http_child_move_above_3(want_remote_ip ? err_pfd[1] : -1);
        int c_cfg = sb_http_child_move_above_3(cfg_pfd[0]);
        int dn = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (dn >= 0 && dn <= 3) dn = sb_http_child_move_above_3(dn);
        if (c_in >= 0) {
            if (dup2(c_in, STDIN_FILENO) < 0) _exit(127);
        } else {
            if (dn < 0 || dup2(dn, STDIN_FILENO) < 0) _exit(127);
        }
        if (dup2(c_out, STDOUT_FILENO) < 0) _exit(127);
        if (c_err >= 0) {
            if (dup2(c_err, STDERR_FILENO) < 0) _exit(127);
        } else {
            if (dn < 0 || dup2(dn, STDERR_FILENO) < 0) _exit(127);
        }
        if (dup2(c_cfg, 3) < 0) _exit(127);
        if (c_in >= 0) close(c_in);
        close(c_out);
        if (c_err >= 0) close(c_err);
        close(c_cfg);
        if (dn >= 0) close(dn);
        execvp("curl", argv);
        _exit(127);
    }

    sb_http_close_fd(&out_pfd[1]);
    sb_http_close_fd(&cfg_pfd[0]);
    sb_http_close_fd(&in_pfd[0]);
    sb_http_close_fd(&err_pfd[1]);

    if (pid < 0) {
        sb_http_close_fd(&out_pfd[0]);
        sb_http_close_fd(&cfg_pfd[1]);
        sb_http_close_fd(&in_pfd[1]);
        sb_http_close_fd(&err_pfd[0]);
        sb_http_memzero(cfg_buf, cfg_len);
        free(cfg_buf);
        sb_http_push_err(j, "spawn");
        return SB_HOP_DONE;
    }

    SbHttpSlot *slot = &g_http_slots[j->slot_idx];
    pthread_mutex_lock(&g_http_mu);
    bool pre_cancel = atomic_load(&slot->cancelled);
    if (!pre_cancel) slot->child_pid = pid;
    pthread_mutex_unlock(&g_http_mu);
    if (pre_cancel) {
        (void)kill(pid, SIGKILL);
        sb_http_close_fd(&out_pfd[0]);
        sb_http_close_fd(&cfg_pfd[1]);
        sb_http_close_fd(&in_pfd[1]);
        sb_http_close_fd(&err_pfd[0]);
        sb_http_memzero(cfg_buf, cfg_len);
        free(cfg_buf);
        int wst = -1;
        (void)os_lin_waitpid_nointr(pid, &wst, 0);
        return SB_HOP_CANCELLED;
    }

    int out_rfd = out_pfd[0];
    int cfg_wfd = cfg_pfd[1];
    int in_wfd = in_pfd[1];
    int err_rfd = err_pfd[0];
    (void)fcntl(out_rfd, F_SETFL, O_NONBLOCK);
    (void)fcntl(cfg_wfd, F_SETFL, O_NONBLOCK);
    if (in_wfd >= 0) (void)fcntl(in_wfd, F_SETFL, O_NONBLOCK);
    if (err_rfd >= 0) (void)fcntl(err_rfd, F_SETFL, O_NONBLOCK);

    size_t cfg_off = 0u, in_off = 0u, hdr_len = 0u, err_len = 0u;
    char err_buf[64] = {0};
    bool in_headers = true, got_headers = false, is_redir = false;
    bool truncated = false, bad_hdr = false, timed_out = false, oom = false, stop_early = false;
    uint16_t status = 0u;
    uint8_t *body_buf = NULL;
    size_t body_cap = 0u, body_got = 0u, stream_sent = 0u;

    while (!stop_early && (out_rfd >= 0 || err_rfd >= 0)) {
        if (atomic_load(&slot->cancelled)) {
            stop_early = true;
            break;
        }
        int pto = 1000;
        if (deadline_ns > 0uLL) {
            uint64_t now = os_lin_mono_ns();
            if (now >= deadline_ns) {
                timed_out = true;
                stop_early = true;
                break;
            }
            uint64_t rem_ms = (deadline_ns - now + 999999uLL) / 1000000uLL;
            pto = (rem_ms < 1000uLL) ? (int)rem_ms : 1000;
        }

        struct pollfd pfds[4];
        int map[4];
        nfds_t nf = 0u;
        if (cfg_wfd >= 0) { pfds[nf] = (struct pollfd){ .fd = cfg_wfd, .events = POLLOUT }; map[nf++] = 0; }
        if (in_wfd >= 0)  { pfds[nf] = (struct pollfd){ .fd = in_wfd,  .events = POLLOUT }; map[nf++] = 1; }
        if (out_rfd >= 0) { pfds[nf] = (struct pollfd){ .fd = out_rfd, .events = POLLIN };  map[nf++] = 2; }
        if (err_rfd >= 0) { pfds[nf] = (struct pollfd){ .fd = err_rfd, .events = POLLIN };  map[nf++] = 3; }

        int pr = poll(pfds, nf, pto);
        if (pr < 0) {
            if (errno == EINTR) continue;
            stop_early = true;
            break;
        }
        if (pr == 0) continue;

        for (nfds_t i = 0u; i < nf && !stop_early; i++) {
            short ev = pfds[i].revents;
            if (ev == 0) continue;
            int which = map[i];
            if (which == 0) {
                if (ev & (POLLERR | POLLHUP | POLLNVAL)) sb_http_close_fd(&cfg_wfd);
                else if (ev & POLLOUT) sb_http_drain_write_fd(&cfg_wfd, (const uint8_t *)cfg_buf, cfg_len, &cfg_off);
            } else if (which == 1) {
                if (ev & (POLLERR | POLLHUP | POLLNVAL)) sb_http_close_fd(&in_wfd);
                else if (ev & POLLOUT) sb_http_drain_write_fd(&in_wfd, j->body, j->body_len, &in_off);
            } else if (which == 3) {
                for (;;) {
                    char sink[64];
                    size_t want = (err_len + 1u < sizeof(err_buf)) ? (sizeof(err_buf) - 1u - err_len) : sizeof(sink);
                    ssize_t r = read(err_rfd, (err_len + 1u < sizeof(err_buf)) ? (err_buf + err_len) : sink, want);
                    if (r > 0) {
                        if (err_len + 1u < sizeof(err_buf)) {
                            err_len += (size_t)r;
                            err_buf[err_len] = '\0';
                        }
                    } else if (r < 0 && errno == EINTR) {
                        continue;
                    } else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    } else {
                        sb_http_close_fd(&err_rfd);
                        break;
                    }
                }
            } else if (which == 2) {
                for (;;) {
                    ssize_t r = read(out_rfd, j->io_tmp, sizeof(j->io_tmp));
                    if (r > 0) {
                        size_t nr = (size_t)r;
                        size_t pos = 0u;
                        while (in_headers && pos < nr && !stop_early) {
                            size_t scan_start = (hdr_len >= 3u) ? (hdr_len - 3u) : 0u;
                            size_t avail = SB_HTTP_MAX_HDR_BYTES - hdr_len;
                            if (avail == 0u) { bad_hdr = true; stop_early = true; break; }
                            size_t old_len = hdr_len;
                            size_t take = nr - pos;
                            if (take > avail) take = avail;
                            memcpy(j->hdr_buf + hdr_len, j->io_tmp + pos, take);
                            hdr_len += take;
                            size_t dlen = 0u;
                            size_t hend = sb_http_find_hdr_end(j->hdr_buf, scan_start, hdr_len, &dlen);
                            if (hend == SIZE_MAX) {
                                pos += take;
                                if (hdr_len >= SB_HTTP_MAX_HDR_BYTES) { bad_hdr = true; stop_early = true; }
                                break;
                            }
                            pos += (hend + dlen) - old_len;
                            SbHttpHdrInfo hi;
                            if (!sb_http_parse_hdr_block(j->hdr_buf, hend, j, &hi)) {
                                bad_hdr = true;
                                stop_early = true;
                                break;
                            }
                            hdr_len = 0u;
                            if ((hi.status >= 100u && hi.status <= 199u) || hi.is_connect_ok) {
                                continue;
                            }
                            status = hi.status;
                            got_headers = true;
                            in_headers = false;
                            bool redir_code = (status == 301u || status == 302u || status == 303u ||
                                               status == 307u || status == 308u);
                            if (!no_redirect && redir_code && hi.has_location) {
                                is_redir = true;
                                stop_early = true;
                                break;
                            }
                            if (is_stream) {
                                const char *peer_str = ((public_only || retain_metrics) && j->peers[0]) ? j->peers : NULL;
                                uint8_t hflags = peer_str ? 4u : 0u;
                                size_t mlen = sb_http_format_meta(
                                    j->meta_buf, sizeof(j->meta_buf),
                                    j->resp_location, j->resp_ctype, j->resp_etag, peer_str
                                );
                                if (!sb_http_push_frame(j, (uint8_t)'H', hflags, status,
                                                        (const uint8_t *)j->meta_buf, mlen, NULL, 0u)) {
                                    if (!atomic_load(&slot->cancelled)) oom = true;
                                    stop_early = true;
                                    break;
                                }
                            }
                        }
                        if (!in_headers && pos < nr && !stop_early) {
                            const uint8_t *bp = j->io_tmp + pos;
                            size_t bl = nr - pos;
                            if (is_stream) {
                                if (j->max_bytes_set) {
                                    if (stream_sent >= j->max_bytes) {
                                        truncated = true;
                                        stop_early = true;
                                        break;
                                    }
                                    if (bl > j->max_bytes - stream_sent) {
                                        bl = j->max_bytes - stream_sent;
                                        truncated = true;
                                    }
                                }
                                size_t off = 0u;
                                while (off < bl) {
                                    size_t cn = bl - off;
                                    if (cn > SB_HTTP_MAX_CHUNK) cn = SB_HTTP_MAX_CHUNK;
                                    if (!sb_http_push_frame(j, (uint8_t)'C', 0u, status, NULL, 0u,
                                                            bp + off, cn)) {
                                        if (!atomic_load(&slot->cancelled)) oom = true;
                                        stop_early = true;
                                        break;
                                    }
                                    off += cn;
                                }
                                stream_sent += bl;
                                if (truncated) stop_early = true;
                            } else if (!is_head) {
                                if (body_got >= j->max_bytes) {
                                    truncated = true;
                                    stop_early = true;
                                } else {
                                    size_t take = bl;
                                    if (take > j->max_bytes - body_got) {
                                        take = j->max_bytes - body_got;
                                        truncated = true;
                                    }
                                    if (body_got + take > body_cap) {
                                        size_t ncap = body_cap ? body_cap : 4096u;
                                        while (ncap < body_got + take) {
                                            ncap = (ncap > j->max_bytes / 2u) ? j->max_bytes : (ncap * 2u);
                                        }
                                        if (ncap > j->max_bytes) ncap = j->max_bytes;
                                        uint8_t *nb = (uint8_t *)realloc(body_buf, ncap);
                                        if (!nb) { oom = true; stop_early = true; break; }
                                        body_buf = nb;
                                        body_cap = ncap;
                                    }
                                    size_t prev_got = body_got;
                                    memcpy(body_buf + body_got, bp, take);
                                    body_got += take;
                                    if (stop_head) {
                                        size_t sfrom = (prev_got > 6u) ? (prev_got - 6u) : 0u;
                                        size_t hend_pos = sb_http_find_end_head(body_buf, sfrom, body_got);
                                        if (hend_pos > 0u) {
                                            body_got = hend_pos;
                                            truncated = true;
                                            stop_early = true;
                                        }
                                    }
                                    if (truncated) stop_early = true;
                                }
                            }
                        }
                    } else if (r < 0 && errno == EINTR) {
                        continue;
                    } else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    } else {
                        sb_http_close_fd(&out_rfd);
                        break;
                    }
                    if (stop_early) break;
                }
            }
        }
    }

    sb_http_close_fd(&out_rfd);
    sb_http_close_fd(&cfg_wfd);
    sb_http_close_fd(&in_wfd);
    sb_http_close_fd(&err_rfd);
    sb_http_memzero(cfg_buf, cfg_len);
    free(cfg_buf);

    pthread_mutex_lock(&g_http_mu);
    slot->child_pid = 0;
    bool need_kill = stop_early || timed_out || bad_hdr || oom || atomic_load(&slot->cancelled);
    pthread_mutex_unlock(&g_http_mu);
    if (need_kill) (void)kill(pid, SIGKILL);

    int wstatus = -1;
    pid_t wr = os_lin_waitpid_nointr(pid, &wstatus, 0);

    if (atomic_load(&slot->cancelled)) {
        free(body_buf);
        return SB_HOP_CANCELLED;
    }
    if (timed_out) {
        free(body_buf);
        sb_http_push_err(j, "timeout");
        return SB_HOP_DONE;
    }
    if (oom) {
        free(body_buf);
        sb_http_push_err(j, "oom");
        return SB_HOP_DONE;
    }
    if (bad_hdr) {
        free(body_buf);
        sb_http_push_err(j, "bad_response");
        return SB_HOP_DONE;
    }
    if (is_redir) {
        free(body_buf);
        *redir_status_out = status;
        return SB_HOP_REDIRECT;
    }

    bool exited_ok = (wr == pid) && WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0;
    if (want_remote_ip && err_len > 0u) {
        os_lin_trim_nl(err_buf);
        if (sb_http_ip_str_valid(err_buf)) {
            sb_http_append_peer(j->peers, sizeof(j->peers), err_buf);
        }
    }
    const char *peer_str = ((public_only || retain_metrics) && j->peers[0]) ? j->peers : NULL;

    if (got_headers && (truncated || exited_ok)) {
        uint8_t rf = (truncated ? 1u : 0u) | (peer_str ? 4u : 0u);
        if (is_stream) {
            size_t mlen = peer_str ? sb_http_format_meta(j->meta_buf, sizeof(j->meta_buf), NULL, NULL, NULL, peer_str) : 0u;
            (void)sb_http_push_frame(j, (uint8_t)'D', rf, status,
                                     mlen > 0u ? (const uint8_t *)j->meta_buf : NULL, mlen, NULL, 0u);
        } else {
            size_t mlen = sb_http_format_meta(
                j->meta_buf, sizeof(j->meta_buf),
                j->resp_location, j->resp_ctype, j->resp_etag, peer_str
            );
            (void)sb_http_push_frame(j, (uint8_t)'R', rf, status,
                                     mlen > 0u ? (const uint8_t *)j->meta_buf : NULL, mlen,
                                     body_buf, body_got);
        }
    } else if (wr == pid && WIFEXITED(wstatus)) {
        sb_http_push_err(j, sb_http_curl_err_code(WEXITSTATUS(wstatus)));
    } else {
        sb_http_push_err(j, "network_error");
    }

    free(body_buf);
    return SB_HOP_DONE;
}
