/*
 * raft.h — picowald control-plane replication (a small Raft subset).
 *
 * picowald remains the sole owner of the applied state machine (the
 * flat keyed-slot state.db handled by kv_file.c). This module adds a
 * SEPARATE ordered, durable control log plus consensus metadata so
 * that, when clustering is enabled, every state API mutation is:
 *
 *   1. accepted only by a leader holding a current, majority-backed
 *      term (writes on a follower are rejected/redirected), and
 *   2. replicated to a majority of the committed voter set before the
 *      client is told it succeeded, and only THEN applied to state.db.
 *
 * Gossip (in picohost) is used ONLY for peer discovery and failure
 * detection; it never confers write authority. Membership authority
 * lives entirely in this module's committed configuration entries.
 *
 * When clustering is disabled (picoraft_start() never called), the
 * daemon behaves exactly as before: the state API writes straight to
 * kv_file.c and this module is dormant.
 *
 * Design constraints (see AGENTS.md): plain C, Linux only, no third-
 * party runtime deps. Transport authentication reuses metalserver's
 * in-tree HMAC-SHA256 (via libpwtls.a), the same primitive gossip
 * uses. Fixed allocations, a hard cap of RAFT_MAX_NODES members, and
 * bounded network buffers/timeouts throughout.
 */
#ifndef PICOWALD_RAFT_H
#define PICOWALD_RAFT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "picowald.h"

/* Hard caps — everything below is sized off these, no dynamic member
 * arrays. Node ids match gossip/placement so the same identifier flows
 * end to end. */
#define RAFT_MAX_NODES    7
#define RAFT_NODE_ID_MAX  63
#define RAFT_ADDR_MAX     45

/* Roles, ordered so a higher number means "more authority". */
#define RAFT_ROLE_FOLLOWER      0
#define RAFT_ROLE_PRECANDIDATE  1
#define RAFT_ROLE_CANDIDATE     2
#define RAFT_ROLE_LEADER        3

typedef struct {
    const char *node_id;      /* this node's stable identity */
    const char *listen_addr;  /* numeric IP the raft transport binds/advertises */
    uint16_t    listen_port;  /* raft transport TCP port */
    const char *key_file;     /* 0600 shared HMAC key for replication auth */
    const char *dir;          /* directory for meta/log/snapshot (created 0700) */
    bool        bootstrap;    /* form a fresh single-voter cluster if no state */
    uint32_t    snap_threshold; /* applied entries since last snapshot before
                                 * compaction kicks in (0 => built-in default) */
    picowal_t  *sm;           /* applied state machine (kv_file handle) */
} picoraft_config_t;

/* Start/stop the replication engine. picoraft_start() returns 0 on
 * success (transport bound, worker threads running), -1 with errno set
 * otherwise. Idempotent stop. */
int  picoraft_start(const picoraft_config_t *cfg);
void picoraft_stop(void);

/* True once picoraft_start() has succeeded; the state API uses this to
 * decide whether writes must go through consensus. */
bool picoraft_enabled(void);

/* Atomically report whether this node is, right now, the Raft leader
 * WITH current majority contact (its lease), i.e. safe to authorize a
 * write on behalf of the cluster. When node_id_out is non-NULL it is
 * filled with this node's stable id (zero-padded). Returns false if
 * clustering is disabled, this node is not the leader, or the leader's
 * majority-contact lease has lapsed. The data-fence check builds on
 * this: a partitioned former leader fails it closed. */
bool picoraft_is_quorum_leader(char *node_id_out, size_t cap);

/* Address hint for reaching a peer's raft transport, learned from
 * picohost's authenticated gossip. This is ONLY a routing hint — it
 * never makes `node_id` a voter. Whether a node participates in quorum
 * is decided solely by committed configuration entries. */
void picoraft_set_peer_hint(const char *node_id, const char *addr, uint16_t port);

typedef enum {
    PICORAFT_OK = 0,      /* committed by a majority and applied */
    PICORAFT_NOT_LEADER,  /* this node is not the leader (hint may be set) */
    PICORAFT_NO_QUORUM,   /* leader, but could not reach a majority in time */
    PICORAFT_INVALID,     /* bad arguments / value too large */
    PICORAFT_IO,          /* local durability failure */
} picoraft_result_t;

typedef struct {
    bool     leader_known;
    char     leader_id[RAFT_NODE_ID_MAX + 1];
    char     leader_addr[RAFT_ADDR_MAX + 1];
    uint16_t leader_port;
    uint64_t term;
} picoraft_leader_hint_t;

/* Propose a state mutation. On the leader these append to the control
 * log, replicate, and block until committed+applied (or a bounded
 * timeout). On a follower they return PICORAFT_NOT_LEADER immediately,
 * filling *hint (if non-NULL) with the last known leader. */
picoraft_result_t picoraft_propose_put(uint16_t pack, uint32_t card,
                                       const void *val, uint32_t len,
                                       picoraft_leader_hint_t *hint);
picoraft_result_t picoraft_propose_delete(uint16_t pack, uint32_t card,
                                          picoraft_leader_hint_t *hint);

/* Point-in-time status for the local control/status channel (picohost
 * reads this to publish leader/term/quorum in /nodes and /cluster). */
typedef struct {
    char     node_id[RAFT_NODE_ID_MAX + 1];
    int      role;
    uint64_t term;
    char     leader_id[RAFT_NODE_ID_MAX + 1];
    uint64_t commit_index;
    uint64_t applied_index;
    uint64_t last_log_index;
    uint64_t snapshot_index;
    uint64_t cluster_id;
    bool     have_quorum;    /* leader can currently reach a voter majority */
    bool     degraded;       /* consensus metadata could not be persisted; not voting */
    int      voter_count;    /* voters in the committed-at-append config */
    int      member_count;   /* voters + learners */
    struct {
        char     node_id[RAFT_NODE_ID_MAX + 1];
        bool     voter;      /* false => non-voting learner */
        bool     reachable;  /* leader has an address hint / recent contact */
        uint64_t match_index;
    } members[RAFT_MAX_NODES];
} picoraft_status_t;

int         picoraft_get_status(picoraft_status_t *out);
const char *picoraft_role_name(int role);

#endif /* PICOWALD_RAFT_H */
