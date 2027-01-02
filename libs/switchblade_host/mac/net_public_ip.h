// Pure C11 public-IP classification and DNS pre-connect guard shared by macOS (http_mac.m)
// and Linux (os_linux_http_parse.c). No Foundation, AppKit, or Objective-C dependencies.
#pragma once

#if !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE) && !defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L
#endif

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>

// True when IPv4 octets are globally routable (rejects 0/8, 10/8, 100.64/10 CGNAT, 127/8 loopback,
// 169.254/16 link-local, 172.16/12, 192.0.0/24 IETF protocol, 192.0.2/24, 192.88.99/24 6to4 relay,
// 192.168/16, 198.18/15 benchmark, 198.51.100/24, 203.0.113/24, 224/4 multicast, 240/4 reserved).
static inline bool sb_ipv4_is_public(const uint8_t ip[4]) {
    if (!ip) return false;
    uint32_t a = ip[0];
    uint32_t b = ip[1];
    uint32_t c = ip[2];
    if (a == 0u || a == 10u || a == 127u || a >= 224u) return false;
    if (a == 100u && (b & 0xC0u) == 64u) return false;
    if (a == 169u && b == 254u) return false;
    if (a == 172u && b >= 16u && b <= 31u) return false;
    if (a == 192u && b == 0u && (c == 0u || c == 2u)) return false;
    if (a == 192u && b == 88u && c == 99u) return false;
    if (a == 192u && b == 168u) return false;
    if (a == 198u && (b == 18u || b == 19u)) return false;
    if (a == 198u && b == 51u && c == 100u) return false;
    if (a == 203u && b == 0u && c == 113u) return false;
    return true;
}

// True when IPv6 octets are globally routable. Matches link_preview_common.h:
// unwraps ::ffff:0:0/96 (IPv4-mapped) and 64:ff9b::/96 (well-known NAT64) to sb_ipv4_is_public,
// rejects 64:ff9b:1::/48 (local-use NAT64) and remaining 0000::/8 (::, ::1, IPv4-compatible ::/96),
// 0100::/16 (discard-only 100::/64), 2002::/16 (6to4), 2001:0000::/32 (Teredo), 2001:0002::/48
// (benchmarking), 2001:20::/28 (ORCHIDv2), 2001:db8::/32 (documentation), fc00::/7 (ULA),
// fe80::/10 (link-local), and ff00::/8 (multicast).
static inline bool sb_ipv6_is_public(const uint8_t ip[16]) {
    if (!ip) return false;
    bool v4m = true;
    for (int i = 0; i < 10; i++) {
        if (ip[i] != 0u) { v4m = false; break; }
    }
    if (v4m && ip[10] == 0xFFu && ip[11] == 0xFFu) {
        return sb_ipv4_is_public(ip + 12);
    }
    if (ip[0] == 0x00u && ip[1] == 0x64u && ip[2] == 0xFFu && ip[3] == 0x9Bu) {
        for (int i = 4; i < 12; i++) {
            if (ip[i] != 0u) return false;
        }
        return sb_ipv4_is_public(ip + 12);
    }
    if (ip[0] == 0x00u) return false;
    if (ip[0] == 0x20u && ip[1] == 0x02u) return false;
    if (ip[0] == 0x20u && ip[1] == 0x01u) {
        if (ip[2] == 0x00u && ip[3] == 0x00u) return false;
        if (ip[2] == 0x00u && ip[3] == 0x02u && ip[4] == 0x00u && ip[5] == 0x00u) return false;
        if (ip[2] == 0x00u && (ip[3] & 0xF0u) == 0x20u) return false;
        if (ip[2] == 0x0Du && ip[3] == 0xB8u) return false;
    }
    if ((ip[0] & 0xFEu) == 0xFCu) return false;
    if (ip[0] == 0xFEu && (ip[1] & 0xC0u) == 0x80u) return false;
    if (ip[0] == 0xFFu) return false;
    if (ip[0] == 0x01u && ip[1] == 0x00u) return false;
    return true;
}

// Parse an IPv4 or IPv6 literal (optional surrounding `[...]`) and verify it is globally routable.
// Any `%scope` zone suffix fails closed (zone-scoped literals are never treated as public).
static inline bool sb_ip_str_is_public(const char *s) {
    if (!s || !s[0] || strchr(s, '%') != NULL) return false;
    char clean[INET6_ADDRSTRLEN + 4];
    size_t n = strlen(s);
    if (n >= 2u && s[0] == '[' && s[n - 1u] == ']') {
        s++;
        n -= 2u;
    }
    if (n == 0u || n >= sizeof(clean)) return false;
    memcpy(clean, s, n);
    clean[n] = '\0';
    struct in_addr a4;
    if (inet_pton(AF_INET, clean, &a4) == 1) {
        uint8_t ip4[4];
        memcpy(ip4, &a4.s_addr, 4u);
        return sb_ipv4_is_public(ip4);
    }
    struct in6_addr a6;
    if (inet_pton(AF_INET6, clean, &a6) == 1) {
        return sb_ipv6_is_public(a6.s6_addr);
    }
    return false;
}

// Resolve `host` via getaddrinfo (AF_UNSPEC / SOCK_STREAM), require at least one A/AAAA record,
// and verify every single returned address is globally routable. Copies the first public IP string
// into `first_ip_out` when provided.
static inline bool sb_host_all_ips_public(const char *host, char *first_ip_out, size_t first_ip_cap) {
    if (first_ip_out && first_ip_cap > 0u) first_ip_out[0] = '\0';
    if (!host || !host[0] || strchr(host, '%') != NULL) return false;
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return false;
    bool any = false;
    bool all_ok = true;
    char picked[INET6_ADDRSTRLEN];
    picked[0] = '\0';
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        if (ai->ai_family == AF_INET) {
            const struct sockaddr_in *s4 = (const struct sockaddr_in *)(const void *)ai->ai_addr;
            uint8_t ip4[4];
            memcpy(ip4, &s4->sin_addr.s_addr, 4u);
            any = true;
            if (!sb_ipv4_is_public(ip4)) { all_ok = false; break; }
            if (!picked[0]) {
                (void)inet_ntop(AF_INET, &s4->sin_addr, picked, (socklen_t)sizeof(picked));
            }
        } else if (ai->ai_family == AF_INET6) {
            const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)(const void *)ai->ai_addr;
            any = true;
            if (!sb_ipv6_is_public(s6->sin6_addr.s6_addr)) { all_ok = false; break; }
            if (!picked[0]) {
                (void)inet_ntop(AF_INET6, &s6->sin6_addr, picked, (socklen_t)sizeof(picked));
            }
        }
    }
    freeaddrinfo(res);
    if (!any || !all_ok || !picked[0]) return false;
    if (first_ip_out && first_ip_cap > 0u) {
        size_t n = strlen(picked);
        if (n >= first_ip_cap) n = first_ip_cap - 1u;
        memcpy(first_ip_out, picked, n);
        first_ip_out[n] = '\0';
    }
    return true;
}
