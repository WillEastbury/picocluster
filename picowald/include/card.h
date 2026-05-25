#ifndef PICOWALD_CARD_H
#define PICOWALD_CARD_H

#include <stdint.h>

extern const uint8_t PICOWAL_CARD_MAGIC[2];

int picowal_card_validate(const void *buf, uint32_t len);

#endif
