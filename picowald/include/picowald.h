/*
 * picowald — Linux picowal daemon.
 *
 * Shared public header used by the daemon, the library
 * (libpicowal.a), and downstream consumers (picohost, picoweb's
 * api_picowal hook).
 *
 * Wire-protocol constants and on-file structures live alongside the
 * code that uses them. This header carries only the user-facing types.
 */
#ifndef PICOWALD_H
#define PICOWALD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PICOWALD_VERSION_MAJOR 0
#define PICOWALD_VERSION_MINOR 1
#define PICOWALD_VERSION_PATCH 0

/* Default path for the Unix-domain state API socket (see
 * state_proto.h for the wire protocol and picowal_client.h for the
 * client library picohost/picoproxy use to reach it). picowald is
 * the only process that ever opens the backing state.db file;
 * everyone else goes through this socket. */
#define PICOWALD_STATE_SOCK_DEFAULT "/run/picocluster/state.sock"

/* ------------------------------------------------------------ */
/* Data model — matches picowal (pack/card) but extends limits  */
/* on the in-process path.                                      */
/* ------------------------------------------------------------ */

/* Pack and card ID limits are unchanged from picowal so we stay
 * wire-compatible with udp_client.py / stress_test.py. */
#define PICOWALD_PACK_MAX   0x03FFu
#define PICOWALD_CARD_MAX   0x3FFFFFu

/* Slot size on Linux defaults to the filesystem block size of the
 * backing file (probed at picowal_open() via fstatvfs() and
 * f_bsize, with a fallback to PICOWALD_SLOT_SIZE_DEFAULT if the
 * probe fails or returns a non-power-of-two). Typical values: 4 KiB
 * on ext4/xfs/btrfs, 4 KiB or 16 KiB on apfs-on-loopback, 512 B on
 * raw block devices.
 *
 * On the Pico, slots are a fixed 512 B (one SD/flash sector minus
 * the 4-byte key footer = 508 B card payload) chosen for flash R/W
 * speed; the picowal wire protocol is the same but picowald
 * advertises its actual slot size in the HELLO_OK response and in
 * the admin /info endpoint so clients can sanity-check.
 *
 * PICOWALD_VALUE_MAX is the largest possible card payload on any
 * supported slot size — used to size client-side buffers. The
 * runtime effective max is picowal_max_value(h) = slot - footer. */
#define PICOWALD_SLOT_SIZE_DEFAULT 4096u
#define PICOWALD_SLOT_SIZE_MIN      512u
#define PICOWALD_SLOT_SIZE_MAX    65536u
#define PICOWALD_SLOT_FOOTER          4u
#define PICOWALD_VALUE_MAX        (PICOWALD_SLOT_SIZE_MAX - PICOWALD_SLOT_FOOTER)

/* Opaque handle — declared early so the slot-size accessors below
 * can reference it. Library mode opens many handles; daemon mode
 * keeps a singleton (see internal.h). */
typedef struct picowal picowal_t;

/* Runtime accessor — returns the effective slot/payload sizes for
 * a given open picowal handle.
 *
 * Slot-size selection at picowal_open() time:
 *   - If the file does not exist: probe the target directory's
 *     filesystem block size via statvfs(); clamp to
 *     [PICOWALD_SLOT_SIZE_MIN, PICOWALD_SLOT_SIZE_MAX], round to a
 *     power of two, and persist into the new file's manifest header.
 *   - If the file exists: read the slot size from its manifest
 *     header and use that, regardless of the current filesystem
 *     block size. (Moving a state.db across filesystems is therefore
 *     safe and stable.)
 *   - --slot-size N on the CLI overrides probing when creating. */
uint32_t picowal_slot_size(const picowal_t *h);
uint32_t picowal_max_value(const picowal_t *h);

typedef enum {
    PICOWAL_API_OK = 0,
    PICOWAL_API_NOT_FOUND,
    PICOWAL_API_EXISTS,
    PICOWAL_API_INVALID,
    PICOWAL_API_NOT_READY,
    PICOWAL_API_IO,
    PICOWAL_API_LOCKED,
} picowal_api_status_t;

/* (pack, card) → packed 32-bit key (10 bits pack, 22 bits card). */
static inline uint32_t picowal_api_key(uint16_t pack, uint32_t card) {
    return ((uint32_t)(pack & PICOWALD_PACK_MAX) << 22)
         | (card & PICOWALD_CARD_MAX);
}

static inline uint16_t picowal_api_key_pack(uint32_t key) {
    return (uint16_t)((key >> 22) & PICOWALD_PACK_MAX);
}

static inline uint32_t picowal_api_key_card(uint32_t key) {
    return key & PICOWALD_CARD_MAX;
}

/* ------------------------------------------------------------ */
/* Library mode — opaque handle, multiple instances possible.    */
/*                                                                */
/* The daemon mode (built without -DPICOWAL_LIB) holds a single   */
/* global handle and exposes the no-handle API for protocol code. */
/* ------------------------------------------------------------ */

picowal_t *picowal_open(const char *path);    /* NULL on failure */

/* Extended open: when creating a new state file, use `slot_size`
 * (must be a power of two in [PICOWALD_SLOT_SIZE_MIN,
 * PICOWALD_SLOT_SIZE_MAX]) instead of the filesystem-probed default.
 * Ignored if the file already exists. Pass 0 for "probe and choose".
 */
picowal_t *picowal_open_ex(const char *path, uint32_t slot_size);
void       picowal_close(picowal_t *h);

picowal_api_status_t picowal_put(picowal_t *h, uint16_t pack, uint32_t card,
                                 const void *data, uint32_t len);
picowal_api_status_t picowal_put_create(picowal_t *h, uint16_t pack,
                                        uint32_t card,
                                        const void *data, uint32_t len);
picowal_api_status_t picowal_get(picowal_t *h, uint16_t pack, uint32_t card,
                                 void *out, uint32_t out_cap,
                                 uint32_t *out_len);
picowal_api_status_t picowal_delete(picowal_t *h, uint16_t pack, uint32_t card);
bool                 picowal_exists(picowal_t *h, uint16_t pack, uint32_t card);
picowal_api_status_t picowal_create_random(picowal_t *h, uint16_t pack,
                                           const void *data, uint32_t len,
                                           uint32_t *out_card);
uint32_t             picowal_list(picowal_t *h, uint16_t pack,
                                  uint32_t *out_cards, uint32_t max_cards);

/* Streaming enumeration — invoke `fn` for every card currently stored
 * in `pack`, in unspecified order, with bounded memory and NO
 * truncation (unlike picowal_list(), which stops filling at max_cards).
 * The callback MUST NOT mutate the store during iteration. If `fn`
 * returns non-zero, iteration stops early and that value is returned;
 * otherwise 0 is returned after every card has been visited. Returns
 * -1 on bad arguments. */
typedef int (*picowal_visit_fn)(uint16_t pack, uint32_t card, void *ctx);
int                  picowal_foreach(picowal_t *h, uint16_t pack,
                                     picowal_visit_fn fn, void *ctx);

/* Backwards-compatible no-handle API for in-tree daemon code that
 * holds a singleton (declared but only defined when not -DPICOWAL_LIB). */
#ifndef PICOWAL_LIB
picowal_t *picowald_singleton(void);
#endif

#endif /* PICOWALD_H */
