/*
 * cluster_link.h — picohost <-> local picowald replication bridge.
 *
 * When control-plane replication is enabled, picohost owns peer
 * discovery (authenticated gossip) while picowald owns consensus. This
 * module is the seam between them:
 *
 *   - a background thread periodically publishes the gossip-discovered
 *     peer set (node id + numeric address + advertised raft port) to
 *     the local picowald cluster control socket, and
 *   - picohost_cluster_link_status() reads back picowald's raft status
 *     (role, term, leader, commit/applied, quorum, membership) so the
 *     control plane can surface it in /nodes and /cluster.
 *
 * See picowald/include/cluster_ctrl.h for the wire protocol. Discovery
 * stays in gossip (authenticated); this local hop is filesystem-
 * permission protected, matching the state API socket's trust model.
 */
#ifndef PICOHOST_CLUSTER_LINK_H
#define PICOHOST_CLUSTER_LINK_H

#include <stdbool.h>
#include <stdint.h>

#define PICOHOST_CLUSTER_MAX_MEMBERS 7

typedef struct {
    bool     enabled;          /* status query succeeded */
    char     node_id[64];
    int      role;             /* 0 follower,1 precandidate,2 candidate,3 leader */
    uint64_t term;
    char     leader_id[64];
    uint64_t commit_index;
    uint64_t applied_index;
    uint64_t last_log_index;
    uint64_t snapshot_index;
    uint64_t cluster_id;
    bool     have_quorum;
    int      voter_count;
    int      member_count;
    struct {
        char     node_id[64];
        bool     voter;
        bool     reachable;
        uint64_t match_index;
    } members[PICOHOST_CLUSTER_MAX_MEMBERS];
} picohost_cluster_status_t;

/* Start/stop the peer-publishing background thread. `picowald_cluster_sock`
 * is the path picowald was told via --cluster-sock. Returns 0/-1. */
int  picohost_cluster_link_start(const char *picowald_cluster_sock);
void picohost_cluster_link_stop(void);

/* One-shot query of the local picowald raft status. Returns 0 on
 * success (out->enabled set), -1 if clustering is off or unreachable. */
int  picohost_cluster_link_status(picohost_cluster_status_t *out);

const char *picohost_cluster_role_name(int role);

#endif /* PICOHOST_CLUSTER_LINK_H */
