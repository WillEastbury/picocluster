/*
 * picokube — single-node "kubelet" for picocluster.
 *
 * Owns the cluster state (a picowal file via in-process libpicowal.a),
 * runs a Unix-socket control plane, and supervises capsule processes
 * (picoweb instances) toward a desired state.
 *
 * Authoritative state path is in-process — picokube and picowald
 * coordinate via OFD locks on the same state.db, so picokube never
 * blocks on the daemon's UDP loop.
 */
#ifndef PICOKUBE_H
#define PICOKUBE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PICOKUBE_VERSION_MAJOR 0
#define PICOKUBE_VERSION_MINOR 1
#define PICOKUBE_VERSION_PATCH 0

/* Reserved packs in the cluster state.db.
 * 0 is reserved by picowald itself for the superblock-aligned slot 0.
 * picokube uses 1 for capsule cards, 2 for routing cards (future). */
#define PICOKUBE_PACK_CAPSULES   1u
#define PICOKUBE_PACK_ROUTES     2u

/* Default control-plane socket path. */
#define PICOKUBE_DEFAULT_SOCK    "/run/picocluster/api.sock"
#define PICOKUBE_DEFAULT_DATA    "/var/lib/picocluster/state.db"
#define PICOKUBE_DEFAULT_ROOT    "/var/lib/picocluster"

#endif
