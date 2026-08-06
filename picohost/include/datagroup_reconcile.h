/*
 * datagroup_reconcile.h — control-plane data-group assignment reconciler.
 *
 * Runs one background thread that, ONLY while the co-located picowald is
 * the current Raft leader with quorum, converges the committed data-group
 * assignment cards (PICO_PACK_DATAGROUPS) for every enabled picoweb-kind
 * capsule that has a volume and a placement:
 *
 *   - members are derived from the capsule's placement targets, filtered
 *     to those currently gossip-ALIVE (never a gossip-dead node);
 *   - the write PRIMARY is chosen deterministically and co-located with
 *     the Raft leader so the mandatory fence can be answered locally
 *     (kept stable while healthy to avoid churn; otherwise the leader if
 *     it is a live placement target, else the lexicographically smallest
 *     live target);
 *   - the epoch is bumped whenever the primary node changes;
 *   - the remaining live placed nodes become followers;
 *   - the assignment is committed through picowald's state API (Raft).
 *
 * On quorum loss the reconciler does nothing: the last committed
 * assignments stay frozen and no new primary is issued.
 */
#ifndef PICOHOST_DATAGROUP_RECONCILE_H
#define PICOHOST_DATAGROUP_RECONCILE_H

struct picowal_client;

/* Start/stop the reconciler thread. `state` is a picowald state API
 * client; `node_id` is this node's stable id (== raft/gossip id).
 * Returns 0 on success, -1 on failure. Safe no-op stop. */
int  picohost_datagroup_reconcile_start(struct picowal_client *state, const char *node_id);
void picohost_datagroup_reconcile_stop(void);

#endif /* PICOHOST_DATAGROUP_RECONCILE_H */
