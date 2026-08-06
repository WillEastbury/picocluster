/*
 * state_api.c — picowald's Unix-domain state API server.
 *
 * picowald is the sole owner and writer of state.db. This is the only
 * way picohost / picoproxy touch cluster state: they link
 * picowal_client.c (libpicowal.a) and speak the fixed binary protocol
 * defined in state_proto.h over this socket instead of ever opening
 * the backing file.
 *
 * Single worker thread, one connection served at a time (poll-based
 * accept loop, same shape as picohost's control.c). The daemon's
 * singleton picowal_t* already serialises concurrent writers via its
 * own mutex + OFD lock, so a single-threaded dispatch loop here adds
 * no additional contention beyond what kv_file.c already handles.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <poll.h>

#include "picowald.h"
#include "internal.h"
#include "state_proto.h"
#include "raft.h"

#define CONN_IO_TIMEOUT_SEC 5

static pthread_t g_thread;
static int       g_listen_fd = -1;
static int       g_stopfd[2] = {-1, -1};
static volatile int g_running = 0;
static char      g_sock_path[256];

/* Bounds how large a LIST response's card-id buffer can get; also the
 * effective ceiling on max_cards regardless of what the client asks
 * for. Kept on the heap-free stack since PWSTATE_MAX_LIST_CARDS*4 is
 * a modest 32 KiB. */
static _Thread_local uint32_t g_list_ids[PWSTATE_MAX_LIST_CARDS];

/* ------------------------------------------------------------------ */
/* Byte-level helpers                                                  */
/* ------------------------------------------------------------------ */

static int read_all(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) { errno = EIO; return -1; }
        got += (size_t)r;
    }
    return 0;
}

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (w == 0) { errno = EPIPE; return -1; }
        p += (size_t)w;
        n -= (size_t)w;
    }
    return 0;
}

static void send_resp(int fd, uint8_t status, const void *body, uint32_t blen) {
    pwstate_resp_t resp = {
        .magic = PWSTATE_MAGIC, .version = PWSTATE_VERSION,
        .status = status, .reserved = 0, .body_len = body ? blen : 0,
    };
    uint8_t hdr[PWSTATE_RESP_HDR_SIZE];
    pwstate_resp_encode(&resp, hdr);
    if (write_all(fd, hdr, sizeof hdr) != 0) return;
    if (body && blen) (void)write_all(fd, body, blen);
}

/* ------------------------------------------------------------------ */
/* Request handling                                                    */
/* ------------------------------------------------------------------ */

/* Encode a leader hint into a NOT_LEADER response body. */
static void send_not_leader(int fd, const picoraft_leader_hint_t *h) {
    uint8_t body[PWSTATE_HINT_SIZE];
    memset(body, 0, sizeof body);
    if (h && h->leader_known) {
        size_t idn = strnlen(h->leader_id, PWSTATE_HINT_ID_SZ - 1);
        memcpy(body, h->leader_id, idn);
        size_t an = strnlen(h->leader_addr, PWSTATE_HINT_ADDR_SZ - 1);
        memcpy(body + PWSTATE_HINT_ID_SZ, h->leader_addr, an);
        wire_wr16(body + PWSTATE_HINT_ID_SZ + PWSTATE_HINT_ADDR_SZ, h->leader_port);
        wire_wr64(body + PWSTATE_HINT_ID_SZ + PWSTATE_HINT_ADDR_SZ + 2, h->term);
    }
    send_resp(fd, PWSTATE_STATUS_NOT_LEADER, body, sizeof body);
}

/* Map a raft propose result onto the wire and reply. */
static void reply_raft_result(int fd, picoraft_result_t r,
                              const picoraft_leader_hint_t *hint) {
    switch (r) {
    case PICORAFT_OK:         send_resp(fd, PICOWAL_API_OK, NULL, 0); break;
    case PICORAFT_NOT_LEADER: send_not_leader(fd, hint); break;
    case PICORAFT_NO_QUORUM:  send_resp(fd, PWSTATE_STATUS_NO_QUORUM, NULL, 0); break;
    case PICORAFT_INVALID:    send_resp(fd, PICOWAL_API_INVALID, NULL, 0); break;
    case PICORAFT_IO:
    default:                  send_resp(fd, PICOWAL_API_IO, NULL, 0); break;
    }
}

static void dispatch_conn(int fd) {
    uint8_t hdrbuf[PWSTATE_REQ_HDR_SIZE];
    if (read_all(fd, hdrbuf, sizeof hdrbuf) != 0) return; /* short read, drop */

    pwstate_req_t req;
    pwstate_req_decode(hdrbuf, &req);

    if (req.magic != PWSTATE_MAGIC || req.version != PWSTATE_VERSION ||
        (req.op != PWSTATE_OP_GET && req.op != PWSTATE_OP_PUT &&
         req.op != PWSTATE_OP_DELETE && req.op != PWSTATE_OP_LIST)) {
        send_resp(fd, PWSTATE_ERR_PROTOCOL, NULL, 0);
        return;
    }

    /* Pack/card range validation up front — defense in depth on top
     * of picowal_put/get/delete's own checks, and lets us reject a
     * bad request without ever touching the KV layer. */
    if (req.pack > PICOWALD_PACK_MAX) {
        send_resp(fd, PICOWAL_API_INVALID, NULL, 0);
        return;
    }
    if (req.op != PWSTATE_OP_LIST && req.card > PICOWALD_CARD_MAX) {
        send_resp(fd, PICOWAL_API_INVALID, NULL, 0);
        return;
    }

    picowal_t *h = picowald_get_singleton();

    switch (req.op) {
    case PWSTATE_OP_GET: {
        static _Thread_local uint8_t buf[PWSTATE_MAX_BODY];
        uint32_t got = 0;
        picowal_api_status_t st = picowal_get(h, (uint16_t)req.pack, req.card,
                                              buf, sizeof buf, &got);
        if (st != PICOWAL_API_OK) { send_resp(fd, (uint8_t)st, NULL, 0); return; }
        send_resp(fd, (uint8_t)st, buf, got);
        return;
    }
    case PWSTATE_OP_PUT: {
        if (req.body_len > PWSTATE_MAX_BODY) {
            send_resp(fd, PWSTATE_ERR_TOO_LARGE, NULL, 0);
            return;
        }
        static _Thread_local uint8_t buf[PWSTATE_MAX_BODY];
        if (req.body_len && read_all(fd, buf, req.body_len) != 0) return;
        /* When clustered, mutations must go through consensus: only a
         * leader with a current majority-backed term commits them, and
         * we only reply OK once a voter majority has the entry and it
         * is applied. Followers reply NOT_LEADER with a leader hint. */
        if (picoraft_enabled()) {
            picoraft_leader_hint_t hint;
            picoraft_result_t r = picoraft_propose_put((uint16_t)req.pack, req.card,
                                                       buf, req.body_len, &hint);
            reply_raft_result(fd, r, &hint);
            return;
        }
        picowal_api_status_t st = picowal_put(h, (uint16_t)req.pack, req.card,
                                              buf, req.body_len);
        send_resp(fd, (uint8_t)st, NULL, 0);
        return;
    }
    case PWSTATE_OP_DELETE: {
        if (picoraft_enabled()) {
            picoraft_leader_hint_t hint;
            picoraft_result_t r = picoraft_propose_delete((uint16_t)req.pack, req.card, &hint);
            reply_raft_result(fd, r, &hint);
            return;
        }
        picowal_api_status_t st = picowal_delete(h, (uint16_t)req.pack, req.card);
        send_resp(fd, (uint8_t)st, NULL, 0);
        return;
    }
    case PWSTATE_OP_LIST: {
        uint32_t requested = req.body_len; /* repurposed: client's cap */
        uint32_t cap = requested < PWSTATE_MAX_LIST_CARDS
                      ? requested : PWSTATE_MAX_LIST_CARDS;
        uint32_t total = picowal_list(h, (uint16_t)req.pack, g_list_ids, cap);
        uint32_t written = total < cap ? total : cap;
        uint8_t out[PWSTATE_MAX_LIST_CARDS * 4];
        for (uint32_t i = 0; i < written; i++)
            wire_wr32(out + i * 4, g_list_ids[i]);
        send_resp(fd, PICOWAL_API_OK, out, written * 4);
        return;
    }
    default:
        send_resp(fd, PWSTATE_ERR_PROTOCOL, NULL, 0);
        return;
    }
}

/* ------------------------------------------------------------------ */
/* Worker thread                                                       */
/* ------------------------------------------------------------------ */

static void *worker_thread(void *arg) {
    (void)arg;
    struct pollfd pfd[2] = {
        { .fd = g_listen_fd, .events = POLLIN },
        { .fd = g_stopfd[0], .events = POLLIN },
    };
    while (g_running) {
        int n = poll(pfd, 2, 1000);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (n == 0) continue;
        if (pfd[1].revents & POLLIN) break;
        if (!(pfd[0].revents & POLLIN)) continue;

        int cfd = accept4(g_listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            break;
        }
        struct timeval tv = { .tv_sec = CONN_IO_TIMEOUT_SEC, .tv_usec = 0 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        dispatch_conn(cfd);
        close(cfd);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Start / stop                                                        */
/* ------------------------------------------------------------------ */

int picowald_state_api_start(const char *sock_path) {
    if (!sock_path) { errno = EINVAL; return -1; }
    if (strlen(sock_path) >= sizeof g_sock_path) { errno = ENAMETOOLONG; return -1; }
    strcpy(g_sock_path, sock_path);

    /* Best-effort directory create, matching picohost's control plane. */
    char dir[256];
    snprintf(dir, sizeof dir, "%s", sock_path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) { *slash = '\0'; (void)mkdir(dir, 0750); }

    unlink(sock_path);

    g_listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (g_listen_fd < 0) return -1;

    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, sock_path, sizeof sa.sun_path - 1);

    if (bind(g_listen_fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        int err = errno; close(g_listen_fd); g_listen_fd = -1; errno = err; return -1;
    }
    if (chmod(sock_path, 0660) != 0) {
        int err = errno; close(g_listen_fd); g_listen_fd = -1;
        unlink(sock_path); errno = err; return -1;
    }
    if (listen(g_listen_fd, 16) != 0) {
        int err = errno; close(g_listen_fd); g_listen_fd = -1;
        unlink(sock_path); errno = err; return -1;
    }
    if (pipe2(g_stopfd, O_NONBLOCK | O_CLOEXEC) != 0) {
        int err = errno; close(g_listen_fd); g_listen_fd = -1;
        unlink(sock_path); errno = err; return -1;
    }

    g_running = 1;
    if (pthread_create(&g_thread, NULL, worker_thread, NULL) != 0) {
        int err = errno;
        g_running = 0;
        close(g_stopfd[0]); close(g_stopfd[1]); g_stopfd[0] = g_stopfd[1] = -1;
        close(g_listen_fd); g_listen_fd = -1;
        unlink(sock_path);
        errno = err;
        return -1;
    }
    return 0;
}

void picowald_state_api_stop(void) {
    if (!g_running) return;
    g_running = 0;
    if (g_stopfd[1] >= 0) { char c = 0; (void)!write(g_stopfd[1], &c, 1); }
    pthread_join(g_thread, NULL);
    if (g_stopfd[0] >= 0) { close(g_stopfd[0]); close(g_stopfd[1]); g_stopfd[0] = g_stopfd[1] = -1; }
    if (g_listen_fd >= 0) { close(g_listen_fd); g_listen_fd = -1; }
    unlink(g_sock_path);
}
