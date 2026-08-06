/*
 * cluster_ctrl.h — picowald's local control/status channel.
 *
 * A tiny AF_UNIX request/response protocol (fixed binary framing, one
 * request per connection, filesystem-permission protected — no HMAC,
 * same trust model as the state API socket) that lets the co-located
 * picohost:
 *
 *   1. PUSH peer routing hints (node id + numeric address + raft
 *      transport port) it discovered via authenticated gossip, and
 *   2. PULL the local raft status (role, term, leader, commit/applied
 *      indexes, quorum, committed membership) to surface in /nodes and
 *      /cluster.
 *
 * This is the clean integration seam: gossip discovers peers,
 * picohost forwards the routing hints here, and picowald's consensus
 * layer decides authority. Discovery is never duplicated and never
 * unauthenticated (gossip already authenticates it upstream).
 */
#ifndef PICOWALD_CLUSTER_CTRL_H
#define PICOWALD_CLUSTER_CTRL_H

#include <stdint.h>

#define PCLUSTER_CTRL_SOCK_DEFAULT "/run/picocluster/cluster.sock"

#define PCLUSTER_CTRL_MAGIC     0x43524C43u   /* "CLRC" LE */
#define PCLUSTER_CTRL_VERSION   1u

#define PCLUSTER_CTRL_OP_PEERS  1u   /* client -> server: routing hints */
#define PCLUSTER_CTRL_OP_STATUS 2u   /* client -> server: read status */

#define PCLUSTER_CTRL_NODE_ID_SZ 64u   /* RAFT_NODE_ID_MAX + 1 */
#define PCLUSTER_CTRL_ADDR_SZ    46u   /* RAFT_ADDR_MAX + 1 */
#define PCLUSTER_CTRL_MAX_PEERS  7u

/* Request header: magic(4) version(1) op(1) count(2). */
#define PCLUSTER_CTRL_REQ_HDR 8u

/* One pushed peer: node_id[64] addr[46] port(2). */
#define PCLUSTER_CTRL_PEER_REC (PCLUSTER_CTRL_NODE_ID_SZ + PCLUSTER_CTRL_ADDR_SZ + 2u)

/* Status response: status(1) then, if status==0, a fixed blob:
 *   node_id[64] role(1) rsv(1) term(8) leader_id[64]
 *   commit(8) applied(8) last_log(8) snapshot(8) cluster(8)
 *   have_quorum(1) voter_count(1) member_count(1)
 *   member_count * { node_id[64] voter(1) reachable(1) match(8) } */
#define PCLUSTER_CTRL_STATUS_FIXED \
    (PCLUSTER_CTRL_NODE_ID_SZ + 1 + 1 + 8 + PCLUSTER_CTRL_NODE_ID_SZ + \
     8 + 8 + 8 + 8 + 8 + 1 + 1 + 1)
#define PCLUSTER_CTRL_MEMBER_REC (PCLUSTER_CTRL_NODE_ID_SZ + 1 + 1 + 8)
#define PCLUSTER_CTRL_STATUS_MAX \
    (1 + PCLUSTER_CTRL_STATUS_FIXED + PCLUSTER_CTRL_MAX_PEERS * PCLUSTER_CTRL_MEMBER_REC)

#endif /* PICOWALD_CLUSTER_CTRL_H */
