/*
 * placement.h - capsule placement card schema.
 *
 * One placement card uses the same card id as its capsule card, but lives
 * in PICOHOST_PACK_PLACEMENTS. A missing placement preserves the legacy
 * single-node behavior. Once present, only listed nodes may run the capsule.
 */
#ifndef PICOHOST_PLACEMENT_H
#define PICOHOST_PLACEMENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PLACEMENT_MAGIC       0xCA71
#define PLACEMENT_VERSION     1
#define PLACEMENT_NODE_MAX   63
#define PLACEMENT_HOST_MAX  255
#define PLACEMENT_TARGETS_MAX 8

typedef struct {
    char node_id[PLACEMENT_NODE_MAX + 1];
    char host[PLACEMENT_HOST_MAX + 1];
} placement_target_t;

typedef struct {
    uint8_t flags;
    char capsule[64];
    uint8_t num_targets;
    placement_target_t targets[PLACEMENT_TARGETS_MAX];
} placement_t;

int placement_encode(const placement_t *p, uint8_t *buf, size_t cap,
                     size_t *out_len);
int placement_decode(const uint8_t *buf, size_t len, placement_t *out);
const char *placement_validate(const placement_t *p);

bool placement_contains_node(const placement_t *p, const char *node_id);
const placement_target_t *placement_select_target(const placement_t *p,
                                                   const char *local_node_id);

#endif
