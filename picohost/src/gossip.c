/*
 * gossip.c — fixed-buffer UDP membership gossip.
 *
 * See include/gossip.h for the protocol overview. This file owns:
 *   - the on-the-wire digest packet format (fixed size, manual LE
 *     encode/decode via picowald's wire.h helpers — no struct blasting
 *     across the network),
 *   - HMAC-SHA256 packet authentication using pwtls's in-tree
 *     hmac_sha256() (see ../../pwtls, backed by metalserver's sha256.c
 *     — no third-party crypto),
 *   - the in-memory membership table (never persisted to picowald),
 *   - the worker thread: periodic digest fanout + bootstrap-ownership
 *     healing.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>

#include "gossip.h"
#include "dns_registration.h"
#include "wire.h"
#include "hmac.h"

/* ------------------------------------------------------------------ */
/* Wire format — fixed size, always sent/received in full. The actual
 * layout constants live in gossip.h (GOSSIP_WIRE_*) so tests can
 * hand-construct authenticated packets; alias them to the shorter
 * local names used throughout this file. */
/* ------------------------------------------------------------------ */

#define GOSSIP_MAGIC          GOSSIP_WIRE_MAGIC
#define GOSSIP_VERSION        GOSSIP_WIRE_VERSION
#define GOSSIP_MSG_DIGEST     GOSSIP_WIRE_MSG_DIGEST

#define GOSSIP_WIRE_NODE_ID    GOSSIP_WIRE_NODE_ID_SIZE
#define GOSSIP_WIRE_ADDRESS    GOSSIP_WIRE_ADDRESS_SIZE
#define GOSSIP_WIRE_MEMBERS    GOSSIP_WIRE_MEMBER_COUNT

#define GOSSIP_HDR_SIZE   GOSSIP_WIRE_HDR_SIZE
#define GOSSIP_ENTRY_SIZE GOSSIP_WIRE_ENTRY_SIZE
#define GOSSIP_MAC_SIZE   GOSSIP_WIRE_MAC_SIZE
#define GOSSIP_WIRE_SIZE  GOSSIP_WIRE_TOTAL_SIZE

/* ------------------------------------------------------------------ */
/* Timing / thresholds                                                 */
/* ------------------------------------------------------------------ */

#define GOSSIP_TICK_MS            500u
#define GOSSIP_DIGEST_EVERY_MS   1000u
#define GOSSIP_OWNER_EVERY_MS    6000u
#define GOSSIP_FANOUT               3
#define GOSSIP_SUSPECT_AFTER_SEC     5u
#define GOSSIP_DEAD_AFTER_SEC       12u
#define GOSSIP_REAP_AFTER_SEC       120u
#define GOSSIP_MAX_SKEW_SEC          30

/* ------------------------------------------------------------------ */
/* Membership table                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    char node_id[GOSSIP_NODE_ID_MAX + 1];
    char address[GOSSIP_ADDRESS_MAX + 1];
    uint16_t gossip_port;
    uint16_t repl_port;           /* raft transport port (advertised) */
    uint32_t incarnation;
    uint64_t last_seen_mono;      /* CLOCK_MONOTONIC seconds, local */
    uint64_t last_recv_timestamp; /* sender wallclock, for replay guard */
    uint32_t last_recv_sequence;
    gossip_peer_state_t state;
    bool is_self;
    bool is_placeholder;   /* seed row created from DNS before we ever
                            * hear from it directly — never advertised
                            * to others and never eligible to "own"
                            * the bootstrap record. */
    bool used;
} member_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static member_t g_members[GOSSIP_MAX_MEMBERS];

static char g_cluster_domain[256];
static char g_node_id[GOSSIP_NODE_ID_MAX + 1];
static char g_bootstrap_name[256];
static char g_dns_api_url[512];
static char g_dns_bearer_file[512];
static uint64_t g_cluster_hash;
static uint16_t g_repl_port;
static uint8_t  g_key[GOSSIP_KEY_MAX];
static size_t   g_key_len;
static uint32_t g_send_sequence;

static pthread_t g_thread;
static int g_sockfd = -1;
static int g_stopfd[2] = {-1, -1};
static volatile int g_running;

static bool node_id_shape_valid(const char *node_id) {
    if (!node_id[0]) return false;
    for (size_t i = 0; node_id[i]; i++) {
        unsigned char c = (unsigned char)node_id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' ||
              c == '.' || c == ':'))
            return false;
    }
    return true;
}

static uint64_t mono_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec;
}

static uint64_t wall_seconds(void) { return (uint64_t)time(NULL); }

static uint64_t fnv1a64(const char *s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 0x100000001b3ull;
    }
    return h;
}

/* ------------------------------------------------------------------ */
/* Membership table helpers — caller must hold g_lock.                */
/* ------------------------------------------------------------------ */

static member_t *find_member(const char *node_id) {
    for (int i = 0; i < GOSSIP_MAX_MEMBERS; i++) {
        if (g_members[i].used && strcmp(g_members[i].node_id, node_id) == 0)
            return &g_members[i];
    }
    return NULL;
}

/* Finds a free slot, or reclaims the oldest DEAD entry if the table is
 * full. Returns NULL only if the table is full of non-DEAD entries. */
static member_t *alloc_member(void) {
    for (int i = 0; i < GOSSIP_MAX_MEMBERS; i++) {
        if (!g_members[i].used) return &g_members[i];
    }
    member_t *oldest_dead = NULL;
    for (int i = 0; i < GOSSIP_MAX_MEMBERS; i++) {
        if (g_members[i].state == GOSSIP_PEER_DEAD &&
            (!oldest_dead || g_members[i].last_seen_mono < oldest_dead->last_seen_mono))
            oldest_dead = &g_members[i];
    }
    return oldest_dead;
}

static void age_and_reap_locked(void) {
    uint64_t now = mono_seconds();
    for (int i = 0; i < GOSSIP_MAX_MEMBERS; i++) {
        member_t *m = &g_members[i];
        if (!m->used || m->is_self) continue;
        uint64_t age = now >= m->last_seen_mono ? now - m->last_seen_mono : 0;
        if (age >= GOSSIP_DEAD_AFTER_SEC) m->state = GOSSIP_PEER_DEAD;
        else if (age >= GOSSIP_SUSPECT_AFTER_SEC) m->state = GOSSIP_PEER_SUSPECT;
        else m->state = GOSSIP_PEER_ALIVE;
        if (m->state == GOSSIP_PEER_DEAD && age >= GOSSIP_REAP_AFTER_SEC) {
            memset(m, 0, sizeof *m);
        }
    }
}

/* Computes the deterministic bootstrap owner: the lexicographically
 * smallest node id among currently ALIVE members (self included). */
static void compute_owner_locked(char out[GOSSIP_NODE_ID_MAX + 1]) {
    out[0] = '\0';
    for (int i = 0; i < GOSSIP_MAX_MEMBERS; i++) {
        member_t *m = &g_members[i];
        if (!m->used || m->is_placeholder || m->state != GOSSIP_PEER_ALIVE) continue;
        if (out[0] == '\0' || strcmp(m->node_id, out) < 0)
            strcpy(out, m->node_id);
    }
}

/* ------------------------------------------------------------------ */
/* Wire encode / decode                                                */
/* ------------------------------------------------------------------ */

static void put_fixed(uint8_t *dst, size_t cap, const char *s) {
    size_t n = strnlen(s, cap - 1);
    memcpy(dst, s, n);
    memset(dst + n, 0, cap - n);
}

static void encode_packet(uint8_t out[GOSSIP_WIRE_SIZE],
                          const member_t *entries, int count,
                          uint64_t timestamp, uint32_t sequence) {
    memset(out, 0, GOSSIP_WIRE_SIZE);
    wire_wr32(out + 0, GOSSIP_MAGIC);
    out[4] = GOSSIP_VERSION;
    out[5] = GOSSIP_MSG_DIGEST;
    wire_wr16(out + 6, (uint16_t)count);
    wire_wr64(out + 8, g_cluster_hash);
    put_fixed(out + 16, GOSSIP_WIRE_NODE_ID, g_node_id);
    wire_wr64(out + 80, timestamp);
    wire_wr32(out + 88, sequence);

    uint8_t *p = out + GOSSIP_HDR_SIZE;
    for (int i = 0; i < (int)GOSSIP_WIRE_MEMBERS; i++, p += GOSSIP_ENTRY_SIZE) {
        if (i >= count) continue;
        const member_t *m = &entries[i];
        put_fixed(p, GOSSIP_WIRE_NODE_ID, m->node_id);
        put_fixed(p + GOSSIP_WIRE_NODE_ID, GOSSIP_WIRE_ADDRESS, m->address);
        size_t off = GOSSIP_WIRE_NODE_ID + GOSSIP_WIRE_ADDRESS;
        wire_wr16(p + off, m->repl_port); off += 2; /* was reserved */
        wire_wr16(p + off, m->gossip_port); off += 2;
        wire_wr32(p + off, m->incarnation); off += 4;
        uint64_t now = mono_seconds();
        uint32_t age = (uint32_t)(now >= m->last_seen_mono ? now - m->last_seen_mono : 0);
        wire_wr32(p + off, age);
    }

    hmac_sha256(g_key, g_key_len, out, GOSSIP_WIRE_SIZE - GOSSIP_MAC_SIZE,
               out + GOSSIP_WIRE_SIZE - GOSSIP_MAC_SIZE);
}

typedef struct {
    uint16_t count;
    uint64_t cluster_hash;
    char sender_node_id[GOSSIP_NODE_ID_MAX + 1];
    uint64_t timestamp;
    uint32_t sequence;
    struct {
        char node_id[GOSSIP_NODE_ID_MAX + 1];
        char address[GOSSIP_ADDRESS_MAX + 1];
        uint16_t gossip_port;
        uint16_t repl_port;
        uint32_t incarnation;
        uint32_t age_seconds;
    } members[GOSSIP_WIRE_MEMBERS];
} decoded_packet_t;

/* Validates magic/version/mac/size and decodes into `out`. Returns 0
 * on a well-formed, authenticated packet; -1 otherwise (malformed or
 * bad MAC — caller must not distinguish further, both are just
 * "reject"). Does NOT check cluster/replay — caller does that so it
 * can log/count each rejection reason distinctly. */
static int decode_packet(const uint8_t *buf, size_t len, decoded_packet_t *out) {
    if (len != GOSSIP_WIRE_SIZE) return -1;
    if (wire_rd32(buf + 0) != GOSSIP_MAGIC) return -1;
    if (buf[4] != GOSSIP_VERSION) return -1;
    if (buf[5] != GOSSIP_MSG_DIGEST) return -1;

    uint8_t expected_mac[GOSSIP_MAC_SIZE];
    hmac_sha256(g_key, g_key_len, buf, GOSSIP_WIRE_SIZE - GOSSIP_MAC_SIZE, expected_mac);
    uint8_t diff = 0;
    for (size_t i = 0; i < GOSSIP_MAC_SIZE; i++)
        diff |= (uint8_t)(expected_mac[i] ^ buf[GOSSIP_WIRE_SIZE - GOSSIP_MAC_SIZE + i]);
    if (diff != 0) return -1;

    uint16_t count = wire_rd16(buf + 6);
    if (count > GOSSIP_WIRE_MEMBERS) return -1;
    out->count = count;
    out->cluster_hash = wire_rd64(buf + 8);
    memcpy(out->sender_node_id, buf + 16, GOSSIP_WIRE_NODE_ID);
    out->sender_node_id[GOSSIP_WIRE_NODE_ID - 1] = '\0';
    if (!node_id_shape_valid(out->sender_node_id)) return -1;
    out->timestamp = wire_rd64(buf + 80);
    out->sequence = wire_rd32(buf + 88);

    const uint8_t *p = buf + GOSSIP_HDR_SIZE;
    for (int i = 0; i < (int)GOSSIP_WIRE_MEMBERS; i++, p += GOSSIP_ENTRY_SIZE) {
        memcpy(out->members[i].node_id, p, GOSSIP_WIRE_NODE_ID);
        out->members[i].node_id[GOSSIP_WIRE_NODE_ID - 1] = '\0';
        memcpy(out->members[i].address, p + GOSSIP_WIRE_NODE_ID, GOSSIP_WIRE_ADDRESS);
        out->members[i].address[GOSSIP_WIRE_ADDRESS - 1] = '\0';
        size_t off = GOSSIP_WIRE_NODE_ID + GOSSIP_WIRE_ADDRESS;
        out->members[i].repl_port = wire_rd16(p + off); off += 2; /* was reserved */
        out->members[i].gossip_port = wire_rd16(p + off); off += 2;
        out->members[i].incarnation = wire_rd32(p + off); off += 4;
        out->members[i].age_seconds = wire_rd32(p + off);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Receive path                                                        */
/* ------------------------------------------------------------------ */

static void merge_member_locked(const char *node_id, const char *address,
                                uint16_t port, uint16_t repl_port,
                                uint32_t incarnation,
                                uint32_t reported_age, bool mark_seen_now) {
    if (strcmp(node_id, g_node_id) == 0) return; /* never overwrite self */
    member_t *m = find_member(node_id);
    if (!m) {
        m = alloc_member();
        if (!m) return; /* table full of live members — drop, bounded */
        memset(m, 0, sizeof *m);
        strncpy(m->node_id, node_id, GOSSIP_NODE_ID_MAX);
        m->used = true;
        m->state = GOSSIP_PEER_SUSPECT;
        uint64_t now = mono_seconds();
        m->last_seen_mono = now > reported_age ? now - reported_age : 0;
    }
    /* Higher incarnation always wins; same incarnation prefers fresher
     * (smaller reported age) information, or a direct hearing. */
    uint64_t now = mono_seconds();
    uint64_t candidate_seen = now > reported_age ? now - reported_age : 0;
    if (incarnation > m->incarnation ||
        (incarnation == m->incarnation && candidate_seen > m->last_seen_mono) ||
        mark_seen_now) {
        strncpy(m->address, address, GOSSIP_ADDRESS_MAX);
        m->gossip_port = port;
        if (repl_port) m->repl_port = repl_port;
        m->incarnation = incarnation;
        if (mark_seen_now) m->last_seen_mono = now;
        else if (candidate_seen > m->last_seen_mono) m->last_seen_mono = candidate_seen;
        if (m->state == GOSSIP_PEER_DEAD) m->state = GOSSIP_PEER_SUSPECT;
    }
}

static void handle_packet(const uint8_t *buf, size_t len,
                          const char *from_address, uint16_t from_port) {
    decoded_packet_t pkt;
    if (decode_packet(buf, len, &pkt) != 0) return; /* malformed or bad MAC */
    if (pkt.cluster_hash != g_cluster_hash) return;  /* wrong cluster */
    if (strcmp(pkt.sender_node_id, g_node_id) == 0) return; /* our own packet, looped back */

    uint64_t now_wall = wall_seconds();
    uint64_t skew = now_wall >= pkt.timestamp ? now_wall - pkt.timestamp
                                              : pkt.timestamp - now_wall;
    if (skew > GOSSIP_MAX_SKEW_SEC) return; /* stale or clock too far off */

    pthread_mutex_lock(&g_lock);
    member_t *sender = find_member(pkt.sender_node_id);
    if (sender) {
        bool replay = (pkt.timestamp < sender->last_recv_timestamp) ||
                     (pkt.timestamp == sender->last_recv_timestamp &&
                      pkt.sequence <= sender->last_recv_sequence);
        if (replay) { pthread_mutex_unlock(&g_lock); return; }
    }

    /* The sender always includes itself among its own member entries
     * (see send_digest_to's snapshot — self is always index 0 and
     * never DEAD), so pull its incarnation from there. The UDP source
     * address/port are authoritative for reachability: our socket is
     * bound (not just connected), so a peer's source port is always
     * its real listening gossip port. */
    uint32_t sender_incarnation = 0;
    uint16_t sender_repl_port = 0;
    for (int i = 0; i < pkt.count; i++) {
        if (strcmp(pkt.members[i].node_id, pkt.sender_node_id) == 0) {
            sender_incarnation = pkt.members[i].incarnation;
            sender_repl_port = pkt.members[i].repl_port;
            break;
        }
    }
    merge_member_locked(pkt.sender_node_id, from_address, from_port,
                       sender_repl_port, sender_incarnation, 0, true);

    for (int i = 0; i < pkt.count; i++) {
        if (strcmp(pkt.members[i].node_id, pkt.sender_node_id) == 0) continue;
        merge_member_locked(pkt.members[i].node_id, pkt.members[i].address,
                           pkt.members[i].gossip_port,
                           pkt.members[i].repl_port,
                           pkt.members[i].incarnation,
                           pkt.members[i].age_seconds, false);
    }

    member_t *s = find_member(pkt.sender_node_id);
    if (s) { s->last_recv_timestamp = pkt.timestamp; s->last_recv_sequence = pkt.sequence; }
    age_and_reap_locked();
    pthread_mutex_unlock(&g_lock);
}

/* ------------------------------------------------------------------ */
/* Send path                                                           */
/* ------------------------------------------------------------------ */

static void send_digest_to(const char *address, uint16_t port) {
    uint8_t pkt[GOSSIP_WIRE_SIZE];
    member_t snapshot[GOSSIP_WIRE_MEMBERS];
    int n = 0;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < GOSSIP_MAX_MEMBERS && n < (int)GOSSIP_WIRE_MEMBERS; i++) {
        if (g_members[i].used && !g_members[i].is_placeholder &&
            g_members[i].state != GOSSIP_PEER_DEAD)
            snapshot[n++] = g_members[i];
    }
    uint32_t seq = ++g_send_sequence;
    pthread_mutex_unlock(&g_lock);

    encode_packet(pkt, snapshot, n, wall_seconds(), seq);

    struct sockaddr_storage ss;
    socklen_t sslen;
    struct sockaddr_in sin;
    struct sockaddr_in6 sin6;
    memset(&sin, 0, sizeof sin);
    memset(&sin6, 0, sizeof sin6);
    if (inet_pton(AF_INET, address, &sin.sin_addr) == 1) {
        sin.sin_family = AF_INET;
        sin.sin_port = htons(port);
        memcpy(&ss, &sin, sizeof sin);
        sslen = sizeof sin;
    } else if (inet_pton(AF_INET6, address, &sin6.sin6_addr) == 1) {
        sin6.sin6_family = AF_INET6;
        sin6.sin6_port = htons(port);
        memcpy(&ss, &sin6, sizeof sin6);
        sslen = sizeof sin6;
    } else {
        return;
    }
    (void)!sendto(g_sockfd, pkt, sizeof pkt, 0, (struct sockaddr *)&ss, sslen);
}

static void fanout_digest_locked_copy(char targets_addr[GOSSIP_FANOUT][GOSSIP_ADDRESS_MAX + 1],
                                     uint16_t targets_port[GOSSIP_FANOUT], int *out_n) {
    static int rotor;
    int n = 0;
    pthread_mutex_lock(&g_lock);
    int total = 0;
    for (int i = 0; i < GOSSIP_MAX_MEMBERS; i++)
        if (g_members[i].used && !g_members[i].is_self &&
            g_members[i].state != GOSSIP_PEER_DEAD)
            total++;
    if (total > 0) {
        int start = rotor % total;
        int seen = 0;
        for (int i = 0; i < GOSSIP_MAX_MEMBERS && n < GOSSIP_FANOUT; i++) {
            if (!g_members[i].used || g_members[i].is_self ||
                g_members[i].state == GOSSIP_PEER_DEAD)
                continue;
            if (seen++ < start) continue;
            strcpy(targets_addr[n], g_members[i].address);
            targets_port[n] = g_members[i].gossip_port;
            n++;
        }
        /* wrap to pick up entries before `start` if fanout not yet filled */
        for (int i = 0; i < GOSSIP_MAX_MEMBERS && n < GOSSIP_FANOUT; i++) {
            if (!g_members[i].used || g_members[i].is_self ||
                g_members[i].state == GOSSIP_PEER_DEAD)
                continue;
            bool dup = false;
            for (int k = 0; k < n; k++)
                if (strcmp(targets_addr[k], g_members[i].address) == 0 &&
                    targets_port[k] == g_members[i].gossip_port) dup = true;
            if (!dup) { strcpy(targets_addr[n], g_members[i].address);
                       targets_port[n] = g_members[i].gossip_port; n++; }
        }
        rotor++;
    }
    pthread_mutex_unlock(&g_lock);
    *out_n = n;
}

/* ------------------------------------------------------------------ */
/* Bootstrap ownership healing                                         */
/* ------------------------------------------------------------------ */

static uint32_t owner_jitter(void) {
    uint32_t h = (uint32_t)fnv1a64(g_node_id);
    return h % (GOSSIP_OWNER_EVERY_MS / 4);
}

static void maybe_reconcile_bootstrap(void) {
    if (!g_bootstrap_name[0] || !g_dns_api_url[0] || !g_dns_bearer_file[0]) return;

    char owner[GOSSIP_NODE_ID_MAX + 1];
    char self_address[GOSSIP_ADDRESS_MAX + 1];
    pthread_mutex_lock(&g_lock);
    compute_owner_locked(owner);
    member_t *self = find_member(g_node_id);
    if (self) strcpy(self_address, self->address); else self_address[0] = '\0';
    pthread_mutex_unlock(&g_lock);

    if (owner[0] == '\0' || strcmp(owner, g_node_id) != 0 || !self_address[0]) return;

    bool conflict = false;
    int status = picohost_dns_reconcile(g_dns_api_url, g_dns_bearer_file,
                                        g_bootstrap_name, self_address, &conflict);
    if (status == 200 || status == 201) {
        fprintf(stderr, "picohost: gossip owner %s reconciled bootstrap %s -> %s\n",
                g_node_id, g_bootstrap_name, self_address);
    } else if (conflict) {
        fprintf(stderr, "picohost: gossip owner %s: bootstrap %s owned by another principal\n",
                g_node_id, g_bootstrap_name);
    } else if (status > 0) {
        fprintf(stderr, "picohost: gossip owner %s: bootstrap reconcile HTTP %d\n",
                g_node_id, status);
    }
}

/* ------------------------------------------------------------------ */
/* Worker thread                                                       */
/* ------------------------------------------------------------------ */

static void *gossip_thread(void *arg) {
    (void)arg;
    /* Both timers are seeded to "now" rather than 0 so the first
     * owner-reconcile check doesn't fire immediately on a freshly
     * started node — before it has had any chance to hear from its
     * seed via gossip, a lone node trivially "elects" itself as the
     * only ALIVE member and would otherwise race to steal bootstrap
     * ownership away from a perfectly healthy existing owner. Digest
     * sends are similarly delayed by one interval, which is harmless
     * (the seed is also kicked immediately at picohost_gossip_start). */
    struct timespec start_ts; clock_gettime(CLOCK_MONOTONIC, &start_ts);
    uint64_t last_digest_ms = (uint64_t)start_ts.tv_sec * 1000u + (uint64_t)(start_ts.tv_nsec / 1000000);
    uint64_t last_owner_ms = last_digest_ms;
    struct pollfd pfd[2] = {
        { .fd = g_sockfd, .events = POLLIN },
        { .fd = g_stopfd[0], .events = POLLIN },
    };
    while (g_running) {
        int n = poll(pfd, 2, (int)GOSSIP_TICK_MS);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (pfd[1].revents & POLLIN) break;
        if (n > 0 && (pfd[0].revents & POLLIN)) {
            uint8_t buf[GOSSIP_WIRE_SIZE + 1];
            struct sockaddr_storage from;
            socklen_t fromlen = sizeof from;
            ssize_t got = recvfrom(g_sockfd, buf, sizeof buf, 0,
                                   (struct sockaddr *)&from, &fromlen);
            if (got > 0) {
                char addrtext[GOSSIP_ADDRESS_MAX + 1] = {0};
                uint16_t port = 0;
                if (from.ss_family == AF_INET) {
                    struct sockaddr_in *sin = (struct sockaddr_in *)&from;
                    inet_ntop(AF_INET, &sin->sin_addr, addrtext, sizeof addrtext);
                    port = ntohs(sin->sin_port);
                } else if (from.ss_family == AF_INET6) {
                    struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&from;
                    inet_ntop(AF_INET6, &sin6->sin6_addr, addrtext, sizeof addrtext);
                    port = ntohs(sin6->sin6_port);
                }
                if (addrtext[0]) handle_packet(buf, (size_t)got, addrtext, port);
            }
        }

        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now_ms = (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);

        if (now_ms - last_digest_ms >= GOSSIP_DIGEST_EVERY_MS) {
            last_digest_ms = now_ms;
            pthread_mutex_lock(&g_lock);
            age_and_reap_locked();
            pthread_mutex_unlock(&g_lock);

            char targets_addr[GOSSIP_FANOUT][GOSSIP_ADDRESS_MAX + 1];
            uint16_t targets_port[GOSSIP_FANOUT];
            int tn = 0;
            fanout_digest_locked_copy(targets_addr, targets_port, &tn);
            for (int i = 0; i < tn; i++) send_digest_to(targets_addr[i], targets_port[i]);
        }

        if (now_ms - last_owner_ms >= GOSSIP_OWNER_EVERY_MS + owner_jitter()) {
            last_owner_ms = now_ms;
            maybe_reconcile_bootstrap();
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Start / stop                                                        */
/* ------------------------------------------------------------------ */

static int read_key_file(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0077) != 0) {
        close(fd); errno = EACCES; return -1;
    }
    uint8_t buf[GOSSIP_KEY_MAX + 1];
    ssize_t n;
    do { n = read(fd, buf, sizeof buf); } while (n < 0 && errno == EINTR);
    int saved = errno;
    close(fd);
    if (n <= 0 || (size_t)n > GOSSIP_KEY_MAX) { errno = n < 0 ? saved : EOVERFLOW; return -1; }
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) n--;
    if (n == 0) { errno = EINVAL; return -1; }
    memcpy(g_key, buf, (size_t)n);
    g_key_len = (size_t)n;
    return 0;
}

int picohost_gossip_start(const picohost_gossip_config_t *cfg) {
    if (g_running) { errno = EALREADY; return -1; }
    if (!cfg || !cfg->cluster_domain || !cfg->node_id || !cfg->bind_address ||
        !cfg->key_file || cfg->port == 0) {
        errno = EINVAL; return -1;
    }
    if (strlen(cfg->cluster_domain) >= sizeof g_cluster_domain ||
        strlen(cfg->node_id) > GOSSIP_NODE_ID_MAX) {
        errno = EINVAL; return -1;
    }

    memset(g_members, 0, sizeof g_members);
    g_send_sequence = 0;
    g_repl_port = cfg->repl_port;
    strcpy(g_cluster_domain, cfg->cluster_domain);
    strcpy(g_node_id, cfg->node_id);
    g_cluster_hash = fnv1a64(g_cluster_domain);
    g_bootstrap_name[0] = g_dns_api_url[0] = g_dns_bearer_file[0] = '\0';
    if (cfg->bootstrap_name) snprintf(g_bootstrap_name, sizeof g_bootstrap_name, "%s", cfg->bootstrap_name);
    if (cfg->dns_api_url) snprintf(g_dns_api_url, sizeof g_dns_api_url, "%s", cfg->dns_api_url);
    if (cfg->dns_bearer_file) snprintf(g_dns_bearer_file, sizeof g_dns_bearer_file, "%s", cfg->dns_bearer_file);

    if (read_key_file(cfg->key_file) != 0) return -1;

    /* Seed the table with self (always ALIVE). */
    member_t *self = &g_members[0];
    memset(self, 0, sizeof *self);
    strcpy(self->node_id, g_node_id);
    strncpy(self->address, cfg->bind_address, GOSSIP_ADDRESS_MAX);
    self->gossip_port = cfg->port;
    self->repl_port = g_repl_port;
    self->incarnation = (uint32_t)wall_seconds();
    self->last_seen_mono = mono_seconds();
    self->state = GOSSIP_PEER_ALIVE;
    self->is_self = true;
    self->used = true;

    if (cfg->seed_address && cfg->seed_address[0] && cfg->seed_port) {
        member_t *seed = &g_members[1];
        memset(seed, 0, sizeof *seed);
        snprintf(seed->node_id, sizeof seed->node_id, "?seed-%s", cfg->seed_address);
        strncpy(seed->address, cfg->seed_address, GOSSIP_ADDRESS_MAX);
        seed->gossip_port = cfg->seed_port;
        seed->state = GOSSIP_PEER_SUSPECT;
        seed->last_seen_mono = mono_seconds();
        seed->is_placeholder = true;
        seed->used = true;
    }

    struct sockaddr_storage ss;
    socklen_t sslen;
    struct sockaddr_in sin;
    struct sockaddr_in6 sin6;
    memset(&sin, 0, sizeof sin);
    memset(&sin6, 0, sizeof sin6);
    int family;
    if (inet_pton(AF_INET, cfg->bind_address, &sin.sin_addr) == 1) {
        family = AF_INET;
        sin.sin_family = AF_INET;
        sin.sin_port = htons(cfg->port);
        memcpy(&ss, &sin, sizeof sin);
        sslen = sizeof sin;
    } else if (inet_pton(AF_INET6, cfg->bind_address, &sin6.sin6_addr) == 1) {
        family = AF_INET6;
        sin6.sin6_family = AF_INET6;
        sin6.sin6_port = htons(cfg->port);
        memcpy(&ss, &sin6, sizeof sin6);
        sslen = sizeof sin6;
    } else {
        memset(g_key, 0, sizeof g_key);
        errno = EINVAL; return -1;
    }

    g_sockfd = socket(family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (g_sockfd < 0) { memset(g_key, 0, sizeof g_key); return -1; }
    if (bind(g_sockfd, (struct sockaddr *)&ss, sslen) != 0) {
        int err = errno; close(g_sockfd); g_sockfd = -1;
        memset(g_key, 0, sizeof g_key); errno = err; return -1;
    }
    if (pipe2(g_stopfd, O_NONBLOCK | O_CLOEXEC) != 0) {
        int err = errno; close(g_sockfd); g_sockfd = -1;
        memset(g_key, 0, sizeof g_key); errno = err; return -1;
    }

    g_running = 1;
    if (pthread_create(&g_thread, NULL, gossip_thread, NULL) != 0) {
        int err = errno;
        g_running = 0;
        close(g_sockfd); g_sockfd = -1;
        close(g_stopfd[0]); close(g_stopfd[1]); g_stopfd[0] = g_stopfd[1] = -1;
        memset(g_key, 0, sizeof g_key);
        errno = err; return -1;
    }

    /* Kick discovery immediately rather than waiting for the first
     * tick, if we have a seed. */
    if (cfg->seed_address && cfg->seed_address[0] && cfg->seed_port)
        send_digest_to(cfg->seed_address, cfg->seed_port);
    return 0;
}

void picohost_gossip_stop(void) {
    if (!g_running) return;
    g_running = 0;
    if (g_stopfd[1] >= 0) { char c = 0; (void)!write(g_stopfd[1], &c, 1); }
    pthread_join(g_thread, NULL);
    if (g_stopfd[0] >= 0) { close(g_stopfd[0]); close(g_stopfd[1]); g_stopfd[0] = g_stopfd[1] = -1; }
    if (g_sockfd >= 0) { close(g_sockfd); g_sockfd = -1; }
    memset(g_key, 0, sizeof g_key);
    g_key_len = 0;
}

int picohost_gossip_snapshot(picohost_gossip_member_view_t *out, int max,
                             int *out_count,
                             char out_bootstrap_owner[GOSSIP_NODE_ID_MAX + 1]) {
    if (out_count) *out_count = 0;
    if (out_bootstrap_owner) out_bootstrap_owner[0] = '\0';
    if (!g_running) return -1;

    pthread_mutex_lock(&g_lock);
    age_and_reap_locked();
    if (out_bootstrap_owner) compute_owner_locked(out_bootstrap_owner);
    int n = 0;
    uint64_t now = mono_seconds();
    for (int i = 0; i < GOSSIP_MAX_MEMBERS && n < max; i++) {
        member_t *m = &g_members[i];
        if (!m->used || m->is_placeholder) continue; /* skip placeholder seed entries */
        picohost_gossip_member_view_t *v = &out[n++];
        strcpy(v->node_id, m->node_id);
        strcpy(v->address, m->address);
        v->gossip_port = m->gossip_port;
        v->repl_port = m->repl_port;
        v->incarnation = m->incarnation;
        v->age_seconds = (uint32_t)(now >= m->last_seen_mono ? now - m->last_seen_mono : 0);
        v->state = m->state;
        v->is_self = m->is_self;
    }
    pthread_mutex_unlock(&g_lock);
    if (out_count) *out_count = n;
    return 0;
}
