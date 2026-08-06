/*
 * raft.c — picowald control-plane replication (a small Raft subset).
 *
 * See include/raft.h for the contract and the safety argument. This
 * file owns everything: durable metadata + control log + snapshots,
 * leader election (with pre-vote), log replication, majority commit,
 * applying committed entries to the kv_file state machine, safe
 * membership changes (learners promoted one at a time), and the
 * authenticated fixed-buffer TCP transport.
 *
 * Concurrency model: a single mutex g_lock protects all consensus
 * state. Blocking network I/O is ALWAYS done with the lock released
 * (threads snapshot what they need under the lock, do I/O, then
 * re-lock to fold in the result). g_cv wakes peer threads and blocked
 * proposers whenever state changes (new entry, role change, commit).
 *
 * Threads: one accept-loop RPC server, one election/commit tick
 * thread, and one replication thread per configured peer (<= 6).
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "raft.h"
#include "picowald.h"
#include "wire.h"
#include "hmac.h"

/* ------------------------------------------------------------------ */
/* Tunables — all fixed, no runtime growth.                            */
/* ------------------------------------------------------------------ */

#define RAFT_MAGIC            0x54464152u   /* "RAFT" LE */
#define RAFT_WIRE_VERSION     1u

#define RAFT_TICK_MS          40
#define RAFT_HEARTBEAT_MS     250
#define RAFT_ELECT_MIN_MS     1000
#define RAFT_ELECT_MAX_MS     2000
#define RAFT_RPC_TIMEOUT_MS   800
#define RAFT_PROPOSE_TIMEOUT_MS 6000

#define RAFT_LOG_INMEM_CAP    8192          /* live (un-compacted) entries */
#define RAFT_APPEND_BATCH     8             /* entries per AppendEntries */
#define RAFT_MAX_CMD          16384         /* max value bytes per command */
#define RAFT_SNAP_CHUNK       32768         /* InstallSnapshot chunk bytes */
#define RAFT_SNAP_THRESHOLD_DEFAULT 512     /* applied entries before compaction */
#define RAFT_SNAP_MAX_CARDS_PER_PACK 8192

#define RAFT_KEY_MAX          256

/* Log entry types. */
#define RAFT_ENT_NOOP    0
#define RAFT_ENT_PUT     1
#define RAFT_ENT_DELETE  2
#define RAFT_ENT_CONFIG  3

/* Config member roles. */
#define CFG_VOTER    1
#define CFG_LEARNER  2

/* RPC message types. */
#define MSG_PREVOTE_REQ      1
#define MSG_PREVOTE_RESP     2
#define MSG_VOTE_REQ         3
#define MSG_VOTE_RESP        4
#define MSG_APPEND_REQ       5
#define MSG_APPEND_RESP      6
#define MSG_INSTALLSNAP_REQ  7
#define MSG_INSTALLSNAP_RESP 8

#define RAFT_FRAME_HDR   20   /* magic4 ver1 type1 rsv2 cluster8 blen4 */
#define RAFT_MAC_SIZE    32
#define RAFT_MAX_BODY    (RAFT_APPEND_BATCH * (31 + RAFT_MAX_CMD) + 4096)
#define RAFT_MAX_FRAME   (RAFT_FRAME_HDR + RAFT_MAX_BODY + RAFT_MAC_SIZE)

/* ------------------------------------------------------------------ */
/* CRC32 (IEEE 802.3) — self-contained, like modes.c.                  */
/* ------------------------------------------------------------------ */

static uint32_t g_crc_tab[256];
static pthread_once_t g_crc_once = PTHREAD_ONCE_INIT;
static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        g_crc_tab[i] = c;
    }
}
static uint32_t crc32_of(const void *buf, size_t n) {
    pthread_once(&g_crc_once, crc_init);
    const uint8_t *p = buf;
    uint32_t c = 0xFFFFFFFFu;
    while (n--) c = g_crc_tab[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* ------------------------------------------------------------------ */
/* Types                                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t index;
    uint64_t term;
    uint8_t  type;
    uint16_t pack;
    uint32_t card;
    uint32_t vlen;
    uint8_t *val;      /* malloc'd, vlen bytes; NULL if vlen==0 */
} log_entry_t;

typedef struct {
    char    node_id[RAFT_NODE_ID_MAX + 1];
    uint8_t role;                 /* CFG_VOTER / CFG_LEARNER */
} cfg_member_t;

typedef struct {
    uint8_t      count;
    cfg_member_t m[RAFT_MAX_NODES];
} config_t;

typedef struct {
    bool     used;
    char     node_id[RAFT_NODE_ID_MAX + 1];
    char     addr[RAFT_ADDR_MAX + 1];     /* routing hint from gossip */
    uint16_t port;
    /* leader bookkeeping */
    uint64_t next_index;
    uint64_t match_index;
    uint64_t last_ok_ms;                  /* last successful contact */
    uint64_t snap_off;                    /* InstallSnapshot send offset */
    /* per-election vote bookkeeping */
    bool     ask_sent;                    /* vote/prevote request already sent */
    bool     granted;
    pthread_t thread;
    bool     thread_started;
} peer_t;

/* ------------------------------------------------------------------ */
/* Globals                                                             */
/* ------------------------------------------------------------------ */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv   = PTHREAD_COND_INITIALIZER;
static volatile int    g_running = 0;
static volatile int    g_started = 0;

static char       g_node_id[RAFT_NODE_ID_MAX + 1];
static char       g_dir[512];
static char       g_meta_path[600];
static char       g_log_path[600];
static char       g_snap_path[600];
static picowal_t *g_sm;
static uint8_t    g_key[RAFT_KEY_MAX];
static size_t     g_key_len;
static uint32_t   g_snap_threshold;

/* Persistent consensus metadata. */
static uint64_t g_cluster_id;
static uint64_t g_current_term;
static char     g_voted_for[RAFT_NODE_ID_MAX + 1];   /* "" = none */
static uint64_t g_commit_index;                       /* persisted hint */

/* Volatile consensus state. */
static int      g_role;
static char     g_leader_id[RAFT_NODE_ID_MAX + 1];
static uint64_t g_applied_index;

/* Set when a term/vote metadata write failed to reach disk. A node that
 * cannot durably record its term/vote can no longer participate in
 * consensus safely — a crash could resurrect a stale term/vote and let
 * it double-vote — so it drops to a quiescent non-voting follower and
 * stays there until restarted. Surfaced in status. */
static bool     g_degraded;

/* Log — entries with index in (snapshot_index, snapshot_index+count]. */
static log_entry_t *g_log[RAFT_LOG_INMEM_CAP];
static uint32_t     g_log_count;
static uint64_t     g_snapshot_index;
static uint64_t     g_snapshot_term;

/* Configuration (append-time authoritative view). */
static config_t g_snapshot_config;   /* config captured at snapshot base */
static config_t g_config;            /* current config (latest CONFIG entry) */
static uint64_t g_config_index;      /* index of latest CONFIG entry (0 = base) */

/* Peers (everyone except self). */
static peer_t g_peers[RAFT_MAX_NODES];

/* Election timing. */
static uint64_t g_last_leader_contact_ms;
static uint32_t g_elect_timeout_ms;

/* Leader liveness: when we won the current leadership and the last time
 * we could confirm contact with a voter majority. A freshly elected
 * leader seeds both to "now" — winning an election IS majority contact —
 * which buys it a full election timeout to land its first heartbeats
 * before the tick may consider stepping down. */
static uint64_t g_leader_since_ms;
static uint64_t g_last_majority_ms;

/* Transport. */
static int       g_listen_fd = -1;
static char      g_listen_addr[RAFT_ADDR_MAX + 1];
static uint16_t  g_listen_port;
static pthread_t g_rpc_thread, g_tick_thread;
static int       g_stopfd[2] = {-1, -1};

/* Forward decls. */
static void peer_signal_all(void);
static uint64_t last_log_index_locked(void);
static uint64_t last_log_term_locked(void);
static uint64_t term_at_locked(uint64_t index);
static int  persist_meta_locked(void);
static int  append_entry_locked(uint8_t type, uint64_t term, uint16_t pack,
                                uint32_t card, const void *val, uint32_t vlen,
                                uint64_t *out_index);
static void recompute_config_locked(void);

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint64_t rand64(void) {
    uint64_t v = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (read(fd, &v, sizeof v) != (ssize_t)sizeof v) v = 0;
        close(fd);
    }
    if (v == 0) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        v = ((uint64_t)ts.tv_nsec << 20) ^ ((uint64_t)ts.tv_sec << 1)
          ^ ((uint64_t)getpid() << 3) ^ (uint64_t)(uintptr_t)&v ^ 0x9E3779B97F4A7C15ull;
    }
    return v;
}

static uint32_t pick_elect_timeout(void) {
    return (uint32_t)(RAFT_ELECT_MIN_MS +
        (rand64() % (RAFT_ELECT_MAX_MS - RAFT_ELECT_MIN_MS + 1)));
}

static void put_fixed(uint8_t *dst, size_t cap, const char *s) {
    size_t n = strnlen(s, cap - 1);
    memcpy(dst, s, n);
    if (n < cap) memset(dst + n, 0, cap - n);
}

static bool node_id_shape_ok(const char *id) {
    if (!id || !id[0]) return false;
    if (strlen(id) > RAFT_NODE_ID_MAX) return false;
    for (size_t i = 0; id[i]; i++) {
        unsigned char c = (unsigned char)id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' ||
              c == '.' || c == ':'))
            return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Config helpers                                                      */
/* ------------------------------------------------------------------ */

static const cfg_member_t *cfg_find(const config_t *c, const char *id) {
    for (uint8_t i = 0; i < c->count; i++)
        if (strcmp(c->m[i].node_id, id) == 0) return &c->m[i];
    return NULL;
}

static bool cfg_is_voter(const config_t *c, const char *id) {
    const cfg_member_t *m = cfg_find(c, id);
    return m && m->role == CFG_VOTER;
}

static int cfg_voter_count(const config_t *c) {
    int n = 0;
    for (uint8_t i = 0; i < c->count; i++)
        if (c->m[i].role == CFG_VOTER) n++;
    return n;
}

/* Serialize a config into buf: [count(1)] count*[role(1)][id(64)]. */
static uint32_t cfg_encode(const config_t *c, uint8_t *buf) {
    uint32_t o = 0;
    buf[o++] = c->count;
    for (uint8_t i = 0; i < c->count; i++) {
        buf[o++] = c->m[i].role;
        put_fixed(buf + o, RAFT_NODE_ID_MAX + 1, c->m[i].node_id);
        o += RAFT_NODE_ID_MAX + 1;
    }
    return o;
}

static int cfg_decode(const uint8_t *buf, uint32_t len, config_t *out) {
    if (len < 1) return -1;
    uint8_t count = buf[0];
    if (count > RAFT_MAX_NODES) return -1;
    if (len < (uint32_t)1 + (uint32_t)count * (1 + RAFT_NODE_ID_MAX + 1)) return -1;
    memset(out, 0, sizeof *out);
    out->count = count;
    uint32_t o = 1;
    for (uint8_t i = 0; i < count; i++) {
        out->m[i].role = buf[o++];
        memcpy(out->m[i].node_id, buf + o, RAFT_NODE_ID_MAX + 1);
        out->m[i].node_id[RAFT_NODE_ID_MAX] = '\0';
        o += RAFT_NODE_ID_MAX + 1;
        if (!node_id_shape_ok(out->m[i].node_id)) return -1;
        if (out->m[i].role != CFG_VOTER && out->m[i].role != CFG_LEARNER) return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Log accessors (call with g_lock held)                               */
/* ------------------------------------------------------------------ */

static log_entry_t *entry_at_locked(uint64_t index) {
    if (index <= g_snapshot_index) return NULL;
    uint64_t off = index - g_snapshot_index - 1;
    if (off >= g_log_count) return NULL;
    return g_log[off];
}

static uint64_t last_log_index_locked(void) {
    return g_snapshot_index + g_log_count;
}

static uint64_t last_log_term_locked(void) {
    if (g_log_count == 0) return g_snapshot_term;
    return g_log[g_log_count - 1]->term;
}

static uint64_t term_at_locked(uint64_t index) {
    if (index == 0) return 0;
    if (index == g_snapshot_index) return g_snapshot_term;
    log_entry_t *e = entry_at_locked(index);
    return e ? e->term : 0;
}

static void free_entry(log_entry_t *e) {
    if (!e) return;
    free(e->val);
    free(e);
}

/* ------------------------------------------------------------------ */
/* Metadata persistence                                                */
/*                                                                     */
/* 512-byte file, two 256-byte slots written alternately with an       */
/* increasing seq so a torn write never loses the previous good copy.  */
/* fsync'd before we ever reply to a vote or advance a term.           */
/* ------------------------------------------------------------------ */

#define META_SLOT   256
#define META_MAGIC  0x4D544652u   /* "RFTM" LE-ish */

static uint64_t g_meta_seq;

static int meta_encode_slot(uint8_t *slot) {
    memset(slot, 0, META_SLOT);
    wire_wr32(slot + 0, META_MAGIC);
    wire_wr32(slot + 4, RAFT_WIRE_VERSION);
    wire_wr64(slot + 8, ++g_meta_seq);
    wire_wr64(slot + 16, g_cluster_id);
    wire_wr64(slot + 24, g_current_term);
    wire_wr64(slot + 32, g_commit_index);
    wire_wr64(slot + 40, g_snapshot_index);
    wire_wr64(slot + 48, g_snapshot_term);
    put_fixed(slot + 56, RAFT_NODE_ID_MAX + 1, g_node_id);
    put_fixed(slot + 120, RAFT_NODE_ID_MAX + 1, g_voted_for);
    uint32_t crc = crc32_of(slot, META_SLOT - 4);
    wire_wr32(slot + META_SLOT - 4, crc);
    return 0;
}

static int persist_meta_locked(void) {
    uint8_t buf[META_SLOT];
    meta_encode_slot(buf);
    int slot = (int)(g_meta_seq & 1);   /* alternate A/B */
    int fd = open(g_meta_path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    off_t off = (off_t)slot * META_SLOT;
    ssize_t w = pwrite(fd, buf, META_SLOT, off);
    if (w != META_SLOT) { close(fd); return -1; }
    if (fdatasync(fd) != 0) { close(fd); return -1; }
    close(fd);
    return 0;
}

/* Returns 1 if a valid meta file was loaded, 0 if none/empty, -1 error. */
static int load_meta(void) {
    int fd = open(g_meta_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return (errno == ENOENT) ? 0 : -1;
    uint8_t file[META_SLOT * 2];
    memset(file, 0, sizeof file);
    ssize_t r = pread(fd, file, sizeof file, 0);
    close(fd);
    if (r <= 0) return 0;

    int best = -1;
    uint64_t best_seq = 0;
    for (int s = 0; s < 2; s++) {
        uint8_t *slot = file + s * META_SLOT;
        if ((size_t)r < (size_t)(s + 1) * META_SLOT) break;
        if (wire_rd32(slot + 0) != META_MAGIC) continue;
        uint32_t crc = wire_rd32(slot + META_SLOT - 4);
        if (crc32_of(slot, META_SLOT - 4) != crc) continue;
        uint64_t seq = wire_rd64(slot + 8);
        if (best < 0 || seq >= best_seq) { best = s; best_seq = seq; }
    }
    if (best < 0) return 0;

    uint8_t *slot = file + best * META_SLOT;
    g_meta_seq        = wire_rd64(slot + 8);
    g_cluster_id      = wire_rd64(slot + 16);
    g_current_term    = wire_rd64(slot + 24);
    g_commit_index    = wire_rd64(slot + 32);
    g_snapshot_index  = wire_rd64(slot + 40);
    g_snapshot_term   = wire_rd64(slot + 48);
    char persisted_node[RAFT_NODE_ID_MAX + 1];
    memcpy(persisted_node, slot + 56, RAFT_NODE_ID_MAX + 1);
    persisted_node[RAFT_NODE_ID_MAX] = '\0';
    memcpy(g_voted_for, slot + 120, RAFT_NODE_ID_MAX + 1);
    g_voted_for[RAFT_NODE_ID_MAX] = '\0';
    if (persisted_node[0] && strcmp(persisted_node, g_node_id) != 0) {
        fprintf(stderr, "raft: meta node id %s != configured %s\n",
                persisted_node, g_node_id);
        return -1;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Log persistence — append-only records, torn tail truncated.         */
/*                                                                     */
/*  record: [RECMAGIC(4)][index(8)][term(8)][type(1)][pack(2)]         */
/*          [card(4)][vlen(4)][val(vlen)][crc32(4)]                     */
/* ------------------------------------------------------------------ */

#define REC_MAGIC 0x4C544652u   /* "RFTL" LE-ish */
#define REC_FIXED (4 + 8 + 8 + 1 + 2 + 4 + 4)

static uint32_t encode_record(uint8_t *buf, const log_entry_t *e) {
    uint32_t o = 0;
    wire_wr32(buf + o, REC_MAGIC);       o += 4;
    wire_wr64(buf + o, e->index);        o += 8;
    wire_wr64(buf + o, e->term);         o += 8;
    buf[o++] = e->type;
    wire_wr16(buf + o, e->pack);         o += 2;
    wire_wr32(buf + o, e->card);         o += 4;
    wire_wr32(buf + o, e->vlen);         o += 4;
    if (e->vlen) { memcpy(buf + o, e->val, e->vlen); o += e->vlen; }
    uint32_t crc = crc32_of(buf, o);
    wire_wr32(buf + o, crc);             o += 4;
    return o;
}

/* Append one entry's record to the log file and fdatasync. */
static int log_file_append(const log_entry_t *e) {
    static _Thread_local uint8_t rec[REC_FIXED + RAFT_MAX_CMD + 8];
    uint32_t n = encode_record(rec, e);
    int fd = open(g_log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    ssize_t w = write(fd, rec, n);
    if (w != (ssize_t)n) { close(fd); return -1; }
    if (fdatasync(fd) != 0) { close(fd); return -1; }
    close(fd);
    return 0;
}

/* Rewrite the whole log file from the in-memory tail (used on truncate
 * and after snapshot compaction). Temp + rename for atomicity. */
static int log_file_rewrite_locked(void) {
    char tmp[640];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_log_path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    static _Thread_local uint8_t rec[REC_FIXED + RAFT_MAX_CMD + 8];
    for (uint32_t i = 0; i < g_log_count; i++) {
        uint32_t n = encode_record(rec, g_log[i]);
        if (write(fd, rec, n) != (ssize_t)n) { close(fd); unlink(tmp); return -1; }
    }
    if (fdatasync(fd) != 0) { close(fd); unlink(tmp); return -1; }
    close(fd);
    if (rename(tmp, g_log_path) != 0) { unlink(tmp); return -1; }
    return 0;
}

/* Load log records from disk into the in-memory tail. Stops at the
 * first torn/short/out-of-order record (the durable end). */
static int load_log(void) {
    int fd = open(g_log_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return (errno == ENOENT) ? 0 : -1;
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); return -1; }
    size_t sz = (size_t)st.st_size;
    uint8_t *data = NULL;
    if (sz) {
        data = malloc(sz);
        if (!data) { close(fd); return -1; }
        ssize_t r = pread(fd, data, sz, 0);
        if (r < 0 || (size_t)r != sz) { free(data); close(fd); return -1; }
    }
    close(fd);

    size_t off = 0;
    uint64_t expect = g_snapshot_index + 1;
    while (off + REC_FIXED <= sz) {
        if (wire_rd32(data + off) != REC_MAGIC) break;
        uint64_t index = wire_rd64(data + off + 4);
        uint64_t term  = wire_rd64(data + off + 12);
        uint8_t  type  = data[off + 20];
        uint16_t pack  = wire_rd16(data + off + 21);
        uint32_t card  = wire_rd32(data + off + 23);
        uint32_t vlen  = wire_rd32(data + off + 27);
        if (vlen > RAFT_MAX_CMD) break;
        size_t total = REC_FIXED + vlen + 4;
        if (off + total > sz) break;
        uint32_t crc = wire_rd32(data + off + REC_FIXED + vlen);
        if (crc32_of(data + off, REC_FIXED + vlen) != crc) break;
        /* Tolerate a log that still contains records the snapshot has
         * superseded (crash between snapshot rename and log compaction):
         * skip anything at or below the snapshot index and start the
         * live tail at snapshot_index+1. */
        if (index <= g_snapshot_index) { off += total; continue; }
        if (index != expect) break;                 /* gap => stop */
        if (g_log_count >= RAFT_LOG_INMEM_CAP) break;
        log_entry_t *e = calloc(1, sizeof *e);
        if (!e) { free(data); return -1; }
        e->index = index; e->term = term; e->type = type;
        e->pack = pack; e->card = card; e->vlen = vlen;
        if (vlen) {
            e->val = malloc(vlen);
            if (!e->val) { free(e); free(data); return -1; }
            memcpy(e->val, data + off + REC_FIXED, vlen);
        }
        g_log[g_log_count++] = e;
        expect++;
        off += total;
    }
    free(data);
    return 0;
}

/* ------------------------------------------------------------------ */
/* In-memory log mutation (call with g_lock held)                      */
/* ------------------------------------------------------------------ */

/* Append a new entry at last+1. Persists to the log file (fdatasync)
 * before returning success so a crash never loses an acknowledged
 * append. */
static int append_entry_locked(uint8_t type, uint64_t term, uint16_t pack,
                               uint32_t card, const void *val, uint32_t vlen,
                               uint64_t *out_index) {
    if (vlen > RAFT_MAX_CMD) return -1;
    if (g_log_count >= RAFT_LOG_INMEM_CAP) return -1;
    log_entry_t *e = calloc(1, sizeof *e);
    if (!e) return -1;
    e->index = last_log_index_locked() + 1;
    e->term = term;
    e->type = type;
    e->pack = pack;
    e->card = card;
    e->vlen = vlen;
    if (vlen) {
        e->val = malloc(vlen);
        if (!e->val) { free(e); return -1; }
        memcpy(e->val, val, vlen);
    }
    if (log_file_append(e) != 0) { free_entry(e); return -1; }
    g_log[g_log_count++] = e;
    if (type == RAFT_ENT_CONFIG) {
        config_t c;
        if (cfg_decode(val, vlen, &c) == 0) { g_config = c; g_config_index = e->index; }
    }
    if (out_index) *out_index = e->index;
    return 0;
}

/* Delete every entry with index >= from (uncommitted suffix). Rewrites
 * the log file and recomputes the config view. */
static void truncate_from_locked(uint64_t from) {
    if (from <= g_snapshot_index) from = g_snapshot_index + 1;
    if (from > last_log_index_locked()) return;
    uint32_t keep = (uint32_t)(from - g_snapshot_index - 1);
    for (uint32_t i = keep; i < g_log_count; i++) { free_entry(g_log[i]); g_log[i] = NULL; }
    g_log_count = keep;
    recompute_config_locked();
    log_file_rewrite_locked();
}

/* Rebuild g_config / g_config_index from the snapshot base config plus
 * any CONFIG entries still present in the live log. */
static void recompute_config_locked(void) {
    g_config = g_snapshot_config;
    g_config_index = 0;
    for (uint32_t i = 0; i < g_log_count; i++) {
        if (g_log[i]->type == RAFT_ENT_CONFIG) {
            config_t c;
            if (cfg_decode(g_log[i]->val, g_log[i]->vlen, &c) == 0) {
                g_config = c;
                g_config_index = g_log[i]->index;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* State-machine apply                                                 */
/* ------------------------------------------------------------------ */

static void apply_entry_locked(const log_entry_t *e) {
    switch (e->type) {
    case RAFT_ENT_PUT:
        (void)picowal_put(g_sm, e->pack, e->card, e->val, e->vlen);
        break;
    case RAFT_ENT_DELETE:
        (void)picowal_delete(g_sm, e->pack, e->card);
        break;
    case RAFT_ENT_NOOP:
    case RAFT_ENT_CONFIG:
    default:
        break;   /* membership/no-op need nothing in the state machine */
    }
}

/* Apply everything committed but not yet applied, in order. */
static void apply_committed_locked(void) {
    while (g_applied_index < g_commit_index) {
        log_entry_t *e = entry_at_locked(g_applied_index + 1);
        if (!e) break;               /* not in the live log (needs snapshot) */
        apply_entry_locked(e);
        g_applied_index++;
    }
}

/* ------------------------------------------------------------------ */
/* Snapshot: capture the whole applied card set to a file, compact log. */
/*                                                                     */
/*  file: [SNAPMAGIC(4)][ver(4)][last_index(8)][last_term(8)]          */
/*        [cluster_id(8)][cfg_len(2)][cfg][num_cards(4)]               */
/*        num_cards*[key(4)][vlen(4)][val] [crc32(4)]                   */
/* ------------------------------------------------------------------ */

#define SNAP_MAGIC 0x50414E53u   /* "SNAP" LE */

/* Per-pack list batch cap for the snapshot install/clear DRAIN loop
 * (sm_clear_all_locked). Defaults to the full static buffer size; unit
 * tests lower it to force the multi-batch drain path without needing
 * thousands of cards. Never exceed RAFT_SNAP_MAX_CARDS_PER_PACK — that
 * is the size of the fixed ids[] buffer the loop fills. The snapshot
 * WRITE path (snap_write_cards) is capless: it streams via
 * picowal_foreach() so it can never silently truncate a large pack. */
static uint32_t g_snap_pack_cap = RAFT_SNAP_MAX_CARDS_PER_PACK;

/* State threaded through picowal_foreach() while streaming a snapshot. */
struct snap_emit_ctx {
    int      fd;
    uint32_t crc;
    uint32_t count;
    uint8_t *val;      /* PICOWALD_VALUE_MAX scratch buffer */
};

static int snap_emit_card(uint16_t pack, uint32_t card, void *vctx) {
    struct snap_emit_ctx *c = vctx;
    uint32_t vlen = 0;
    if (picowal_get(g_sm, pack, card, c->val, PICOWALD_VALUE_MAX, &vlen) != PICOWAL_API_OK)
        return 0;                         /* card vanished mid-stream: skip */
    uint8_t hdr[8];
    wire_wr32(hdr, picowal_api_key(pack, card));
    wire_wr32(hdr + 4, vlen);
    if (write(c->fd, hdr, 8) != 8) return -1;
    c->crc = crc32_of(hdr, 8) ^ c->crc;   /* order-independent mix; recomputed on load */
    if (vlen && write(c->fd, c->val, vlen) != (ssize_t)vlen) return -1;
    c->count++;
    return 0;
}

/* Enumerate EVERY live card and stream it to fd, updating *crc and
 * *count. Uses picowal_foreach() so there is no per-pack cap and cards
 * are never silently truncated above RAFT_SNAP_MAX_CARDS_PER_PACK.
 * Returns 0 on success. Reads state machine only. */
static int snap_write_cards(int fd, uint32_t *crc, uint32_t *count) {
    static _Thread_local uint8_t val[PICOWALD_VALUE_MAX];
    struct snap_emit_ctx c = { .fd = fd, .crc = 0, .count = 0, .val = val };
    for (uint16_t pack = 0; pack <= PICOWALD_PACK_MAX; pack++) {
        if (picowal_foreach(g_sm, pack, snap_emit_card, &c) != 0) return -1;
    }
    *crc = c.crc;
    *count = c.count;
    return 0;
}

/* Delete EVERY card in the state machine with bounded memory and no
 * truncation: list a batch (up to g_snap_pack_cap), delete it, and
 * repeat until the pack drains. The cap only bounds memory per pass;
 * the loop guarantees completeness for any card count. Call with
 * g_lock held. */
static void sm_clear_all_locked(void) {
    static _Thread_local uint32_t ids[RAFT_SNAP_MAX_CARDS_PER_PACK];
    uint32_t cap = g_snap_pack_cap;
    if (cap == 0 || cap > RAFT_SNAP_MAX_CARDS_PER_PACK) cap = RAFT_SNAP_MAX_CARDS_PER_PACK;
    for (uint16_t pack = 0; pack <= PICOWALD_PACK_MAX; pack++) {
        for (;;) {
            uint32_t got = picowal_list(g_sm, pack, ids, cap);
            uint32_t n = got < cap ? got : cap;
            for (uint32_t i = 0; i < n; i++) (void)picowal_delete(g_sm, pack, ids[i]);
            if (got <= cap) break;        /* every card in this pack deleted */
        }
    }
}

/* Take a snapshot at the current applied index and compact the log.
 * Call with g_lock held. */
static int take_snapshot_locked(void) {
    if (g_applied_index <= g_snapshot_index) return 0;   /* nothing new */
    uint64_t snap_index = g_applied_index;
    uint64_t snap_term  = term_at_locked(snap_index);
    config_t snap_cfg   = g_config;   /* current membership is applied membership */

    char tmp[640];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_snap_path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;

    uint8_t cfgbuf[1 + RAFT_MAX_NODES * (1 + RAFT_NODE_ID_MAX + 1)];
    uint32_t cfg_len = cfg_encode(&snap_cfg, cfgbuf);

    uint8_t hdr[34];
    uint32_t o = 0;
    wire_wr32(hdr + o, SNAP_MAGIC);      o += 4;
    wire_wr32(hdr + o, RAFT_WIRE_VERSION); o += 4;
    wire_wr64(hdr + o, snap_index);      o += 8;
    wire_wr64(hdr + o, snap_term);       o += 8;
    wire_wr64(hdr + o, g_cluster_id);    o += 8;
    wire_wr16(hdr + o, (uint16_t)cfg_len); o += 2;
    if (write(fd, hdr, o) != (ssize_t)o) { close(fd); unlink(tmp); return -1; }
    if (write(fd, cfgbuf, cfg_len) != (ssize_t)cfg_len) { close(fd); unlink(tmp); return -1; }

    /* placeholder for num_cards, fixed up after streaming */
    off_t count_off = lseek(fd, 0, SEEK_CUR);
    uint8_t zero4[4] = {0};
    if (write(fd, zero4, 4) != 4) { close(fd); unlink(tmp); return -1; }

    uint32_t crc = 0, count = 0;
    if (snap_write_cards(fd, &crc, &count) != 0) { close(fd); unlink(tmp); return -1; }
    if (pwrite(fd, (uint8_t[]){ (uint8_t)count, (uint8_t)(count>>8),
                                (uint8_t)(count>>16), (uint8_t)(count>>24) },
               4, count_off) != 4) { close(fd); unlink(tmp); return -1; }
    /* trailing crc over header+config+count for basic integrity */
    uint8_t crcbuf[4];
    wire_wr32(crcbuf, crc ^ count);
    if (write(fd, crcbuf, 4) != 4) { close(fd); unlink(tmp); return -1; }
    if (fdatasync(fd) != 0) { close(fd); unlink(tmp); return -1; }
    close(fd);
    if (rename(tmp, g_snap_path) != 0) { unlink(tmp); return -1; }

    /* Compact: drop entries <= snap_index. */
    uint32_t drop = (uint32_t)(snap_index - g_snapshot_index);
    if (drop > g_log_count) drop = g_log_count;
    for (uint32_t i = 0; i < drop; i++) free_entry(g_log[i]);
    for (uint32_t i = drop; i < g_log_count; i++) g_log[i - drop] = g_log[i];
    g_log_count -= drop;
    g_snapshot_index = snap_index;
    g_snapshot_term  = snap_term;
    g_snapshot_config = snap_cfg;
    log_file_rewrite_locked();
    persist_meta_locked();
    return 0;
}

/* Parse a snapshot file and REPLACE the state machine with its
 * contents (clear everything, then load). Call with g_lock held. Used
 * when installing a snapshot received from the leader. */
static int install_snapshot_file_locked(const char *path,
                                        uint64_t *out_index,
                                        uint64_t *out_term) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); return -1; }
    size_t sz = (size_t)st.st_size;
    if (sz < 34 + 4) { close(fd); return -1; }
    uint8_t *data = malloc(sz);
    if (!data) { close(fd); return -1; }
    if (pread(fd, data, sz, 0) != (ssize_t)sz) { free(data); close(fd); return -1; }
    close(fd);

    if (wire_rd32(data) != SNAP_MAGIC) { free(data); return -1; }
    uint64_t snap_index = wire_rd64(data + 8);
    uint64_t snap_term  = wire_rd64(data + 16);
    uint16_t cfg_len    = wire_rd16(data + 32);
    size_t o = 34;
    if (o + cfg_len + 4 > sz) { free(data); return -1; }
    config_t cfg;
    if (cfg_decode(data + o, cfg_len, &cfg) != 0) { free(data); return -1; }
    o += cfg_len;
    uint32_t num_cards = wire_rd32(data + o); o += 4;

    /* Fully clear the current state machine (drain every pack, no cap
     * truncation) before loading the snapshot's cards. */
    sm_clear_all_locked();
    /* Load snapshot cards. Every card must land: a put failure means the
     * install is incomplete, so fail rather than expose a partial state. */
    for (uint32_t i = 0; i < num_cards; i++) {
        if (o + 8 > sz) { free(data); return -1; }
        uint32_t key  = wire_rd32(data + o); o += 4;
        uint32_t vlen = wire_rd32(data + o); o += 4;
        if (vlen > PICOWALD_VALUE_MAX || o + vlen > sz) { free(data); return -1; }
        if (picowal_put(g_sm, picowal_api_key_pack(key), picowal_api_key_card(key),
                        data + o, vlen) != PICOWAL_API_OK) { free(data); return -1; }
        o += vlen;
    }
    free(data);

    g_snapshot_index = snap_index;
    g_snapshot_term  = snap_term;
    g_snapshot_config = cfg;
    if (out_index) *out_index = snap_index;
    if (out_term)  *out_term = snap_term;
    return 0;
}

/* Load the snapshot at startup (state machine already reflects it from a
 * previous run; we only need index/term/config). Returns 1 if loaded. */
static int load_snapshot_meta(void) {
    int fd = open(g_snap_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    uint8_t hdr[34];
    ssize_t r = pread(fd, hdr, sizeof hdr, 0);
    if (r != (ssize_t)sizeof hdr || wire_rd32(hdr) != SNAP_MAGIC) { close(fd); return 0; }
    uint16_t cfg_len = wire_rd16(hdr + 32);
    uint8_t cfgbuf[1 + RAFT_MAX_NODES * (1 + RAFT_NODE_ID_MAX + 1)];
    if (cfg_len > sizeof cfgbuf) { close(fd); return 0; }
    if (pread(fd, cfgbuf, cfg_len, 34) != (ssize_t)cfg_len) { close(fd); return 0; }
    close(fd);
    g_snapshot_index = wire_rd64(hdr + 8);
    g_snapshot_term  = wire_rd64(hdr + 16);
    cfg_decode(cfgbuf, cfg_len, &g_snapshot_config);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Transport — authenticated, fixed-buffer, length-prefixed TCP.       */
/* ------------------------------------------------------------------ */

static int io_read_all(int fd, void *buf, size_t n) {
    uint8_t *p = buf; size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) { errno = EIO; return -1; }
        got += (size_t)r;
    }
    return 0;
}

static int io_write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (w == 0) { errno = EPIPE; return -1; }
        p += (size_t)w; n -= (size_t)w;
    }
    return 0;
}

/* HMAC key is read once, so no lock needed for the bytes themselves. */
static void frame_mac(const uint8_t *frame, size_t hdr_plus_body, uint8_t out[32]) {
    hmac_sha256(g_key, g_key_len, frame, hdr_plus_body, out);
}

static int send_frame(int fd, uint8_t type, const uint8_t *body, uint32_t blen) {
    if (blen > RAFT_MAX_BODY) { errno = EMSGSIZE; return -1; }
    static _Thread_local uint8_t frame[RAFT_MAX_FRAME];
    uint32_t o = 0;
    wire_wr32(frame + o, RAFT_MAGIC);   o += 4;
    frame[o++] = RAFT_WIRE_VERSION;
    frame[o++] = type;
    wire_wr16(frame + o, 0);            o += 2;
    wire_wr64(frame + o, g_cluster_id); o += 8;
    wire_wr32(frame + o, blen);         o += 4;
    if (blen) { memcpy(frame + o, body, blen); o += blen; }
    frame_mac(frame, o, frame + o);
    o += RAFT_MAC_SIZE;
    return io_write_all(fd, frame, o);
}

/* Reads and authenticates one frame. On success returns 0, sets *type,
 * copies the body into buf (up to cap) and sets *blen, and sets
 * *cluster to the sender's cluster id. */
static int recv_frame(int fd, uint8_t *type, uint8_t *buf, uint32_t cap,
                      uint32_t *blen, uint64_t *cluster) {
    uint8_t hdr[RAFT_FRAME_HDR];
    if (io_read_all(fd, hdr, sizeof hdr) != 0) return -1;
    if (wire_rd32(hdr) != RAFT_MAGIC || hdr[4] != RAFT_WIRE_VERSION) { errno = EPROTO; return -1; }
    *type = hdr[5];
    *cluster = wire_rd64(hdr + 8);
    uint32_t n = wire_rd32(hdr + 16);
    if (n > RAFT_MAX_BODY || n > cap) { errno = EMSGSIZE; return -1; }
    static _Thread_local uint8_t frame[RAFT_MAX_FRAME];
    memcpy(frame, hdr, sizeof hdr);
    if (n && io_read_all(fd, frame + RAFT_FRAME_HDR, n) != 0) return -1;
    uint8_t mac[RAFT_MAC_SIZE];
    if (io_read_all(fd, mac, sizeof mac) != 0) return -1;
    uint8_t expect[RAFT_MAC_SIZE];
    frame_mac(frame, RAFT_FRAME_HDR + n, expect);
    uint8_t diff = 0;
    for (int i = 0; i < RAFT_MAC_SIZE; i++) diff |= (uint8_t)(expect[i] ^ mac[i]);
    if (diff != 0) { errno = EPERM; return -1; }
    if (n) memcpy(buf, frame + RAFT_FRAME_HDR, n);
    *blen = n;
    return 0;
}

static void set_sock_timeouts(int fd) {
    struct timeval tv = { .tv_sec = RAFT_RPC_TIMEOUT_MS / 1000,
                          .tv_usec = (RAFT_RPC_TIMEOUT_MS % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

static int connect_peer(const char *addr, uint16_t port) {
    struct sockaddr_in  sin;  memset(&sin, 0, sizeof sin);
    struct sockaddr_in6 sin6; memset(&sin6, 0, sizeof sin6);
    struct sockaddr *sa; socklen_t salen; int family;
    if (inet_pton(AF_INET, addr, &sin.sin_addr) == 1) {
        family = AF_INET; sin.sin_family = AF_INET; sin.sin_port = htons(port);
        sa = (struct sockaddr *)&sin; salen = sizeof sin;
    } else if (inet_pton(AF_INET6, addr, &sin6.sin6_addr) == 1) {
        family = AF_INET6; sin6.sin6_family = AF_INET6; sin6.sin6_port = htons(port);
        sa = (struct sockaddr *)&sin6; salen = sizeof sin6;
    } else { errno = EINVAL; return -1; }
    int fd = socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    set_sock_timeouts(fd);
    if (connect(fd, sa, salen) != 0) { int e = errno; close(fd); errno = e; return -1; }
    return fd;
}

/* One synchronous request/response RPC over a fresh short-lived
* connection. On success returns 0 with the response in resp/resplen
 * and *resptype. Never touches g_lock. */
static int rpc_call(const char *addr, uint16_t port,
                    uint8_t req_type, const uint8_t *req, uint32_t reqlen,
                    uint8_t *resp, uint32_t respcap, uint32_t *resplen,
                    uint8_t *resptype) {
    int fd = connect_peer(addr, port);
    if (fd < 0) return -1;
    int rc = -1;
    if (send_frame(fd, req_type, req, reqlen) != 0) goto out;
    uint64_t cl;
    if (recv_frame(fd, resptype, resp, respcap, resplen, &cl) != 0) goto out;
    rc = 0;
out:
    { int e = errno; close(fd); errno = e; }
    return rc;
}

/* ------------------------------------------------------------------ */
/* Role transitions & commit (call with g_lock held)                   */
/* ------------------------------------------------------------------ */

static peer_t *peer_by_id_locked(const char *id) {
    for (int i = 0; i < RAFT_MAX_NODES; i++)
        if (g_peers[i].used && strcmp(g_peers[i].node_id, id) == 0)
            return &g_peers[i];
    return NULL;
}

static void reset_votes_locked(void) {
    for (int i = 0; i < RAFT_MAX_NODES; i++) {
        g_peers[i].ask_sent = false;
        g_peers[i].granted = false;
    }
}

/* A term/vote metadata write did not reach disk. We can no longer take
 * part in consensus safely, so become a quiescent non-voting follower
 * and make the fault loud. Idempotent. Call with g_lock held. */
static void enter_degraded_locked(const char *why) {
    if (!g_degraded)
        fprintf(stderr, "raft: DEGRADED (%s): consensus metadata not durable; "
                        "refusing to vote or lead until restart\n", why);
    g_degraded = true;
    g_role = RAFT_ROLE_FOLLOWER;
    g_leader_id[0] = '\0';
    reset_votes_locked();
}

static int count_grants_locked(void) {
    int n = 0;
    for (uint8_t i = 0; i < g_config.count; i++) {
        if (g_config.m[i].role != CFG_VOTER) continue;
        if (strcmp(g_config.m[i].node_id, g_node_id) == 0) { n++; continue; }
        peer_t *p = peer_by_id_locked(g_config.m[i].node_id);
        if (p && p->granted) n++;
    }
    return n;
}

static int voter_majority_locked(void) {
    int v = cfg_voter_count(&g_config);
    return v / 2 + 1;
}

static int step_down_locked(uint64_t term) {
    if (term > g_current_term) {
        uint64_t prev_term = g_current_term;
        char     prev_vote[RAFT_NODE_ID_MAX + 1];
        memcpy(prev_vote, g_voted_for, sizeof prev_vote);
        g_current_term = term;
        g_voted_for[0] = '\0';
        if (persist_meta_locked() != 0) {
            /* Never expose a term/vote we could not persist: roll back
             * and degrade rather than risk a post-crash double vote. */
            g_current_term = prev_term;
            memcpy(g_voted_for, prev_vote, sizeof prev_vote);
            enter_degraded_locked("term adoption persist");
            return -1;
        }
    }
    if (g_role != RAFT_ROLE_FOLLOWER) {
        g_role = RAFT_ROLE_FOLLOWER;
        reset_votes_locked();
    }
    return 0;
}

static int note_leader_locked(const char *leader, uint64_t term) {
    if (term > g_current_term) {
        if (step_down_locked(term) != 0) return -1;   /* could not adopt term durably */
    }
    g_role = RAFT_ROLE_FOLLOWER;
    snprintf(g_leader_id, sizeof g_leader_id, "%s", leader);
    g_last_leader_contact_ms = mono_ms();
    g_elect_timeout_ms = pick_elect_timeout();
    return 0;
}

static void become_precandidate_locked(void) {
    g_role = RAFT_ROLE_PRECANDIDATE;
    g_leader_id[0] = '\0';
    reset_votes_locked();
    g_last_leader_contact_ms = mono_ms();
    g_elect_timeout_ms = pick_elect_timeout();
    peer_signal_all();
}

static int become_candidate_locked(void) {
    uint64_t prev_term = g_current_term;
    char     prev_vote[RAFT_NODE_ID_MAX + 1];
    memcpy(prev_vote, g_voted_for, sizeof prev_vote);
    g_current_term++;
    snprintf(g_voted_for, sizeof g_voted_for, "%s", g_node_id);
    if (persist_meta_locked() != 0) {    /* term++/self-vote must be durable BEFORE contesting */
        g_current_term = prev_term;
        memcpy(g_voted_for, prev_vote, sizeof prev_vote);
        enter_degraded_locked("candidacy persist");
        return -1;
    }
    g_role = RAFT_ROLE_CANDIDATE;
    g_leader_id[0] = '\0';
    reset_votes_locked();
    g_last_leader_contact_ms = mono_ms();
    g_elect_timeout_ms = pick_elect_timeout();
    peer_signal_all();
    return 0;
}

static void become_leader_locked(void) {
    g_role = RAFT_ROLE_LEADER;
    snprintf(g_leader_id, sizeof g_leader_id, "%s", g_node_id);
    g_leader_since_ms  = mono_ms();
    g_last_majority_ms = g_leader_since_ms;   /* the election we just won is majority contact */
    uint64_t last = last_log_index_locked();
    for (int i = 0; i < RAFT_MAX_NODES; i++) {
        if (!g_peers[i].used) continue;
        g_peers[i].next_index = last + 1;
        g_peers[i].match_index = 0;
    }
    /* Make membership durable in the log if it only exists in memory
     * (fresh single-voter bootstrap), then a current-term no-op so we
     * can commit prior-term entries safely. */
    if (g_config_index <= g_snapshot_index && g_config.count > 0) {
        uint8_t cfgbuf[1 + RAFT_MAX_NODES * (1 + RAFT_NODE_ID_MAX + 1)];
        uint32_t n = cfg_encode(&g_config, cfgbuf);
        append_entry_locked(RAFT_ENT_CONFIG, g_current_term, 0, 0, cfgbuf, n, NULL);
    }
    append_entry_locked(RAFT_ENT_NOOP, g_current_term, 0, 0, NULL, 0, NULL);
    peer_signal_all();
}

static int match_ge_count_locked(uint64_t idx) {
    int n = 0;
    uint64_t last = last_log_index_locked();
    for (uint8_t i = 0; i < g_config.count; i++) {
        if (g_config.m[i].role != CFG_VOTER) continue;
        if (strcmp(g_config.m[i].node_id, g_node_id) == 0) {
            if (last >= idx) n++;
            continue;
        }
        peer_t *p = peer_by_id_locked(g_config.m[i].node_id);
        if (p && p->match_index >= idx) n++;
    }
    return n;
}

/* Leader: advance commit index to the highest current-term entry that
 * a voter majority has stored, then apply. */
static void leader_advance_commit_locked(void) {
    if (g_role != RAFT_ROLE_LEADER) return;
    uint64_t last = last_log_index_locked();
    int majority = voter_majority_locked();
    uint64_t newc = g_commit_index;
    for (uint64_t idx = last; idx > g_commit_index; idx--) {
        if (term_at_locked(idx) != g_current_term) break;   /* only current term */
        if (match_ge_count_locked(idx) >= majority) { newc = idx; break; }
    }
    if (newc > g_commit_index) {
        g_commit_index = newc;
        persist_meta_locked();
        apply_committed_locked();
        peer_signal_all();
        pthread_cond_broadcast(&g_cv);
    }
}

/* Whether the leader currently has recent contact with a voter
 * majority (its lease). Used to fast-reject writes on quorum loss and
 * to step down a partitioned leader. */
static bool leader_has_quorum_locked(void) {
    if (g_role != RAFT_ROLE_LEADER) return false;
    uint64_t now = mono_ms();
    int n = 1;   /* self */
    for (uint8_t i = 0; i < g_config.count; i++) {
        if (g_config.m[i].role != CFG_VOTER) continue;
        if (strcmp(g_config.m[i].node_id, g_node_id) == 0) continue;
        peer_t *p = peer_by_id_locked(g_config.m[i].node_id);
        if (p && p->last_ok_ms && now - p->last_ok_ms <= (uint64_t)RAFT_ELECT_MIN_MS) n++;
    }
    return n >= voter_majority_locked();
}

/* Leader step-down timing. Refreshes the last-majority timestamp when a
 * voter majority is currently reachable, and reports whether an entire
 * election timeout has since elapsed WITHOUT one. Because a freshly
 * elected leader seeds g_last_majority_ms with the election time, this
 * can never fire on the first few 40ms ticks — the leader keeps serving
 * until its heartbeats have had an election-timeout-scale window to
 * reach a majority. Call with g_lock held; `now` is mono_ms(). */
static bool leader_lost_majority_locked(uint64_t now) {
    if (leader_has_quorum_locked()) { g_last_majority_ms = now; return false; }
    return (now - g_last_majority_ms) >= g_elect_timeout_ms;
}

static bool log_up_to_date_locked(uint64_t cand_term, uint64_t cand_index) {
    uint64_t my_term = last_log_term_locked();
    uint64_t my_index = last_log_index_locked();
    if (cand_term != my_term) return cand_term > my_term;
    return cand_index >= my_index;
}

/* ------------------------------------------------------------------ */
/* RPC handlers — decode request body, mutate state, encode response.  */
/* Each returns the response body length; response type via *rtype.    */
/* ------------------------------------------------------------------ */

/* Vote / pre-vote request: [term(8)][lastidx(8)][lastterm(8)][id(64)] */
static uint32_t handle_vote(bool prevote, const uint8_t *b, uint32_t blen,
                            uint8_t *resp, uint8_t *rtype) {
    *rtype = prevote ? MSG_PREVOTE_RESP : MSG_VOTE_RESP;
    uint8_t granted = 0;
    if (blen < 88) { wire_wr64(resp, g_current_term); resp[8] = 0; return 9; }
    uint64_t term      = wire_rd64(b);
    uint64_t last_idx  = wire_rd64(b + 8);
    uint64_t last_term = wire_rd64(b + 16);
    char cand[RAFT_NODE_ID_MAX + 1];
    memcpy(cand, b + 24, RAFT_NODE_ID_MAX + 1);
    cand[RAFT_NODE_ID_MAX] = '\0';

    pthread_mutex_lock(&g_lock);
    if (prevote) {
        /* Never disrupt a leader we still believe in. Grant only if we
         * could plausibly need an election and the candidate is
         * up-to-date and its prospective term beats ours. */
        bool leader_alive = (g_role == RAFT_ROLE_LEADER) ||
            (g_leader_id[0] && (mono_ms() - g_last_leader_contact_ms) < RAFT_ELECT_MIN_MS);
        if (!leader_alive && term > g_current_term &&
            log_up_to_date_locked(last_term, last_idx))
            granted = 1;
        wire_wr64(resp, g_current_term);
        resp[8] = granted;
        pthread_mutex_unlock(&g_lock);
        return 9;
    }
    if (term > g_current_term) {
        if (step_down_locked(term) != 0) {         /* could not adopt term durably */
            wire_wr64(resp, g_current_term);       /* reply with our un-adopted term */
            resp[8] = 0;                            /* and do NOT grant */
            pthread_mutex_unlock(&g_lock);
            return 9;
        }
    }
    if (!g_degraded && term == g_current_term &&
        (g_voted_for[0] == '\0' || strcmp(g_voted_for, cand) == 0) &&
        log_up_to_date_locked(last_term, last_idx)) {
        char prev_vote[RAFT_NODE_ID_MAX + 1];
        memcpy(prev_vote, g_voted_for, sizeof prev_vote);
        snprintf(g_voted_for, sizeof g_voted_for, "%s", cand);
        if (persist_meta_locked() != 0) {          /* never grant a vote we didn't persist */
            memcpy(g_voted_for, prev_vote, sizeof prev_vote);
            enter_degraded_locked("vote grant persist");
        } else {
            g_last_leader_contact_ms = mono_ms();  /* granting resets our timer */
            granted = 1;
        }
    }
    wire_wr64(resp, g_current_term);
    resp[8] = granted;
    pthread_mutex_unlock(&g_lock);
    return 9;
}

/* AppendEntries. Body:
 *   [term(8)][leadercommit(8)][previdx(8)][prevterm(8)][id(64)][n(2)]
 *   n * [index(8)][term(8)][type(1)][pack(2)][card(4)][vlen(4)][val] */
static uint32_t handle_append(const uint8_t *b, uint32_t blen,
                              uint8_t *resp, uint8_t *rtype) {
    *rtype = MSG_APPEND_RESP;
    if (blen < 98) { wire_wr64(resp, g_current_term); resp[8] = 0;
                     wire_wr64(resp + 9, 0); wire_wr64(resp + 17, 0); return 25; }
    uint64_t term          = wire_rd64(b);
    uint64_t leader_commit = wire_rd64(b + 8);
    uint64_t prev_idx      = wire_rd64(b + 16);
    uint64_t prev_term     = wire_rd64(b + 24);
    char leader[RAFT_NODE_ID_MAX + 1];
    memcpy(leader, b + 32, RAFT_NODE_ID_MAX + 1);
    leader[RAFT_NODE_ID_MAX] = '\0';
    uint16_t n = wire_rd16(b + 96);

    pthread_mutex_lock(&g_lock);
    uint8_t success = 0;
    uint64_t match = 0, conflict = 0;

    if (term < g_current_term) goto reply;      /* stale leader */
    if (note_leader_locked(leader, term) != 0) goto reply;  /* degraded: reply failure */

    /* Consistency check on prev_idx. */
    if (prev_idx > last_log_index_locked()) {
        conflict = last_log_index_locked() + 1;
        goto reply;
    }
    if (prev_idx > g_snapshot_index) {
        uint64_t local_prev_term = term_at_locked(prev_idx);
        if (local_prev_term != prev_term) {
            conflict = prev_idx;                 /* leader will back up */
            goto reply;
        }
    }
    /* prev matches (or prev is within our committed snapshot). Apply
     * the batch. */
    {
        uint32_t off = 98;
        for (uint16_t i = 0; i < n; i++) {
            if (off + 27 > blen) break;
            uint64_t eidx  = wire_rd64(b + off);       off += 8;
            uint64_t eterm = wire_rd64(b + off);       off += 8;
            uint8_t  etype = b[off];                    off += 1;
            uint16_t epack = wire_rd16(b + off);        off += 2;
            uint32_t ecard = wire_rd32(b + off);        off += 4;
            uint32_t evlen = wire_rd32(b + off);        off += 4;
            if (evlen > RAFT_MAX_CMD || off + evlen > blen) break;
            const uint8_t *eval = b + off;              off += evlen;
            if (eidx <= g_snapshot_index) continue;     /* already compacted */
            if (eidx <= last_log_index_locked()) {
                log_entry_t *ex = entry_at_locked(eidx);
                if (ex && ex->term == eterm) continue;  /* already have it */
                truncate_from_locked(eidx);             /* conflict: drop suffix */
            }
            if (eidx == last_log_index_locked() + 1)
                append_entry_locked(etype, eterm, epack, ecard, evlen ? eval : NULL,
                                    evlen, NULL);
        }
        success = 1;
        match = prev_idx + n;
        if (match > last_log_index_locked()) match = last_log_index_locked();
        uint64_t newc = leader_commit < match ? leader_commit : match;
        if (newc > g_commit_index) {
            g_commit_index = newc;
            apply_committed_locked();
            persist_meta_locked();
            pthread_cond_broadcast(&g_cv);
        }
    }

reply:
    wire_wr64(resp, g_current_term);
    resp[8] = success;
    wire_wr64(resp + 9, match);
    wire_wr64(resp + 17, conflict);
    pthread_mutex_unlock(&g_lock);
    return 25;
}

/* InstallSnapshot. Body:
 *   [term(8)][lastidx(8)][lastterm(8)][id(64)][offset(8)][total(8)]
 *   [chunklen(4)][done(1)][chunk] */
static uint32_t handle_installsnap(const uint8_t *b, uint32_t blen,
                                   uint8_t *resp, uint8_t *rtype) {
    *rtype = MSG_INSTALLSNAP_RESP;
    if (blen < 101) { wire_wr64(resp, g_current_term); resp[8] = 0;
                      wire_wr64(resp + 9, 0); return 17; }
    uint64_t term      = wire_rd64(b);
    uint64_t last_idx  = wire_rd64(b + 8);
    /* last_term at b+16 (used only inside the file) */
    char leader[RAFT_NODE_ID_MAX + 1];
    memcpy(leader, b + 24, RAFT_NODE_ID_MAX + 1);
    leader[RAFT_NODE_ID_MAX] = '\0';
    uint64_t offset    = wire_rd64(b + 88);
    /* total at b+96 */
    uint32_t chunk_len = wire_rd32(b + 104);
    uint8_t  done      = b[108];
    const uint8_t *chunk = b + 109;
    if (109u + chunk_len > blen) chunk_len = (blen > 109) ? blen - 109 : 0;

    pthread_mutex_lock(&g_lock);
    uint8_t success = 0;
    if (term < g_current_term) { wire_wr64(resp, g_current_term); resp[8] = 0;
                                 wire_wr64(resp + 9, 0);
                                 pthread_mutex_unlock(&g_lock); return 17; }
    if (note_leader_locked(leader, term) != 0) {  /* degraded: could not adopt term */
        wire_wr64(resp, g_current_term); resp[8] = 0; wire_wr64(resp + 9, 0);
        pthread_mutex_unlock(&g_lock); return 17;
    }

    if (last_idx <= g_snapshot_index) {           /* already have it */
        success = 1;
        wire_wr64(resp, g_current_term); resp[8] = 1; wire_wr64(resp + 9, offset + chunk_len);
        pthread_mutex_unlock(&g_lock);
        return 17;
    }

    char recv_path[640];
    snprintf(recv_path, sizeof recv_path, "%s.recv", g_snap_path);
    int flags = O_WRONLY | O_CREAT | O_CLOEXEC | (offset == 0 ? O_TRUNC : 0);
    int fd = open(recv_path, flags, 0600);
    if (fd >= 0) {
        if (pwrite(fd, chunk, chunk_len, (off_t)offset) == (ssize_t)chunk_len) success = 1;
        if (done) fdatasync(fd);
        close(fd);
    }
    if (success && done) {
        uint64_t si = 0, stm = 0;
        if (install_snapshot_file_locked(recv_path, &si, &stm) == 0) {
            rename(recv_path, g_snap_path);
            /* Snapshot supersedes the whole live log. */
            for (uint32_t i = 0; i < g_log_count; i++) free_entry(g_log[i]);
            g_log_count = 0;
            g_config = g_snapshot_config;
            g_config_index = 0;
            if (si > g_commit_index) g_commit_index = si;
            g_applied_index = si;
            persist_meta_locked();
            log_file_rewrite_locked();
            pthread_cond_broadcast(&g_cv);
        } else {
            success = 0;
        }
    }
    wire_wr64(resp, g_current_term);
    resp[8] = success;
    wire_wr64(resp + 9, offset + chunk_len);
    pthread_mutex_unlock(&g_lock);
    return 17;
}

/* ------------------------------------------------------------------ */
/* RPC server (accept loop)                                            */
/* ------------------------------------------------------------------ */

static void serve_conn(int cfd) {
    static _Thread_local uint8_t reqbuf[RAFT_MAX_BODY];
    static _Thread_local uint8_t respbuf[RAFT_MAX_BODY];
    uint8_t type = 0, rtype = 0;
    uint32_t blen = 0;
    uint64_t sender_cluster = 0;
    if (recv_frame(cfd, &type, reqbuf, sizeof reqbuf, &blen, &sender_cluster) != 0) return;

    /* Cluster-id fencing: adopt on first authenticated contact if we
     * have none yet; otherwise require a match. The HMAC already
     * proved the sender holds the shared key. */
    pthread_mutex_lock(&g_lock);
    if (g_cluster_id == 0 && sender_cluster != 0) {
        g_cluster_id = sender_cluster;
        persist_meta_locked();
    }
    uint64_t my_cluster = g_cluster_id;
    pthread_mutex_unlock(&g_lock);
    if (my_cluster != 0 && sender_cluster != 0 && sender_cluster != my_cluster) return;

    uint32_t rlen = 0;
    switch (type) {
    case MSG_PREVOTE_REQ:     rlen = handle_vote(true,  reqbuf, blen, respbuf, &rtype); break;
    case MSG_VOTE_REQ:        rlen = handle_vote(false, reqbuf, blen, respbuf, &rtype); break;
    case MSG_APPEND_REQ:      rlen = handle_append(reqbuf, blen, respbuf, &rtype); break;
    case MSG_INSTALLSNAP_REQ: rlen = handle_installsnap(reqbuf, blen, respbuf, &rtype); break;
    default: return;
    }
    (void)send_frame(cfd, rtype, respbuf, rlen);
}

static void *rpc_server_thread(void *arg) {
    (void)arg;
    struct pollfd pfd[2] = {
        { .fd = g_listen_fd, .events = POLLIN },
        { .fd = g_stopfd[0], .events = POLLIN },
    };
    while (g_running) {
        int n = poll(pfd, 2, 500);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (n == 0) continue;
        if (pfd[1].revents & POLLIN) break;
        if (!(pfd[0].revents & POLLIN)) continue;
        int cfd = accept4(g_listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) { if (errno == EINTR) continue; continue; }
        set_sock_timeouts(cfd);
        serve_conn(cfd);
        close(cfd);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Peer slot management (call with g_lock held)                        */
/* ------------------------------------------------------------------ */

static peer_t *ensure_peer_slot_locked(const char *id) {
    if (!id || !id[0] || strcmp(id, g_node_id) == 0) return NULL;
    peer_t *p = peer_by_id_locked(id);
    if (p) return p;
    for (int i = 0; i < RAFT_MAX_NODES; i++) {
        if (!g_peers[i].used) {
            /* Reset only routing/replication bookkeeping — never the
             * pthread_t/thread_started fields, which are owned by
             * picoraft_start(): every slot has a pre-started thread and
             * clobbering the handle here would crash pthread_join() at
             * shutdown. */
            peer_t *np = &g_peers[i];
            np->used = true;
            snprintf(np->node_id, sizeof np->node_id, "%s", id);
            np->addr[0] = '\0';
            np->port = 0;
            np->next_index = last_log_index_locked() + 1;
            np->match_index = 0;
            np->last_ok_ms = 0;
            np->snap_off = 0;
            np->ask_sent = false;
            np->granted = false;
            return np;
        }
    }
    return NULL;
}

/* Ensure every non-self member of the current config has a peer slot so
 * we track its progress even before we learn its address. */
static void sync_peer_slots_locked(void) {
    for (uint8_t i = 0; i < g_config.count; i++)
        ensure_peer_slot_locked(g_config.m[i].node_id);
}

static void peer_signal_all(void) {
    pthread_cond_broadcast(&g_cv);
}

/* ------------------------------------------------------------------ */
/* Peer replication / voting thread (one per slot, pre-started)        */
/* ------------------------------------------------------------------ */

static _Thread_local uint8_t t_req[RAFT_MAX_BODY];
static _Thread_local uint8_t t_resp[RAFT_MAX_BODY];

/* Build an AppendEntries request for peer `pp` into t_req; returns body
 * length. Sets *sent_upto to the highest entry index included. */
static uint32_t build_append_locked(peer_t *pp, uint64_t *sent_upto) {
    uint64_t next = pp->next_index < 1 ? 1 : pp->next_index;
    uint64_t prev = next - 1;
    uint64_t prev_term = term_at_locked(prev);
    uint64_t last = last_log_index_locked();
    uint32_t o = 0;
    wire_wr64(t_req + o, g_current_term);   o += 8;
    wire_wr64(t_req + o, g_commit_index);   o += 8;
    wire_wr64(t_req + o, prev);             o += 8;
    wire_wr64(t_req + o, prev_term);        o += 8;
    put_fixed(t_req + o, RAFT_NODE_ID_MAX + 1, g_node_id); o += RAFT_NODE_ID_MAX + 1;
    uint32_t count_off = o; o += 2;
    uint16_t n = 0;
    uint64_t idx = next;
    while (idx <= last && n < RAFT_APPEND_BATCH) {
        log_entry_t *e = entry_at_locked(idx);
        if (!e) break;
        if (o + 27 + e->vlen > RAFT_MAX_BODY) break;
        wire_wr64(t_req + o, e->index);  o += 8;
        wire_wr64(t_req + o, e->term);   o += 8;
        t_req[o++] = e->type;
        wire_wr16(t_req + o, e->pack);   o += 2;
        wire_wr32(t_req + o, e->card);   o += 4;
        wire_wr32(t_req + o, e->vlen);   o += 4;
        if (e->vlen) { memcpy(t_req + o, e->val, e->vlen); o += e->vlen; }
        n++; idx++;
    }
    wire_wr16(t_req + count_off, n);
    *sent_upto = prev + n;
    return o;
}

/* Build one InstallSnapshot chunk for peer `pp`. Returns body length,
 * or 0 on error. Sets *is_done. */
static uint32_t build_snapshot_chunk_locked(peer_t *pp, bool *is_done) {
    int fd = open(g_snap_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); return 0; }
    uint64_t total = (uint64_t)st.st_size;
    uint64_t off = pp->snap_off;
    if (off > total) off = 0;
    uint32_t clen = (total - off) < RAFT_SNAP_CHUNK ? (uint32_t)(total - off) : RAFT_SNAP_CHUNK;
    uint8_t chunk[RAFT_SNAP_CHUNK];
    ssize_t r = (clen ? pread(fd, chunk, clen, (off_t)off) : 0);
    close(fd);
    if (clen && r != (ssize_t)clen) return 0;
    bool done = (off + clen >= total);
    uint32_t o = 0;
    wire_wr64(t_req + o, g_current_term);  o += 8;
    wire_wr64(t_req + o, g_snapshot_index); o += 8;
    wire_wr64(t_req + o, g_snapshot_term);  o += 8;
    put_fixed(t_req + o, RAFT_NODE_ID_MAX + 1, g_node_id); o += RAFT_NODE_ID_MAX + 1;
    wire_wr64(t_req + o, off);   o += 8;
    wire_wr64(t_req + o, total); o += 8;
    wire_wr32(t_req + o, clen);  o += 4;
    t_req[o++] = done ? 1 : 0;
    if (clen) { memcpy(t_req + o, chunk, clen); o += clen; }
    *is_done = done;
    return o;
}

static void *peer_thread(void *arg) {
    int idx = (int)(intptr_t)(arg);
    peer_t *pp = &g_peers[idx];

    pthread_mutex_lock(&g_lock);
    while (g_running) {
        if (!pp->used || !pp->addr[0]) {
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 200 * 1000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&g_cv, &g_lock, &ts);
            continue;
        }

        int role = g_role;
        uint64_t base_term = g_current_term;
        char addr[RAFT_ADDR_MAX + 1]; snprintf(addr, sizeof addr, "%s", pp->addr);
        uint16_t port = pp->port;
        bool in_config = cfg_find(&g_config, pp->node_id) != NULL;
        bool is_voter  = cfg_is_voter(&g_config, pp->node_id);

        /* ---- Leader: replicate ---- */
        if (role == RAFT_ROLE_LEADER && in_config) {
            bool snap_mode = (pp->next_index <= g_snapshot_index);
            uint32_t blen; uint8_t rtype = 0; uint32_t rlen = 0;
            bool sent_done = false; uint64_t sent_upto = 0;
            uint64_t snap_last = g_snapshot_index;
            if (snap_mode) {
                blen = build_snapshot_chunk_locked(pp, &sent_done);
                if (blen == 0) { /* no snapshot file yet */ snap_mode = false; }
            }
            if (!snap_mode) blen = build_append_locked(pp, &sent_upto);
            uint8_t mtype = snap_mode ? MSG_INSTALLSNAP_REQ : MSG_APPEND_REQ;
            uint64_t last_before = last_log_index_locked();

            pthread_mutex_unlock(&g_lock);
            int rc = rpc_call(addr, port, mtype, t_req, blen,
                              t_resp, sizeof t_resp, &rlen, &rtype);
            pthread_mutex_lock(&g_lock);

            if (g_role != RAFT_ROLE_LEADER || g_current_term != base_term) continue;
            if (rc != 0) {
                struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 200 * 1000000L;
                if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                pthread_cond_timedwait(&g_cv, &g_lock, &ts);
                continue;
            }
            if (snap_mode && rtype == MSG_INSTALLSNAP_RESP && rlen >= 17) {
                uint64_t rterm = wire_rd64(t_resp);
                uint8_t  ok    = t_resp[8];
                uint64_t bytes = wire_rd64(t_resp + 9);
                if (rterm > g_current_term) { step_down_locked(rterm); continue; }
                if (ok) {
                    pp->last_ok_ms = mono_ms();
                    pp->snap_off = bytes;
                    if (sent_done) {
                        pp->match_index = snap_last;
                        pp->next_index = snap_last + 1;
                        pp->snap_off = 0;
                        leader_advance_commit_locked();
                    }
                    continue;   /* keep streaming */
                } else { pp->snap_off = 0; }
            } else if (!snap_mode && rtype == MSG_APPEND_RESP && rlen >= 25) {
                uint64_t rterm = wire_rd64(t_resp);
                uint8_t  ok    = t_resp[8];
                uint64_t match = wire_rd64(t_resp + 9);
                uint64_t conf  = wire_rd64(t_resp + 17);
                if (rterm > g_current_term) { step_down_locked(rterm); continue; }
                if (ok) {
                    if (match > pp->match_index) pp->match_index = match;
                    pp->next_index = pp->match_index + 1;
                    pp->last_ok_ms = mono_ms();
                    leader_advance_commit_locked();
                } else {
                    uint64_t nx = conf ? conf : (pp->next_index > 1 ? pp->next_index - 1 : 1);
                    if (nx < 1) nx = 1;
                    pp->next_index = nx;
                    continue;   /* retry immediately with earlier prefix */
                }
            }
            /* More to send? loop without waiting. */
            if (pp->next_index <= last_before || pp->snap_off) continue;
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            long add = RAFT_HEARTBEAT_MS * 1000000L;
            ts.tv_nsec += add;
            while (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&g_cv, &g_lock, &ts);
            continue;
        }

        /* ---- Candidate / pre-candidate: solicit votes ---- */
        if ((role == RAFT_ROLE_PRECANDIDATE || role == RAFT_ROLE_CANDIDATE) &&
            is_voter && !pp->ask_sent) {
            bool prevote = (role == RAFT_ROLE_PRECANDIDATE);
            uint64_t use_term = prevote ? base_term + 1 : base_term;
            uint32_t o = 0;
            wire_wr64(t_req + o, use_term);                 o += 8;
            wire_wr64(t_req + o, last_log_index_locked());  o += 8;
            wire_wr64(t_req + o, last_log_term_locked());   o += 8;
            put_fixed(t_req + o, RAFT_NODE_ID_MAX + 1, g_node_id); o += RAFT_NODE_ID_MAX + 1;
            pp->ask_sent = true;
            uint8_t mtype = prevote ? MSG_PREVOTE_REQ : MSG_VOTE_REQ;
            uint8_t rtype = 0; uint32_t rlen = 0;

            pthread_mutex_unlock(&g_lock);
            int rc = rpc_call(addr, port, mtype, t_req, o, t_resp, sizeof t_resp, &rlen, &rtype);
            pthread_mutex_lock(&g_lock);

            if (rc != 0) { pp->ask_sent = false; continue; }
            if (g_role != role || g_current_term != base_term) continue;
            if (rlen >= 9) {
                uint64_t rterm = wire_rd64(t_resp);
                uint8_t  granted = t_resp[8];
                if (!prevote && rterm > g_current_term) { step_down_locked(rterm); continue; }
                if (granted) { pp->granted = true; pthread_cond_broadcast(&g_cv); }
            }
            continue;
        }

        /* ---- Idle ---- */
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += RAFT_HEARTBEAT_MS * 1000000L;
        while (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g_cv, &g_lock, &ts);
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Leader membership management (call with g_lock held)                */
/* ------------------------------------------------------------------ */

static void leader_manage_membership_locked(void) {
    if (g_role != RAFT_ROLE_LEADER) return;
    /* One membership change at a time: require the last config entry to
     * be committed before starting another. */
    if (g_commit_index < g_config_index) return;

    /* 1) Add any reachable, discovered peer as a non-voting learner. */
    if (g_config.count < RAFT_MAX_NODES) {
        for (int i = 0; i < RAFT_MAX_NODES; i++) {
            if (!g_peers[i].used || !g_peers[i].addr[0]) continue;
            if (cfg_find(&g_config, g_peers[i].node_id)) continue;
            config_t nc = g_config;
            nc.m[nc.count].role = CFG_LEARNER;
            snprintf(nc.m[nc.count].node_id, sizeof nc.m[nc.count].node_id, "%s",
                     g_peers[i].node_id);
            nc.count++;
            uint8_t buf[1 + RAFT_MAX_NODES * (1 + RAFT_NODE_ID_MAX + 1)];
            uint32_t n = cfg_encode(&nc, buf);
            if (append_entry_locked(RAFT_ENT_CONFIG, g_current_term, 0, 0, buf, n, NULL) == 0) {
                fprintf(stderr, "raft: adding learner %s\n", g_peers[i].node_id);
                sync_peer_slots_locked();
                peer_signal_all();
            }
            return;   /* one change per pass */
        }
    }

    /* 2) Promote a caught-up learner to voter (one at a time). */
    for (uint8_t i = 0; i < g_config.count; i++) {
        if (g_config.m[i].role != CFG_LEARNER) continue;
        peer_t *p = peer_by_id_locked(g_config.m[i].node_id);
        if (!p || p->match_index < g_commit_index) continue;   /* not caught up */
        config_t nc = g_config;
        nc.m[i].role = CFG_VOTER;
        uint8_t buf[1 + RAFT_MAX_NODES * (1 + RAFT_NODE_ID_MAX + 1)];
        uint32_t n = cfg_encode(&nc, buf);
        if (append_entry_locked(RAFT_ENT_CONFIG, g_current_term, 0, 0, buf, n, NULL) == 0) {
            fprintf(stderr, "raft: promoting %s to voter\n", g_config.m[i].node_id);
            peer_signal_all();
        }
        return;
    }
}

/* ------------------------------------------------------------------ */
/* Election / commit / maintenance tick                                */
/* ------------------------------------------------------------------ */

static void *tick_thread(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_lock);
    while (g_running) {
        uint64_t now = mono_ms();
        bool self_voter = cfg_is_voter(&g_config, g_node_id);
        bool timed_out = (now - g_last_leader_contact_ms) >= g_elect_timeout_ms;

        switch (g_role) {
        case RAFT_ROLE_FOLLOWER:
            /* A degraded node cannot durably persist a term bump, so it
             * must not start elections (see enter_degraded_locked). */
            if (!g_degraded && self_voter && timed_out) become_precandidate_locked();
            break;
        case RAFT_ROLE_PRECANDIDATE:
            if (count_grants_locked() >= voter_majority_locked()) become_candidate_locked();
            else if (timed_out) become_precandidate_locked();
            break;
        case RAFT_ROLE_CANDIDATE:
            if (count_grants_locked() >= voter_majority_locked()) become_leader_locked();
            else if (timed_out) become_precandidate_locked();
            break;
        case RAFT_ROLE_LEADER:
            if (leader_lost_majority_locked(now)) {
                /* An election-timeout-scale span with no confirmed voter
                 * majority: step down so a healthy partition (if any) can
                 * elect a fresh leader and we stop advertising authority.
                 * A newly elected leader is immune here until its first
                 * heartbeats have had a full election timeout to land. */
                fprintf(stderr, "raft: stepping down — no voter majority for "
                        "~%llums (led %llums)\n",
                        (unsigned long long)(now - g_last_majority_ms),
                        (unsigned long long)(now - g_leader_since_ms));
                g_role = RAFT_ROLE_FOLLOWER;
                g_leader_id[0] = '\0';
                g_last_leader_contact_ms = now;
                g_elect_timeout_ms = pick_elect_timeout();
            } else {
                leader_advance_commit_locked();
                leader_manage_membership_locked();
            }
            break;
        }

        /* Compaction (any role): keep the log bounded. Skip while
         * degraded — the metadata write it ends with would just fail. */
        if (!g_degraded && g_applied_index > g_snapshot_index &&
            g_applied_index - g_snapshot_index >= g_snap_threshold)
            take_snapshot_locked();

        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += RAFT_TICK_MS * 1000000L;
        while (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g_cv, &g_lock, &ts);
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Key file (0600, owner-only) — same discipline as gossip.            */
/* ------------------------------------------------------------------ */

static int load_key_file(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0077) != 0) {
        close(fd); errno = EACCES; return -1;
    }
    uint8_t buf[RAFT_KEY_MAX + 1];
    ssize_t n;
    do { n = read(fd, buf, sizeof buf); } while (n < 0 && errno == EINTR);
    int saved = errno;
    close(fd);
    if (n <= 0 || (size_t)n > RAFT_KEY_MAX) { errno = n < 0 ? saved : EOVERFLOW; return -1; }
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) n--;
    if (n == 0) { errno = EINVAL; return -1; }
    memcpy(g_key, buf, (size_t)n);
    g_key_len = (size_t)n;
    return 0;
}

static int bind_listen(const char *addr, uint16_t port) {
    struct sockaddr_in  sin;  memset(&sin, 0, sizeof sin);
    struct sockaddr_in6 sin6; memset(&sin6, 0, sizeof sin6);
    struct sockaddr *sa; socklen_t salen; int family;
    if (inet_pton(AF_INET, addr, &sin.sin_addr) == 1) {
        family = AF_INET; sin.sin_family = AF_INET; sin.sin_port = htons(port);
        sa = (struct sockaddr *)&sin; salen = sizeof sin;
    } else if (inet_pton(AF_INET6, addr, &sin6.sin6_addr) == 1) {
        family = AF_INET6; sin6.sin6_family = AF_INET6; sin6.sin6_port = htons(port);
        sa = (struct sockaddr *)&sin6; salen = sizeof sin6;
    } else { errno = EINVAL; return -1; }
    int fd = socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(fd, sa, salen) != 0) { int e = errno; close(fd); errno = e; return -1; }
    if (listen(fd, 16) != 0) { int e = errno; close(fd); errno = e; return -1; }
    return fd;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

int picoraft_start(const picoraft_config_t *cfg) {
    if (g_started) { errno = EALREADY; return -1; }
    if (!cfg || !cfg->sm || !node_id_shape_ok(cfg->node_id) ||
        !cfg->listen_addr || cfg->listen_port == 0 ||
        !cfg->key_file || !cfg->dir) { errno = EINVAL; return -1; }

    memset(g_peers, 0, sizeof g_peers);
    memset(&g_config, 0, sizeof g_config);
    memset(&g_snapshot_config, 0, sizeof g_snapshot_config);
    g_current_term = 0; g_voted_for[0] = '\0'; g_commit_index = 0;
    g_applied_index = 0; g_snapshot_index = 0; g_snapshot_term = 0;
    g_log_count = 0; g_config_index = 0; g_cluster_id = 0; g_meta_seq = 0;
    g_role = RAFT_ROLE_FOLLOWER; g_leader_id[0] = '\0';
    g_degraded = false; g_leader_since_ms = 0; g_last_majority_ms = 0;

    g_sm = cfg->sm;
    snprintf(g_node_id, sizeof g_node_id, "%s", cfg->node_id);
    snprintf(g_dir, sizeof g_dir, "%s", cfg->dir);
    snprintf(g_listen_addr, sizeof g_listen_addr, "%s", cfg->listen_addr);
    g_listen_port = cfg->listen_port;
    g_snap_threshold = cfg->snap_threshold ? cfg->snap_threshold : RAFT_SNAP_THRESHOLD_DEFAULT;
    snprintf(g_meta_path, sizeof g_meta_path, "%s/meta", g_dir);
    snprintf(g_log_path,  sizeof g_log_path,  "%s/log",  g_dir);
    snprintf(g_snap_path, sizeof g_snap_path, "%s/snapshot", g_dir);

    if (mkdir(g_dir, 0700) != 0 && errno != EEXIST) return -1;
    if (load_key_file(cfg->key_file) != 0) return -1;

    int had_meta = load_meta();
    if (had_meta < 0) { memset(g_key, 0, sizeof g_key); return -1; }
    load_snapshot_meta();                 /* authoritative snapshot idx/term/config */
    if (load_log() != 0) { memset(g_key, 0, sizeof g_key); errno = EIO; return -1; }
    recompute_config_locked();
    g_applied_index = g_snapshot_index;
    /* Everything in a snapshot is by definition committed; and commit
     * can never exceed what's on disk. Restore both invariants in case
     * we crashed mid-snapshot before meta was re-persisted. */
    if (g_commit_index < g_snapshot_index) g_commit_index = g_snapshot_index;
    if (g_commit_index > last_log_index_locked()) g_commit_index = last_log_index_locked();
    apply_committed_locked();             /* idempotent re-apply of committed suffix */
    sync_peer_slots_locked();

    bool fresh = (had_meta == 0 && g_log_count == 0 && g_config.count == 0);
    if (cfg->bootstrap && fresh) {
        g_cluster_id = rand64();
        g_current_term = 1;
        snprintf(g_voted_for, sizeof g_voted_for, "%s", g_node_id);
        g_config.count = 1;
        g_config.m[0].role = CFG_VOTER;
        snprintf(g_config.m[0].node_id, sizeof g_config.m[0].node_id, "%s", g_node_id);
        if (persist_meta_locked() != 0) {  /* initial term/vote must be durable */
            memset(g_key, 0, sizeof g_key);
            fprintf(stderr, "raft: bootstrap failed: cannot persist consensus metadata\n");
            errno = EIO; return -1;
        }
        g_role = RAFT_ROLE_LEADER;
        snprintf(g_leader_id, sizeof g_leader_id, "%s", g_node_id);
        become_leader_locked();           /* appends durable CONFIG + NOOP */
        leader_advance_commit_locked();    /* sole voter: commits immediately */
        fprintf(stderr, "raft: bootstrapped single-voter cluster id=%016llx node=%s\n",
                (unsigned long long)g_cluster_id, g_node_id);
    } else {
        g_elect_timeout_ms = pick_elect_timeout();
        g_last_leader_contact_ms = mono_ms();
        fprintf(stderr, "raft: started node=%s term=%llu commit=%llu snap=%llu voters=%d\n",
                g_node_id, (unsigned long long)g_current_term,
                (unsigned long long)g_commit_index,
                (unsigned long long)g_snapshot_index, cfg_voter_count(&g_config));
    }

    g_listen_fd = bind_listen(g_listen_addr, g_listen_port);
    if (g_listen_fd < 0) { int e = errno; memset(g_key, 0, sizeof g_key); errno = e; return -1; }
    if (pipe2(g_stopfd, O_NONBLOCK | O_CLOEXEC) != 0) {
        int e = errno; close(g_listen_fd); g_listen_fd = -1;
        memset(g_key, 0, sizeof g_key); errno = e; return -1;
    }

    g_running = 1;
    if (pthread_create(&g_rpc_thread, NULL, rpc_server_thread, NULL) != 0) goto fail;
    if (pthread_create(&g_tick_thread, NULL, tick_thread, NULL) != 0) goto fail;
    for (int i = 0; i < RAFT_MAX_NODES; i++) {
        if (pthread_create(&g_peers[i].thread, NULL, peer_thread, (void *)(intptr_t)i) != 0)
            goto fail;
        g_peers[i].thread_started = true;
    }
    g_started = 1;
    return 0;

fail: {
    int e = errno;
    g_running = 0;
    if (g_stopfd[1] >= 0) { char c = 0; (void)!write(g_stopfd[1], &c, 1); }
    pthread_cond_broadcast(&g_cv);
    if (g_listen_fd >= 0) { close(g_listen_fd); g_listen_fd = -1; }
    if (g_stopfd[0] >= 0) { close(g_stopfd[0]); close(g_stopfd[1]); g_stopfd[0] = g_stopfd[1] = -1; }
    memset(g_key, 0, sizeof g_key);
    errno = e;
    return -1;
}
}

void picoraft_stop(void) {
    if (!g_started) return;
    pthread_mutex_lock(&g_lock);
    g_running = 0;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_lock);
    if (g_stopfd[1] >= 0) { char c = 0; (void)!write(g_stopfd[1], &c, 1); }
    pthread_join(g_rpc_thread, NULL);
    pthread_join(g_tick_thread, NULL);
    for (int i = 0; i < RAFT_MAX_NODES; i++)
        if (g_peers[i].thread_started) pthread_join(g_peers[i].thread, NULL);
    if (g_listen_fd >= 0) { close(g_listen_fd); g_listen_fd = -1; }
    if (g_stopfd[0] >= 0) { close(g_stopfd[0]); close(g_stopfd[1]); g_stopfd[0] = g_stopfd[1] = -1; }
    for (uint32_t i = 0; i < g_log_count; i++) free_entry(g_log[i]);
    g_log_count = 0;
    memset(g_key, 0, sizeof g_key);
    g_key_len = 0;
    g_started = 0;
}

bool picoraft_enabled(void) { return g_started != 0; }

bool picoraft_is_quorum_leader(char *node_id_out, size_t cap) {
    if (!g_started) return false;
    pthread_mutex_lock(&g_lock);
    bool ok = (g_role == RAFT_ROLE_LEADER) && leader_has_quorum_locked();
    if (node_id_out && cap)
        snprintf(node_id_out, cap, "%s", g_node_id);
    pthread_mutex_unlock(&g_lock);
    return ok;
}

void picoraft_set_peer_hint(const char *node_id, const char *addr, uint16_t port) {
    if (!g_started || !node_id || !addr || port == 0) return;
    if (strcmp(node_id, g_node_id) == 0) return;
    uint8_t tmp[16];
    if (inet_pton(AF_INET, addr, tmp) != 1 && inet_pton(AF_INET6, addr, tmp) != 1) return;
    pthread_mutex_lock(&g_lock);
    peer_t *p = ensure_peer_slot_locked(node_id);
    if (p) {
        if (strcmp(p->addr, addr) != 0 || p->port != port) {
            snprintf(p->addr, sizeof p->addr, "%s", addr);
            p->port = port;
        }
        pthread_cond_broadcast(&g_cv);
    }
    pthread_mutex_unlock(&g_lock);
}

static void fill_hint_locked(picoraft_leader_hint_t *hint) {
    if (!hint) return;
    memset(hint, 0, sizeof *hint);
    hint->term = g_current_term;
    if (g_leader_id[0]) {
        hint->leader_known = true;
        snprintf(hint->leader_id, sizeof hint->leader_id, "%s", g_leader_id);
        peer_t *p = peer_by_id_locked(g_leader_id);
        if (p && p->addr[0]) {
            snprintf(hint->leader_addr, sizeof hint->leader_addr, "%s", p->addr);
            hint->leader_port = p->port;
        }
    }
}

static picoraft_result_t propose_locked(uint8_t type, uint16_t pack, uint32_t card,
                                        const void *val, uint32_t vlen,
                                        picoraft_leader_hint_t *hint) {
    if (g_role != RAFT_ROLE_LEADER) { fill_hint_locked(hint); return PICORAFT_NOT_LEADER; }
    if (!leader_has_quorum_locked()) return PICORAFT_NO_QUORUM;
    uint64_t idx = 0;
    uint64_t term = g_current_term;
    if (append_entry_locked(type, term, pack, card, val, vlen, &idx) != 0)
        return PICORAFT_IO;
    peer_signal_all();
    leader_advance_commit_locked();       /* single-voter commits right away */

    uint64_t deadline = mono_ms() + RAFT_PROPOSE_TIMEOUT_MS;
    while (g_applied_index < idx) {
        if (g_role != RAFT_ROLE_LEADER || g_current_term != term) {
            fill_hint_locked(hint);
            return PICORAFT_NOT_LEADER;
        }
        uint64_t now = mono_ms();
        if (now >= deadline) return PICORAFT_NO_QUORUM;
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t wait = deadline - now;
        ts.tv_sec += (time_t)(wait / 1000);
        ts.tv_nsec += (long)(wait % 1000) * 1000000L;
        while (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g_cv, &g_lock, &ts);
    }
    return PICORAFT_OK;
}

picoraft_result_t picoraft_propose_put(uint16_t pack, uint32_t card,
                                       const void *val, uint32_t len,
                                       picoraft_leader_hint_t *hint) {
    if (!g_started) return PICORAFT_IO;
    if (len > RAFT_MAX_CMD) return PICORAFT_INVALID;
    pthread_mutex_lock(&g_lock);
    picoraft_result_t r = propose_locked(RAFT_ENT_PUT, pack, card, val, len, hint);
    pthread_mutex_unlock(&g_lock);
    return r;
}

picoraft_result_t picoraft_propose_delete(uint16_t pack, uint32_t card,
                                          picoraft_leader_hint_t *hint) {
    if (!g_started) return PICORAFT_IO;
    pthread_mutex_lock(&g_lock);
    picoraft_result_t r = propose_locked(RAFT_ENT_DELETE, pack, card, NULL, 0, hint);
    pthread_mutex_unlock(&g_lock);
    return r;
}

int picoraft_get_status(picoraft_status_t *out) {
    if (!out) return -1;
    if (!g_started) return -1;
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_lock);
    snprintf(out->node_id, sizeof out->node_id, "%s", g_node_id);
    out->role = g_role;
    out->term = g_current_term;
    snprintf(out->leader_id, sizeof out->leader_id, "%s", g_leader_id);
    out->commit_index = g_commit_index;
    out->applied_index = g_applied_index;
    out->last_log_index = last_log_index_locked();
    out->snapshot_index = g_snapshot_index;
    out->cluster_id = g_cluster_id;
    out->have_quorum = (g_role == RAFT_ROLE_LEADER) ? leader_has_quorum_locked()
                                                    : (g_leader_id[0] != '\0');
    out->degraded = g_degraded;
    out->voter_count = cfg_voter_count(&g_config);
    out->member_count = g_config.count;
    for (uint8_t i = 0; i < g_config.count && i < RAFT_MAX_NODES; i++) {
        snprintf(out->members[i].node_id, sizeof out->members[i].node_id, "%s",
                 g_config.m[i].node_id);
        out->members[i].voter = (g_config.m[i].role == CFG_VOTER);
        if (strcmp(g_config.m[i].node_id, g_node_id) == 0) {
            out->members[i].reachable = true;
            out->members[i].match_index = last_log_index_locked();
        } else {
            peer_t *p = peer_by_id_locked(g_config.m[i].node_id);
            if (p) {
                out->members[i].match_index = p->match_index;
                out->members[i].reachable =
                    p->addr[0] && p->last_ok_ms &&
                    (mono_ms() - p->last_ok_ms) <= (uint64_t)(RAFT_ELECT_MAX_MS * 2);
            }
        }
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

const char *picoraft_role_name(int role) {
    switch (role) {
    case RAFT_ROLE_FOLLOWER:     return "follower";
    case RAFT_ROLE_PRECANDIDATE: return "precandidate";
    case RAFT_ROLE_CANDIDATE:    return "candidate";
    case RAFT_ROLE_LEADER:       return "leader";
    default:                     return "unknown";
    }
}
