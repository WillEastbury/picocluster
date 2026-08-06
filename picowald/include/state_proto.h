/*
 * state_proto.h — wire protocol for picowald's Unix-domain state API.
 *
 * picowald is the sole process that ever opens state.db. picohost and
 * picoproxy reach cluster state exclusively through this protocol
 * (see picowal_client.h for the consumer-facing API and src/state_api.c
 * for the server side). It is a small fixed-header binary framing,
 * matching the encode/decode style already used for the UDP WAL wire
 * protocol in wire.h — little-endian, explicit sizes, no padding
 * surprises from compiler-dependent struct layout.
 *
 * Request:  [hdr:16][body:hdr.body_len]      (body only for PUT)
 * Response: [hdr:12][body:hdr.body_len]      (body for GET/LIST)
 *
 * One request per connection: the client connects, writes the
 * request, reads the response, and closes. This keeps the server
 * single-threaded-safe without per-connection state and makes a
 * picowald restart transparent to callers (they just reconnect).
 */
#ifndef PICOWALD_STATE_PROTO_H
#define PICOWALD_STATE_PROTO_H

#include <stddef.h>
#include <stdint.h>

#include "picowald.h"
#include "wire.h"

#define PWSTATE_MAGIC        0x53545731u  /* "1TWS" on the wire (LE) */
#define PWSTATE_VERSION      1u

#define PWSTATE_OP_GET       1u
#define PWSTATE_OP_PUT       2u
#define PWSTATE_OP_DELETE    3u
#define PWSTATE_OP_LIST      4u

/* Status values beyond picowal_api_status_t (see picowald.h), used
 * when a request is malformed at the protocol level rather than
 * rejected by the KV layer. Chosen well outside picowal_api_status_t's
 * range (0..6) so the two never collide in the wire status byte. */
#define PWSTATE_ERR_PROTOCOL   0x7Eu   /* bad magic/version/op */
#define PWSTATE_ERR_TOO_LARGE  0x7Fu   /* body_len exceeds server limits */

/* Cluster-mode write outcomes (also outside the 0..6 KV range). When
 * clustering is enabled every PUT/DELETE goes through consensus:
 *   NOT_LEADER — this node is a follower; the response body carries a
 *                leader hint (see PWSTATE_HINT_SIZE) so the caller can
 *                redirect. Reads are still served locally from applied
 *                state, preserving client compatibility.
 *   NO_QUORUM  — this node is the leader but could not reach a voter
 *                majority in time; the write was not committed. */
#define PWSTATE_STATUS_NOT_LEADER 0x10u
#define PWSTATE_STATUS_NO_QUORUM  0x11u

/* Leader-hint body carried on a NOT_LEADER response (best effort — it
 * may be all zeroes if no leader is currently known):
 *   leader_id[64] addr[46] port(2 LE) term(8 LE). */
#define PWSTATE_HINT_ID_SZ    64u
#define PWSTATE_HINT_ADDR_SZ  46u
#define PWSTATE_HINT_SIZE     (PWSTATE_HINT_ID_SZ + PWSTATE_HINT_ADDR_SZ + 2u + 8u)

/* Largest PUT body / GET payload the protocol will carry. Matches
 * picowald's absolute max slot payload (see PICOWALD_VALUE_MAX);
 * the daemon's actual per-card limit (picowal_max_value()) may be
 * smaller depending on the configured slot size, and is enforced
 * again by picowal_put() itself. */
#define PWSTATE_MAX_BODY        PICOWALD_VALUE_MAX

/* Hard cap on how many card ids a single LIST response will carry,
 * regardless of how many the client asked for or how many exist.
 * Bounds both the server's response buffer and wire size. */
#define PWSTATE_MAX_LIST_CARDS  8192u

#define PWSTATE_REQ_HDR_SIZE   16
#define PWSTATE_RESP_HDR_SIZE  12

typedef struct {
    uint32_t magic;
    uint8_t  version;
    uint8_t  op;
    uint16_t pack;
    uint32_t card;      /* ignored for LIST */
    uint32_t body_len;  /* PUT: payload bytes that follow. LIST: requested
                         * max card count. GET/DELETE: must be 0. */
} pwstate_req_t;

typedef struct {
    uint32_t magic;
    uint8_t  version;
    uint8_t  status;    /* picowal_api_status_t, or a PWSTATE_ERR_* code */
    uint16_t reserved;
    uint32_t body_len;  /* bytes following this header */
} pwstate_resp_t;

static inline void pwstate_req_encode(const pwstate_req_t *r,
                                      uint8_t out[PWSTATE_REQ_HDR_SIZE]) {
    wire_wr32(out,      r->magic);
    out[4] = r->version;
    out[5] = r->op;
    wire_wr16(out + 6,  r->pack);
    wire_wr32(out + 8,  r->card);
    wire_wr32(out + 12, r->body_len);
}

static inline void pwstate_req_decode(const uint8_t in[PWSTATE_REQ_HDR_SIZE],
                                      pwstate_req_t *r) {
    r->magic    = wire_rd32(in);
    r->version  = in[4];
    r->op       = in[5];
    r->pack     = wire_rd16(in + 6);
    r->card     = wire_rd32(in + 8);
    r->body_len = wire_rd32(in + 12);
}

static inline void pwstate_resp_encode(const pwstate_resp_t *r,
                                       uint8_t out[PWSTATE_RESP_HDR_SIZE]) {
    wire_wr32(out,     r->magic);
    out[4] = r->version;
    out[5] = r->status;
    wire_wr16(out + 6, r->reserved);
    wire_wr32(out + 8, r->body_len);
}

static inline void pwstate_resp_decode(const uint8_t in[PWSTATE_RESP_HDR_SIZE],
                                       pwstate_resp_t *r) {
    r->magic    = wire_rd32(in);
    r->version  = in[4];
    r->status   = in[5];
    r->reserved = wire_rd16(in + 6);
    r->body_len = wire_rd32(in + 8);
}

#endif /* PICOWALD_STATE_PROTO_H */
