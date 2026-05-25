/*
 * card.c — picowal card encoding.
 *
 * Card binary format (matches picowal):
 *   [magic:2 = 0xCA7D][flags:1][reserved:1][fields...]
 *
 * Each field:
 *   [ordinal:varint][len:varint][bytes...]
 *
 * The picowal Pico implementation uses fixed-width framing inside the
 * 508-byte slot; on Linux we use variable framing up to the
 * slot-footer boundary because we have the room. For wire-protocol
 * compatibility we also accept the Pico framing on the read path
 * (sniffed by the magic + flags byte).
 *
 * This file is a stub for the skeleton build — full encode/decode
 * lands in the picowald-card-format todo.
 */

#include <stdint.h>
#include <string.h>

#include "picowald.h"
#include "card.h"

const uint8_t PICOWAL_CARD_MAGIC[2] = { 0x7D, 0xCA };  /* little-endian 0xCA7D */

int picowal_card_validate(const void *buf, uint32_t len) {
    if (!buf || len < 4) return -1;
    const uint8_t *p = buf;
    if (p[0] != PICOWAL_CARD_MAGIC[0] || p[1] != PICOWAL_CARD_MAGIC[1])
        return -1;
    return 0;
}
