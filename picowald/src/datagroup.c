/*
 * datagroup.c — encode / decode / validate the data-group assignment
 * card schema (see datagroup.h).
 *
 * All multi-byte fields little-endian. Encoder bounds-checks every
 * write; decoder verifies magic + version + each length prefix before
 * reading. No allocation. LE helpers are duplicated locally (matching
 * capsule.c / placement.c) so this file is self-contained whether it is
 * compiled into the picowald daemon or into libpicowal.a.
 */

#include <ctype.h>
#include <stdint.h>
#include <string.h>

#include "datagroup.h"

static void le_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}
static void le_wr64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xFF);
}
static uint16_t le_rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static uint64_t le_rd64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

/* ------------------------------------------------------------------ */
/* Validation                                                          */
/* ------------------------------------------------------------------ */

static bool valid_group(const char *s) {
    if (!s || !*s) return false;
    size_t n = strlen(s);
    if (n > DATAGROUP_GROUP_MAX) return false;
    if (s[0] == '-' || s[n - 1] == '-') return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return false;
    }
    return true;
}

static bool valid_node(const char *s) {
    if (!s || !*s) return false;
    size_t n = strlen(s);
    if (n > DATAGROUP_NODE_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '-' || c == '_' || c == '.' || c == ':'))
            return false;
    }
    return true;
}

static bool valid_host(const char *s) {
    if (!s || !*s) return false;
    size_t n = strlen(s);
    if (n > DATAGROUP_ADDR_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c == 0x7f || c == '/' || c == '\\') return false;
    }
    return true;
}

static bool valid_prefix(const char *s) {
    if (!s || !*s) return false;             /* required, e.g. "/repl/" */
    size_t n = strlen(s);
    if (n > DATAGROUP_PREFIX_MAX) return false;
    if (s[0] != '/') return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c == 0x7f) return false;
    }
    return true;
}

const char *datagroup_validate(const datagroup_t *d) {
    if (!d)                                     return "null";
    if (!valid_group(d->group))                 return "bad group";
    if (!valid_node(d->primary_node))           return "bad primary node";
    if (!valid_host(d->primary_host))           return "bad primary host";
    if (d->primary_port == 0)                   return "bad primary port";
    if (!valid_prefix(d->repl_prefix))          return "bad repl prefix";
    if (d->num_followers > DATAGROUP_FOLLOWERS_MAX) return "too many followers";
    for (uint8_t i = 0; i < d->num_followers; i++) {
        if (!valid_node(d->followers[i].node_id)) return "bad follower node";
        if (!valid_host(d->followers[i].host))    return "bad follower host";
        if (strcmp(d->followers[i].node_id, d->primary_node) == 0)
            return "follower duplicates primary";
        for (uint8_t j = 0; j < i; j++) {
            if (strcmp(d->followers[i].node_id, d->followers[j].node_id) == 0)
                return "duplicate follower node";
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Encode                                                              */
/* ------------------------------------------------------------------ */

#define NEED(n) do { if (off + (n) > cap) return -1; } while (0)

static int put_str(uint8_t *buf, size_t cap, size_t *off, const char *s) {
    size_t n = strlen(s);
    if (n > 255) return -1;
    if (*off + 1 + n > cap) return -1;
    buf[(*off)++] = (uint8_t)n;
    if (n) memcpy(buf + *off, s, n);
    *off += n;
    return 0;
}

int datagroup_encode(const datagroup_t *d, uint8_t *buf, size_t cap, size_t *out_len) {
    if (!d || !buf || !out_len) return -1;
    if (datagroup_validate(d))  return -1;

    size_t off = 0;
    NEED(2); le_wr16(buf + off, DATAGROUP_MAGIC); off += 2;
    NEED(1); buf[off++] = DATAGROUP_VERSION;
    NEED(1); buf[off++] = d->flags;
    NEED(8); le_wr64(buf + off, d->epoch); off += 8;

    if (put_str(buf, cap, &off, d->group)        != 0) return -1;
    if (put_str(buf, cap, &off, d->primary_node) != 0) return -1;
    if (put_str(buf, cap, &off, d->primary_host) != 0) return -1;
    NEED(2); le_wr16(buf + off, d->primary_port); off += 2;
    if (put_str(buf, cap, &off, d->repl_prefix)  != 0) return -1;

    NEED(1); buf[off++] = d->num_followers;
    for (uint8_t i = 0; i < d->num_followers; i++) {
        if (put_str(buf, cap, &off, d->followers[i].node_id) != 0) return -1;
        if (put_str(buf, cap, &off, d->followers[i].host)    != 0) return -1;
    }

    *out_len = off;
    return 0;
}
#undef NEED

/* ------------------------------------------------------------------ */
/* Decode                                                              */
/* ------------------------------------------------------------------ */

static int read_field(const uint8_t *buf, size_t len, size_t *off,
                      char *out, size_t max) {
    if (*off + 1 > len) return -1;
    size_t n = buf[(*off)++];
    if (n > max || *off + n > len) return -1;
    memcpy(out, buf + *off, n);
    out[n] = '\0';
    *off += n;
    return 0;
}

int datagroup_decode(const uint8_t *buf, size_t len, datagroup_t *out) {
    if (!buf || !out) return -1;
    if (len < 14)     return -1;

    size_t off = 0;
    if (le_rd16(buf) != DATAGROUP_MAGIC) return -1;
    off += 2;
    if (buf[off++] != DATAGROUP_VERSION) return -1;

    memset(out, 0, sizeof *out);
    out->flags = buf[off++];
    out->epoch = le_rd64(buf + off); off += 8;

    if (read_field(buf, len, &off, out->group,        DATAGROUP_GROUP_MAX) != 0) return -1;
    if (read_field(buf, len, &off, out->primary_node, DATAGROUP_NODE_MAX)  != 0) return -1;
    if (read_field(buf, len, &off, out->primary_host, DATAGROUP_ADDR_MAX)  != 0) return -1;
    if (off + 2 > len) return -1;
    out->primary_port = le_rd16(buf + off); off += 2;
    if (read_field(buf, len, &off, out->repl_prefix,  DATAGROUP_PREFIX_MAX) != 0) return -1;

    if (off + 1 > len) return -1;
    out->num_followers = buf[off++];
    if (out->num_followers > DATAGROUP_FOLLOWERS_MAX) return -1;
    for (uint8_t i = 0; i < out->num_followers; i++) {
        if (read_field(buf, len, &off, out->followers[i].node_id, DATAGROUP_NODE_MAX) != 0) return -1;
        if (read_field(buf, len, &off, out->followers[i].host,    DATAGROUP_ADDR_MAX) != 0) return -1;
    }

    if (off != len) return -1;
    if (datagroup_validate(out)) return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Card id — stable hash of the group name (matches capsule_card_id)   */
/* ------------------------------------------------------------------ */

uint32_t datagroup_card_id(const char *group) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)group; p && *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    uint32_t id = h & 0x3FFFFFu;
    if (id == 0) id = 1;
    return id;
}

bool datagroup_is_primary(const datagroup_t *d, const char *node_id) {
    if (!d || !node_id) return false;
    return strcmp(d->primary_node, node_id) == 0;
}

bool datagroup_is_follower(const datagroup_t *d, const char *node_id) {
    if (!d || !node_id) return false;
    for (uint8_t i = 0; i < d->num_followers; i++) {
        if (strcmp(d->followers[i].node_id, node_id) == 0) return true;
    }
    return false;
}
