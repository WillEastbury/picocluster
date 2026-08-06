/*
 * dns_resolve.h — bounded, single-shot UDP DNS A/AAAA client.
 *
 * Cluster bootstrap discovery (see cluster_bootstrap.c) must query the
 * stable bootstrap record directly against the operator-configured
 * numeric picodns resolver rather than trusting the host's system
 * resolver (which may be unconfigured, cached, or pointed elsewhere).
 * picodns's HTTP API only exposes POST/DELETE for registration (see
 * dns_registration.c) — there is no HTTP GET for a record — so a
 * direct DNS-protocol lookup is the only way to read the current
 * owner of a name before deciding whether to create or take it over.
 *
 * This client sends exactly one query and waits for exactly one
 * bounded read (default 2s); on timeout or a malformed reply it
 * returns a transport error rather than retrying indefinitely.
 */
#ifndef PICOHOST_DNS_RESOLVE_H
#define PICOHOST_DNS_RESOLVE_H

#include <stdbool.h>
#include <stdint.h>

#define PICOHOST_DNS_RESOLVE_ADDR_MAX 45   /* longest IPv4-mapped IPv6 text form */
#define PICOHOST_DNS_RESOLVE_TIMEOUT_MS 2000

/* Queries `name` against resolver_addr:resolver_port (both numeric —
 * resolver_addr must be a literal IPv4/IPv6 address). Tries an A
 * record first, then AAAA, each bounded to one request/one reply.
 *
 * Returns 0 if the query round-trip completed (even if the name does
 * not exist — check *out_found), or -1 on a transport/protocol error
 * (bad resolver address, timeout, truncated/malformed reply) with
 * errno set. On success with *out_found true, out_address holds the
 * resolved numeric address as text. */
int picohost_dns_resolve_a(const char *resolver_addr, uint16_t resolver_port,
                          const char *name,
                          char out_address[PICOHOST_DNS_RESOLVE_ADDR_MAX + 1],
                          bool *out_found);

#endif
