/*
 * datagroup.h — data-group assignment card schema.
 *
 * A data-group assignment records the control-plane-chosen replication
 * topology for one clustered picoweb capsule volume (whole-volume, no
 * sharding): which node is the current write PRIMARY, at which epoch,
 * where its picowal replication feed lives, and which nodes are read
 * FOLLOWERS. It is the single source of truth the mandatory fence check
 * (picowald) and the supervisor/proxy (picohost/picoproxy) agree on.
 *
 * One assignment = one (PICO_PACK_DATAGROUPS, datagroup_card_id(group))
 * entry in state.db. The group id equals the capsule name (one data
 * group per capsule). The card carries NO secret — the picowal
 * replication token is distributed out of band (0600 file / env), never
 * here.
 *
 * This header lives in picowald/include because picowald owns state.db
 * and answers the fence check; picohost (reconciler, supervisor, proxy)
 * already depends on picowald/include, so both sides share one schema.
 * datagroup.c is compiled into both the picowald daemon and
 * libpicowal.a (picohost/picoproxy link the latter).
 *
 *   wire layout (little-endian throughout):
 *     [magic:2  = 0xDA70]
 *     [version:1 = 1]
 *     [flags:1]                          (bit0: assigned)
 *     [epoch:8]                          (monotonic; bumped on primary change)
 *     [group_len:1][group:..]            (1..63, == capsule name)
 *     [primary_node_len:1][primary_node] (node id of the write primary)
 *     [primary_host_len:1][primary_host] (numeric address of the primary)
 *     [primary_port:2]                   (picoweb listener/repl port)
 *     [prefix_len:1][prefix:..]          (replication feed prefix, e.g. /repl/)
 *     [num_followers:1]
 *     followers[num_followers]:
 *       [node_len:1][node:..][host_len:1][host:..]
 */
#ifndef PICOWALD_DATAGROUP_H
#define PICOWALD_DATAGROUP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* picowald pack holding data-group assignment cards (packs 1/2/3 are
 * capsules/routes/placements in picohost.h). */
#define PICO_PACK_DATAGROUPS      4u

#define DATAGROUP_MAGIC           0xDA70
#define DATAGROUP_VERSION         1

#define DATAGROUP_GROUP_MAX       63
#define DATAGROUP_NODE_MAX        63
#define DATAGROUP_ADDR_MAX        45
#define DATAGROUP_PREFIX_MAX      63
#define DATAGROUP_FOLLOWERS_MAX    8

#define DATAGROUP_FLAG_ASSIGNED   0x01

typedef struct {
    char node_id[DATAGROUP_NODE_MAX + 1];
    char host[DATAGROUP_ADDR_MAX + 1];
} datagroup_member_t;

typedef struct {
    uint8_t  flags;
    uint64_t epoch;
    char     group[DATAGROUP_GROUP_MAX + 1];
    char     primary_node[DATAGROUP_NODE_MAX + 1];
    char     primary_host[DATAGROUP_ADDR_MAX + 1];
    uint16_t primary_port;
    char     repl_prefix[DATAGROUP_PREFIX_MAX + 1];
    uint8_t  num_followers;
    datagroup_member_t followers[DATAGROUP_FOLLOWERS_MAX];
} datagroup_t;

/* Returns 0 on success, -1 on error. *out_len receives bytes written. */
int  datagroup_encode(const datagroup_t *d, uint8_t *buf, size_t cap, size_t *out_len);

/* Returns 0 on success, -1 on bad/short/invalid card. */
int  datagroup_decode(const uint8_t *buf, size_t len, datagroup_t *out);

/* Validation: returns NULL if ok, else a static error string. */
const char *datagroup_validate(const datagroup_t *d);

/* Stable 32-bit card id derived from the group name (FNV1a, masked into
 * picowal's 22-bit card-id space). */
uint32_t datagroup_card_id(const char *group);

bool datagroup_is_primary(const datagroup_t *d, const char *node_id);
bool datagroup_is_follower(const datagroup_t *d, const char *node_id);

#endif /* PICOWALD_DATAGROUP_H */
