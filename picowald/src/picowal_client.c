/*
 * picowal_client.c — client for picowald's Unix-domain state API.
 *
 * See include/picowal_client.h for the API contract and
 * include/state_proto.h for the wire format. Builds into
 * lib/libpicowal.a only (not the picowald daemon itself, which talks
 * to kv_file.c in-process).
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "picowal_client.h"
#include "picowald.h"
#include "state_proto.h"

#define PWC_IO_TIMEOUT_SEC 5

struct picowal_client {
    char sock_path[256];
};

static int connect_unix(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, path, sizeof sa.sun_path - 1);

    struct timeval tv = { .tv_sec = PWC_IO_TIMEOUT_SEC, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    return fd;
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

picowal_client_t *picowal_client_connect(const char *sock_path) {
    if (!sock_path || !sock_path[0]) { errno = EINVAL; return NULL; }

    picowal_client_t *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    if (snprintf(c->sock_path, sizeof c->sock_path, "%s", sock_path)
        >= (int)sizeof c->sock_path) {
        free(c);
        errno = ENAMETOOLONG;
        return NULL;
    }

    /* Fail fast if picowald isn't listening, mirroring picowal_open()'s
     * "NULL on failure" contract. */
    int fd = connect_unix(c->sock_path);
    if (fd < 0) {
        int err = errno;
        free(c);
        errno = err;
        return NULL;
    }
    close(fd);
    return c;
}

void picowal_client_close(picowal_client_t *c) {
    free(c);
}

const char *picowal_client_sock_path(const picowal_client_t *c) {
    return c ? c->sock_path : NULL;
}

/* Sends `req` (+ body, for PUT) and reads back the response header
 * into `resp`. On success (0), the caller must still read `resp->body_len`
 * bytes from `fd` if it wants the body (GET/LIST) before closing it —
 * `*out_fd` is left open and positioned right after the response header. */
static int do_request(picowal_client_t *c, const pwstate_req_t *req,
                      const void *body, pwstate_resp_t *resp, int *out_fd) {
    int fd = connect_unix(c->sock_path);
    if (fd < 0) return -1;

    uint8_t hdr[PWSTATE_REQ_HDR_SIZE];
    pwstate_req_encode(req, hdr);
    if (write_all(fd, hdr, sizeof hdr) != 0) goto io_err;
    if (req->op == PWSTATE_OP_PUT && req->body_len > 0) {
        if (write_all(fd, body, req->body_len) != 0) goto io_err;
    }

    uint8_t rhdr[PWSTATE_RESP_HDR_SIZE];
    if (read_all(fd, rhdr, sizeof rhdr) != 0) goto io_err;
    pwstate_resp_decode(rhdr, resp);
    if (resp->magic != PWSTATE_MAGIC || resp->version != PWSTATE_VERSION) {
        errno = EPROTO;
        goto io_err;
    }

    *out_fd = fd;
    return 0;

io_err: {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
}

/* Maps a wire status byte to picowal_api_status_t. PWSTATE_ERR_* codes
 * indicate a client/protocol bug rather than a data-layer outcome, so
 * they surface as PICOWAL_API_IO. The cluster-mode NOT_LEADER /
 * NO_QUORUM codes surface as PICOWAL_API_NOT_READY so callers that
 * don't inspect the leader hint keep their existing error handling. */
static picowal_api_status_t map_status(uint8_t wire_status) {
    switch (wire_status) {
    case PICOWAL_API_OK:
    case PICOWAL_API_NOT_FOUND:
    case PICOWAL_API_EXISTS:
    case PICOWAL_API_INVALID:
    case PICOWAL_API_NOT_READY:
    case PICOWAL_API_IO:
    case PICOWAL_API_LOCKED:
        return (picowal_api_status_t)wire_status;
    case PWSTATE_STATUS_NOT_LEADER:
    case PWSTATE_STATUS_NO_QUORUM:
        return PICOWAL_API_NOT_READY;
    default:
        return PICOWAL_API_IO;
    }
}

picowal_api_status_t picowal_client_get(picowal_client_t *c,
                                        uint16_t pack, uint32_t card,
                                        void *out, uint32_t out_cap,
                                        uint32_t *out_len) {
    if (!c) return PICOWAL_API_INVALID;
    if (pack > PICOWALD_PACK_MAX || card > PICOWALD_CARD_MAX)
        return PICOWAL_API_INVALID;

    pwstate_req_t req = {
        .magic = PWSTATE_MAGIC, .version = PWSTATE_VERSION,
        .op = PWSTATE_OP_GET, .pack = pack, .card = card, .body_len = 0,
    };
    pwstate_resp_t resp;
    int fd = -1;
    if (do_request(c, &req, NULL, &resp, &fd) != 0) return PICOWAL_API_IO;

    picowal_api_status_t st = map_status(resp.status);
    if (st != PICOWAL_API_OK) {
        /* Drain and discard any (unexpected) body so the connection
         * closes cleanly; body_len should be 0 on non-OK responses. */
        close(fd);
        return st;
    }

    if (out_len) *out_len = resp.body_len;
    uint32_t remaining = resp.body_len;
    uint32_t copy = remaining < out_cap ? remaining : out_cap;
    int rc = 0;
    if (out && copy) rc = read_all(fd, out, copy);
    /* Drain any remainder beyond the caller's buffer so the server's
     * write completes without EPIPE noise (best-effort only). */
    if (rc == 0 && remaining > copy) {
        uint8_t trash[256];
        uint32_t left = remaining - copy;
        while (left) {
            uint32_t n = left < sizeof trash ? left : (uint32_t)sizeof trash;
            if (read_all(fd, trash, n) != 0) break;
            left -= n;
        }
    }
    close(fd);
    if (rc != 0) return PICOWAL_API_IO;
    return PICOWAL_API_OK;
}

/* Reads the optional NOT_LEADER hint body (best effort) and fills
 * *hint. `fd` is positioned right after the response header. */
static void read_hint_body(int fd, const pwstate_resp_t *resp,
                           picowal_leader_hint_t *hint) {
    if (!hint) return;
    if (resp->status == PWSTATE_STATUS_NOT_LEADER) hint->not_leader = 1;
    if (resp->status == PWSTATE_STATUS_NO_QUORUM)  hint->no_quorum = 1;
    if (resp->status != PWSTATE_STATUS_NOT_LEADER) return;
    if (resp->body_len < PWSTATE_HINT_SIZE) return;
    uint8_t body[PWSTATE_HINT_SIZE];
    if (read_all(fd, body, PWSTATE_HINT_SIZE) != 0) return;
    if (body[0]) {
        hint->leader_known = 1;
        memcpy(hint->leader_id, body, PWSTATE_HINT_ID_SZ - 1 < sizeof hint->leader_id
               ? PWSTATE_HINT_ID_SZ - 1 : sizeof hint->leader_id - 1);
        hint->leader_id[sizeof hint->leader_id - 1] = '\0';
        memcpy(hint->leader_addr, body + PWSTATE_HINT_ID_SZ, sizeof hint->leader_addr - 1);
        hint->leader_addr[sizeof hint->leader_addr - 1] = '\0';
        hint->leader_port = wire_rd16(body + PWSTATE_HINT_ID_SZ + PWSTATE_HINT_ADDR_SZ);
        hint->term = wire_rd64(body + PWSTATE_HINT_ID_SZ + PWSTATE_HINT_ADDR_SZ + 2);
    }
}

picowal_api_status_t picowal_client_put_ex(picowal_client_t *c,
                                           uint16_t pack, uint32_t card,
                                           const void *data, uint32_t len,
                                           picowal_leader_hint_t *hint) {
    if (hint) memset(hint, 0, sizeof *hint);
    if (!c) return PICOWAL_API_INVALID;
    if (pack > PICOWALD_PACK_MAX || card > PICOWALD_CARD_MAX)
        return PICOWAL_API_INVALID;
    if (len > 0 && !data) return PICOWAL_API_INVALID;
    if (len > PWSTATE_MAX_BODY) return PICOWAL_API_INVALID;

    pwstate_req_t req = {
        .magic = PWSTATE_MAGIC, .version = PWSTATE_VERSION,
        .op = PWSTATE_OP_PUT, .pack = pack, .card = card, .body_len = len,
    };
    pwstate_resp_t resp;
    int fd = -1;
    if (do_request(c, &req, data, &resp, &fd) != 0) return PICOWAL_API_IO;
    read_hint_body(fd, &resp, hint);
    close(fd);
    return map_status(resp.status);
}

picowal_api_status_t picowal_client_put(picowal_client_t *c,
                                        uint16_t pack, uint32_t card,
                                        const void *data, uint32_t len) {
    return picowal_client_put_ex(c, pack, card, data, len, NULL);
}

picowal_api_status_t picowal_client_delete_ex(picowal_client_t *c,
                                              uint16_t pack, uint32_t card,
                                              picowal_leader_hint_t *hint) {
    if (hint) memset(hint, 0, sizeof *hint);
    if (!c) return PICOWAL_API_INVALID;
    if (pack > PICOWALD_PACK_MAX || card > PICOWALD_CARD_MAX)
        return PICOWAL_API_INVALID;

    pwstate_req_t req = {
        .magic = PWSTATE_MAGIC, .version = PWSTATE_VERSION,
        .op = PWSTATE_OP_DELETE, .pack = pack, .card = card, .body_len = 0,
    };
    pwstate_resp_t resp;
    int fd = -1;
    if (do_request(c, &req, NULL, &resp, &fd) != 0) return PICOWAL_API_IO;
    read_hint_body(fd, &resp, hint);
    close(fd);
    return map_status(resp.status);
}

picowal_api_status_t picowal_client_delete(picowal_client_t *c,
                                           uint16_t pack, uint32_t card) {
    return picowal_client_delete_ex(c, pack, card, NULL);
}

picowal_api_status_t picowal_client_list(picowal_client_t *c,
                                         uint16_t pack,
                                         uint32_t *out_cards,
                                         uint32_t max_cards,
                                         uint32_t *out_count) {
    if (out_count) *out_count = 0;
    if (!c) return PICOWAL_API_INVALID;
    if (pack > PICOWALD_PACK_MAX) return PICOWAL_API_INVALID;

    pwstate_req_t req = {
        .magic = PWSTATE_MAGIC, .version = PWSTATE_VERSION,
        .op = PWSTATE_OP_LIST, .pack = pack, .card = 0,
        .body_len = max_cards, /* repurposed: requested cap */
    };
    pwstate_resp_t resp;
    int fd = -1;
    if (do_request(c, &req, NULL, &resp, &fd) != 0) return PICOWAL_API_IO;

    picowal_api_status_t st = map_status(resp.status);
    if (st != PICOWAL_API_OK) { close(fd); return st; }

    uint32_t count = resp.body_len / 4;
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint8_t buf4[4];
        if (read_all(fd, buf4, sizeof buf4) != 0) { close(fd); return PICOWAL_API_IO; }
        if (out_cards && n < max_cards) out_cards[n] = wire_rd32(buf4);
        n++;
    }
    close(fd);
    if (out_count) *out_count = n;
    return PICOWAL_API_OK;
}
