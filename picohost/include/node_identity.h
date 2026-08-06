#ifndef PICOHOST_NODE_IDENTITY_H
#define PICOHOST_NODE_IDENTITY_H

#include <stdbool.h>
#include <stddef.h>

#include "placement.h"

bool pico_node_id_valid(const char *node_id);

/*
 * Resolve a node id from an explicit override or <data_path>.node-id.
 * A missing identity file is created atomically with a random 128-bit id.
 */
int pico_node_id_resolve(const char *data_path, const char *override,
                         char out[PLACEMENT_NODE_MAX + 1]);

#endif
