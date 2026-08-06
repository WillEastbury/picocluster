/*
 * capsule.h — capsule card schema.
 *
 * One capsule = one (PACK_CAPSULES, card_id) entry in state.db.
 * The payload is a length-prefixed key/value structure rather than
 * YAML/JSON to keep the parser tiny and the format stable.
 *
 *   wire layout (little-endian throughout):
 *     [magic:2 = 0xCA70]
 *     [version:1 = 1 or 2]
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
 *                                         2=https-offload, 3=tcp, 4=udp)
 *       [port:2]                         (capsule-local target port)
 *       [host_len:1][host:..]            (vhost for HTTP/TLS, bind host for tcp/udp)
 *     optional extension tail:
 *       [ext_magic:2 = 0x5843]["capsule extension TLVs"...]
 *       TLV: [tag:1][len:1][value:len]
 *       tags 7/8 (v2): bundle zip path + rootfs path for picopod
 */
#ifndef PICOHOST_CAPSULE_H
#define PICOHOST_CAPSULE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CAPSULE_MAGIC          0xCA70
#define CAPSULE_VERSION        2
#define CAPSULE_VERSION_MIN    1
#define CAPSULE_EXT_MAGIC      0x5843
#define CAPSULE_FLAG_ENABLED   0x01

#define CAPSULE_NAME_MAX        63
#define CAPSULE_PATH_MAX       255
#define CAPSULE_NEEDS_MAX      127
#define CAPSULE_LISTENERS_MAX    8

#define CAPSULE_PROTO_HTTP             0
#define CAPSULE_PROTO_HTTPS_PASSTHRU   1
#define CAPSULE_PROTO_HTTPS_OFFLOAD    2
#define CAPSULE_PROTO_TCP              3
#define CAPSULE_PROTO_UDP              4

/* Capsule runtime kind. Selects how the supervisor builds the child's
 * argv: a GENERIC capsule keeps the historical `--www <dir> --port
 * <proto:port:host>` contract; a PICOWEB capsule launches picoweb with
 * its real CLI (positional PORT WWWROOT, plus picowal/replication/fence
 * flags for clustered data). Encoded as ext TLV tag 9; absent => 0
 * (generic) so every pre-existing card keeps its behaviour. */
#define CAPSULE_KIND_GENERIC           0
#define CAPSULE_KIND_PICOWEB           1
#define CAPSULE_KIND_MAX               1

#define CAPSULE_MEMORY_DEFAULT_BYTES   (256ull << 20)
#define CAPSULE_MEMORY_MIN_BYTES       (16ull  << 20)

typedef struct {
    uint8_t  proto;
    uint16_t port;                         /* capsule-local target port */
    uint16_t bind_port;                    /* tcp/udp public port; 0 = port */
    char     host[CAPSULE_NAME_MAX + 1];   /* vhost, or bind host for tcp/udp */
} capsule_listener_t;

typedef struct {
    uint8_t  flags;
    uint8_t  kind;                         /* CAPSULE_KIND_* (0 = generic) */
    uint32_t uid;
    uint32_t gid;
    uint32_t cpu_millis;                   /* 0 = unset/declarative */
    uint64_t memory_bytes;                 /* 0 = default */
    uint64_t storage_bytes;                /* 0 = unset/declarative */
    char     name[CAPSULE_NAME_MAX + 1];
    char     wwwroot[CAPSULE_PATH_MAX + 1];
    char     volume[CAPSULE_PATH_MAX + 1];   /* "" = no volume */
    char     exec[CAPSULE_PATH_MAX + 1];
    char     needs[CAPSULE_NEEDS_MAX + 1];       /* comma-separated capabilities */
    char     quiesce_hook[CAPSULE_PATH_MAX + 1]; /* "" = none */
    char     resume_hook[CAPSULE_PATH_MAX + 1];  /* "" = none */
    char     bundle_zip[CAPSULE_PATH_MAX + 1];   /* "" = direct exec; zip rootfs bundle */
    char     rootfs[CAPSULE_PATH_MAX + 1];       /* "" = host root; absolute rootfs dir */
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
