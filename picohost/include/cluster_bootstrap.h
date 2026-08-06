/*
 * cluster_bootstrap.h — membership-gossip bootstrap orchestration.
 *
 * Ties together three already-independent pieces so that the very
 * first node in a cluster and every node that joins later end up
 * pointed at each other automatically:
 *
 *   1. dns_registration.h  — HTTP/token client for picodns (register
 *      this node's own record; also reused here for a one-shot
 *      reconcile of the stable bootstrap record).
 *   2. dns_resolve.h        — bounded UDP DNS client used to look up
 *      the bootstrap record directly (picodns's HTTP API has no GET).
 *   3. gossip.h             — the UDP membership protocol that takes
 *      over once at least one peer address is known.
 *
 * This whole feature is opt-in: it is only started when every field
 * below is present and valid (see picohost_cluster_validate() and
 * main.c's wiring). Any missing field means picohost runs exactly as
 * before — no cluster bootstrap, no gossip socket, no extra threads.
 */
#ifndef PICOHOST_CLUSTER_BOOTSTRAP_H
#define PICOHOST_CLUSTER_BOOTSTRAP_H

#include <stdint.h>

typedef struct {
    const char *domain;             /* explicit cluster name/domain, e.g. "cluster.internal" */
    const char *node_id;

    /* Reuses picodns's existing HTTP API + picoSTS bearer-file config
     * (same flags as standalone --dns-api / --dns-bearer-file). */
    const char *dns_api_url;
    const char *dns_bearer_file;

    /* Numeric picodns resolver used for the direct bounded UDP A/AAAA
     * lookup of the bootstrap record (never the system resolver). */
    const char *dns_resolver_addr;
    uint16_t    dns_resolver_port;  /* default 53 */

    /* Numeric gossip advertise/bind address, reused as this node's
     * registered DNS address unless --dns-address overrides it. */
    const char *gossip_address;
    uint16_t    gossip_port;        /* default GOSSIP_DEFAULT_PORT */

    /* This node's raft (control-replication) transport port. Advertised
     * to peers via gossip so picohost can hand picowald routing hints.
     * 0 when picowald clustering is not in use on this host. */
    uint16_t    repl_port;

    const char *gossip_key_file;    /* 0600 shared HMAC secret */
} picohost_cluster_config_t;

/* Returns 0 iff every field required to enable cluster bootstrap is
 * present and well-formed (numeric addresses, valid names, sane
 * ports). main.c calls this to decide whether the feature is enabled
 * at all — an incomplete config always means "disabled", never a
 * startup error. */
int picohost_cluster_validate(const picohost_cluster_config_t *cfg);

/* Derives and validates the stable bootstrap record name
 * ("bootstrap.<domain>") and the unique per-node record name
 * ("<node_id>.<domain>"), both within picodns's naming limits. */
int picohost_cluster_derive_names(const picohost_cluster_config_t *cfg,
                                  char bootstrap_name[256],
                                  char node_name[256]);

/* Runs the one-shot bootstrap discovery sequence and starts the
 * gossip worker. Assumes the caller has already started this node's
 * own per-node DNS registration (see main.c / dns_registration.h) —
 * cluster_bootstrap only owns the *stable* bootstrap record and the
 * gossip socket, reusing the per-node registration thread rather than
 * duplicating it. Returns 0 on success (gossip is running, with or
 * without a seed), -1 if the gossip socket itself could not start. */
int picohost_cluster_start(const picohost_cluster_config_t *cfg);
void picohost_cluster_stop(void);

#endif
