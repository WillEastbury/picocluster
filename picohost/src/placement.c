/*
 * placement.c - encode, decode, and select capsule placement targets.
 *
 * Wire format, little-endian:
 *   [magic:2][version:1][flags:1]
 *   [capsule_len:1][capsule]
 *   [target_count:1]
 *   targets: [node_len:1][node][host_len:1][host]
 */

#include <ctype.h>
#include <stdint.h>
#include <string.h>

#include "placement.h"

static void le_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static uint16_t le_rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static bool valid_capsule_name(const char *s) {
    if (!s || !s[0]) return false;
    size_t n = strlen(s);
    if (n > 63 || s[0] == '-' || s[n - 1] == '-') return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return false;
    }
    return true;
}

static bool valid_node_id(const char *s) {
    if (!s || !s[0]) return false;
    size_t n = strlen(s);
    if (n > PLACEMENT_NODE_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '-' || c == '_' || c == '.' || c == ':'))
            return false;
    }
    return true;
}

static bool valid_host(const char *s) {
    if (!s || !s[0]) return false;
    size_t n = strlen(s);
    if (n > PLACEMENT_HOST_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c == 0x7f || c == '/' || c == '\\') return false;
    }
    return true;
}

const char *placement_validate(const placement_t *p) {
    if (!p) return "null";
    if (!valid_capsule_name(p->capsule)) return "bad capsule name";
    if (p->num_targets > PLACEMENT_TARGETS_MAX) return "too many targets";
    for (uint8_t i = 0; i < p->num_targets; i++) {
        if (!valid_node_id(p->targets[i].node_id)) return "bad node id";
        if (!valid_host(p->targets[i].host)) return "bad host";
        for (uint8_t j = 0; j < i; j++) {
            if (strcmp(p->targets[i].node_id, p->targets[j].node_id) == 0)
                return "duplicate node id";
        }
    }
    return NULL;
}

int placement_encode(const placement_t *p, uint8_t *buf, size_t cap,
                     size_t *out_len) {
    if (!p || !buf || !out_len || placement_validate(p)) return -1;
    size_t off = 0;
#define NEED(n) do { if (off + (n) > cap) return -1; } while (0)
    NEED(4);
    le_wr16(buf + off, PLACEMENT_MAGIC); off += 2;
    buf[off++] = PLACEMENT_VERSION;
    buf[off++] = p->flags;

    size_t capsule_len = strlen(p->capsule);
    NEED(1 + capsule_len + 1);
    buf[off++] = (uint8_t)capsule_len;
    memcpy(buf + off, p->capsule, capsule_len);
    off += capsule_len;
    buf[off++] = p->num_targets;

    for (uint8_t i = 0; i < p->num_targets; i++) {
        size_t node_len = strlen(p->targets[i].node_id);
        size_t host_len = strlen(p->targets[i].host);
        NEED(2 + node_len + host_len);
        buf[off++] = (uint8_t)node_len;
        memcpy(buf + off, p->targets[i].node_id, node_len);
        off += node_len;
        buf[off++] = (uint8_t)host_len;
        memcpy(buf + off, p->targets[i].host, host_len);
        off += host_len;
    }
#undef NEED
    *out_len = off;
    return 0;
}

static int read_field(const uint8_t *buf, size_t len, size_t *off,
                      char *out, size_t max) {
    if (*off >= len) return -1;
    size_t n = buf[(*off)++];
    if (n > max || *off + n > len) return -1;
    memcpy(out, buf + *off, n);
    out[n] = '\0';
    *off += n;
    return 0;
}

int placement_decode(const uint8_t *buf, size_t len, placement_t *out) {
    if (!buf || !out || len < 6) return -1;
    if (le_rd16(buf) != PLACEMENT_MAGIC || buf[2] != PLACEMENT_VERSION)
        return -1;

    memset(out, 0, sizeof *out);
    out->flags = buf[3];
    size_t off = 4;
    if (read_field(buf, len, &off, out->capsule,
                   sizeof out->capsule - 1) != 0)
        return -1;
    if (off >= len) return -1;
    out->num_targets = buf[off++];
    if (out->num_targets > PLACEMENT_TARGETS_MAX) return -1;

    for (uint8_t i = 0; i < out->num_targets; i++) {
        if (read_field(buf, len, &off, out->targets[i].node_id,
                       PLACEMENT_NODE_MAX) != 0)
            return -1;
        if (read_field(buf, len, &off, out->targets[i].host,
                       PLACEMENT_HOST_MAX) != 0)
            return -1;
    }
    if (off != len || placement_validate(out)) return -1;
    return 0;
}

bool placement_contains_node(const placement_t *p, const char *node_id) {
    if (!p || !node_id) return false;
    for (uint8_t i = 0; i < p->num_targets; i++) {
        if (strcmp(p->targets[i].node_id, node_id) == 0) return true;
    }
    return false;
}

const placement_target_t *placement_select_target(const placement_t *p,
                                                   const char *local_node_id) {
    if (!p || p->num_targets == 0) return NULL;
    if (local_node_id) {
        for (uint8_t i = 0; i < p->num_targets; i++) {
            if (strcmp(p->targets[i].node_id, local_node_id) == 0)
                return &p->targets[i];
        }
    }
    return &p->targets[0];
}
