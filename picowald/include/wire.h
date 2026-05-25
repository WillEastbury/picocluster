/*
 * wire.h — UDP WAL wire protocol constants and helpers.
 *
 * All multi-byte fields on the wire are little-endian (matching the
 * reference Pico implementation in C:\source\picowal\src\udp_wal.h
 * and the Python test client udp_client.py).
 */
#ifndef PICOWALD_WIRE_H
#define PICOWALD_WIRE_H

#include <stddef.h>
#include <stdint.h>

#define UDP_WAL_PORT_DEFAULT  8002
#define UDP_WAL_MAX_DGRAM     1400
#define UDP_WAL_HDR_SIZE        15   /* sid(8)+epoch(2)+seq(4)+type(1) */
#define UDP_WAL_MAX_PAYLOAD   (UDP_WAL_MAX_DGRAM - UDP_WAL_HDR_SIZE)

/* Server-side session capacity. */
#define UDP_WAL_MAX_SESSIONS    8

/* Batch cap is governed by the response bitmap (uint32_t). The
 * reference firmware's UDP_WAL_MAX_BATCH=16 is a Pico-side memory
 * limit; the Python client sends up to 32 and the bitmap supports
 * 32. We accept up to 32 on the Linux daemon. */
#define UDP_WAL_MAX_BATCH      32

/* Message types. */
#define UMSG_HELLO            0x10
#define UMSG_HELLO_OK         0x11
#define UMSG_RESUME           0x12
#define UMSG_RESUME_OK        0x13
#define UMSG_RESUME_FAIL      0x14

#define UMSG_BATCH_WRITE      0x20
#define UMSG_BATCH_QUEUED     0x21
#define UMSG_BATCH_COMMITTED  0x22

#define UMSG_READ             0x30
#define UMSG_DATA             0x31
#define UMSG_NOT_FOUND        0x32

#define UMSG_BACKPRESSURE     0x40

/* Durability levels (in BATCH_WRITE payload byte 3). */
#define UDUR_FIRE_AND_FORGET   0x01
#define UDUR_ACK_QUEUED        0x02
#define UDUR_ACK_DURABLE       0x03
#define UDUR_ACK_ALL_COMMITTED 0x04

/* ----- little-endian encode / decode helpers ----- */

static inline void wire_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v       & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}
static inline void wire_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v        & 0xFF);
    p[1] = (uint8_t)((v >>  8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}
static inline void wire_wr64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xFF);
}
static inline uint16_t wire_rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static inline uint32_t wire_rd32(const uint8_t *p) {
    return  (uint32_t)p[0]
         | ((uint32_t)p[1] <<  8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}
static inline uint64_t wire_rd64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= ((uint64_t)p[i]) << (8 * i);
    return v;
}

/* Encode a wire header into a 15-byte buffer.
 * `epoch` here is the 2-byte header echo, NOT the 4-byte server
 * epoch reported in HELLO_OK / RESUME_OK payloads. */
static inline void wire_pack_hdr(uint8_t hdr[UDP_WAL_HDR_SIZE],
                                 uint64_t sid, uint16_t epoch,
                                 uint32_t seq, uint8_t msg_type) {
    wire_wr64(hdr,      sid);
    wire_wr16(hdr + 8,  epoch);
    wire_wr32(hdr + 10, seq);
    hdr[14] = msg_type;
}

#endif /* PICOWALD_WIRE_H */
