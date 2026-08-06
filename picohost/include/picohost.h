/*
 * picohost — single-node "kubelet" for picocluster.
 *
 * Runs a Unix-socket control plane and supervises capsule processes
 * (picoweb instances) toward a desired state. Cluster state (capsule
 * and placement cards) lives exclusively in picowald's state.db;
 * picohost never opens that file. It reaches state through picowald's
 * Unix-domain state API (see picowal_client.h / --state-sock), so
 * picowald remains the sole owner and writer of cluster state.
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
 * 0 is reserved by picowald itself for the superblock-aligned slot 0. */
#define PICOHOST_PACK_CAPSULES   1u
#define PICOHOST_PACK_ROUTES     2u
#define PICOHOST_PACK_PLACEMENTS 3u
/* Pack 4 holds data-group assignment cards; the schema + PICO_PACK_DATAGROUPS
 * live in picowald/include/datagroup.h (shared with picowald's fence check). */
#define PICOHOST_PACK_DATAGROUPS 4u

/* Default control-plane socket path (picoctl <-> picohost). */
#define PICOHOST_DEFAULT_SOCK    "/run/picocluster/api.sock"

/* --data is kept only as the base path used to derive this host's
 * persisted node identity (<path>.node-id) — picohost never opens
 * state.db itself. Cluster state is reached exclusively through
 * picowald's Unix-domain state API; see --state-sock and
 * PICOWALD_STATE_SOCK_DEFAULT in picowald.h. */
#define PICOHOST_DEFAULT_DATA    "/var/lib/picocluster/state.db"
#define PICOHOST_DEFAULT_ROOT    "/var/lib/picocluster"

#endif
