/*
 * udp_wal.c — UDP WAL listener for picowald.
 *
 * Single dedicated worker thread that owns the UDP socket and the
 * session table. Wire protocol matches the Pico firmware in
 * C:\source\picowal\src\udp_wal.h; acceptance is the unmodified
 * udp_client.py / stress_test.py harness against this daemon.
 *
 * Writes go through the in-process picowal handle (kv_file backend),
 * which already serialises via OFD locks and fdatasyncs every put.
 * That means ACK_DURABLE and ACK_ALL_COMMITTED are honoured by the
 * very act of returning from picowal_put(); ACK_QUEUED is a label
 * we apply to the same operation. Per-batch fsync coalescing is a
 * future optimisation.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/random.h>
#include <sys/socket.h>

#include "picowald.h"
#include "internal.h"
#include "wire.h"

/* ------------------------------------------------------------------ */
/* Session table                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    bool                in_use;
    uint64_t            session_id;
    uint32_t            last_seen_ms;
    uint32_t            send_seq;     /* server-side counter         */
    uint16_t            client_epoch; /* echo this back in headers   */
    struct sockaddr_in  peer;
    uint8_t             client_random[16];
    uint8_t             server_random[16];
} udp_session_t;

static udp_session_t g_sessions[UDP_WAL_MAX_SESSIONS];
static uint32_t      g_server_epoch;        /* 4 bytes, persists for run */

static pthread_t  g_thread;
static int        g_sock      = -1;
static int        g_epfd      = -1;
static int        g_stopfd[2] = {-1, -1};
static volatile int g_running = 0;

/* ------------------------------------------------------------------ */
/* Utility                                                            */
/* ------------------------------------------------------------------ */

static uint32_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

static void fill_random(void *buf, size_t n) {
    ssize_t r = getrandom(buf, n, 0);
    if (r != (ssize_t)n) {
        /* Fallback — should be unreachable on any Linux >= 3.17 */
        uint8_t *p = (uint8_t *)buf;
        for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(rand() & 0xFF);
    }
}

static udp_session_t *session_find(uint64_t sid) {
    if (sid == 0) return NULL;
    for (int i = 0; i < UDP_WAL_MAX_SESSIONS; i++) {
        if (g_sessions[i].in_use && g_sessions[i].session_id == sid)
            return &g_sessions[i];
    }
    return NULL;
}

/* Allocate a slot — prefer empty, else evict LRU. */
static udp_session_t *session_alloc(void) {
    udp_session_t *lru = &g_sessions[0];
    for (int i = 0; i < UDP_WAL_MAX_SESSIONS; i++) {
        if (!g_sessions[i].in_use) { lru = &g_sessions[i]; break; }
        if (g_sessions[i].last_seen_ms < lru->last_seen_ms) lru = &g_sessions[i];
    }
    memset(lru, 0, sizeof *lru);
    lru->in_use = true;
    return lru;
}

/* ------------------------------------------------------------------ */
/* Send helpers                                                       */
/* ------------------------------------------------------------------ */

static void send_msg(udp_session_t *s, uint8_t msg_type,
                     const void *payload, size_t plen)
{
    if (plen > UDP_WAL_MAX_PAYLOAD) return;
    uint8_t buf[UDP_WAL_MAX_DGRAM];
    s->send_seq++;
    wire_pack_hdr(buf, s->session_id, s->client_epoch, s->send_seq, msg_type);
    if (plen) memcpy(buf + UDP_WAL_HDR_SIZE, payload, plen);
    sendto(g_sock, buf, UDP_WAL_HDR_SIZE + plen, 0,
           (struct sockaddr *)&s->peer, sizeof s->peer);
}

/* ------------------------------------------------------------------ */
/* Message handlers                                                   */
/* ------------------------------------------------------------------ */

static void handle_hello(const struct sockaddr_in *src,
                         uint16_t client_epoch,
                         const uint8_t *payload, size_t plen)
{
    if (plen < 16) return;

    udp_session_t *s = session_alloc();
    s->peer         = *src;
    s->last_seen_ms = now_ms();
    s->send_seq     = 0;
    s->client_epoch = client_epoch;
    memcpy(s->client_random, payload, 16);
    fill_random(s->server_random, 16);
    do { fill_random(&s->session_id, 8); } while (s->session_id == 0);

    /* HELLO_OK payload: [session_id:8][server_random:16][epoch:4] */
    uint8_t out[28];
    wire_wr64(out,      s->session_id);
    memcpy   (out + 8,  s->server_random, 16);
    wire_wr32(out + 24, g_server_epoch);
    send_msg(s, UMSG_HELLO_OK, out, sizeof out);
}

static void handle_resume(const struct sockaddr_in *src,
                          uint64_t sid_hdr,
                          const uint8_t *payload, size_t plen)
{
    /* RESUME payload carries session_id again; trust it as primary. */
    uint64_t sid = sid_hdr;
    if (plen >= 8) sid = wire_rd64(payload);

    udp_session_t *s = session_find(sid);
    if (!s) {
        /* Send RESUME_FAIL using a transient session shell. */
        udp_session_t tmp = { .in_use = true, .session_id = sid,
                              .peer = *src, .send_seq = 0 };
        send_msg(&tmp, UMSG_RESUME_FAIL, NULL, 0);
        return;
    }
    s->peer = *src;
    s->last_seen_ms = now_ms();
    uint8_t out[4];
    wire_wr32(out, g_server_epoch);
    send_msg(s, UMSG_RESUME_OK, out, sizeof out);
}

static void handle_batch_write(udp_session_t *s,
                               const uint8_t *payload, size_t plen)
{
    if (plen < 4) return;
    uint16_t batch_seq  = wire_rd16(payload);
    uint8_t  count      = payload[2];
    uint8_t  durability = payload[3];
    if (count == 0 || count > UDP_WAL_MAX_BATCH) return;

    picowal_t *h = picowald_get_singleton();
    if (!h) return;

    size_t   off    = 4;
    uint32_t bitmap = 0;
    uint32_t max_payload = picowal_max_value(h);

    for (uint8_t i = 0; i < count; i++) {
        if (off + 8 > plen) break;                    /* truncated */
        uint16_t pack  = wire_rd16(payload + off);     off += 2;
        uint32_t card  = wire_rd32(payload + off);     off += 4;
        uint16_t clen  = wire_rd16(payload + off);     off += 2;
        if (off + clen > plen) break;                  /* truncated */

        bool ok = false;
        if (clen <= max_payload && pack <= PICOWALD_PACK_MAX
                                && card <= PICOWALD_CARD_MAX) {
            picowal_api_status_t st = picowal_put(h, pack, card,
                                                  payload + off, clen);
            ok = (st == PICOWAL_API_OK);
        }
        if (ok) bitmap |= (1u << i);
        off += clen;
    }

    if (durability == UDUR_FIRE_AND_FORGET) return;

    /* QUEUED first (skipped only for ACK_ALL_COMMITTED) */
    if (durability == UDUR_ACK_QUEUED || durability == UDUR_ACK_DURABLE) {
        uint8_t out[9];
        wire_wr16(out,     batch_seq);
        out[2] = count;
        wire_wr32(out + 3, bitmap);
        wire_wr16(out + 7, 0);                         /* est_ms = 0 */
        send_msg(s, UMSG_BATCH_QUEUED, out, sizeof out);
    }

    /* COMMITTED for DURABLE / ALL_COMMITTED.
     * kv_file already fdatasync'd every successful put. */
    if (durability == UDUR_ACK_DURABLE
        || durability == UDUR_ACK_ALL_COMMITTED) {
        uint8_t out[7];
        wire_wr16(out,     batch_seq);
        out[2] = count;
        wire_wr32(out + 3, bitmap);
        send_msg(s, UMSG_BATCH_COMMITTED, out, sizeof out);
    }
}

static void handle_read(udp_session_t *s,
                        const uint8_t *payload, size_t plen)
{
    if (plen < 6) return;
    uint16_t pack = wire_rd16(payload);
    uint32_t card = wire_rd32(payload + 2);

    picowal_t *h = picowald_get_singleton();
    if (!h) return;
    uint32_t max_payload = picowal_max_value(h);

    uint8_t out[UDP_WAL_MAX_PAYLOAD];
    /* DATA: [pack:2][card:4][len:2][payload:len] */
    wire_wr16(out,     pack);
    wire_wr32(out + 2, card);

    uint32_t got = 0;
    picowal_api_status_t st = picowal_get(h, pack, card,
                                          out + 8, max_payload, &got);
    if (st == PICOWAL_API_OK) {
        wire_wr16(out + 6, (uint16_t)got);
        size_t total = 8 + got;
        if (total > UDP_WAL_MAX_PAYLOAD) return;
        send_msg(s, UMSG_DATA, out, total);
    } else {
        uint8_t nf[6];
        wire_wr16(nf,     pack);
        wire_wr32(nf + 2, card);
        send_msg(s, UMSG_NOT_FOUND, nf, sizeof nf);
    }
}

/* ------------------------------------------------------------------ */
/* Dispatch                                                            */
/* ------------------------------------------------------------------ */

static void dispatch(const struct sockaddr_in *src,
                     const uint8_t *buf, size_t len)
{
    if (len < UDP_WAL_HDR_SIZE) return;
    uint64_t sid          = wire_rd64(buf);
    uint16_t epoch        = wire_rd16(buf + 8);
    /* uint32_t seq    = wire_rd32(buf + 10);  -- not yet enforced */
    uint8_t  msg_type     = buf[14];
    const uint8_t *payload = buf + UDP_WAL_HDR_SIZE;
    size_t   plen         = len  - UDP_WAL_HDR_SIZE;

    if (msg_type == UMSG_HELLO) {
        handle_hello(src, epoch, payload, plen);
        return;
    }
    if (msg_type == UMSG_RESUME) {
        handle_resume(src, sid, payload, plen);
        return;
    }

    udp_session_t *s = session_find(sid);
    if (!s) return;                                    /* unknown sid */
    s->peer         = *src;
    s->last_seen_ms = now_ms();
    s->client_epoch = epoch;

    switch (msg_type) {
        case UMSG_BATCH_WRITE: handle_batch_write(s, payload, plen); break;
        case UMSG_READ:        handle_read       (s, payload, plen); break;
        default: /* unknown — drop */                                break;
    }
}

/* ------------------------------------------------------------------ */
/* Worker thread                                                       */
/* ------------------------------------------------------------------ */

static void *udp_wal_thread(void *arg) {
    (void)arg;
    struct epoll_event ev;
    uint8_t buf[UDP_WAL_MAX_DGRAM + 64];

    while (g_running) {
        int n = epoll_wait(g_epfd, &ev, 1, 1000);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) continue;
        if (ev.data.fd == g_stopfd[0]) break;

        for (;;) {
            struct sockaddr_in src;
            socklen_t srclen = sizeof src;
            ssize_t r = recvfrom(g_sock, buf, sizeof buf, 0,
                                 (struct sockaddr *)&src, &srclen);
            if (r < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR) continue;
                break;
            }
            if (r == 0) break;
            if ((size_t)r > UDP_WAL_MAX_DGRAM) continue;  /* policy drop */
            dispatch(&src, buf, (size_t)r);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Public start / stop                                                 */
/* ------------------------------------------------------------------ */

int picowald_udp_wal_start(const char *bind_addr, uint16_t port) {
    memset(g_sessions, 0, sizeof g_sessions);
    /* Epoch is shipped as 4 bytes in HELLO_OK payload but echoed in
     * 2 bytes in subsequent headers (reference-client quirk).
     * Keep it within 16 bits so the existing Python client works. */
    fill_random(&g_server_epoch, sizeof g_server_epoch);
    g_server_epoch &= 0xFFFFu;
    if (g_server_epoch == 0) g_server_epoch = 1;

    g_sock = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (g_sock < 0) return -1;

    int one = 1;
    setsockopt(g_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(port);
    if (inet_pton(AF_INET, bind_addr, &sa.sin_addr) != 1) {
        close(g_sock); g_sock = -1; return -1;
    }
    if (bind(g_sock, (struct sockaddr *)&sa, sizeof sa) != 0) {
        int err = errno; close(g_sock); g_sock = -1; errno = err; return -1;
    }

    if (pipe2(g_stopfd, O_NONBLOCK | O_CLOEXEC) != 0) {
        close(g_sock); g_sock = -1; return -1;
    }

    g_epfd = epoll_create1(EPOLL_CLOEXEC);
    if (g_epfd < 0) goto fail;
    struct epoll_event ev = { .events = EPOLLIN };
    ev.data.fd = g_sock;
    if (epoll_ctl(g_epfd, EPOLL_CTL_ADD, g_sock, &ev) != 0) goto fail;
    ev.data.fd = g_stopfd[0];
    if (epoll_ctl(g_epfd, EPOLL_CTL_ADD, g_stopfd[0], &ev) != 0) goto fail;

    g_running = 1;
    if (pthread_create(&g_thread, NULL, udp_wal_thread, NULL) != 0) {
        g_running = 0; goto fail;
    }
    return 0;

fail: {
    int err = errno;
    if (g_epfd >= 0)      { close(g_epfd); g_epfd = -1; }
    if (g_stopfd[0] >= 0) { close(g_stopfd[0]); close(g_stopfd[1]);
                            g_stopfd[0] = g_stopfd[1] = -1; }
    if (g_sock >= 0)      { close(g_sock); g_sock  = -1; }
    errno = err;
    return -1;
}
}

void picowald_udp_wal_stop(void) {
    if (!g_running) return;
    g_running = 0;
    if (g_stopfd[1] >= 0) { char c = 0; (void)!write(g_stopfd[1], &c, 1); }
    pthread_join(g_thread, NULL);
    if (g_epfd >= 0)      { close(g_epfd); g_epfd = -1; }
    if (g_stopfd[0] >= 0) { close(g_stopfd[0]); close(g_stopfd[1]);
                            g_stopfd[0] = g_stopfd[1] = -1; }
    if (g_sock  >= 0)     { close(g_sock);  g_sock  = -1; }
}
