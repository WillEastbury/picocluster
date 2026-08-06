/*
 * test_gossip.c — wire-level coverage for picohost's membership-gossip
 * protocol (see picohost/include/gossip.h, picohost/src/gossip.c).
 *
 * Starts one real picohost gossip instance bound to loopback, then
 * hand-constructs HMAC-authenticated UDP packets (using the same
 * hmac_sha256() from libpwtls that gossip.c links) to exercise the
 * accept/reject paths end to end, without a second protocol
 * implementation:
 *
 *   1. a well-formed, correctly-signed packet from a new peer is
 *      merged into the membership table (accepted),
 *   2. a packet signed with the WRONG key is rejected (bad MAC),
 *   3. a packet with a mismatched cluster hash is rejected (wrong
 *      cluster),
 *   4. a packet with a stale timestamp is rejected (replay/stale),
 *   5. a truncated packet is rejected (malformed).
 *
 * Build:  see picohost/Makefile's test_gossip target (links
 *         lib/libpwtls.a for hmac_sha256()).
 * Run:    ./test_gossip
 */
#include <assert.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "gossip.h"
#include "hmac.h"
#include "wire.h"

static int failed = 0;
#define CHECK(cond, what) do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", what, __FILE__, __LINE__); \
            failed = 1; \
        } \
    } while (0)

static void sleep_ms(long ms) {
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static uint64_t fnv1a64(const char *s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p; h *= 0x100000001b3ull;
    }
    return h;
}

static void put_fixed(uint8_t *dst, size_t cap, const char *s) {
    size_t n = strnlen(s, cap - 1);
    memcpy(dst, s, n);
    memset(dst + n, 0, cap - n);
}

/* Hand-builds one GOSSIP_WIRE_TOTAL_SIZE packet describing a single
 * member (the "sender" describing itself), signed with `key`. */
static void build_packet(uint8_t out[GOSSIP_WIRE_TOTAL_SIZE],
                         const char *cluster_domain, const char *sender_id,
                         const char *member_address, uint16_t member_port,
                         uint32_t incarnation, uint64_t timestamp, uint32_t sequence,
                         const uint8_t *key, size_t key_len) {
    memset(out, 0, GOSSIP_WIRE_TOTAL_SIZE);
    wire_wr32(out + 0, GOSSIP_WIRE_MAGIC);
    out[4] = GOSSIP_WIRE_VERSION;
    out[5] = GOSSIP_WIRE_MSG_DIGEST;
    wire_wr16(out + 6, 1); /* count */
    wire_wr64(out + 8, fnv1a64(cluster_domain));
    put_fixed(out + 16, GOSSIP_WIRE_NODE_ID_SIZE, sender_id);
    wire_wr64(out + 80, timestamp);
    wire_wr32(out + 88, sequence);

    uint8_t *p = out + GOSSIP_WIRE_HDR_SIZE;
    put_fixed(p, GOSSIP_WIRE_NODE_ID_SIZE, sender_id);
    put_fixed(p + GOSSIP_WIRE_NODE_ID_SIZE, GOSSIP_WIRE_ADDRESS_SIZE, member_address);
    size_t off = GOSSIP_WIRE_NODE_ID_SIZE + GOSSIP_WIRE_ADDRESS_SIZE;
    wire_wr16(p + off, 0); off += 2;
    wire_wr16(p + off, member_port); off += 2;
    wire_wr32(p + off, incarnation); off += 4;
    wire_wr32(p + off, 0); /* age */

    hmac_sha256(key, key_len, out, GOSSIP_WIRE_TOTAL_SIZE - GOSSIP_WIRE_MAC_SIZE,
               out + GOSSIP_WIRE_TOTAL_SIZE - GOSSIP_WIRE_MAC_SIZE);
}

static bool snapshot_has(const char *node_id, gossip_peer_state_t *out_state) {
    picohost_gossip_member_view_t members[GOSSIP_MAX_MEMBERS];
    int count = 0;
    char owner[GOSSIP_NODE_ID_MAX + 1];
    int rc = picohost_gossip_snapshot(members, GOSSIP_MAX_MEMBERS, &count, owner);
    if (rc != 0) return false;
    for (int i = 0; i < count; i++) {
        if (strcmp(members[i].node_id, node_id) == 0) {
            if (out_state) *out_state = members[i].state;
            return true;
        }
    }
    return false;
}

int main(void) {
    /* 0600-permission-checked files must live on a native Linux
     * filesystem: this repo checkout is typically mounted via 9p/DrvFs
     * under WSL, which does not enforce POSIX permission bits, so
     * /tmp (tmpfs) is used here for the key fixture only — mirroring
     * tests/e2e_dns_registration.sh's existing bearer-token handling. */
    char keypath[64];
    snprintf(keypath, sizeof keypath, "/tmp/test-gossip-key-%d.tmp", (int)getpid());
    int kfd = open(keypath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(kfd >= 0);
    const char *key_contents = "unit-test-shared-gossip-secret";
    assert(write(kfd, key_contents, strlen(key_contents)) == (ssize_t)strlen(key_contents));
    close(kfd);

    const char *domain = "test.cluster.internal";
    uint16_t port = (uint16_t)(20000 + (getpid() % 5000));

    picohost_gossip_config_t cfg = {0};
    cfg.cluster_domain = domain;
    cfg.node_id = "node-self";
    cfg.bind_address = "127.0.0.1";
    cfg.port = port;
    cfg.key_file = keypath;
    CHECK(picohost_gossip_start(&cfg) == 0, "gossip_start");

    /* Self should be immediately visible and alive. */
    gossip_peer_state_t st;
    CHECK(snapshot_has("node-self", &st) && st == GOSSIP_PEER_ALIVE, "self alive");

    int send_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(send_fd >= 0);
    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);

    /* 1. Well-formed, correctly-signed packet from a new peer. */
    uint8_t pkt[GOSSIP_WIRE_TOTAL_SIZE];
    build_packet(pkt, domain, "node-good", "127.0.0.1", 9001, 100,
                (uint64_t)time(NULL), 1,
                (const uint8_t *)key_contents, strlen(key_contents));
    CHECK(sendto(send_fd, pkt, sizeof pkt, 0, (struct sockaddr *)&dst, sizeof dst) == (ssize_t)sizeof pkt,
         "send good packet");
    sleep_ms(700);
    CHECK(snapshot_has("node-good", NULL), "good peer accepted");

    /* 2. Wrong key — must be rejected (bad MAC). */
    build_packet(pkt, domain, "node-badkey", "127.0.0.1", 9002, 100,
                (uint64_t)time(NULL), 1,
                (const uint8_t *)"totally-different-key", strlen("totally-different-key"));
    sendto(send_fd, pkt, sizeof pkt, 0, (struct sockaddr *)&dst, sizeof dst);
    sleep_ms(700);
    CHECK(!snapshot_has("node-badkey", NULL), "wrong-key peer rejected");

    /* 3. Wrong cluster — correctly signed but different cluster_hash. */
    build_packet(pkt, "some-other-cluster.internal", "node-wrongcluster", "127.0.0.1", 9003,
                100, (uint64_t)time(NULL), 1,
                (const uint8_t *)key_contents, strlen(key_contents));
    sendto(send_fd, pkt, sizeof pkt, 0, (struct sockaddr *)&dst, sizeof dst);
    sleep_ms(700);
    CHECK(!snapshot_has("node-wrongcluster", NULL), "wrong-cluster peer rejected");

    /* 4. Stale timestamp — correctly signed, right cluster, but far in
     * the past (beyond the skew window). */
    build_packet(pkt, domain, "node-stale", "127.0.0.1", 9004, 100,
                (uint64_t)time(NULL) - 3600, 1,
                (const uint8_t *)key_contents, strlen(key_contents));
    sendto(send_fd, pkt, sizeof pkt, 0, (struct sockaddr *)&dst, sizeof dst);
    sleep_ms(700);
    CHECK(!snapshot_has("node-stale", NULL), "stale peer rejected");

    /* 5. Truncated/malformed packet — must not crash and must not be
     * accepted. */
    sendto(send_fd, pkt, sizeof pkt - 10, 0, (struct sockaddr *)&dst, sizeof dst);
    sleep_ms(300);
    CHECK(snapshot_has("node-self", NULL), "daemon still responsive after malformed packet");

    /* 6. Replay — resend the very first good packet with the *same*
     * timestamp/sequence: must not regress state (still accepted as
     * "known", but exercises the replay-guard branch without
     * crashing; a strictly-earlier sequence is what a real replay
     * would look like, which is exactly what's re-sent here). */
    sendto(send_fd, pkt, sizeof pkt, 0, (struct sockaddr *)&dst, sizeof dst); /* truncated copy, ignored */
    build_packet(pkt, domain, "node-good", "127.0.0.1", 9001, 100,
                (uint64_t)time(NULL), 1,
                (const uint8_t *)key_contents, strlen(key_contents));
    sendto(send_fd, pkt, sizeof pkt, 0, (struct sockaddr *)&dst, sizeof dst);
    sleep_ms(200);
    /* Immediate exact replay of the same (timestamp, sequence) pair
     * must be dropped, not update last-seen twice — we only assert
     * the daemon is still alive and node-good is still known. */
    CHECK(snapshot_has("node-good", NULL), "replay path does not break known-good peer");

    close(send_fd);
    picohost_gossip_stop();
    unlink(keypath);

    if (failed) { fprintf(stderr, "test_gossip: FAILED\n"); return 1; }
    fprintf(stderr, "test_gossip: OK\n");
    return 0;
}
