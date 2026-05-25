/*
 * capsule.h — capsule card schema.
 *
 * One capsule = one (PACK_CAPSULES, card_id) entry in state.db.
 * The payload is a length-prefixed key/value structure rather than
 * YAML/JSON to keep the parser tiny and the format stable.
 *
 *   wire layout (little-endian throughout):
 *     [magic:2 = 0xCA70]
 *     [version:1 = 1]
 *     [flags:1]                          (bit0: enabled)
 *     [uid:4]                            (numeric uid, never 0)
 *     [gid:4]                            (numeric gid, never 0)
 *     [name_len:1][name:name_len]        (1..63 ascii [a-z0-9-])
 *     [wwwroot_len:1][wwwroot:..]        (absolute path)
 *     [volume_len:1][volume:..]          (absolute path or 0 for none)
 *     [exec_len:1][exec:..]              (absolute path to capsule binary)
 *     [num_listeners:1]
 *     listeners[num_listeners]:
 *       [proto:1]                        (0=http, 1=https-passthrough,
 *                                         2=https-offload)
 *       [port:2]
 *       [host_len:1][host:..]            (vhost for routing, may be empty)
 */
#ifndef PICOKUBE_CAPSULE_H
#define PICOKUBE_CAPSULE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CAPSULE_MAGIC          0xCA70
#define CAPSULE_VERSION        1
#define CAPSULE_FLAG_ENABLED   0x01

#define CAPSULE_NAME_MAX        63
#define CAPSULE_PATH_MAX       255
#define CAPSULE_LISTENERS_MAX    8

#define CAPSULE_PROTO_HTTP             0
#define CAPSULE_PROTO_HTTPS_PASSTHRU   1
#define CAPSULE_PROTO_HTTPS_OFFLOAD    2

typedef struct {
    uint8_t  proto;
    uint16_t port;
    char     host[CAPSULE_NAME_MAX + 1];   /* may be empty */
} capsule_listener_t;

typedef struct {
    uint8_t  flags;
    uint32_t uid;
    uint32_t gid;
    char     name[CAPSULE_NAME_MAX + 1];
    char     wwwroot[CAPSULE_PATH_MAX + 1];
    char     volume[CAPSULE_PATH_MAX + 1];   /* "" = no volume */
    char     exec[CAPSULE_PATH_MAX + 1];
    uint8_t  num_listeners;
    capsule_listener_t listeners[CAPSULE_LISTENERS_MAX];
} capsule_t;

/* Returns 0 on success, -1 on error. *out_len receives bytes written. */
int  capsule_encode(const capsule_t *c, uint8_t *buf, size_t cap, size_t *out_len);

/* Returns 0 on success, -1 on bad/short/invalid card. */
int  capsule_decode(const uint8_t *buf, size_t len, capsule_t *out);

/* Validation: returns NULL if ok, else a static error string. */
const char *capsule_validate(const capsule_t *c);

/* Stable 32-bit card id derived from name (FNV1a). */
uint32_t capsule_card_id(const char *name);

#endif
