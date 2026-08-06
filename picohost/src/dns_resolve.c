/*
 * dns_resolve.c — bounded, single-shot UDP DNS A/AAAA client.
 *
 * See include/dns_resolve.h. Builds a minimal standard DNS query by
 * hand (no resolver library, no /etc/resolv.conf) and parses just
 * enough of the reply to pull the first A or AAAA record's address
 * out of the answer section, including simple compression-pointer
 * following (bounded so a hostile/broken reply can't spin us).
 */
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include "dns_resolve.h"

#define DNS_QUERY_MAX     300   /* header(12) + encoded name(<=255+2) + qtype/qclass(4) */
#define DNS_REPLY_MAX      512  /* classic (non-EDNS) UDP DNS reply ceiling */
#define DNS_TYPE_A         1u
#define DNS_TYPE_AAAA      28u
#define DNS_CLASS_IN       1u
#define DNS_MAX_POINTER_HOPS 32
#define DNS_MAX_RR         64   /* bound how many answer RRs we'll walk */

static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xff);
}
static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

/* Encodes `name` (dotted labels, no trailing dot) into DNS wire format
 * at buf[off..]. Returns the new offset, or -1 if it would overflow
 * `cap` or a label exceeds 63 bytes. */
static int encode_qname(const char *name, uint8_t *buf, size_t cap, size_t off) {
    size_t n = strlen(name);
    if (n == 0 || n > 253) return -1;
    size_t label_start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || name[i] == '.') {
            size_t label_len = i - label_start;
            if (label_len == 0 || label_len > 63) return -1;
            if (off + 1 + label_len > cap) return -1;
            buf[off++] = (uint8_t)label_len;
            memcpy(buf + off, name + label_start, label_len);
            off += label_len;
            label_start = i + 1;
        }
    }
    if (off + 1 > cap) return -1;
    buf[off++] = 0; /* root */
    return (int)off;
}

/* Skips one DNS name (following at most one compression pointer chain,
 * bounded) starting at buf[off], returning the offset immediately
 * after the name, or -1 on malformed/overflowing input. */
static int skip_name(const uint8_t *buf, size_t len, size_t off) {
    int hops = 0;
    bool first = true;
    size_t start_off = off;
    for (;;) {
        if (off >= len) return -1;
        uint8_t b = buf[off];
        if ((b & 0xC0) == 0xC0) {
            if (off + 1 >= len) return -1;
            if (++hops > DNS_MAX_POINTER_HOPS) return -1;
            size_t ptr = (size_t)((b & 0x3F) << 8) | buf[off + 1];
            if (ptr >= len) return -1;
            if (first) { start_off = off + 2; first = false; }
            off = ptr;
            continue;
        }
        if (b & 0xC0) return -1; /* reserved label bits */
        if (b == 0) {
            off += 1;
            break;
        }
        off += 1 + b;
        if (off > len) return -1;
    }
    return first ? (int)off : (int)start_off;
}

static int send_query(int fd, const char *name, uint16_t qtype, uint16_t txid) {
    uint8_t pkt[DNS_QUERY_MAX];
    wr16(pkt + 0, txid);
    wr16(pkt + 2, 0x0000); /* standard query, no recursion needed for an authoritative resolver */
    wr16(pkt + 4, 1);      /* QDCOUNT */
    wr16(pkt + 6, 0);
    wr16(pkt + 8, 0);
    wr16(pkt + 10, 0);
    int off = encode_qname(name, pkt, sizeof pkt, 12);
    if (off < 0) { errno = EINVAL; return -1; }
    if ((size_t)off + 4 > sizeof pkt) { errno = EINVAL; return -1; }
    wr16(pkt + off, qtype); off += 2;
    wr16(pkt + off, DNS_CLASS_IN); off += 2;
    ssize_t sent = send(fd, pkt, (size_t)off, 0);
    if (sent < 0) return -1;
    if ((size_t)sent != (size_t)off) { errno = EIO; return -1; }
    return 0;
}

/* One bounded query/reply round trip for a single qtype. Returns 0 on
 * a well-formed reply (check *out_found), -1 on transport/timeout. */
static int query_once(int fd, const char *name, uint16_t qtype,
                      char out_address[PICOHOST_DNS_RESOLVE_ADDR_MAX + 1],
                      bool *out_found) {
    *out_found = false;
    uint16_t txid = (uint16_t)(getpid() ^ (uint16_t)(uintptr_t)name ^ qtype);
    if (send_query(fd, name, qtype, txid) != 0) return -1;

    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int polled;
    do {
        polled = poll(&pfd, 1, PICOHOST_DNS_RESOLVE_TIMEOUT_MS);
    } while (polled < 0 && errno == EINTR);
    if (polled <= 0) {
        if (polled == 0) errno = ETIMEDOUT;
        return -1;
    }

    uint8_t reply[DNS_REPLY_MAX];
    ssize_t got;
    do {
        got = recv(fd, reply, sizeof reply, 0);
    } while (got < 0 && errno == EINTR);
    if (got < 12) { errno = EPROTO; return -1; }

    if (rd16(reply) != txid) { errno = EPROTO; return -1; }
    uint16_t flags = rd16(reply + 2);
    if (!(flags & 0x8000u)) { errno = EPROTO; return -1; } /* not a response */
    uint16_t rcode = flags & 0x000Fu;
    uint16_t qdcount = rd16(reply + 4);
    uint16_t ancount = rd16(reply + 6);
    if (qdcount != 1) { errno = EPROTO; return -1; }

    size_t off = 12;
    int qend = skip_name(reply, (size_t)got, off);
    if (qend < 0 || (size_t)qend + 4 > (size_t)got) { errno = EPROTO; return -1; }
    off = (size_t)qend + 4; /* skip QTYPE + QCLASS */

    if (rcode == 3 /* NXDOMAIN */ || ancount == 0) return 0; /* found=false, no error */
    if (ancount > DNS_MAX_RR) ancount = DNS_MAX_RR;

    for (uint16_t i = 0; i < ancount; i++) {
        int nend = skip_name(reply, (size_t)got, off);
        if (nend < 0 || (size_t)nend + 10 > (size_t)got) { errno = EPROTO; return -1; }
        off = (size_t)nend;
        uint16_t rtype = rd16(reply + off);
        uint16_t rclass = rd16(reply + off + 2);
        (void)rd32(reply + off + 4); /* TTL, unused */
        uint16_t rdlen = rd16(reply + off + 8);
        off += 10;
        if (off + rdlen > (size_t)got) { errno = EPROTO; return -1; }

        if (rclass == DNS_CLASS_IN && rtype == DNS_TYPE_A && rdlen == 4) {
            if (!inet_ntop(AF_INET, reply + off, out_address,
                           PICOHOST_DNS_RESOLVE_ADDR_MAX + 1)) {
                errno = EPROTO; return -1;
            }
            *out_found = true;
            return 0;
        }
        if (rclass == DNS_CLASS_IN && rtype == DNS_TYPE_AAAA && rdlen == 16) {
            if (!inet_ntop(AF_INET6, reply + off, out_address,
                           PICOHOST_DNS_RESOLVE_ADDR_MAX + 1)) {
                errno = EPROTO; return -1;
            }
            *out_found = true;
            return 0;
        }
        off += rdlen;
    }
    return 0; /* answers present but none we understand — treat as not found */
}

int picohost_dns_resolve_a(const char *resolver_addr, uint16_t resolver_port,
                          const char *name,
                          char out_address[PICOHOST_DNS_RESOLVE_ADDR_MAX + 1],
                          bool *out_found) {
    if (out_found) *out_found = false;
    if (!resolver_addr || !name || !out_address || !out_found || resolver_port == 0) {
        errno = EINVAL;
        return -1;
    }

    struct sockaddr_storage ss;
    socklen_t sslen;
    struct sockaddr_in sin;
    struct sockaddr_in6 sin6;
    memset(&sin, 0, sizeof sin);
    memset(&sin6, 0, sizeof sin6);
    if (inet_pton(AF_INET, resolver_addr, &sin.sin_addr) == 1) {
        sin.sin_family = AF_INET;
        sin.sin_port = htons(resolver_port);
        memcpy(&ss, &sin, sizeof sin);
        sslen = sizeof sin;
    } else if (inet_pton(AF_INET6, resolver_addr, &sin6.sin6_addr) == 1) {
        sin6.sin6_family = AF_INET6;
        sin6.sin6_port = htons(resolver_port);
        memcpy(&ss, &sin6, sizeof sin6);
        sslen = sizeof sin6;
    } else {
        errno = EINVAL;
        return -1;
    }

    int fd = socket(ss.ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&ss, sslen) != 0) {
        int err = errno; close(fd); errno = err; return -1;
    }

    bool found = false;
    int rc = query_once(fd, name, DNS_TYPE_A, out_address, &found);
    if (rc == 0 && !found) {
        rc = query_once(fd, name, DNS_TYPE_AAAA, out_address, &found);
    }
    close(fd);
    if (rc != 0) return -1;
    *out_found = found;
    return 0;
}
