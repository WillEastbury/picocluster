/*
 * capsule.c — encode / decode / validate the capsule card schema.
 *
 * All multi-byte fields little-endian. Encoder uses a strict bounds
 * check on every write; decoder verifies magic + version + each
 * length-prefix before reading. No allocation.
 */

#include <ctype.h>
#include <stdint.h>
#include <string.h>

#include "capsule.h"

/* ------------------------------------------------------------------ */
/* LE helpers — duplicated rather than shared, picohost and picowald  */
/* are different binaries.                                            */
/* ------------------------------------------------------------------ */

static void le_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v       & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}
static void le_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v        & 0xFF);
    p[1] = (uint8_t)((v >>  8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}
static void le_wr64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xFF);
}
static uint16_t le_rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static uint32_t le_rd32(const uint8_t *p) {
    return  (uint32_t)p[0]
         | ((uint32_t)p[1] <<  8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}
static uint64_t le_rd64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

static int put_tlv(uint8_t *buf, size_t cap, size_t *off,
                   uint8_t tag, const void *src, size_t n) {
    if (n > 255 || *off + 2 + n > cap) return -1;
    buf[(*off)++] = tag;
    buf[(*off)++] = (uint8_t)n;
    memcpy(buf + *off, src, n);
    *off += n;
    return 0;
}

static int put_tlv_str(uint8_t *buf, size_t cap, size_t *off,
                       uint8_t tag, const char *s) {
    size_t n = strlen(s);
    if (!n) return 0;
    return put_tlv(buf, cap, off, tag, s, n);
}

/* ------------------------------------------------------------------ */
/* Validation                                                          */
/* ------------------------------------------------------------------ */

static bool valid_name(const char *s) {
    if (!s || !*s) return false;
    size_t n = strlen(s);
    if (n > CAPSULE_NAME_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return false;
    }
    /* No leading/trailing dash. */
    if (s[0] == '-' || s[n - 1] == '-') return false;
    return true;
}

static bool valid_abs_path_or_empty(const char *s, bool allow_empty) {
    if (!s) return false;
    if (!*s) return allow_empty;
    if (s[0] != '/') return false;
    size_t n = strlen(s);
    if (n > CAPSULE_PATH_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f) return false;
    }
    return true;
}

static bool valid_needs(const char *s) {
    if (!s) return false;
    size_t n = strlen(s);
    if (n > CAPSULE_NEEDS_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' ||
              c == '.' || c == ',' || c == ':')) return false;
    }
    return true;
}

const char *capsule_validate(const capsule_t *c) {
    if (!c)                                            return "null";
    if (!valid_name(c->name))                          return "bad name";
    if (c->uid == 0)                                   return "uid must be non-zero";
    if (c->gid == 0)                                   return "gid must be non-zero";
    if (!valid_abs_path_or_empty(c->wwwroot, false))   return "bad wwwroot";
    if (!valid_abs_path_or_empty(c->exec,    false))   return "bad exec";
    if (!valid_abs_path_or_empty(c->volume,  true))    return "bad volume";
    if (!valid_abs_path_or_empty(c->bundle_zip, true)) return "bad bundle";
    if (!valid_abs_path_or_empty(c->rootfs, true))     return "bad rootfs";
    if (c->bundle_zip[0] && !c->rootfs[0])             return "bundle needs rootfs";
    if (!valid_needs(c->needs))                        return "bad needs";
    if (!valid_abs_path_or_empty(c->quiesce_hook, true)) return "bad quiesce hook";
    if (!valid_abs_path_or_empty(c->resume_hook,  true)) return "bad resume hook";
    if (c->memory_bytes && c->memory_bytes < CAPSULE_MEMORY_MIN_BYTES)
                                                        return "memory too small";
    if (c->kind > CAPSULE_KIND_MAX)                    return "bad kind";
    if (c->num_listeners > CAPSULE_LISTENERS_MAX)      return "too many listeners";
    for (uint8_t i = 0; i < c->num_listeners; i++) {
        const capsule_listener_t *l = &c->listeners[i];
        if (l->port == 0)                              return "bad listener port";
        if (l->proto > CAPSULE_PROTO_UDP)              return "bad listener proto";
        if ((l->proto == CAPSULE_PROTO_TCP || l->proto == CAPSULE_PROTO_UDP) &&
            l->bind_port == 0) {
            /* Decoder normalises old/missing bind ports to the target port. */
        }
        size_t hn = strlen(l->host);
        if (hn > CAPSULE_NAME_MAX)                     return "bad listener host";
        for (size_t j = 0; j < hn; j++) {
            unsigned char ch = (unsigned char)l->host[j];
            if (ch < 0x20 || ch == 0x7f)               return "bad listener host";
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Encode                                                              */
/* ------------------------------------------------------------------ */

#define NEED(n) do { if (off + (n) > cap) return -1; } while (0)

int capsule_encode(const capsule_t *c, uint8_t *buf, size_t cap, size_t *out_len) {
    if (!c || !buf || !out_len) return -1;
    if (capsule_validate(c))    return -1;

    size_t off = 0;

    NEED(2); le_wr16(buf + off, CAPSULE_MAGIC); off += 2;
    NEED(1); buf[off++] = CAPSULE_VERSION;
    NEED(1); buf[off++] = c->flags;
    NEED(4); le_wr32(buf + off, c->uid); off += 4;
    NEED(4); le_wr32(buf + off, c->gid); off += 4;

    size_t nl = strlen(c->name);
    NEED(1 + nl); buf[off++] = (uint8_t)nl; memcpy(buf + off, c->name, nl); off += nl;

    size_t wl = strlen(c->wwwroot);
    NEED(1 + wl); buf[off++] = (uint8_t)wl; memcpy(buf + off, c->wwwroot, wl); off += wl;

    size_t vl = strlen(c->volume);
    NEED(1 + vl); buf[off++] = (uint8_t)vl;
    if (vl) memcpy(buf + off, c->volume, vl);
    off += vl;

    size_t el = strlen(c->exec);
    NEED(1 + el); buf[off++] = (uint8_t)el; memcpy(buf + off, c->exec, el); off += el;

    NEED(1); buf[off++] = c->num_listeners;
    for (uint8_t i = 0; i < c->num_listeners; i++) {
        const capsule_listener_t *l = &c->listeners[i];
        NEED(1); buf[off++] = l->proto;
        NEED(2); le_wr16(buf + off, l->port); off += 2;
        size_t hl = strlen(l->host);
        NEED(1 + hl);
        buf[off++] = (uint8_t)hl;
        if (hl) memcpy(buf + off, l->host, hl);
        off += hl;
    }

    bool has_ext = c->cpu_millis || c->memory_bytes || c->storage_bytes ||
                   c->needs[0] || c->quiesce_hook[0] || c->resume_hook[0] ||
                   c->bundle_zip[0] || c->rootfs[0] || c->kind;
    for (uint8_t i = 0; i < c->num_listeners; i++) {
        if (c->listeners[i].bind_port && c->listeners[i].bind_port != c->listeners[i].port)
            has_ext = true;
    }
    if (has_ext) {
        NEED(2); le_wr16(buf + off, CAPSULE_EXT_MAGIC); off += 2;
        if (c->cpu_millis) {
            uint8_t tmp[4]; le_wr32(tmp, c->cpu_millis);
            if (put_tlv(buf, cap, &off, 1, tmp, sizeof tmp) != 0) return -1;
        }
        if (c->memory_bytes) {
            uint8_t tmp[8]; le_wr64(tmp, c->memory_bytes);
            if (put_tlv(buf, cap, &off, 2, tmp, sizeof tmp) != 0) return -1;
        }
        if (c->storage_bytes) {
            uint8_t tmp[8]; le_wr64(tmp, c->storage_bytes);
            if (put_tlv(buf, cap, &off, 3, tmp, sizeof tmp) != 0) return -1;
        }
        if (put_tlv_str(buf, cap, &off, 4, c->needs) != 0) return -1;
        if (put_tlv_str(buf, cap, &off, 5, c->quiesce_hook) != 0) return -1;
        if (put_tlv_str(buf, cap, &off, 6, c->resume_hook) != 0) return -1;
        if (put_tlv_str(buf, cap, &off, 7, c->bundle_zip) != 0) return -1;
        if (put_tlv_str(buf, cap, &off, 8, c->rootfs) != 0) return -1;
        if (c->kind) {
            uint8_t tmp = c->kind;
            if (put_tlv(buf, cap, &off, 9, &tmp, 1) != 0) return -1;
        }
        for (uint8_t i = 0; i < c->num_listeners; i++) {
            const capsule_listener_t *l = &c->listeners[i];
            if (l->bind_port && l->bind_port != l->port) {
                uint8_t tmp[3] = { i, 0, 0 };
                le_wr16(tmp + 1, l->bind_port);
                if (put_tlv(buf, cap, &off, 32, tmp, sizeof tmp) != 0) return -1;
            }
        }
    }

    *out_len = off;
    return 0;
}
#undef NEED

/* ------------------------------------------------------------------ */
/* Decode                                                              */
/* ------------------------------------------------------------------ */

#define READ_FIELD(dst, max) do {                                       \
        if (off + 1 > len) return -1;                                   \
        size_t _l = buf[off++];                                         \
        if (_l > (max)) return -1;                                      \
        if (off + _l > len) return -1;                                  \
        memcpy((dst), buf + off, _l);                                   \
        (dst)[_l] = '\0';                                               \
        off += _l;                                                      \
    } while (0)

int capsule_decode(const uint8_t *buf, size_t len, capsule_t *out) {
    if (!buf || !out) return -1;
    if (len < 12)     return -1;

    size_t off = 0;
    if (le_rd16(buf) != CAPSULE_MAGIC) return -1;
    off += 2;
    uint8_t version = buf[off++];
    if (version < CAPSULE_VERSION_MIN || version > CAPSULE_VERSION) return -1;

    memset(out, 0, sizeof *out);
    out->flags = buf[off++];
    out->uid   = le_rd32(buf + off); off += 4;
    out->gid   = le_rd32(buf + off); off += 4;

    READ_FIELD(out->name,    CAPSULE_NAME_MAX);
    READ_FIELD(out->wwwroot, CAPSULE_PATH_MAX);
    READ_FIELD(out->volume,  CAPSULE_PATH_MAX);
    READ_FIELD(out->exec,    CAPSULE_PATH_MAX);

    if (off + 1 > len) return -1;
    out->num_listeners = buf[off++];
    if (out->num_listeners > CAPSULE_LISTENERS_MAX) return -1;

    for (uint8_t i = 0; i < out->num_listeners; i++) {
        capsule_listener_t *l = &out->listeners[i];
        if (off + 3 > len) return -1;
        l->proto = buf[off++];
        l->port  = le_rd16(buf + off); off += 2;
        l->bind_port = l->port;
        READ_FIELD(l->host, CAPSULE_NAME_MAX);
    }

    if (off + 2 <= len && le_rd16(buf + off) == CAPSULE_EXT_MAGIC) {
        off += 2;
        while (off + 2 <= len) {
            uint8_t tag = buf[off++];
            uint8_t tl  = buf[off++];
            if (off + tl > len) return -1;
            const uint8_t *v = buf + off;
            switch (tag) {
            case 1:
                if (tl == 4) out->cpu_millis = le_rd32(v);
                break;
            case 2:
                if (tl == 8) out->memory_bytes = le_rd64(v);
                break;
            case 3:
                if (tl == 8) out->storage_bytes = le_rd64(v);
                break;
            case 4:
                if (tl <= CAPSULE_NEEDS_MAX) {
                    memcpy(out->needs, v, tl); out->needs[tl] = '\0';
                }
                break;
            case 5:
                memcpy(out->quiesce_hook, v, tl); out->quiesce_hook[tl] = '\0';
                break;
            case 6:
                memcpy(out->resume_hook, v, tl); out->resume_hook[tl] = '\0';
                break;
            case 7:
                memcpy(out->bundle_zip, v, tl); out->bundle_zip[tl] = '\0';
                break;
            case 8:
                memcpy(out->rootfs, v, tl); out->rootfs[tl] = '\0';
                break;
            case 9:
                if (tl == 1 && v[0] <= CAPSULE_KIND_MAX) out->kind = v[0];
                break;
            case 32:
                if (tl == 3 && v[0] < out->num_listeners)
                    out->listeners[v[0]].bind_port = le_rd16(v + 1);
                break;
            default:
                break;
            }
            off += tl;
        }
        if (off != len) return -1;
    }

    if (capsule_validate(out)) return -1;
    return 0;
}
#undef READ_FIELD

/* ------------------------------------------------------------------ */
/* Card id — stable hash of the name                                  */
/* ------------------------------------------------------------------ */

uint32_t capsule_card_id(const char *name) {
    /* FNV-1a 32-bit, masked into the 22-bit card-id space (picowal). */
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)name; p && *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    /* Reserve card 0 for a future "tombstone of names" index card.
     * Map 0 onto a fixed non-zero slot. */
    uint32_t id = h & 0x3FFFFFu;
    if (id == 0) id = 1;
    return id;
}
