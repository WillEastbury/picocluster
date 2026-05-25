/*
 * kv_file.h — on-file format for picowald state files.
 *
 * Single-file, slot-aligned, append-mostly KV store.
 *
 * Layout:
 *   slot 0       : superblock (PWAL_SB_MAGIC, version, slot_size,
 *                  slot_count, next_free, write_seq, crc32)
 *   slot 1..N-1  : card slots, each holding:
 *                    [key:4 BE][len:4 BE][payload:up to slot-8 bytes]
 *
 * A `key` of 0xFFFFFFFF means the slot is free / unused.
 * A `len`  of 0xFFFFFFFF in an in-use slot means tombstone (deleted).
 *
 * In-memory index: a chaining hash table mapping `key -> slot_idx`,
 * rebuilt at open() by scanning every slot. Latest write of a given
 * key wins (slots scanned in order, last assignment kept). On delete,
 * the in-memory entry is removed and a tombstone slot is appended.
 *
 * Write path:
 *   1. F_OFD_SETLKW(manifest range — first 64 bytes of slot 0)
 *   2. write card to slot `next_free`, fdatasync
 *   3. update in-memory index
 *   4. bump superblock next_free + write_seq + crc, fdatasync
 *   5. release lock
 *
 * Read path is lock-free: in-memory index lookup, mmap read.
 *
 * Concurrent picowald + picokube processes both write through this
 * file: the F_OFD_SETLKW serialises writers; readers use a seqcount-
 * style check on the superblock to detect a write in flight.
 */
#ifndef KV_FILE_H
#define KV_FILE_H

#include <stdint.h>

#define PWAL_SB_MAGIC      0x50574C44u   /* 'PWLD' little-endian */
#define PWAL_SB_VERSION    1u
#define PWAL_KEY_FREE      0xFFFFFFFFu
#define PWAL_LEN_TOMBSTONE 0xFFFFFFFFu

/* On-file superblock. Stored at offset 0; total size <= slot_size.
 * Padded out by the kv_file write path; only this prefix is read. */
typedef struct __attribute__((packed)) {
    uint32_t magic;           /* PWAL_SB_MAGIC */
    uint32_t version;         /* PWAL_SB_VERSION */
    uint32_t slot_size;       /* bytes per slot, power of two */
    uint32_t slot_count;      /* total slots in file, incl. superblock */
    uint32_t next_free;       /* first never-written slot (>= 1) */
    uint32_t write_seq;       /* monotonically incremented per commit */
    uint32_t reserved[10];
    uint32_t crc32;           /* CRC32 of bytes [0 .. sizeof(sb)-4) */
} pwal_superblock_t;

/* On-file card slot header. Followed by `len` bytes of payload. */
typedef struct __attribute__((packed)) {
    uint32_t key;             /* picowal_api_key(pack, card), BE */
    uint32_t len;             /* payload length in bytes, BE */
} pwal_slot_hdr_t;

#endif
