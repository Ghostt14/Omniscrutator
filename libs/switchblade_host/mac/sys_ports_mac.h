// Cached per-PID listening TCP port lookup for sys_mac.m (libproc, no shell forks).
#pragma once
#include <arpa/inet.h>
#include <libproc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc_info.h>

#define PROC_PORT_CACHE_CAP 2048u
#define PROC_PORTS_PER_PID 32u

typedef struct {
    pid_t    pid;
    uint64_t start_sec;
    uint64_t cached_ns;
    uint16_t ports[PROC_PORTS_PER_PID];
    uint8_t  count;
    bool     used;
} ProcPortCache;

static ProcPortCache g_port_cache[PROC_PORT_CACHE_CAP];

static void proc_ports_insert(uint16_t *ports, uint8_t *count, uint16_t port) {
    if (port == 0) return;
    uint8_t n = *count;
    uint8_t pos = 0;
    while (pos < n && ports[pos] < port) pos++;
    if (pos < n && ports[pos] == port) return;
    if (pos >= PROC_PORTS_PER_PID) return;
    if (n < PROC_PORTS_PER_PID) n++;
    for (uint8_t i = (uint8_t)(n - 1u); i > pos; i--) ports[i] = ports[i - 1u];
    ports[pos] = port;
    *count = n;
}

static void proc_ports_format(const uint16_t *ports, uint8_t count, char *out, size_t out_sz) {
    if (out_sz == 0) return;
    if (count == 0) {
        snprintf(out, out_sz, "0");
        return;
    }
    size_t off = 0;
    for (uint8_t i = 0; i < count && off + 1u < out_sz; i++) {
        int w = snprintf(out + off, out_sz - off, i == 0 ? "%u" : ",%u", (unsigned)ports[i]);
        if (w <= 0 || off + (size_t)w >= out_sz) {
            out[off] = '\0';
            break;
        }
        off += (size_t)w;
    }
}

static void find_listening_tcp_ports(pid_t pid, uint64_t start_sec, uint64_t now_ns,
                                     char *out, size_t out_sz) {
    uint32_t slot = ((uint32_t)pid * 2654435761u) & (PROC_PORT_CACHE_CAP - 1u);
    ProcPortCache *ce = &g_port_cache[slot];
    if (ce->used && ce->pid == pid && ce->start_sec == start_sec &&
        now_ns >= ce->cached_ns && (now_ns - ce->cached_ns) < 5000000000uLL) {
        proc_ports_format(ce->ports, ce->count, out, out_sz);
        return;
    }
    int buf_sz = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
    if (buf_sz <= 0 || buf_sz > 256 * 1024) {
        proc_ports_format(NULL, 0, out, out_sz);
        return;
    }
    struct proc_fdinfo *fds = (struct proc_fdinfo *)malloc((size_t)buf_sz);
    if (!fds) {
        proc_ports_format(NULL, 0, out, out_sz);
        return;
    }
    int actual = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds, buf_sz);
    uint16_t found[PROC_PORTS_PER_PID];
    uint8_t found_n = 0;
    if (actual > 0) {
        int count = actual / (int)sizeof(struct proc_fdinfo);
        for (int i = 0; i < count; i++) {
            if (fds[i].proc_fdtype != PROX_FDTYPE_SOCKET) continue;
            struct socket_fdinfo si;
            int sr = proc_pidfdinfo(pid, fds[i].proc_fd, PROC_PIDFDSOCKETINFO, &si, (int)sizeof(si));
            if (sr != (int)sizeof(si)) continue;
            if (si.psi.soi_kind == SOCKINFO_TCP &&
                si.psi.soi_proto.pri_tcp.tcpsi_state == TSI_S_LISTEN) {
                uint16_t port = (uint16_t)ntohs((uint16_t)si.psi.soi_proto.pri_tcp.tcpsi_ini.insi_lport);
                proc_ports_insert(found, &found_n, port);
            }
        }
    }
    free(fds);
    ce->pid = pid;
    ce->start_sec = start_sec;
    ce->cached_ns = now_ns;
    ce->count = found_n;
    if (found_n > 0) memcpy(ce->ports, found, (size_t)found_n * sizeof(uint16_t));
    ce->used = true;
    proc_ports_format(found, found_n, out, out_sz);
}
