/*
 * kv_file.c — single-file mmap-backed slot store for picowald.
 * See include/kv_file.h for the on-file layout.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <unistd.h>

#include "picowald.h"
#include "kv_file.h"

static ssize_t getrandom_compat(void *buf, size_t buflen) {
    return getrandom(buf, buflen, 0);
}

#include "picowald.h"
#include "kv_file.h"

/* ----- CRC32 (IEEE 802.3, table-based, computed once) ------------- */
static uint32_t crc32_tab[256];
static pthread_once_t crc32_once = PTHREAD_ONCE_INIT;
static void crc32_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & -(int32_t)(c & 1));
        crc32_tab[i] = c;
    }
}
static uint32_t crc32_of(const void *buf, size_t n) {
    pthread_once(&crc32_once, crc32_init);
    const uint8_t *p = buf;
    uint32_t c = 0xFFFFFFFFu;
    while (n--) c = crc32_tab[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* ----- In-memory chaining hash index ------------------------------ */
typedef struct idx_entry {
    uint32_t key;
    uint32_t slot;
    struct idx_entry *next;
} idx_entry_t;

#define IDX_BUCKETS 4096u   /* power of two */

struct picowal {
    char     path[4096];
    int      fd;
    uint32_t slot_size;
    uint32_t slot_count;       /* cached from sb */
    uint32_t next_free;        /* cached from sb */
    uint32_t write_seq;        /* cached from sb */
    uint8_t *map;              /* mmap of full file */
    size_t   map_size;
    pthread_mutex_t mu;        /* serialises writers within this proc */
    idx_entry_t *buckets[IDX_BUCKETS];
};

static uint32_t key_hash(uint32_t k) {
    /* fmix32 from MurmurHash3 — good distribution for low-entropy keys. */
    k ^= k >> 16; k *= 0x85ebca6bu;
    k ^= k >> 13; k *= 0xc2b2ae35u;
    k ^= k >> 16;
    return k & (IDX_BUCKETS - 1);
}

static idx_entry_t *idx_find(picowal_t *h, uint32_t k) {
    for (idx_entry_t *e = h->buckets[key_hash(k)]; e; e = e->next)
        if (e->key == k) return e;
    return NULL;
}

static int idx_put(picowal_t *h, uint32_t k, uint32_t slot) {
    idx_entry_t *e = idx_find(h, k);
    if (e) { e->slot = slot; return 0; }
    e = malloc(sizeof *e);
    if (!e) return -1;
    e->key = k; e->slot = slot;
    uint32_t b = key_hash(k);
    e->next = h->buckets[b];
    h->buckets[b] = e;
    return 0;
}

static void idx_del(picowal_t *h, uint32_t k) {
    uint32_t b = key_hash(k);
    idx_entry_t **pp = &h->buckets[b];
    while (*pp) {
        if ((*pp)->key == k) { idx_entry_t *e = *pp; *pp = e->next; free(e); return; }
        pp = &(*pp)->next;
    }
}

static void idx_clear(picowal_t *h) {
    for (uint32_t b = 0; b < IDX_BUCKETS; b++) {
        idx_entry_t *e = h->buckets[b];
        while (e) { idx_entry_t *n = e->next; free(e); e = n; }
        h->buckets[b] = NULL;
    }
}

/* ----- FS block-size probe ---------------------------------------- */
static uint32_t probe_fs_block_size(const char *path) {
    char dir[4096];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) { *slash = '\0'; if (dir[0] == '\0') strcpy(dir, "/"); }
    else strcpy(dir, ".");
    struct statvfs sv;
    if (statvfs(dir, &sv) != 0) return 0;
    unsigned long b = sv.f_bsize;
    if (b < PICOWALD_SLOT_SIZE_MIN || b > PICOWALD_SLOT_SIZE_MAX) return 0;
    if ((b & (b - 1)) != 0) return 0;
    return (uint32_t)b;
}

/* ----- mmap (re)bind ---------------------------------------------- */
static int rebind_map(picowal_t *h) {
    if (h->map) { munmap(h->map, h->map_size); h->map = NULL; h->map_size = 0; }
    struct stat st;
    if (fstat(h->fd, &st) != 0) return -1;
    if (st.st_size == 0) return 0;
    void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, h->fd, 0);
    if (m == MAP_FAILED) return -1;
    h->map = m;
    h->map_size = (size_t)st.st_size;
    return 0;
}

/* ----- Superblock read / write ------------------------------------ */
static int sb_read(picowal_t *h, pwal_superblock_t *sb) {
    if (pread(h->fd, sb, sizeof *sb, 0) != (ssize_t)sizeof *sb) return -1;
    if (sb->magic != PWAL_SB_MAGIC) { errno = EILSEQ; return -1; }
    if (sb->version != PWAL_SB_VERSION) { errno = ENOTSUP; return -1; }
    uint32_t want = sb->crc32;
    sb->crc32 = 0;
    uint32_t have = crc32_of(sb, sizeof *sb - sizeof(uint32_t));
    if (want != have) { errno = EILSEQ; return -1; }
    sb->crc32 = want;
    return 0;
}

static int sb_write(picowal_t *h, pwal_superblock_t *sb) {
    sb->crc32 = 0;
    sb->crc32 = crc32_of(sb, sizeof *sb - sizeof(uint32_t));
    if (pwrite(h->fd, sb, sizeof *sb, 0) != (ssize_t)sizeof *sb) return -1;
    if (fdatasync(h->fd) != 0) return -1;
    h->next_free = sb->next_free;
    h->write_seq = sb->write_seq;
    h->slot_count = sb->slot_count;
    return 0;
}

/* ----- File create / init ----------------------------------------- */
static int file_init(picowal_t *h, uint32_t slot_size) {
    /* Extend to 1 slot (just the superblock); slots grow on demand. */
    if (ftruncate(h->fd, slot_size) != 0) return -1;
    pwal_superblock_t sb = {
        .magic      = PWAL_SB_MAGIC,
        .version    = PWAL_SB_VERSION,
        .slot_size  = slot_size,
        .slot_count = 1,
        .next_free  = 1,
        .write_seq  = 0,
    };
    if (sb_write(h, &sb) != 0) return -1;
    /* fsync containing directory so the new file's metadata is durable. */
    char dir[4096];
    snprintf(dir, sizeof dir, "%s", h->path);
    char *slash = strrchr(dir, '/');
    if (slash) { *slash = '\0'; if (dir[0] == '\0') strcpy(dir, "/"); }
    else strcpy(dir, ".");
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) { fsync(dfd); close(dfd); }
    h->slot_size = slot_size;
    return 0;
}

/* ----- Index rebuild from file ------------------------------------ */
static int rebuild_index(picowal_t *h) {
    idx_clear(h);
    if (!h->map) return 0;
    for (uint32_t s = 1; s < h->next_free; s++) {
        const uint8_t *p = h->map + (size_t)s * h->slot_size;
        if ((size_t)(s + 1) * h->slot_size > h->map_size) break;
        pwal_slot_hdr_t hdr;
        memcpy(&hdr, p, sizeof hdr);
        uint32_t key = ntohl(hdr.key);
        uint32_t len = ntohl(hdr.len);
        if (key == PWAL_KEY_FREE) continue;
        if (len == PWAL_LEN_TOMBSTONE) { idx_del(h, key); continue; }
        if (idx_put(h, key, s) != 0) return -1;
    }
    return 0;
}

/* ntohl/htonl portability for headers we serialised as BE. */

/* ----- Public API ------------------------------------------------- */
picowal_t *picowal_open(const char *path) { return picowal_open_ex(path, 0); }

picowal_t *picowal_open_ex(const char *path, uint32_t slot_size_hint) {
    if (!path) { errno = EINVAL; return NULL; }
    picowal_t *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    snprintf(h->path, sizeof h->path, "%s", path);
    h->fd = -1;
    pthread_mutex_init(&h->mu, NULL);

    h->fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (h->fd < 0) goto fail;

    struct stat st;
    if (fstat(h->fd, &st) != 0) goto fail;

    if (st.st_size == 0) {
        /* New file: choose slot size. */
        uint32_t slot = slot_size_hint
                      ? slot_size_hint
                      : probe_fs_block_size(path);
        if (slot == 0) slot = PICOWALD_SLOT_SIZE_DEFAULT;
        if (file_init(h, slot) != 0) goto fail;
    } else {
        /* Existing file: read superblock, use its slot_size. */
        pwal_superblock_t sb;
        if (sb_read(h, &sb) != 0) goto fail;
        h->slot_size  = sb.slot_size;
        h->slot_count = sb.slot_count;
        h->next_free  = sb.next_free;
        h->write_seq  = sb.write_seq;
    }

    if (rebind_map(h) != 0) goto fail;
    if (rebuild_index(h) != 0) goto fail;
    return h;

fail: {
    int err = errno;
    if (h->map) munmap(h->map, h->map_size);
    if (h->fd >= 0) close(h->fd);
    idx_clear(h);
    pthread_mutex_destroy(&h->mu);
    free(h);
    errno = err ? err : EIO;
    return NULL;
}
}

void picowal_close(picowal_t *h) {
    if (!h) return;
    if (h->map) munmap(h->map, h->map_size);
    if (h->fd >= 0) close(h->fd);
    idx_clear(h);
    pthread_mutex_destroy(&h->mu);
    free(h);
}

uint32_t picowal_slot_size(const picowal_t *h) { return h ? h->slot_size : 0; }
uint32_t picowal_max_value(const picowal_t *h) {
    return h ? (h->slot_size - (uint32_t)sizeof(pwal_slot_hdr_t)) : 0;
}

/* ----- write path -------------------------------------------------- */

/* Acquire an OFD lock on the superblock range so cross-process
 * writers (picohost + picowald) are serialised. Within a process,
 * the mutex provides the same. */
static int acquire_writer_lock(picowal_t *h) {
    struct flock fl = {0};
    fl.l_type = F_WRLCK; fl.l_whence = SEEK_SET;
    fl.l_start = 0; fl.l_len = sizeof(pwal_superblock_t);
    return fcntl(h->fd, F_OFD_SETLKW, &fl);
}
static void release_writer_lock(picowal_t *h) {
    struct flock fl = {0};
    fl.l_type = F_UNLCK; fl.l_whence = SEEK_SET;
    fl.l_start = 0; fl.l_len = sizeof(pwal_superblock_t);
    (void)fcntl(h->fd, F_OFD_SETLK, &fl);
}

/* Ensure file is large enough to hold slot `s`. */
static int ensure_slot(picowal_t *h, uint32_t s) {
    off_t needed = (off_t)((uint64_t)(s + 1) * h->slot_size);
    if ((off_t)h->map_size >= needed) return 0;
    if (ftruncate(h->fd, needed) != 0) return -1;
    if (h->map) munmap(h->map, h->map_size);
    h->map = NULL; h->map_size = 0;
    return rebind_map(h);
}

static picowal_api_status_t write_slot(picowal_t *h, uint32_t key,
                                       const void *data, uint32_t len) {
    bool tombstone = (len == PWAL_LEN_TOMBSTONE);
    if (!tombstone && len > picowal_max_value(h)) return PICOWAL_API_INVALID;

    pthread_mutex_lock(&h->mu);
    if (acquire_writer_lock(h) != 0) {
        pthread_mutex_unlock(&h->mu);
        return PICOWAL_API_LOCKED;
    }

    /* Re-read sb to pick up writes from other processes since open. */
    pwal_superblock_t sb;
    if (sb_read(h, &sb) != 0) goto io_err;
    if (sb.write_seq != h->write_seq) {
        /* Another writer changed the file — re-bind and re-scan. */
        h->next_free  = sb.next_free;
        h->slot_count = sb.slot_count;
        h->write_seq  = sb.write_seq;
        if (rebind_map(h) != 0) goto io_err;
        if (rebuild_index(h) != 0) goto io_err;
    }

    uint32_t s = h->next_free;
    if (ensure_slot(h, s) != 0) goto io_err;

    /* Write [key:4 BE][len:4 BE][payload] into slot s. */
    pwal_slot_hdr_t hdr = { .key = htonl(key), .len = htonl(len) };
    off_t off = (off_t)s * h->slot_size;
    if (pwrite(h->fd, &hdr, sizeof hdr, off) != (ssize_t)sizeof hdr)
        goto io_err;
    if (!tombstone && len > 0) {
        if (pwrite(h->fd, data, len, off + (off_t)sizeof hdr) != (ssize_t)len)
            goto io_err;
    }
    if (fdatasync(h->fd) != 0) goto io_err;

    /* Update index. */
    if (tombstone) idx_del(h, key);
    else if (idx_put(h, key, s) != 0) goto io_err;

    /* Commit: bump superblock. */
    sb.next_free = s + 1;
    sb.slot_count = s + 1;
    sb.write_seq += 1;
    if (sb_write(h, &sb) != 0) goto io_err;
    if (rebind_map(h) != 0) goto io_err;

    release_writer_lock(h);
    pthread_mutex_unlock(&h->mu);
    return PICOWAL_API_OK;

io_err: {
    int err = errno;
    release_writer_lock(h);
    pthread_mutex_unlock(&h->mu);
    errno = err;
    return PICOWAL_API_IO;
}
}

picowal_api_status_t picowal_put(picowal_t *h, uint16_t pack, uint32_t card,
                                 const void *data, uint32_t len) {
    if (!h) return PICOWAL_API_INVALID;
    if (pack > PICOWALD_PACK_MAX || card > PICOWALD_CARD_MAX)
        return PICOWAL_API_INVALID;
    if (len > 0 && !data) return PICOWAL_API_INVALID;
    if (len == PWAL_LEN_TOMBSTONE) return PICOWAL_API_INVALID; /* reserved */
    uint32_t key = picowal_api_key(pack, card);
    return write_slot(h, key, data, len);
}

picowal_api_status_t picowal_put_create(picowal_t *h, uint16_t pack,
                                        uint32_t card,
                                        const void *data, uint32_t len) {
    if (!h) return PICOWAL_API_INVALID;
    if (picowal_exists(h, pack, card)) return PICOWAL_API_EXISTS;
    return picowal_put(h, pack, card, data, len);
}

picowal_api_status_t picowal_get(picowal_t *h, uint16_t pack, uint32_t card,
                                 void *out, uint32_t out_cap,
                                 uint32_t *out_len) {
    if (!h) return PICOWAL_API_INVALID;
    uint32_t key = picowal_api_key(pack, card);
    idx_entry_t *e = idx_find(h, key);
    if (!e) return PICOWAL_API_NOT_FOUND;
    if (!h->map) return PICOWAL_API_IO;
    const uint8_t *p = h->map + (size_t)e->slot * h->slot_size;
    pwal_slot_hdr_t hdr;
    memcpy(&hdr, p, sizeof hdr);
    uint32_t len = ntohl(hdr.len);
    if (len == PWAL_LEN_TOMBSTONE) return PICOWAL_API_NOT_FOUND;
    if (out_len) *out_len = len;
    if (out && out_cap > 0) {
        uint32_t n = len < out_cap ? len : out_cap;
        memcpy(out, p + sizeof hdr, n);
    }
    return PICOWAL_API_OK;
}

picowal_api_status_t picowal_delete(picowal_t *h, uint16_t pack, uint32_t card) {
    if (!h) return PICOWAL_API_INVALID;
    if (!picowal_exists(h, pack, card)) return PICOWAL_API_NOT_FOUND;
    uint32_t key = picowal_api_key(pack, card);
    /* Write a tombstone with len = PWAL_LEN_TOMBSTONE, payload empty. */
    return write_slot(h, key, NULL, PWAL_LEN_TOMBSTONE);
}

bool picowal_exists(picowal_t *h, uint16_t pack, uint32_t card) {
    if (!h) return false;
    uint32_t key = picowal_api_key(pack, card);
    return idx_find(h, key) != NULL;
}

picowal_api_status_t picowal_create_random(picowal_t *h, uint16_t pack,
                                           const void *data, uint32_t len,
                                           uint32_t *out_card) {
    if (!h || !out_card) return PICOWAL_API_INVALID;
    /* Try random card ids until one is unclaimed. */
    for (int i = 0; i < 32; i++) {
        uint32_t r;
        ssize_t n;
        do { n = getrandom_compat(&r, sizeof r); }
        while (n != (ssize_t)sizeof r);
        r &= PICOWALD_CARD_MAX;
        if (r == 0) continue;
        if (!picowal_exists(h, pack, r)) {
            picowal_api_status_t s = picowal_put(h, pack, r, data, len);
            if (s == PICOWAL_API_OK) { *out_card = r; return s; }
            return s;
        }
    }
    return PICOWAL_API_EXISTS;
}

uint32_t picowal_list(picowal_t *h, uint16_t pack,
                      uint32_t *out_cards, uint32_t max_cards) {
    if (!h) return 0;
    uint32_t n = 0;
    for (uint32_t b = 0; b < IDX_BUCKETS; b++) {
        for (idx_entry_t *e = h->buckets[b]; e; e = e->next) {
            if (picowal_api_key_pack(e->key) != pack) continue;
            if (out_cards && n < max_cards)
                out_cards[n] = picowal_api_key_card(e->key);
            n++;
        }
    }
    return n;
}

int picowal_foreach(picowal_t *h, uint16_t pack,
                    picowal_visit_fn fn, void *ctx) {
    if (!h || !fn) return -1;
    for (uint32_t b = 0; b < IDX_BUCKETS; b++) {
        for (idx_entry_t *e = h->buckets[b]; e; e = e->next) {
            if (picowal_api_key_pack(e->key) != pack) continue;
            int rc = fn(pack, picowal_api_key_card(e->key), ctx);
            if (rc) return rc;
        }
    }
    return 0;
}
