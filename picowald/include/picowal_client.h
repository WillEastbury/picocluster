/*
 * picowal_client.h — reusable client for picowald's Unix-domain state
 * API (see state_proto.h for the wire format, src/state_api.c for the
 * server). picohost and picoproxy link this (via libpicowal.a) instead
 * of ever opening state.db themselves — picowald is the sole owner and
 * writer of cluster state.
 *
 * Each call opens a short-lived connection, sends one request, reads
 * one response, and closes. This keeps the handle free of any shared
 * mutable socket state, so a single picowal_client_t can safely be
 * used from multiple threads without external locking, and a picowald
 * restart is transparent to callers (the next call just reconnects).
 *
 * Error reporting reuses picowal_api_status_t (declared in
 * picowald.h) so callers migrating from the in-process picowal_get/
 * put/delete/list API keep the same status handling.
 */
#ifndef PICOWAL_CLIENT_H
#define PICOWAL_CLIENT_H

#include <stdint.h>

#include "picowald.h"

typedef struct picowal_client picowal_client_t;

/* Cluster-mode write outcome hint. When clustering is enabled a PUT or
 * DELETE that reaches a follower is rejected: `not_leader` is set and,
 * if the follower knows the current leader, `leader_known` plus the
 * leader's id/address/port/term are filled so the caller can redirect.
 * `no_quorum` is set when the local node is the leader but could not
 * commit to a majority. In both cases the status is NOT_READY, so
 * callers that ignore the hint keep their existing error handling. */
typedef struct {
    int      not_leader;
    int      no_quorum;
    int      leader_known;
    char     leader_id[64];
    char     leader_addr[46];
    uint16_t leader_port;
    uint64_t term;
} picowal_leader_hint_t;

/* Validates sock_path and stashes it; does not connect yet on its
 * own strictly, but does a one-shot probe connect to fail fast if
 * picowald is unreachable (mirrors picowal_open()'s "NULL on
 * failure" contract). Returns NULL on failure with errno set. */
picowal_client_t *picowal_client_connect(const char *sock_path);
void               picowal_client_close(picowal_client_t *c);

const char *picowal_client_sock_path(const picowal_client_t *c);

picowal_api_status_t picowal_client_get(picowal_client_t *c,
                                        uint16_t pack, uint32_t card,
                                        void *out, uint32_t out_cap,
                                        uint32_t *out_len);

picowal_api_status_t picowal_client_put(picowal_client_t *c,
                                        uint16_t pack, uint32_t card,
                                        const void *data, uint32_t len);

picowal_api_status_t picowal_client_delete(picowal_client_t *c,
                                           uint16_t pack, uint32_t card);

/* Extended PUT/DELETE that additionally report the cluster-mode leader
 * hint (see picowal_leader_hint_t). `hint` may be NULL. Standalone
 * (non-clustered) picowald never sets the hint fields. */
picowal_api_status_t picowal_client_put_ex(picowal_client_t *c,
                                           uint16_t pack, uint32_t card,
                                           const void *data, uint32_t len,
                                           picowal_leader_hint_t *hint);

picowal_api_status_t picowal_client_delete_ex(picowal_client_t *c,
                                              uint16_t pack, uint32_t card,
                                              picowal_leader_hint_t *hint);

/* Fills out_cards[0 .. *out_count) with card ids from `pack`.
 * *out_count is the number of entries actually written — capped at
 * max_cards, at the server's PWSTATE_MAX_LIST_CARDS, and at however
 * many cards actually exist — never more than fits in out_cards.
 * (This is a stricter contract than the in-process picowal_list(),
 * which can return a total greater than what it wrote; callers must
 * not read out_cards[out_count] or beyond.) */
picowal_api_status_t picowal_client_list(picowal_client_t *c,
                                         uint16_t pack,
                                         uint32_t *out_cards,
                                         uint32_t max_cards,
                                         uint32_t *out_count);

#endif /* PICOWAL_CLIENT_H */
