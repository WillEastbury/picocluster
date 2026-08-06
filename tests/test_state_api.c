/*
 * test_state_api.c — round-trip coverage for picowald's Unix-domain
 * state API.
 *
 * Exercises three things against a running picowald instance:
 *   1. picowal_client.h happy-path: put/get/list/delete and the
 *      missing-card behaviour (NOT_FOUND after delete, on a pack
 *      that was never written).
 *   2. Bounds validation: out-of-range pack/card is rejected by the
 *      client before it even hits the wire, and a PUT body larger
 *      than the protocol max is rejected too.
 *   3. Malformed requests sent directly over a raw AF_UNIX socket
 *      (bad magic, unknown op, oversized claimed body_len) — the
 *      server must reject cleanly without wedging or crashing, and
 *      the daemon must still answer a normal request afterwards.
 *
 * Build:  cc -O2 -Iinclude tests/test_state_api.c lib/libpicowal.a -o test_state_api
 * Run:    ./test_state_api /path/to/state.sock
 */

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "picowal_client.h"
#include "picowald.h"
#include "state_proto.h"

static int failed = 0;

#define CHECK(cond, what) do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", what, __FILE__, __LINE__); \
            failed = 1; \
        } \
    } while (0)

static int connect_raw(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, path, sizeof sa.sun_path - 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        int e = errno; close(fd); errno = e; return -1;
    }
    return fd;
}

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (w == 0) return -1;
        p += (size_t)w; n -= (size_t)w;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

/* Sends a raw, hand-built request header (optionally with a body) and
 * returns the response status byte, or -1 on connect/IO failure. */
static int raw_request(const char *sock, uint32_t magic, uint8_t version,
                       uint8_t op, uint16_t pack, uint32_t card,
                       uint32_t body_len, const void *body) {
    int fd = connect_raw(sock);
    if (fd < 0) return -1;
    pwstate_req_t req = { magic, version, op, pack, card, body_len };
    uint8_t hdr[PWSTATE_REQ_HDR_SIZE];
    pwstate_req_encode(&req, hdr);
    if (write_all(fd, hdr, sizeof hdr) != 0) { close(fd); return -1; }
    if (body && body_len) {
        if (write_all(fd, body, body_len) != 0) { close(fd); return -1; }
    }
    uint8_t rhdr[PWSTATE_RESP_HDR_SIZE];
    if (read_all(fd, rhdr, sizeof rhdr) != 0) { close(fd); return -1; }
    pwstate_resp_t resp;
    pwstate_resp_decode(rhdr, &resp);
    close(fd);
    return resp.status;
}

static void test_client_round_trip(const char *sock) {
    picowal_client_t *c = picowal_client_connect(sock);
    CHECK(c != NULL, "client connect");
    if (!c) return;

    const uint16_t pack = 9;
    const uint32_t card = 4242;
    const char msg[] = "hello state api";

    /* Missing-card behaviour before anything is written. */
    char buf[256]; uint32_t got = 0;
    picowal_api_status_t st = picowal_client_get(c, pack, card, buf, sizeof buf, &got);
    CHECK(st == PICOWAL_API_NOT_FOUND, "get before put -> NOT_FOUND");

    st = picowal_client_put(c, pack, card, msg, (uint32_t)sizeof msg);
    CHECK(st == PICOWAL_API_OK, "put ok");

    st = picowal_client_get(c, pack, card, buf, sizeof buf, &got);
    CHECK(st == PICOWAL_API_OK, "get ok");
    CHECK(got == sizeof msg, "get length matches");
    CHECK(memcmp(buf, msg, sizeof msg) == 0, "get content matches");

    for (int i = 0; i < 5; i++) {
        char body[16];
        snprintf(body, sizeof body, "row-%d", i);
        st = picowal_client_put(c, pack, (uint32_t)(card + 1 + i), body,
                                (uint32_t)strlen(body));
        CHECK(st == PICOWAL_API_OK, "list-fixture put");
    }

    uint32_t ids[64]; uint32_t count = 0;
    st = picowal_client_list(c, pack, ids, 64, &count);
    CHECK(st == PICOWAL_API_OK, "list ok");
    CHECK(count == 6, "list count (1 + 5 fixtures)");

    /* A tiny cap must never overflow the caller's array. */
    uint32_t small[2]; uint32_t small_count = 99;
    st = picowal_client_list(c, pack, small, 2, &small_count);
    CHECK(st == PICOWAL_API_OK, "capped list ok");
    CHECK(small_count == 2, "capped list respects max_cards");

    st = picowal_client_delete(c, pack, card);
    CHECK(st == PICOWAL_API_OK, "delete ok");
    st = picowal_client_get(c, pack, card, buf, sizeof buf, &got);
    CHECK(st == PICOWAL_API_NOT_FOUND, "get after delete -> NOT_FOUND");
    st = picowal_client_delete(c, pack, card);
    CHECK(st == PICOWAL_API_NOT_FOUND, "second delete -> NOT_FOUND");

    /* Out-of-range pack/card must be rejected client-side, without a
     * round trip to the server. */
    st = picowal_client_get(c, PICOWALD_PACK_MAX + 1, 0, buf, sizeof buf, &got);
    CHECK(st == PICOWAL_API_INVALID, "pack out of range -> INVALID");
    st = picowal_client_put(c, pack, PICOWALD_CARD_MAX + 1, msg, sizeof msg);
    CHECK(st == PICOWAL_API_INVALID, "card out of range -> INVALID");
    st = picowal_client_put(c, pack, card, msg, PWSTATE_MAX_BODY + 1);
    CHECK(st == PICOWAL_API_INVALID, "oversized put body -> INVALID");

    picowal_client_close(c);
}

static void test_malformed_requests(const char *sock) {
    uint8_t body[8] = {0};

    /* Bad magic. */
    int status = raw_request(sock, 0xDEADBEEF, PWSTATE_VERSION,
                             PWSTATE_OP_GET, 1, 1, 0, NULL);
    CHECK(status == PWSTATE_ERR_PROTOCOL, "bad magic -> protocol error");

    /* Bad version. */
    status = raw_request(sock, PWSTATE_MAGIC, 99,
                         PWSTATE_OP_GET, 1, 1, 0, NULL);
    CHECK(status == PWSTATE_ERR_PROTOCOL, "bad version -> protocol error");

    /* Unknown op. */
    status = raw_request(sock, PWSTATE_MAGIC, PWSTATE_VERSION,
                         0x77, 1, 1, 0, NULL);
    CHECK(status == PWSTATE_ERR_PROTOCOL, "unknown op -> protocol error");

    /* Pack out of range, sent raw (bypassing the client's own guard). */
    status = raw_request(sock, PWSTATE_MAGIC, PWSTATE_VERSION,
                         PWSTATE_OP_GET, 0xFFFF, 1, 0, NULL);
    CHECK(status == PICOWAL_API_INVALID, "raw pack out of range -> INVALID");

    /* Card out of range on a GET. */
    status = raw_request(sock, PWSTATE_MAGIC, PWSTATE_VERSION,
                         PWSTATE_OP_GET, 1, 0xFFFFFFFFu, 0, NULL);
    CHECK(status == PICOWAL_API_INVALID, "raw card out of range -> INVALID");

    /* Claimed body_len far beyond the protocol max — must be rejected
     * without the server trying to read a giant body. */
    status = raw_request(sock, PWSTATE_MAGIC, PWSTATE_VERSION,
                         PWSTATE_OP_PUT, 1, 1, 0xFFFFFFF0u, NULL);
    CHECK(status == PWSTATE_ERR_TOO_LARGE, "oversized body_len -> TOO_LARGE");

    /* Truncated request (fewer than the 16-byte header) — the server
     * must just drop the connection, not crash or hang. */
    int fd = connect_raw(sock);
    CHECK(fd >= 0, "connect for truncated request");
    if (fd >= 0) {
        uint8_t partial[4] = {1, 2, 3, 4};
        (void)write_all(fd, partial, sizeof partial);
        close(fd);
    }
    (void)body;

    /* The daemon must still be healthy after all of the above. */
    status = raw_request(sock, PWSTATE_MAGIC, PWSTATE_VERSION,
                         PWSTATE_OP_LIST, 1, 0, 64, NULL);
    CHECK(status == PICOWAL_API_OK, "daemon still responsive after malformed input");
}

int main(int argc, char **argv) {
    const char *sock = argc > 1 ? argv[1] : "/tmp/picowald-state-test.sock";
    test_client_round_trip(sock);
    test_malformed_requests(sock);
    if (failed) { fprintf(stderr, "SOME TESTS FAILED\n"); return 1; }
    printf("ALL OK\n");
    return 0;
}
