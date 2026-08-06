/*
 * gossip.h — fixed-buffer UDP membership gossip for cluster bootstrap.
 *
 * Every node runs one UDP socket and one worker thread. On a fixed
 * tick it sends a bounded "digest" packet (this node's view of the
 * membership table, capped at GOSSIP_DIGEST_MAX_MEMBERS entries) to a
 * small fanout of known peers, and merges any digest it receives back
 * in. This is how membership propagates past the single DNS-derived
 * seed without any node needing to know the whole cluster up front.
 *
 * Every packet is authenticated with HMAC-SHA256 (see gossip.c) using
 * a shared key read once from a protected 0600 file. Packets that are
 * malformed, claim the wrong cluster, are stale/replayed, or fail the
 * MAC check are dropped before touching the membership table.
 *
 * Membership itself is purely in-memory — picowald's state.db never
 * sees gossip churn (see AGENTS.md's "no heartbeat persisted" rule).
 *
 * Bootstrap ownership healing: on each tick, the node with the
 * lexicographically smallest node id among currently ALIVE members
 * is the deterministic bootstrap-record owner. Only that node
 * periodically reconciles the stable bootstrap DNS record to its own
 * address (see dns_registration.h's picohost_dns_reconcile()), so a
 * survivor can take over the pointer if the original owner dies.
 */
#ifndef PICOHOST_GOSSIP_H
#define PICOHOST_GOSSIP_H

#include <stdbool.h>
#include <stdint.h>

#include "placement.h"

#define GOSSIP_NODE_ID_MAX     PLACEMENT_NODE_MAX  /* 63 */
#define GOSSIP_ADDRESS_MAX     45                  /* longest IPv6 text form */
#define GOSSIP_DEFAULT_PORT    7946
#define GOSSIP_MAX_MEMBERS     64
#define GOSSIP_KEY_MAX         256

typedef enum {
    GOSSIP_PEER_ALIVE   = 0,
    GOSSIP_PEER_SUSPECT = 1,
    GOSSIP_PEER_DEAD     = 2,
} gossip_peer_state_t;

typedef struct {
    char node_id[GOSSIP_NODE_ID_MAX + 1];
    char address[GOSSIP_ADDRESS_MAX + 1];
    uint16_t gossip_port;
    uint16_t repl_port;        /* raft transport port advertised by this peer */
    uint32_t incarnation;
    uint32_t age_seconds;      /* time since this node last heard about the peer */
    gossip_peer_state_t state;
    bool is_self;
} picohost_gossip_member_view_t;

typedef struct {
    /* Validated cluster identity — see cluster_bootstrap.c. */
    const char *cluster_domain;
    const char *node_id;

    /* Local bind/advertise address for the gossip UDP socket. Numeric
     * only — gossip never depends on name resolution. */
    const char *bind_address;
    uint16_t    port;

    /* This node's raft (control-replication) transport port, advertised
     * to peers in the otherwise-reserved per-entry field so picohost can
     * hand picowald routing hints for every peer without a second,
     * unauthenticated discovery channel. 0 if clustering is disabled. */
    uint16_t    repl_port;

    /* Path to a 0600 shared secret used to HMAC-authenticate every
     * gossip packet. Read once at start; the raw bytes are the HMAC
     * key material (no further KDF — the file itself is the secret). */
    const char *key_file;

    /* Optional initial peer learned from the bootstrap DNS record.
     * NULL/0 means "no seed yet" — the node still listens and can be
     * discovered by others, or learn peers later via digests relayed
     * through any node that does reach it. */
    const char *seed_address;
    uint16_t    seed_port;

    /* Bootstrap ownership healing — reused from dns_registration.h's
     * one-shot reconcile path (see cluster_bootstrap.c). */
    const char *bootstrap_name;
    const char *dns_api_url;
    const char *dns_bearer_file;
} picohost_gossip_config_t;

int  picohost_gossip_start(const picohost_gossip_config_t *cfg);
void picohost_gossip_stop(void);

/* Fills out[0..min(*out_count,max)) with the current membership view
 * (including self), and *out_bootstrap_owner with the node id
 * currently believed to own the bootstrap DNS record (may be empty if
 * no members are alive). Returns 0 on success, -1 if gossip is not
 * running. */
int picohost_gossip_snapshot(picohost_gossip_member_view_t *out, int max,
                             int *out_count,
                             char out_bootstrap_owner[GOSSIP_NODE_ID_MAX + 1]);

/* ------------------------------------------------------------------ */
/* Wire format constants — exposed only so tests (see
 * tests/test_gossip.c) can hand-construct and HMAC-authenticate
 * packets to exercise the malformed/wrong-cluster/replay/bad-MAC
 * rejection paths without a second protocol implementation. Normal
 * callers should never need these — use the functions above. Keep in
 * sync with gossip.c's encode_packet()/decode_packet(). */
/* ------------------------------------------------------------------ */
#define GOSSIP_WIRE_MAGIC         0x504F4753u /* "SGOP" on the wire (LE) */
#define GOSSIP_WIRE_VERSION       1u
#define GOSSIP_WIRE_MSG_DIGEST    1u
#define GOSSIP_WIRE_NODE_ID_SIZE    64u  /* GOSSIP_NODE_ID_MAX + 1 */
#define GOSSIP_WIRE_ADDRESS_SIZE    46u  /* GOSSIP_ADDRESS_MAX + 1 */
#define GOSSIP_WIRE_MEMBER_COUNT     8u  /* members carried per packet */
#define GOSSIP_WIRE_HDR_SIZE   (4+1+1+2+8 + GOSSIP_WIRE_NODE_ID_SIZE + 8+4)  /* 92 */
#define GOSSIP_WIRE_ENTRY_SIZE (GOSSIP_WIRE_NODE_ID_SIZE + GOSSIP_WIRE_ADDRESS_SIZE + 2+2+4+4) /* 122 */
#define GOSSIP_WIRE_MAC_SIZE     32u
#define GOSSIP_WIRE_TOTAL_SIZE \
    (GOSSIP_WIRE_HDR_SIZE + GOSSIP_WIRE_MEMBER_COUNT * GOSSIP_WIRE_ENTRY_SIZE + GOSSIP_WIRE_MAC_SIZE)

#endif
