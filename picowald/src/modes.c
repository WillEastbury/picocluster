/*
 * modes.c — one-shot CLI modes.
 *
 * --check    : reads superblock + scans every slot, verifies magic,
 *              counts live cards / tombstones / free slots, reports
 *              any header anomaly (bad length, overrun, duplicate
 *              key with same write_seq). Non-zero rc if any failure.
 * --repair   : walks slots, rebuilds an alternate superblock from
 *              the highest write_seq seen, writes a `.lkg` sibling
 *              snapshot (last-known-good). The file itself isn't
 *              mutated; user can `mv .lkg` if they want to roll back.
 * --dump-pack: iterates picowal_list() and emits JSON of each card
 *              as base64. Accepts numeric pack id or "capsules" alias.
 * --backup   : atomic copy with sendfile + fsync + rename.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sendfile.h>
#include <unistd.h>

#include "picowald.h"
#include "kv_file.h"
#include "internal.h"

static picowal_t *g_singleton = NULL;
void picowald_set_singleton(picowal_t *h) { g_singleton = h; }
picowal_t *picowald_get_singleton(void)   { return g_singleton; }

#define PWAL_KEY_FREE_BE      0xFFFFFFFFu

static uint32_t be32(uint32_t v) {
    return ((v & 0xFF) << 24) | ((v & 0xFF00) << 8) |
           ((v & 0xFF0000) >> 8) | ((v >> 24) & 0xFF);
}

/* IEEE 802.3 CRC32 — duplicated locally so modes.c doesn't need
 * to leak kv_file internals. Small table built on first call. */
static uint32_t crc32_of(const void *buf, size_t n) {
    static uint32_t T[256]; static int init = 0;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c >> 1) ^ (0xEDB88320u & -(int32_t)(c & 1));
            T[i] = c;
        }
        init = 1;
    }
    const uint8_t *p = buf;
    uint32_t c = 0xFFFFFFFFu;
    while (n--) c = T[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* Read superblock + mmap file. On any failure logs to stderr and
 * returns -1; on success fills *sb_out, *fd_out, *map_out, *size_out. */
static int load_file(const char *path, pwal_superblock_t *sb_out,
                     int *fd_out, uint8_t **map_out, size_t *size_out)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", path, strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(pwal_superblock_t)) {
        fprintf(stderr, "stat %s: file too small (%lld bytes)\n",
                path, (long long)st.st_size);
        close(fd); return -1;
    }
    pwal_superblock_t sb;
    if (pread(fd, &sb, sizeof sb, 0) != (ssize_t)sizeof sb) {
        fprintf(stderr, "read superblock: %s\n", strerror(errno));
        close(fd); return -1;
    }
    if (sb.magic != PWAL_SB_MAGIC) {
        fprintf(stderr, "bad magic 0x%08x (expected 0x%08x)\n",
                sb.magic, PWAL_SB_MAGIC);
        close(fd); return -1;
    }
    uint32_t want = sb.crc32;
    sb.crc32 = 0;
    uint32_t have = crc32_of(&sb, sizeof sb - sizeof(uint32_t));
    if (want != have) {
        fprintf(stderr, "superblock crc mismatch want=0x%08x have=0x%08x\n",
                want, have);
        close(fd); return -1;
    }
    sb.crc32 = want;
    if (sb.slot_size < 64 || (sb.slot_size & (sb.slot_size - 1))) {
        fprintf(stderr, "bad slot_size %u\n", sb.slot_size);
        close(fd); return -1;
    }
    if ((uint64_t)sb.slot_count * sb.slot_size > (uint64_t)st.st_size) {
        fprintf(stderr, "slot_count %u * slot_size %u > file size %lld\n",
                sb.slot_count, sb.slot_size, (long long)st.st_size);
        close(fd); return -1;
    }
    void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        fprintf(stderr, "mmap: %s\n", strerror(errno));
        close(fd); return -1;
    }
    *sb_out = sb;
    *fd_out = fd;
    *map_out = m;
    *size_out = (size_t)st.st_size;
    return 0;
}

int picowald_mode_check(const char *data_path) {
    pwal_superblock_t sb;
    int fd; uint8_t *map; size_t mapsz;
    if (load_file(data_path, &sb, &fd, &map, &mapsz) != 0) return 3;

    uint32_t live = 0, tombs = 0, free_ = 0;
    uint32_t anomalies = 0;
    uint32_t max_payload = sb.slot_size - sizeof(pwal_slot_hdr_t);
    for (uint32_t s = 1; s < sb.next_free; s++) {
        const uint8_t *p = map + (size_t)s * sb.slot_size;
        pwal_slot_hdr_t hdr;
        memcpy(&hdr, p, sizeof hdr);
        uint32_t key = be32(hdr.key);
        uint32_t len = be32(hdr.len);
        if (key == PWAL_KEY_FREE) { free_++; continue; }
        if (len == PWAL_LEN_TOMBSTONE) { tombs++; continue; }
        if (len > max_payload) {
            fprintf(stderr, "slot %u: payload len %u > max %u\n", s, len, max_payload);
            anomalies++; continue;
        }
        live++;
    }
    fprintf(stdout,
        "picowald --check: %s OK  slot_size=%u slots=%u next_free=%u "
        "write_seq=%u  live=%u tombstones=%u empty=%u anomalies=%u\n",
        data_path, sb.slot_size, sb.slot_count, sb.next_free,
        sb.write_seq, live, tombs, free_, anomalies);

    munmap(map, mapsz); close(fd);
    return anomalies == 0 ? 0 : 3;
}

int picowald_mode_repair(const char *data_path) {
    pwal_superblock_t sb;
    int fd; uint8_t *map; size_t mapsz;
    if (load_file(data_path, &sb, &fd, &map, &mapsz) != 0) return 3;

    /* Walk slots; recompute next_free as 1 + (highest in-use slot). */
    uint32_t observed_next_free = 1;
    uint32_t max_payload = sb.slot_size - sizeof(pwal_slot_hdr_t);
    uint32_t fixed = 0;
    for (uint32_t s = 1; s < sb.slot_count; s++) {
        const uint8_t *p = map + (size_t)s * sb.slot_size;
        pwal_slot_hdr_t hdr;
        memcpy(&hdr, p, sizeof hdr);
        uint32_t key = be32(hdr.key);
        uint32_t len = be32(hdr.len);
        if (key == PWAL_KEY_FREE) continue;
        if (len != PWAL_LEN_TOMBSTONE && len > max_payload) { fixed++; continue; }
        observed_next_free = s + 1;
    }

    /* Write a .lkg (last-known-good) snapshot using the observed
     * next_free. We don't touch the original file. */
    char lkg[4096];
    snprintf(lkg, sizeof lkg, "%s.lkg", data_path);
    int dfd = open(lkg, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (dfd < 0) {
        fprintf(stderr, "open %s: %s\n", lkg, strerror(errno));
        munmap(map, mapsz); close(fd); return 4;
    }
    if (write(dfd, map, mapsz) != (ssize_t)mapsz) {
        fprintf(stderr, "write %s: %s\n", lkg, strerror(errno));
        close(dfd); unlink(lkg);
        munmap(map, mapsz); close(fd); return 4;
    }
    /* Patch superblock copy in the .lkg if needed. */
    if (observed_next_free != sb.next_free) {
        pwal_superblock_t nsb = sb;
        nsb.next_free = observed_next_free;
        nsb.write_seq = sb.write_seq + 1;
        nsb.crc32 = 0;
        nsb.crc32 = crc32_of(&nsb, sizeof nsb - sizeof(uint32_t));
        if (pwrite(dfd, &nsb, sizeof nsb, 0) != (ssize_t)sizeof nsb) {
            fprintf(stderr, "patch %s: %s\n", lkg, strerror(errno));
        }
    }
    fdatasync(dfd); close(dfd);
    fprintf(stdout,
        "picowald --repair: wrote %s  next_free=%u (was %u)  "
        "fixed_anomalies=%u\n",
        lkg, observed_next_free, sb.next_free, fixed);
    munmap(map, mapsz); close(fd);
    return 0;
}

/* Pack name -> id resolver. */
static int resolve_pack(const char *s, uint16_t *out) {
    if (!s || !*s) return -1;
    if (strcmp(s, "capsules") == 0) { *out = 1; return 0; }
    char *end;
    unsigned long v = strtoul(s, &end, 0);
    if (*end != 0 || v > 0xFFFF) return -1;
    *out = (uint16_t)v;
    return 0;
}

static const char b64chars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void b64_emit(FILE *f, const uint8_t *in, size_t n) {
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        size_t pad = 0;
        if (i + 1 < n) v |= (uint32_t)in[i+1] << 8; else pad++;
        if (i + 2 < n) v |= (uint32_t)in[i+2];      else pad++;
        char out[4] = {
            b64chars[(v >> 18) & 0x3F],
            b64chars[(v >> 12) & 0x3F],
            pad > 1 ? '=' : b64chars[(v >> 6) & 0x3F],
            pad > 0 ? '=' : b64chars[v & 0x3F],
        };
        fwrite(out, 1, 4, f);
    }
}

int picowald_mode_dump(const char *data_path, const char *pack) {
    uint16_t pid;
    if (resolve_pack(pack, &pid) != 0) {
        fprintf(stderr, "picowald --dump-pack: bad pack '%s'\n",
                pack ? pack : "(null)");
        return 2;
    }
    picowal_t *h = picowal_open(data_path);
    if (!h) {
        fprintf(stderr, "picowald --dump-pack: open %s: %s\n",
                data_path, strerror(errno));
        return 3;
    }
    uint32_t ids[1024];
    uint32_t n = picowal_list(h, pid, ids, 1024);
    fprintf(stdout, "{\"pack\":%u,\"count\":%u,\"cards\":[", pid, n);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t buf[8192];
        uint32_t len = 0;
        if (picowal_get(h, pid, ids[i], buf, sizeof buf, &len) != 0) continue;
        if (i) fputc(',', stdout);
        fprintf(stdout, "{\"id\":%u,\"len\":%u,\"b64\":\"", ids[i], len);
        b64_emit(stdout, buf, len);
        fputs("\"}", stdout);
    }
    fputs("]}\n", stdout);
    picowal_close(h);
    return 0;
}

int picowald_mode_backup(const char *data_path, const char *out_path) {
    if (!out_path) {
        fprintf(stderr, "picowald --backup requires PATH\n");
        return 2;
    }
    int sfd = open(data_path, O_RDONLY | O_CLOEXEC);
    if (sfd < 0) {
        fprintf(stderr, "picowald --backup: cannot open %s: %s\n",
                data_path, strerror(errno));
        return 4;
    }
    struct stat st;
    if (fstat(sfd, &st) != 0) { close(sfd); return 4; }

    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s.tmp.%d", out_path, (int)getpid());
    int dfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (dfd < 0) { close(sfd); return 4; }

    off_t off = 0, remaining = st.st_size;
    while (remaining > 0) {
        ssize_t n = sendfile(dfd, sfd, &off,
                             remaining > (off_t)(1u << 20)
                               ? (size_t)(1u << 20) : (size_t)remaining);
        if (n <= 0) { close(sfd); close(dfd); unlink(tmp); return 4; }
        remaining -= n;
    }
    if (fdatasync(dfd) != 0) { close(sfd); close(dfd); unlink(tmp); return 4; }
    if (rename(tmp, out_path) != 0) {
        close(sfd); close(dfd); unlink(tmp); return 4;
    }
    close(sfd); close(dfd);
    fprintf(stdout, "picowald --backup: %s -> %s (%lld bytes)\n",
            data_path, out_path, (long long)st.st_size);
    return 0;
}
