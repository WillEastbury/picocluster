/*
 * internal.h — daemon-internal interfaces (not exposed to library users).
 */
#ifndef PICOWALD_INTERNAL_H
#define PICOWALD_INTERNAL_H

#include <stdint.h>
#include "picowald.h"

/* Singleton hook used by daemon-only protocol code. */
void       picowald_set_singleton(picowal_t *h);
picowal_t *picowald_get_singleton(void);

/* UDP WAL listener — starts background thread, returns 0 on success. */
int  picowald_udp_wal_start(const char *bind_addr, uint16_t port);
void picowald_udp_wal_stop(void);

/* Admin HTTP server — small REST surface for inspection/health. */
int  picowald_admin_http_start(const char *bind_addr, uint16_t port);
void picowald_admin_http_stop(void);

/* Unix-domain state API — the only supported way for picohost /
 * picoproxy to reach cluster state (see include/state_proto.h for
 * the wire protocol, include/picowal_client.h for the client side).
 * Recreates sock_path (unlinking any stale file) and chmod's it to
 * 0660. Returns 0 on success, -1 on bind/listen failure. */
int  picowald_state_api_start(const char *sock_path);
void picowald_state_api_stop(void);

/* Local cluster control/status Unix socket (see include/cluster_ctrl.h).
 * Only started when clustering is enabled; lets the co-located picohost
 * push gossip-discovered peer routing hints and read raft status. */
int  picowald_cluster_ctrl_start(const char *sock_path);
void picowald_cluster_ctrl_stop(void);

/* Data-fence check Unix socket (see include/fence_proto.h). Only started
 * when clustering is enabled. Answers a clustered picoweb primary's
 * per-write "am I still the committed write owner?" probe, authorized
 * only when this node is the quorum-backed Raft leader AND the committed
 * data-group assignment names it primary at the requested epoch. Created
 * world-connectable (0666) so a capsule under its own uid can reach it. */
int  picowald_fence_api_start(const char *sock_path);
void picowald_fence_api_stop(void);

/* One-shot CLI modes. Each returns a process exit code. */
int picowald_mode_check(const char *data_path);
int picowald_mode_repair(const char *data_path);
int picowald_mode_dump(const char *data_path, const char *pack);
int picowald_mode_backup(const char *data_path, const char *out_path);

#endif
