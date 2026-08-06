#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "node_identity.h"
#include "placement.h"

int main(void) {
    placement_t p = {0};
    strcpy(p.capsule, "alpha");
    p.num_targets = 2;
    strcpy(p.targets[0].node_id, "node-a");
    strcpy(p.targets[0].host, "10.0.0.1");
    strcpy(p.targets[1].node_id, "node-b");
    strcpy(p.targets[1].host, "node-b.local");
    assert(placement_validate(&p) == NULL);

    uint8_t encoded[4096];
    size_t encoded_len = 0;
    assert(placement_encode(&p, encoded, sizeof encoded, &encoded_len) == 0);

    placement_t decoded;
    assert(placement_decode(encoded, encoded_len, &decoded) == 0);
    assert(strcmp(decoded.capsule, "alpha") == 0);
    assert(placement_contains_node(&decoded, "node-b"));
    assert(!placement_contains_node(&decoded, "node-c"));
    assert(strcmp(placement_select_target(&decoded, "node-b")->host,
                  "node-b.local") == 0);
    assert(strcmp(placement_select_target(&decoded, "node-c")->node_id,
                  "node-a") == 0);

    strcpy(p.targets[1].node_id, "node-a");
    assert(placement_validate(&p) != NULL);

    char data_path[128];
    snprintf(data_path, sizeof data_path, "/tmp/picocluster-node-%d.db",
             (int)getpid());
    char identity_path[160];
    snprintf(identity_path, sizeof identity_path, "%s.node-id", data_path);
    unlink(identity_path);
    char first[PLACEMENT_NODE_MAX + 1];
    char second[PLACEMENT_NODE_MAX + 1];
    assert(pico_node_id_resolve(data_path, NULL, first) == 0);
    assert(strlen(first) == 32);
    assert(pico_node_id_resolve(data_path, NULL, second) == 0);
    assert(strcmp(first, second) == 0);
    assert(pico_node_id_resolve(data_path, "node-override", second) == 0);
    assert(strcmp(second, "node-override") == 0);
    unlink(identity_path);

    puts("placement tests: OK");
    return 0;
}
