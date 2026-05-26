/*
 * picohost — single-node "kubelet" for picocluster.
 *
 * Owns the cluster state (a picowal file via in-process libpicowal.a),
 * runs a Unix-socket control plane, and supervises capsule processes
 * (picoweb instances) toward a desired state.
 *
 * Authoritative state path is in-process — picohost and picowald
 * coordinate via OFD locks on the same state.db, so picohost never
 * blocks on the daemon's UDP loop.
 */
#ifndef PICOHOST_H
#define PICOHOST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PICOHOST_VERSION_MAJOR 0
#define PICOHOST_VERSION_MINOR 1
#define PICOHOST_VERSION_PATCH 0

/* Reserved packs in the cluster state.db.
 * 0 is reserved by picowald itself for the superblock-aligned slot 0.
 * picohost uses 1 for capsule cards, 2 for routing cards (future). */
#define PICOHOST_PACK_CAPSULES   1u
#define PICOHOST_PACK_ROUTES     2u

/* Default control-plane socket path. */
#define PICOHOST_DEFAULT_SOCK    "/run/picocluster/api.sock"
#define PICOHOST_DEFAULT_DATA    "/var/lib/picocluster/state.db"
#define PICOHOST_DEFAULT_ROOT    "/var/lib/picocluster"

#endif
