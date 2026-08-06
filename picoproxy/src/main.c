/*
 * picoproxy passthrough — SNI / HTTP-Host TCP forwarder.
 *
 * Listens on one or more TCP ports. For each accepted connection,
 * peeks the first up-to-PEEK_MAX bytes within PEEK_TIMEOUT_MS,
 * extracts a hostname (TLS SNI for ports flagged --tls, HTTP Host:
 * header otherwise), looks up the destination capsule in the
 * picowald-backed routing table, then splice()s bytes both ways.
 *
 * Routing table is built by reading capsule cards through picowald's
 * Unix-domain state API (libpicowal.a's picowal_client_*, same
 * pack/format picohost writes) — picoproxy never opens state.db
 * itself. Refreshed every REFRESH_MS, or on SIGHUP. Per-connection
 * lookups take a snapshot pointer via an rwlock; the refresher swaps
 * pointers under the write lock and frees the old table after a grace.
 *
 * Each listener is one accept thread. Each connection is handled
 * by a short-lived worker thread (POSIX detach). Splice loop uses
 * a pipe pair per direction for zero-copy.
 *
 * For v1: HTTP host:port routing assumes lowercase ASCII hosts,
 * and a single host: line in the first 16 KiB of the request.
 */

#include "picowald.h"
#include "picowal_client.h"
#include "capsule.h"
#include "node_identity.h"
#include "datagroup.h"
#include "placement.h"
#include "picohost.h"
#include "tls_offload.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define PEEK_MAX        16384
#define PEEK_TIMEOUT_MS 5000
#define SPLICE_CHUNK    65536
#define REFRESH_MS      2000
#define MAX_ROUTES      256
#define MAX_LISTENERS   8

#define PX_HTTP         0
#define PX_TLS          1
#define PX_TLS_OFFLOAD  2
#define PX_TCP          3
#define PX_UDP          4
#define PX_CONTROL      5

typedef struct {
    char     host[128];
    char     bind_host[64];     /* "" = any/route default */
    uint16_t bind_port;
    char     upstream_host[PLACEMENT_HOST_MAX + 1]; /* "" = 127.0.0.1 */
    uint16_t upstream_port;
    uint8_t  proto;              /* capsule proto */
} route_t;

typedef struct {
    route_t  routes[MAX_ROUTES];
    size_t   count;
    int      refcnt;
} route_table_t;

typedef struct {
    uint16_t port;
    int      kind;
    char     bind_host[64];      /* "" = 0.0.0.0 */
    char     control_sock[256];  /* only for PX_CONTROL */
} listener_t;

static picowal_client_t  *g_state;
static const char       *g_data_path;
static listener_t        g_listeners[MAX_LISTENERS];
static int               g_nlisteners;
static pthread_rwlock_t  g_table_lock = PTHREAD_RWLOCK_INITIALIZER;
static route_table_t    *g_active_table;
static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_reload;
static char g_node_id[PLACEMENT_NODE_MAX + 1];

static void on_signal(int s) {
    if (s == SIGHUP) g_reload = 1;
    else g_stop = 1;
}

static void logmsg(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof buf) n = sizeof buf - 1;
    fprintf(stderr, "[picoproxy] %.*s\n", n, buf);
}

/* ---------- routing table build from picowald cards ---------- */

static route_table_t *table_build(void) {
    route_table_t *t = calloc(1, sizeof *t);
    if (!t) return NULL;

    /* List cards in the capsules pack. picowald always answers with
     * its current view, so there is no reopen/reconnect dance here
     * (unlike the old in-process kv_file index, which had to be
     * rebuilt to see writes from other processes). */
    uint32_t ids[512];
    uint32_t n = 0;
    picowal_client_list(g_state, PICOHOST_PACK_CAPSULES, ids, 512, &n);

    for (uint32_t i = 0; i < n && t->count < MAX_ROUTES; i++) {
        uint8_t buf[2048];
        uint32_t len = 0;
        if (picowal_client_get(g_state, PICOHOST_PACK_CAPSULES, ids[i],
                               buf, sizeof buf, &len) != PICOWAL_API_OK) continue;
        capsule_t c;
        if (capsule_decode(buf, (size_t)len, &c) != 0) continue;
        if (!(c.flags & CAPSULE_FLAG_ENABLED)) continue;

        char upstream_host[PLACEMENT_HOST_MAX + 1] = {0};
        uint8_t placement_buf[4096];
        uint32_t placement_len = 0;
        picowal_api_status_t placement_status =
            picowal_client_get(g_state, PICOHOST_PACK_PLACEMENTS, ids[i],
                               placement_buf, sizeof placement_buf, &placement_len);
        if (placement_status == PICOWAL_API_OK) {
            placement_t placement;
            if (placement_decode(placement_buf, placement_len, &placement) != 0 ||
                strcmp(placement.capsule, c.name) != 0) {
                logmsg("invalid placement for capsule %s", c.name);
                continue;
            }
            const placement_target_t *target =
                placement_select_target(&placement, g_node_id);
            if (!target) continue;
            if (strcmp(target->node_id, g_node_id) != 0)
                strcpy(upstream_host, target->host);
        } else if (placement_status != PICOWAL_API_NOT_FOUND) {
            logmsg("placement read failed for capsule %s", c.name);
            continue;
        }

        /* Clustered picoweb (a committed data-group assignment exists):
         * a follower's local instance is read-only, so route ALL traffic
         * for this capsule to the CURRENT PRIMARY (writes must land there;
         * reads are served consistently too). On a primary change the
         * next refresh re-points here. Local primary => 127.0.0.1. */
        uint8_t dg_buf[512];
        uint32_t dg_len = 0;
        if (picowal_client_get(g_state, PICO_PACK_DATAGROUPS, ids[i],
                               dg_buf, sizeof dg_buf, &dg_len) == PICOWAL_API_OK) {
            datagroup_t dg;
            if (datagroup_decode(dg_buf, dg_len, &dg) == 0 &&
                strcmp(dg.group, c.name) == 0 &&
                (dg.flags & DATAGROUP_FLAG_ASSIGNED)) {
                if (strcmp(dg.primary_node, g_node_id) == 0)
                    upstream_host[0] = '\0';              /* primary is local */
                else {
                    size_t hl = strnlen(dg.primary_host, sizeof upstream_host - 1);
                    memcpy(upstream_host, dg.primary_host, hl);
                    upstream_host[hl] = '\0';
                }
            }
        }

        for (size_t L = 0; L < c.num_listeners && t->count < MAX_ROUTES; L++) {
            capsule_listener_t *ln = &c.listeners[L];
            route_t *r = &t->routes[t->count++];
            if (ln->proto == CAPSULE_PROTO_TCP || ln->proto == CAPSULE_PROTO_UDP) {
                size_t bl = strnlen(ln->host, sizeof r->bind_host - 1);
                memcpy(r->bind_host, ln->host, bl);
                r->bind_host[bl] = 0;
                r->bind_port = ln->bind_port ? ln->bind_port : ln->port;
            } else {
                if (ln->host[0] == 0) { t->count--; continue; } /* needs explicit hostname */
                size_t hl = strnlen(ln->host, sizeof r->host - 1);
                for (size_t k = 0; k < hl; k++) r->host[k] = (char)tolower((unsigned char)ln->host[k]);
                r->host[hl] = 0;
            }
            strcpy(r->upstream_host, upstream_host);
            r->upstream_port = ln->port;
            r->proto = ln->proto;
        }
    }

    t->refcnt = 1;
    return t;
}

static const route_t *route_lookup_l4(const route_table_t *t, int kind,
                                      const char *bind_host, uint16_t bind_port)
{
    if (!t) return NULL;
    uint8_t want = (kind == PX_UDP) ? CAPSULE_PROTO_UDP : CAPSULE_PROTO_TCP;
    for (size_t i = 0; i < t->count; i++) {
        const route_t *r = &t->routes[i];
        if (r->proto != want) continue;
        if (r->bind_port != bind_port) continue;
        if (r->bind_host[0] && bind_host && bind_host[0] &&
            strcmp(r->bind_host, bind_host) != 0) continue;
        return r;
    }
    return NULL;
}

static route_table_t *table_acquire(void) {
    pthread_rwlock_rdlock(&g_table_lock);
    route_table_t *t = g_active_table;
    if (t) __atomic_add_fetch(&t->refcnt, 1, __ATOMIC_ACQ_REL);
    pthread_rwlock_unlock(&g_table_lock);
    return t;
}
static void table_release(route_table_t *t) {
    if (!t) return;
    if (__atomic_sub_fetch(&t->refcnt, 1, __ATOMIC_ACQ_REL) == 0) free(t);
}
static void table_swap(route_table_t *fresh) {
    pthread_rwlock_wrlock(&g_table_lock);
    route_table_t *old = g_active_table;
    g_active_table = fresh;
    pthread_rwlock_unlock(&g_table_lock);
    table_release(old);
}

/* NB: the 4th arg's numeric values intentionally match the legacy
 * 0=http / 1=tls-passthrough / 2=tls-offload mapping. Callers now
 * pass `w.kind` which is one of the PX_* constants — only PX_HTTP=0,
 * PX_TLS=1, PX_TLS_OFFLOAD=2 reach this function (PX_TCP/PX_UDP are
 * handled by route_lookup_l4, PX_CONTROL doesn't route at all). Keep
 * the PX_HTTP/TLS/TLS_OFFLOAD numeric values stable or this breaks. */
static const route_t *route_lookup(const route_table_t *t,
                                   const char *host, uint16_t port, int tls)
{
    if (!t || !host) return NULL;
    char lo[128];
    size_t hl = strnlen(host, sizeof lo - 1);
    for (size_t i = 0; i < hl; i++) lo[i] = (char)tolower((unsigned char)host[i]);
    lo[hl] = 0;

    /* tls==2 is offload: the routing table entry is the capsule's
     * *internal* listener (http upstream, the capsule serves plaintext
     * on 127.0.0.1:<port>). Operators mark that listener with
     * proto=https-offload so picoproxy terminates TLS and forwards
     * plaintext. proto==0 (http) is also acceptable for offload — we
     * accept either to keep config simple. */
    uint8_t want_proto = (tls == 1) ? 1 : 0;
    int accept_offload = (tls == 2);
    for (size_t i = 0; i < t->count; i++) {
        const route_t *r = &t->routes[i];
        if (accept_offload) {
            if (r->proto != 2 && r->proto != 0) continue;
        } else if (r->proto != want_proto) continue;
        (void)port;
        if (strcmp(r->host, lo) == 0) return r;
    }
    return NULL;
}

/* ---------- protocol peek ---------- */

/* Parse "Host: hostname[:port]" from the first PEEK_MAX HTTP bytes.
 * Returns 0 on success, -1 on incomplete, -2 on malformed. */
static int parse_http_host(const uint8_t *buf, size_t n, char *out, size_t outsz) {
    /* Need at least one request line and \r\n\r\n. */
    const uint8_t *end = memmem(buf, n, "\r\n\r\n", 4);
    if (!end) return -1;
    /* Scan for "\r\nHost:". */
    const uint8_t *p = buf;
    while (p < end) {
        const uint8_t *nl = memchr(p, '\n', (size_t)(end - p));
        if (!nl) break;
        const uint8_t *line = p;
        p = nl + 1;
        size_t llen = (size_t)(nl - line);
        if (llen && line[llen - 1] == '\r') llen--;
        if (llen < 5) continue;
        if (strncasecmp((const char *)line, "Host:", 5) != 0) continue;
        const uint8_t *v = line + 5;
        size_t vlen = llen - 5;
        while (vlen && (*v == ' ' || *v == '\t')) { v++; vlen--; }
        /* strip :port */
        const uint8_t *colon = memchr(v, ':', vlen);
        size_t hl = colon ? (size_t)(colon - v) : vlen;
        if (hl == 0 || hl >= outsz) return -2;
        memcpy(out, v, hl);
        out[hl] = 0;
        return 0;
    }
    return -2;
}

/* Minimal TLS ClientHello SNI extractor.
 * Returns 0 ok, -1 incomplete, -2 malformed/no SNI. */
static int parse_tls_sni(const uint8_t *buf, size_t n, char *out, size_t outsz) {
    if (n < 5) return -1;
    if (buf[0] != 0x16) return -2;              /* TLS handshake */
    size_t reclen = ((size_t)buf[3] << 8) | buf[4];
    if (n < 5 + reclen) return -1;
    const uint8_t *p = buf + 5, *e = buf + 5 + reclen;
    if (p + 4 > e) return -2;
    if (p[0] != 0x01) return -2;                /* ClientHello */
    size_t hslen = ((size_t)p[1] << 16) | ((size_t)p[2] << 8) | p[3];
    p += 4;
    if (p + hslen > e) return -2;
    e = p + hslen;
    if (p + 2 + 32 > e) return -2;
    p += 2 + 32;                                /* version + random */
    if (p + 1 > e) return -2;
    size_t sidlen = *p++;
    if (p + sidlen > e) return -2;
    p += sidlen;
    if (p + 2 > e) return -2;
    size_t cslen = ((size_t)p[0] << 8) | p[1]; p += 2;
    if (p + cslen > e) return -2;
    p += cslen;
    if (p + 1 > e) return -2;
    size_t cmlen = *p++;
    if (p + cmlen > e) return -2;
    p += cmlen;
    if (p + 2 > e) return -2;
    size_t extlen = ((size_t)p[0] << 8) | p[1]; p += 2;
    if (p + extlen > e) return -2;
    const uint8_t *ee = p + extlen;
    while (p + 4 <= ee) {
        uint16_t etype = ((uint16_t)p[0] << 8) | p[1];
        uint16_t elen  = ((uint16_t)p[2] << 8) | p[3];
        p += 4;
        if (p + elen > ee) return -2;
        if (etype == 0x0000) {                  /* server_name */
            if (elen < 5) return -2;
            const uint8_t *sp = p;
            sp += 2;                            /* list len */
            if (sp[0] != 0) return -2;          /* name type host_name */
            uint16_t nlen = ((uint16_t)sp[1] << 8) | sp[2];
            sp += 3;
            if (sp + nlen > p + elen) return -2;
            if (nlen == 0 || nlen >= outsz) return -2;
            memcpy(out, sp, nlen);
            out[nlen] = 0;
            return 0;
        }
        p += elen;
    }
    return -2;
}

/* Peek up to PEEK_MAX with a poll timeout. Returns bytes peeked. */
static ssize_t peek_with_timeout(int fd, uint8_t *buf, size_t cap, int (*ready)(const uint8_t *, size_t, char *, size_t), char *host, size_t hostsz) {
    size_t got = 0;
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
        int remaining = PEEK_TIMEOUT_MS - (int)elapsed;
        if (remaining <= 0) return -1;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, remaining);
        if (pr <= 0) return -1;
        ssize_t r = recv(fd, buf, cap, MSG_PEEK);
        if (r <= 0) return -1;
        got = (size_t)r;
        int s = ready(buf, got, host, hostsz);
        if (s == 0) return (ssize_t)got;
        if (s == -2) return -1;
        if (got == cap) return -1;              /* full buffer, still incomplete */
        /* loop and re-peek; recv will block briefly until more bytes arrive */
        usleep(2000);
    }
}

/* ---------- splice loop ---------- */

static int splice_one(int from, int to, int pipe_w, int pipe_r) {
    ssize_t n = splice(from, NULL, pipe_w, NULL, SPLICE_CHUNK, SPLICE_F_MOVE | SPLICE_F_NONBLOCK);
    if (n == 0) return 0;
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 1;
        return -1;
    }
    while (n > 0) {
        ssize_t w = splice(pipe_r, NULL, to, NULL, (size_t)n, SPLICE_F_MOVE);
        if (w <= 0) return -1;
        n -= w;
    }
    return 1;
}

static void shuttle(int c, int u) {
    int pcu[2], puc[2];
    if (pipe2(pcu, O_NONBLOCK) < 0) return;
    if (pipe2(puc, O_NONBLOCK) < 0) { close(pcu[0]); close(pcu[1]); return; }
    int closed_c = 0, closed_u = 0;
    while (!closed_c || !closed_u) {
        struct pollfd pfd[2] = {
            { .fd = closed_c ? -1 : c, .events = POLLIN },
            { .fd = closed_u ? -1 : u, .events = POLLIN },
        };
        int pr = poll(pfd, 2, 60000);
        if (pr <= 0) break;
        if (pfd[0].revents & (POLLIN | POLLHUP)) {
            int s = splice_one(c, u, pcu[1], pcu[0]);
            if (s <= 0) { shutdown(u, SHUT_WR); closed_c = 1; }
        }
        if (pfd[1].revents & (POLLIN | POLLHUP)) {
            int s = splice_one(u, c, puc[1], puc[0]);
            if (s <= 0) { shutdown(c, SHUT_WR); closed_u = 1; }
        }
    }
    close(pcu[0]); close(pcu[1]); close(puc[0]); close(puc[1]);
}

static int connect_upstream(const char *host, uint16_t port, int socktype) {
    char port_buf[16];
    snprintf(port_buf, sizeof port_buf, "%u", port);
    struct addrinfo hints = {0};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = socktype;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host && host[0] ? host : "127.0.0.1",
                    port_buf, &hints, &res) != 0) {
        errno = EHOSTUNREACH;
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *it = res; it; it = it->ai_next) {
        fd = socket(it->ai_family, it->ai_socktype | SOCK_CLOEXEC,
                    it->ai_protocol);
        if (fd < 0) continue;
        if (socktype == SOCK_STREAM) {
            int yes = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
        }
        if (connect(fd, it->ai_addr, it->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int connect_unix_sock(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, path, sizeof sa.sun_path - 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        int e = errno; close(fd); errno = e; return -1;
    }
    return fd;
}

static int parse_bind_spec(const char *spec, char *host, size_t hostcap, uint16_t *port) {
    const char *colon = strrchr(spec, ':');
    const char *port_s = spec;
    host[0] = '\0';
    if (colon) {
        size_t hl = (size_t)(colon - spec);
        if (hl >= hostcap) return -1;
        memcpy(host, spec, hl); host[hl] = '\0';
        port_s = colon + 1;
    }
    char *end = NULL;
    long p = strtol(port_s, &end, 10);
    if (!end || *end || p <= 0 || p > 65535) return -1;
    *port = (uint16_t)p;
    return 0;
}

static int bind_inet_socket(int type, const char *host, uint16_t port) {
    int s = socket(AF_INET, type | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    if (type == SOCK_STREAM) setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof yes);
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    if (host && host[0]) {
        if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
            close(s); errno = EINVAL; return -1;
        }
    } else {
        sa.sin_addr.s_addr = htonl(INADDR_ANY);
    }
    if (bind(s, (struct sockaddr *)&sa, sizeof sa) < 0) {
        int e = errno; close(s); errno = e; return -1;
    }
    return s;
}

/* ---------- per-connection worker ---------- */

typedef struct {
    int fd;
    uint16_t port;
    int kind;
    char bind_host[64];
    char control_sock[256];
} work_t;

static void *conn_worker(void *arg) {
    work_t w = *(work_t *)arg;
    free(arg);

    if (w.kind == PX_CONTROL) {
        int u = connect_unix_sock(w.control_sock);
        if (u < 0) { logmsg("control connect %s: %s", w.control_sock, strerror(errno)); close(w.fd); return NULL; }
        logmsg("control %s:%u -> %s", w.bind_host[0] ? w.bind_host : "0.0.0.0", w.port, w.control_sock);
        shuttle(w.fd, u);
        close(w.fd); close(u);
        return NULL;
    }

    if (w.kind == PX_TCP) {
        route_table_t *t = table_acquire();
        const route_t *r = route_lookup_l4(t, PX_TCP, w.bind_host, w.port);
        uint16_t up = r ? r->upstream_port : 0;
        char up_host[PLACEMENT_HOST_MAX + 1] = {0};
        if (r) strcpy(up_host, r->upstream_host);
        table_release(t);
        if (!up) { logmsg("no tcp route bind=%s:%u", w.bind_host[0] ? w.bind_host : "*", w.port); close(w.fd); return NULL; }
        int u = connect_upstream(up_host, up, SOCK_STREAM);
        if (u < 0) { logmsg("tcp upstream connect failed -> %s:%u", up_host[0] ? up_host : "127.0.0.1", up); close(w.fd); return NULL; }
        logmsg("tcp %s:%u -> %s:%u", w.bind_host[0] ? w.bind_host : "*", w.port, up_host[0] ? up_host : "127.0.0.1", up);
        shuttle(w.fd, u);
        close(w.fd); close(u);
        return NULL;
    }

    char host[256] = {0};
    uint8_t buf[PEEK_MAX];
    int parse_tls = (w.kind != PX_HTTP);   /* offload also needs SNI peek */
    ssize_t got = peek_with_timeout(w.fd, buf, sizeof buf,
        (int (*)(const uint8_t *, size_t, char *, size_t))(parse_tls ? parse_tls_sni : parse_http_host),
        host, sizeof host);
    if (got < 0 || host[0] == 0) { close(w.fd); return NULL; }

    route_table_t *t = table_acquire();
    const route_t *r = route_lookup(t, host, w.port, w.kind);
    if (!r) {
        logmsg("no route host=%s port=%u kind=%d", host, w.port, w.kind);
        table_release(t);
        close(w.fd);
        return NULL;
    }
    uint16_t up = r->upstream_port;
    char up_host[PLACEMENT_HOST_MAX + 1] = {0};
    strcpy(up_host, r->upstream_host);
    table_release(t);

    int u = connect_upstream(up_host, up, SOCK_STREAM);
    if (u < 0) { logmsg("upstream connect failed host=%s -> %s:%u", host, up_host[0] ? up_host : "127.0.0.1", up); close(w.fd); return NULL; }

    int yes = 1;
    setsockopt(w.fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);

    if (w.kind == PX_TLS_OFFLOAD) {
        logmsg("offload host=%s -> %s:%u", host, up_host[0] ? up_host : "127.0.0.1", up);
        tls_offload_handle(w.fd, u, host);
    } else {
        logmsg("route host=%s -> %s:%u", host, up_host[0] ? up_host : "127.0.0.1", up);
        shuttle(w.fd, u);
    }
    close(w.fd); close(u);
    return NULL;
}

/* ---------- accept thread per listener ---------- */

static void *accept_thread(void *arg) {
    listener_t *L = (listener_t *)arg;
    int s = bind_inet_socket(SOCK_STREAM, L->bind_host, L->port);
    if (s < 0) { logmsg("socket: %s", strerror(errno)); return NULL; }
    if (listen(s, 128) < 0) { logmsg("listen :%u: %s", L->port, strerror(errno)); close(s); return NULL; }
    logmsg("listening %s:%u kind=%d", L->bind_host[0] ? L->bind_host : "0.0.0.0", L->port, L->kind);
    if (L->kind == PX_CONTROL) {
        logmsg("WARNING: control bridge on %s:%u has NO authentication — "
               "any local process can drive picohost. Restrict at host firewall.",
               L->bind_host, L->port);
    }

    while (!g_stop) {
        struct pollfd pfd = { .fd = s, .events = POLLIN };
        if (poll(&pfd, 1, 500) <= 0) continue;
        int c = accept4(s, NULL, NULL, SOCK_CLOEXEC);
        if (c < 0) continue;
        work_t *w = calloc(1, sizeof *w);
        if (!w) { close(c); continue; }
        w->fd = c; w->port = L->port; w->kind = L->kind;
        strncpy(w->bind_host, L->bind_host, sizeof w->bind_host - 1);
        strncpy(w->control_sock, L->control_sock, sizeof w->control_sock - 1);
        pthread_t th;
        if (pthread_create(&th, NULL, conn_worker, w) != 0) { free(w); close(c); continue; }
        pthread_detach(th);
    }
    close(s);
    return NULL;
}

static void *udp_thread(void *arg) {
        listener_t *L = (listener_t *)arg;
        int s = bind_inet_socket(SOCK_DGRAM, L->bind_host, L->port);
        if (s < 0) { logmsg("udp bind %s:%u: %s", L->bind_host[0] ? L->bind_host : "0.0.0.0", L->port, strerror(errno)); return NULL; }
        logmsg("udp listening %s:%u", L->bind_host[0] ? L->bind_host : "0.0.0.0", L->port);
        while (!g_stop) {
            uint8_t buf[65535];
            struct sockaddr_in client;
            socklen_t clen = sizeof client;
            struct pollfd pfd = { .fd = s, .events = POLLIN };
            if (poll(&pfd, 1, 500) <= 0) continue;
            ssize_t n = recvfrom(s, buf, sizeof buf, 0, (struct sockaddr *)&client, &clen);
            if (n <= 0) continue;

            route_table_t *t = table_acquire();
            const route_t *r = route_lookup_l4(t, PX_UDP, L->bind_host, L->port);
            uint16_t up = r ? r->upstream_port : 0;
            char up_host[PLACEMENT_HOST_MAX + 1] = {0};
            if (r) strcpy(up_host, r->upstream_host);
            table_release(t);
            if (!up) { logmsg("no udp route bind=%s:%u", L->bind_host[0] ? L->bind_host : "*", L->port); continue; }

            int u = connect_upstream(up_host, up, SOCK_DGRAM);
            if (u < 0) continue;
            if (send(u, buf, (size_t)n, 0) == n) {
                struct pollfd upfd = { .fd = u, .events = POLLIN };
                if (poll(&upfd, 1, 250) > 0 && (upfd.revents & POLLIN)) {
                    ssize_t rn = recv(u, buf, sizeof buf, 0);
                    if (rn > 0) (void)sendto(s, buf, (size_t)rn, 0, (struct sockaddr *)&client, clen);
                }
            }
            close(u);
        }
    close(s);
    return NULL;
}

/* ---------- refresher ---------- */

static void *refresh_thread(void *arg) { (void)arg;
    while (!g_stop) {
        for (int i = 0; i < REFRESH_MS / 100 && !g_stop && !g_reload; i++) usleep(100 * 1000);
        g_reload = 0;
        route_table_t *fresh = table_build();
        if (fresh) { logmsg("routes refreshed: %zu", fresh->count); table_swap(fresh); }
    }
    return NULL;
}

/* ---------- main ---------- */

static void usage(void) {
    fprintf(stderr,
        "usage: picoproxy --state-sock <sock> [--http PORT] [--tls PORT]\n"
        "                 [--node-id ID]\n"
        "                 [--tls-offload PORT --certs-dir DIR]\n"
        "                 [--tcp [HOST:]PORT] [--udp [HOST:]PORT]\n"
        "                 [--control 127.0.0.1:PORT=SOCK]\n"
        "  --state-sock      picowald's Unix-domain state API socket\n"
        "                    (default: /run/picocluster/state.sock)\n"
        "  --data            deprecated alias: no longer opens a file —\n"
        "                    only used to derive <PATH>.node-id when\n"
        "                    --node-id is not given\n"
        "  --node-id         node identity (default: persisted beside --data)\n"
        "  --http PORT       listen for plaintext HTTP, route by Host:\n"
        "  --tls PORT        listen for TLS, route by SNI (passthrough)\n"
        "  --tls-offload PORT  terminate TLS using metalserver engine\n"
        "                    and forward plaintext to capsule upstream\n"
        "  --certs-dir DIR   load <DIR>/<host>/server.{crt,key}\n"
        "                    (use bin/picocert to mint)\n"
        "  --tcp/--udp       generic L4 forwarding from capsule tcp/udp cards\n"
        "  --control         loopback-only TCP bridge to picohost's Unix socket\n");
}

static int add_listener(int kind, const char *spec, const char *control_sock) {
    if (g_nlisteners >= MAX_LISTENERS) return -1;
    listener_t *L = &g_listeners[g_nlisteners];
    memset(L, 0, sizeof *L);
    L->kind = kind;
    if (parse_bind_spec(spec, L->bind_host, sizeof L->bind_host, &L->port) != 0)
        return -1;
    if (control_sock) {
        if (strcmp(L->bind_host, "127.0.0.1") != 0) return -1;
        strncpy(L->control_sock, control_sock, sizeof L->control_sock - 1);
    }
    g_nlisteners++;
    return 0;
}

int main(int argc, char **argv) {
    const char *data = "/var/lib/picocluster/state.db";
    const char *state_sock = PICOWALD_STATE_SOCK_DEFAULT;
    const char *certs_dir = NULL;
    const char *node_id_override = NULL;
    int want_offload = 0;
    static struct option opts[] = {
        { "data",        required_argument, 0, 'd' },
        { "state-sock",  required_argument, 0, 's' },
        { "node-id",     required_argument, 0, 'n' },
        { "http",        required_argument, 0, 'H' },
        { "tls",         required_argument, 0, 'T' },
        { "tls-offload", required_argument, 0, 'O' },
        { "certs-dir",   required_argument, 0, 'C' },
        { "tcp",         required_argument, 0, 'P' },
        { "udp",         required_argument, 0, 'U' },
        { "control",     required_argument, 0, 'A' },
        { "help",        no_argument,       0, 'h' },
        { 0,0,0,0 }
    };
    int c;
    while ((c = getopt_long(argc, argv, "d:s:n:H:T:O:C:P:U:A:h", opts, NULL)) != -1) {
        switch (c) {
            case 'd': data = optarg; break;
            case 's': state_sock = optarg; break;
            case 'n': node_id_override = optarg; break;
            case 'H': if (add_listener(PX_HTTP, optarg, NULL) != 0) { usage(); return 2; } break;
            case 'T': if (add_listener(PX_TLS, optarg, NULL) != 0) { usage(); return 2; } break;
            case 'O': if (add_listener(PX_TLS_OFFLOAD, optarg, NULL) != 0) { usage(); return 2; } want_offload = 1; break;
            case 'C': certs_dir = optarg; break;
            case 'P': if (add_listener(PX_TCP, optarg, NULL) != 0) { usage(); return 2; } break;
            case 'U': if (add_listener(PX_UDP, optarg, NULL) != 0) { usage(); return 2; } break;
            case 'A': {
                char tmp[512];
                if (strlen(optarg) >= sizeof tmp) { usage(); return 2; }
                strcpy(tmp, optarg);
                char *eq = strchr(tmp, '=');
                if (!eq) { usage(); return 2; }
                *eq++ = '\0';
                if (add_listener(PX_CONTROL, tmp, eq) != 0) {
                    fprintf(stderr, "picoproxy: --control must bind 127.0.0.1 only\n");
                    return 2;
                }
                break;
            }
            case 'h': default: usage(); return c == 'h' ? 0 : 2;
        }
    }
    if (g_nlisteners == 0) { usage(); return 2; }
    if (want_offload) {
        if (!certs_dir) {
            fprintf(stderr, "picoproxy: --tls-offload requires --certs-dir\n");
            return 2;
        }
        if (tls_offload_init(certs_dir) != 0) {
            fprintf(stderr, "picoproxy: tls_offload_init failed\n");
            return 1;
        }
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = {0}; sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL); sigaction(SIGTERM, &sa, NULL); sigaction(SIGHUP, &sa, NULL);

    g_data_path = data;
    if (pico_node_id_resolve(data, node_id_override, g_node_id) != 0) {
        logmsg("node identity: %s", strerror(errno));
        return 1;
    }
    g_state = picowal_client_connect(state_sock);
    if (!g_state) { logmsg("connect state API %s: %s", state_sock, strerror(errno)); return 1; }

    g_active_table = table_build();
    if (!g_active_table) { logmsg("table_build failed"); return 1; }
    logmsg("node=%s initial routes: %zu", g_node_id, g_active_table->count);

    pthread_t ths[MAX_LISTENERS + 1];
    int nth = 0;
    for (int i = 0; i < g_nlisteners; i++) {
        void *(*fn)(void *) = (g_listeners[i].kind == PX_UDP) ? udp_thread : accept_thread;
        if (pthread_create(&ths[nth++], NULL, fn, &g_listeners[i]) != 0) {
            logmsg("pthread_create listener"); return 1;
        }
    }
    if (pthread_create(&ths[nth++], NULL, refresh_thread, NULL) != 0) {
        logmsg("pthread_create refresh"); return 1;
    }

    while (!g_stop) pause();
    logmsg("shutdown");
    for (int i = 0; i < nth; i++) pthread_join(ths[i], NULL);
    table_release(g_active_table);
    picowal_client_close(g_state);
    return 0;
}
