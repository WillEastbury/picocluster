/*
 * cluster_bootstrap.c — see include/cluster_bootstrap.h.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cluster_bootstrap.h"
#include "dns_registration.h"
#include "dns_resolve.h"
#include "gossip.h"

static bool numeric_address_valid(const char *addr) {
    uint8_t buf[sizeof(struct in6_addr)];
    if (!addr || !addr[0]) return false;
    return inet_pton(AF_INET, addr, buf) == 1 || inet_pton(AF_INET6, addr, buf) == 1;
}

int picohost_cluster_validate(const picohost_cluster_config_t *cfg) {
    if (!cfg) return -1;
    if (!cfg->domain || !cfg->domain[0]) return -1;
    if (!cfg->node_id || !cfg->node_id[0]) return -1;
    if (!cfg->dns_api_url || !cfg->dns_api_url[0]) return -1;
    if (!cfg->dns_bearer_file || !cfg->dns_bearer_file[0]) return -1;
    if (!numeric_address_valid(cfg->dns_resolver_addr)) return -1;
    if (cfg->dns_resolver_port == 0) return -1;
    if (!numeric_address_valid(cfg->gossip_address)) return -1;
    if (cfg->gossip_port == 0) return -1;
    if (!cfg->gossip_key_file || !cfg->gossip_key_file[0]) return -1;
    if (!picohost_dns_name_valid(cfg->domain)) return -1;

    char bootstrap_name[256], node_name[256];
    if (picohost_cluster_derive_names(cfg, bootstrap_name, node_name) != 0) return -1;
    return 0;
}

int picohost_cluster_derive_names(const picohost_cluster_config_t *cfg,
                                  char bootstrap_name[256],
                                  char node_name[256]) {
    if (!cfg || !cfg->domain || !cfg->node_id) return -1;
    int n = snprintf(bootstrap_name, 256, "bootstrap.%s", cfg->domain);
    if (n <= 0 || n >= 256 || !picohost_dns_name_valid(bootstrap_name)) return -1;
    n = snprintf(node_name, 256, "%s.%s", cfg->node_id, cfg->domain);
    if (n <= 0 || n >= 256 || !picohost_dns_name_valid(node_name)) return -1;
    return 0;
}

int picohost_cluster_start(const picohost_cluster_config_t *cfg) {
    if (picohost_cluster_validate(cfg) != 0) { errno = EINVAL; return -1; }

    char bootstrap_name[256], node_name[256];
    if (picohost_cluster_derive_names(cfg, bootstrap_name, node_name) != 0) {
        errno = EINVAL;
        return -1;
    }

    char seed_address[PICOHOST_DNS_RESOLVE_ADDR_MAX + 1] = {0};
    bool have_seed = false;

    bool found = false;
    char resolved[PICOHOST_DNS_RESOLVE_ADDR_MAX + 1];
    if (picohost_dns_resolve_a(cfg->dns_resolver_addr, cfg->dns_resolver_port,
                               bootstrap_name, resolved, &found) == 0 && found) {
        snprintf(seed_address, sizeof seed_address, "%s", resolved);
        have_seed = true;
        fprintf(stderr, "picohost: cluster bootstrap %s -> %s (seed)\n",
                bootstrap_name, resolved);
    } else {
        bool conflict = false;
        int status = picohost_dns_reconcile(cfg->dns_api_url, cfg->dns_bearer_file,
                                            bootstrap_name, cfg->gossip_address,
                                            &conflict);
        if (status == 200 || status == 201) {
            fprintf(stderr,
                    "picohost: cluster bootstrap %s created -> %s (this node is first)\n",
                    bootstrap_name, cfg->gossip_address);
        } else if (conflict) {
            /* Someone else registered it between our query and our
             * attempt to claim it — re-query once (still bounded: one
             * extra UDP round trip, no retry loop) to pick up the
             * winner as our seed. */
            found = false;
            if (picohost_dns_resolve_a(cfg->dns_resolver_addr, cfg->dns_resolver_port,
                                       bootstrap_name, resolved, &found) == 0 && found) {
                snprintf(seed_address, sizeof seed_address, "%s", resolved);
                have_seed = true;
                fprintf(stderr,
                        "picohost: cluster bootstrap %s owned by another node -> %s (seed)\n",
                        bootstrap_name, resolved);
            } else {
                fprintf(stderr,
                        "picohost: cluster bootstrap %s: conflict, re-query failed; "
                        "continuing without a seed\n", bootstrap_name);
            }
        } else if (status > 0) {
            fprintf(stderr,
                    "picohost: cluster bootstrap %s: reconcile HTTP %d; "
                    "continuing without a seed\n", bootstrap_name, status);
        } else {
            fprintf(stderr,
                    "picohost: cluster bootstrap %s: reconcile failed; "
                    "continuing without a seed\n", bootstrap_name);
        }
    }

    picohost_gossip_config_t gcfg = {0};
    gcfg.cluster_domain = cfg->domain;
    gcfg.node_id = cfg->node_id;
    gcfg.bind_address = cfg->gossip_address;
    gcfg.port = cfg->gossip_port;
    gcfg.repl_port = cfg->repl_port;
    gcfg.key_file = cfg->gossip_key_file;
    if (have_seed) {
        gcfg.seed_address = seed_address;
        gcfg.seed_port = cfg->gossip_port;
    }
    gcfg.bootstrap_name = bootstrap_name;
    gcfg.dns_api_url = cfg->dns_api_url;
    gcfg.dns_bearer_file = cfg->dns_bearer_file;

    return picohost_gossip_start(&gcfg);
}

void picohost_cluster_stop(void) {
    picohost_gossip_stop();
}
