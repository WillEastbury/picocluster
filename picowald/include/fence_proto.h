/*
 * fence_proto.h — wire protocol for picowald's data-fence check socket.
 *
 * A clustered picoweb PRIMARY must prove, before every picowal mutation,
 * that it is still the legitimate write owner for its data group. It does
 * so over a tiny local Unix-domain socket served by the co-located
 * picowald (the only process that can consult Raft leadership + the
 * committed assignment atomically). This is the mandatory control-plane
 * fence: a partitioned former primary cannot pass it and so fails closed.
 *
 * Fixed-size request and response (no variable framing) — group and node
 * ids are bounded, so 64-byte zero-padded fields keep the parser trivial
 * and DoS-free. One request per connection, like the state API.
 *
 * The socket is created world-connectable (0666) on purpose: the check
 * leaks nothing (it only ever returns "allow" on the node that genuinely
 * is the quorum-backed leader AND the committed primary for group+epoch,
 * and the caller cannot forge that), and the capsule runs under its own
 * dedicated uid that is not in picowald's group. Authorization is
 * intrinsic to the answer, not to who may ask.
 *
 * picoweb defines a byte-for-byte matching copy of these constants in
 * its own tree (src/picowal_fence.c) rather than including this header,
 * keeping the picoweb change self-contained.
 */
#ifndef PICOWALD_FENCE_PROTO_H
#define PICOWALD_FENCE_PROTO_H

#include <stdint.h>

#define PICOWALD_FENCE_SOCK_DEFAULT "/run/picocluster/fence.sock"

#define PWFENCE_MAGIC        0x434E4546u   /* "FENC" LE */
#define PWFENCE_VERSION      1u
#define PWFENCE_OP_CHECK     1u

#define PWFENCE_GROUP_SZ     64u   /* DATAGROUP_GROUP_MAX + 1 */
#define PWFENCE_NODE_SZ      64u   /* DATAGROUP_NODE_MAX  + 1 */

/* Request:  magic(4) version(1) op(1) rsv(2) epoch(8) group[64] node[64] */
#define PWFENCE_REQ_SIZE     (4u + 1u + 1u + 2u + 8u + PWFENCE_GROUP_SZ + PWFENCE_NODE_SZ)
/* Response: magic(4) version(1) status(1) rsv(2) lease_ms(4) */
#define PWFENCE_RESP_SIZE    (4u + 1u + 1u + 2u + 4u)

/* Response status byte. 0 == authorized; anything else is fail-closed. */
#define PWFENCE_OK            0u   /* leader+quorum, assignment matches, caller is primary */
#define PWFENCE_NOT_LEADER    1u   /* local picowald is not the current leader */
#define PWFENCE_NO_QUORUM     2u   /* leader but lacks current majority contact */
#define PWFENCE_NO_ASSIGN     3u   /* no committed assignment for this group */
#define PWFENCE_EPOCH_STALE   4u   /* assignment epoch != requested epoch */
#define PWFENCE_NOT_PRIMARY   5u   /* committed primary is not this node/caller */
#define PWFENCE_DISABLED      6u   /* clustering not enabled on this picowald */
#define PWFENCE_PROTOCOL      0x7Eu /* malformed request */

/* Server-suggested lease cap in the response (ms). Callers must still
 * clamp to their own bound; the fence lease must never exceed 1000ms. */
#define PWFENCE_LEASE_MS      500u

#endif /* PICOWALD_FENCE_PROTO_H */
