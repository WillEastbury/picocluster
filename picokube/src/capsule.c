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
/* LE helpers — duplicated rather than shared, picokube and picowald  */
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
static uint16_t le_rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static uint32_t le_rd32(const uint8_t *p) {
    return  (uint32_t)p[0]
         | ((uint32_t)p[1] <<  8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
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

const char *capsule_validate(const capsule_t *c) {
    if (!c)                                            return "null";
    if (!valid_name(c->name))                          return "bad name";
    if (c->uid == 0)                                   return "uid must be non-zero";
    if (c->gid == 0)                                   return "gid must be non-zero";
    if (!valid_abs_path_or_empty(c->wwwroot, false))   return "bad wwwroot";
    if (!valid_abs_path_or_empty(c->exec,    false))   return "bad exec";
    if (!valid_abs_path_or_empty(c->volume,  true))    return "bad volume";
    if (c->num_listeners > CAPSULE_LISTENERS_MAX)      return "too many listeners";
    for (uint8_t i = 0; i < c->num_listeners; i++) {
        const capsule_listener_t *l = &c->listeners[i];
        if (l->port == 0)                              return "bad listener port";
        if (l->proto > CAPSULE_PROTO_HTTPS_OFFLOAD)    return "bad listener proto";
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
    if (buf[off++] != CAPSULE_VERSION) return -1;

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
        READ_FIELD(l->host, CAPSULE_NAME_MAX);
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
