/*
 * control.c — picohost Unix-socket control plane.
 *
 * Single-threaded poll loop. One request per connection, fixed-size
 * buffers, no chunked encoding, no keep-alive. Bodies cap at
 * CAP_BODY_MAX so a malformed PUT can't OOM the daemon.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <poll.h>

#include "picowald.h"
#include "picowal_client.h"
#include "picohost.h"
#include "capsule.h"
#include "control.h"
#include "cluster_link.h"
#include "datagroup.h"
#include "gossip.h"
#include "placement.h"

#define CAP_HEAD_MAX   2048
#define CAP_BODY_MAX   (16 * 1024)

static pthread_t g_thread;
static int       g_listen_fd = -1;
static int       g_stopfd[2] = {-1, -1};
static volatile int g_running = 0;
static char      g_sock_path[256];
static picowal_client_t *g_state;

static int json_escape(const char *in, char *out, size_t cap);

/* ------------------------------------------------------------------ */
/* Tiny HTTP helpers                                                  */
/* ------------------------------------------------------------------ */

static void send_status(int fd, int code, const char *reason,
                        const char *ctype, const void *body, size_t blen)
{
    char hdr[256];
    int n = snprintf(hdr, sizeof hdr,
        "HTTP/1.0 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Connection: close\r\n\r\n",
        code, reason, ctype, blen);
    if (n <= 0) return;
    (void)!write(fd, hdr, (size_t)n);
    if (blen) (void)!write(fd, body, blen);
}

static void send_text(int fd, int code, const char *reason, const char *s) {
    send_status(fd, code, reason, "text/plain", s, strlen(s));
}

static void send_json(int fd, int code, const char *reason, const char *s) {
    send_status(fd, code, reason, "application/json", s, strlen(s));
}

static void send_404(int fd) { send_text(fd, 404, "Not Found",        "not found\n"); }
static void send_400(int fd, const char *why) {
    char buf[256];
    snprintf(buf, sizeof buf, "bad request: %s\n", why);
    send_text(fd, 400, "Bad Request", buf);
}
static void send_500(int fd, const char *why) {
    char buf[256];
    snprintf(buf, sizeof buf, "internal error: %s\n", why);
    send_text(fd, 500, "Internal Server Error", buf);
}

/* Cluster write fencing: when the local picowald is a follower a
 * mutation comes back NOT_LEADER with a leader hint; surface it as a
 * 421 so the caller can retry against the leader. NO_QUORUM (leader but
 * no majority) becomes a 503. Returns true if it emitted a response. */
static bool handled_write_redirect(int fd, picowal_api_status_t st,
                                   const picowal_leader_hint_t *hint) {
    if (st == PICOWAL_API_OK) return false;
    if (hint && hint->not_leader) {
        char id_e[160] = "", addr_e[160] = "";
        (void)json_escape(hint->leader_id, id_e, sizeof id_e);
        (void)json_escape(hint->leader_addr, addr_e, sizeof addr_e);
        char out[512];
        snprintf(out, sizeof out,
            "{\"error\":\"not leader\",\"leader\":\"%s\",\"leader_address\":\"%s\","
            "\"leader_port\":%u,\"term\":%llu}\n",
            hint->leader_known ? id_e : "", hint->leader_known ? addr_e : "",
            hint->leader_port, (unsigned long long)hint->term);
        send_json(fd, 421, "Misdirected Request", out);
        return true;
    }
    if (hint && hint->no_quorum) {
        send_text(fd, 503, "Service Unavailable",
                  "cluster has no quorum; write rejected\n");
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* JSON helpers — minimal, single-pass escaping for capsule fields.   */
/* ------------------------------------------------------------------ */

static int json_escape(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const char *p = in; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (o + 7 >= cap) return -1;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (c < 0x20)  { o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c); }
        else                { out[o++] = (char)c; }
    }
    out[o] = '\0';
    return (int)o;
}

static int capsule_to_json(const capsule_t *c, char *out, size_t cap) {
    char name_e[256], www_e[1024], vol_e[1024], exec_e[1024];
    char needs_e[256], quiesce_e[1024], resume_e[1024];
    char bundle_e[1024], rootfs_e[1024];
    if (json_escape(c->name,    name_e, sizeof name_e) < 0) return -1;
    if (json_escape(c->wwwroot, www_e,  sizeof www_e)  < 0) return -1;
    if (json_escape(c->volume,  vol_e,  sizeof vol_e)  < 0) return -1;
    if (json_escape(c->exec,    exec_e, sizeof exec_e) < 0) return -1;
    if (json_escape(c->needs,   needs_e, sizeof needs_e) < 0) return -1;
    if (json_escape(c->quiesce_hook, quiesce_e, sizeof quiesce_e) < 0) return -1;
    if (json_escape(c->resume_hook,  resume_e,  sizeof resume_e)  < 0) return -1;
    if (json_escape(c->bundle_zip, bundle_e, sizeof bundle_e) < 0) return -1;
    if (json_escape(c->rootfs, rootfs_e, sizeof rootfs_e) < 0) return -1;

    int n = snprintf(out, cap,
        "{\"name\":\"%s\",\"kind\":\"%s\",\"uid\":%u,\"gid\":%u,\"enabled\":%s,"
        "\"wwwroot\":\"%s\",\"volume\":\"%s\",\"exec\":\"%s\","
        "\"bundle\":\"%s\",\"rootfs\":\"%s\","
        "\"resources\":{\"cpu_millis\":%u,\"memory_bytes\":%llu,"
        "\"storage_bytes\":%llu,\"needs\":\"%s\"},"
        "\"hooks\":{\"quiesce\":\"%s\",\"resume\":\"%s\"},"
        "\"listeners\":[",
        name_e, c->kind == CAPSULE_KIND_PICOWEB ? "picoweb" : "generic",
        c->uid, c->gid,
        (c->flags & CAPSULE_FLAG_ENABLED) ? "true" : "false",
        www_e, vol_e, exec_e, bundle_e, rootfs_e,
        c->cpu_millis,
        (unsigned long long)c->memory_bytes,
        (unsigned long long)c->storage_bytes,
        needs_e, quiesce_e, resume_e);
    if (n < 0 || (size_t)n >= cap) return -1;
    size_t off = (size_t)n;

    for (uint8_t i = 0; i < c->num_listeners; i++) {
        const capsule_listener_t *l = &c->listeners[i];
        char host_e[256];
        if (json_escape(l->host, host_e, sizeof host_e) < 0) return -1;
        const char *proto = (l->proto == CAPSULE_PROTO_HTTP) ? "http"
                        : (l->proto == CAPSULE_PROTO_HTTPS_PASSTHRU) ? "https-passthrough"
                        : (l->proto == CAPSULE_PROTO_HTTPS_OFFLOAD) ? "https-offload"
                        : (l->proto == CAPSULE_PROTO_TCP) ? "tcp"
                        : "udp";
        n = snprintf(out + off, cap - off,
            "%s{\"proto\":\"%s\",\"port\":%u,\"host\":\"%s\",\"bind_port\":%u}",
            i ? "," : "", proto, l->port, host_e, l->bind_port);
        if (n < 0 || (size_t)(off + n) >= cap) return -1;
        off += (size_t)n;
    }

    n = snprintf(out + off, cap - off, "]}\n");
    if (n < 0 || (size_t)(off + n) >= cap) return -1;
    return (int)(off + n);
}

static int placement_to_json(const placement_t *p, char *out, size_t cap) {
    char capsule_e[256];
    if (json_escape(p->capsule, capsule_e, sizeof capsule_e) < 0) return -1;
    int n = snprintf(out, cap, "{\"capsule\":\"%s\",\"targets\":[", capsule_e);
    if (n < 0 || (size_t)n >= cap) return -1;
    size_t off = (size_t)n;
    for (uint8_t i = 0; i < p->num_targets; i++) {
        char node_e[256], host_e[1024];
        if (json_escape(p->targets[i].node_id, node_e, sizeof node_e) < 0 ||
            json_escape(p->targets[i].host, host_e, sizeof host_e) < 0)
            return -1;
        n = snprintf(out + off, cap - off,
                     "%s{\"node\":\"%s\",\"host\":\"%s\"}",
                     i ? "," : "", node_e, host_e);
        if (n < 0 || (size_t)n >= cap - off) return -1;
        off += (size_t)n;
    }
    n = snprintf(out + off, cap - off, "]}\n");
    if (n < 0 || (size_t)n >= cap - off) return -1;
    return (int)(off + (size_t)n);
}

/* ------------------------------------------------------------------ */
/* Request parsing                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    char    method[8];
    char    path[256];
    size_t  content_length;
    size_t  header_bytes;
} req_t;

static int parse_request(const char *head, size_t head_len, req_t *r) {
    memset(r, 0, sizeof *r);

    /* First line: METHOD SP PATH SP VER CRLF */
    const char *eol = memmem(head, head_len, "\r\n", 2);
    if (!eol) return -1;
    size_t line_len = (size_t)(eol - head);
    if (line_len < 5 || line_len > 1024) return -1;

    size_t sp1 = 0;
    while (sp1 < line_len && head[sp1] != ' ') sp1++;
    if (sp1 == 0 || sp1 >= sizeof r->method) return -1;
    memcpy(r->method, head, sp1);

    size_t pstart = sp1 + 1;
    size_t sp2    = pstart;
    while (sp2 < line_len && head[sp2] != ' ') sp2++;
    if (sp2 == pstart || (sp2 - pstart) >= sizeof r->path) return -1;
    memcpy(r->path, head + pstart, sp2 - pstart);

    /* Walk headers for Content-Length */
    const char *cur = eol + 2;
    while (cur < head + head_len) {
        const char *next = memmem(cur, (size_t)((head + head_len) - cur), "\r\n", 2);
        if (!next) return -1;
        size_t L = (size_t)(next - cur);
        if (L == 0) {
            r->header_bytes = (size_t)((next + 2) - head);
            return 0;
        }
        if (L > 17 && strncasecmp(cur, "Content-Length:", 15) == 0) {
            const char *v = cur + 15;
            while (v < next && (*v == ' ' || *v == '\t')) v++;
            char num[32] = {0};
            size_t nl = (size_t)(next - v);
            if (nl >= sizeof num) return -1;
            memcpy(num, v, nl);
            char *end = NULL;
            unsigned long n = strtoul(num, &end, 10);
            if (!end || n > CAP_BODY_MAX) return -1;
            r->content_length = (size_t)n;
        }
        cur = next + 2;
    }
    return -1;  /* no terminating blank line */
}

/* Read at most max bytes, growing until either a CRLFCRLF is found or
 * we hit max. Returns total bytes read, or -1. */
static ssize_t read_full(int fd, void *buf, size_t need) {
    size_t got = 0;
    uint8_t *p = (uint8_t *)buf;
    while (got < need) {
        ssize_t r = read(fd, p + got, need - got);
        if (r == 0) return (ssize_t)got;
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        got += (size_t)r;
    }
    return (ssize_t)got;
}

/* ------------------------------------------------------------------ */
/* Route handlers                                                     */
/* ------------------------------------------------------------------ */

static void handle_capsules_list(int fd) {
    uint32_t ids[1024];
    uint32_t n = 0;
    picowal_client_list(g_state, PICOHOST_PACK_CAPSULES, ids, 1024, &n);

    /* Build JSON: [{"name":..,"card":..}, ...] */
    char out[16384];
    size_t off = 0;
    int w = snprintf(out + off, sizeof out - off, "[");
    if (w < 0) { send_500(fd, "json"); return; }
    off += (size_t)w;

    bool first = true;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t  buf[4096];
        uint32_t got = 0;
        if (picowal_client_get(g_state, PICOHOST_PACK_CAPSULES, ids[i],
                               buf, sizeof buf, &got) != PICOWAL_API_OK) continue;
        capsule_t c;
        if (capsule_decode(buf, got, &c) != 0) continue;
        char one[4096];
        if (capsule_to_json(&c, one, sizeof one) < 0) continue;
        /* strip trailing newline added by capsule_to_json */
        size_t ol = strlen(one);
        if (ol && one[ol - 1] == '\n') one[--ol] = '\0';
        if (off + ol + 2 >= sizeof out) break;
        if (!first) out[off++] = ',';
        first = false;
        memcpy(out + off, one, ol); off += ol;
    }
    if (off + 3 >= sizeof out) { send_500(fd, "json overflow"); return; }
    out[off++] = ']';
    out[off++] = '\n';
    out[off]   = '\0';
    send_json(fd, 200, "OK", out);
}

static void handle_capsule_get(int fd, const char *name) {
    uint32_t cid = capsule_card_id(name);
    uint8_t  buf[4096];
    uint32_t got = 0;
    picowal_api_status_t st = picowal_client_get(g_state, PICOHOST_PACK_CAPSULES, cid,
                                                 buf, sizeof buf, &got);
    if (st == PICOWAL_API_NOT_FOUND) { send_404(fd); return; }
    if (st != PICOWAL_API_OK)        { send_500(fd, "get"); return; }
    capsule_t c;
    if (capsule_decode(buf, got, &c) != 0) { send_500(fd, "decode"); return; }
    /* Defence in depth: if a name collision yielded a different
     * stored name on the same card id, treat it as 404. */
    if (strcmp(c.name, name) != 0) { send_404(fd); return; }
    char out[4096];
    if (capsule_to_json(&c, out, sizeof out) < 0) { send_500(fd, "json"); return; }
    send_json(fd, 200, "OK", out);
}

static void handle_capsule_put(int fd, const char *name,
                               const uint8_t *body, size_t blen)
{
    capsule_t c;
    if (capsule_decode(body, blen, &c) != 0) { send_400(fd, "decode"); return; }
    if (strcmp(c.name, name) != 0) {
        send_400(fd, "name in URL does not match card");
        return;
    }
    uint32_t cid = capsule_card_id(name);
    picowal_leader_hint_t hint;
    picowal_api_status_t st = picowal_client_put_ex(g_state, PICOHOST_PACK_CAPSULES,
                                                    cid, body, (uint32_t)blen, &hint);
    if (handled_write_redirect(fd, st, &hint)) return;
    if (st != PICOWAL_API_OK) { send_500(fd, "put"); return; }
    char out[4096];
    if (capsule_to_json(&c, out, sizeof out) < 0) { send_500(fd, "json"); return; }
    send_json(fd, 200, "OK", out);
}

static void handle_capsule_delete(int fd, const char *name) {
    uint32_t cid = capsule_card_id(name);
    picowal_leader_hint_t hint;
    picowal_api_status_t st = picowal_client_delete_ex(g_state, PICOHOST_PACK_CAPSULES,
                                                       cid, &hint);
    if (handled_write_redirect(fd, st, &hint)) return;
    if (st == PICOWAL_API_NOT_FOUND) { send_404(fd); return; }
    if (st != PICOWAL_API_OK)        { send_500(fd, "delete"); return; }
    st = picowal_client_delete(g_state, PICOHOST_PACK_PLACEMENTS, cid);
    if (st != PICOWAL_API_OK && st != PICOWAL_API_NOT_FOUND)
        fprintf(stderr, "picohost: failed to delete placement for %s\n", name);
    send_text(fd, 200, "OK", "deleted\n");
}

static void handle_placements_list(int fd) {
    uint32_t ids[1024];
    uint32_t n = 0;
    picowal_client_list(g_state, PICOHOST_PACK_PLACEMENTS, ids, 1024, &n);
    char out[16384];
    size_t off = 0;
    out[off++] = '[';
    bool first = true;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t buf[4096];
        uint32_t got = 0;
        if (picowal_client_get(g_state, PICOHOST_PACK_PLACEMENTS, ids[i],
                               buf, sizeof buf, &got) != PICOWAL_API_OK)
            continue;
        placement_t p;
        if (placement_decode(buf, got, &p) != 0 ||
            capsule_card_id(p.capsule) != ids[i])
            continue;
        char one[4096];
        if (placement_to_json(&p, one, sizeof one) < 0) continue;
        size_t one_len = strlen(one);
        if (one_len && one[one_len - 1] == '\n') one_len--;
        size_t comma_len = first ? 0u : 1u;
        if (off + comma_len + one_len + 3 > sizeof out) break;
        if (!first) out[off++] = ',';
        first = false;
        memcpy(out + off, one, one_len);
        off += one_len;
    }
    if (off + 3 > sizeof out) {
        send_500(fd, "placement json overflow");
        return;
    }
    out[off++] = ']';
    out[off++] = '\n';
    out[off] = '\0';
    send_json(fd, 200, "OK", out);
}

static const char *gossip_state_text(gossip_peer_state_t s) {
    switch (s) {
    case GOSSIP_PEER_ALIVE:   return "alive";
    case GOSSIP_PEER_SUSPECT: return "suspect";
    case GOSSIP_PEER_DEAD:    return "dead";
    default:                  return "unknown";
    }
}

/* Serialise the local picowald raft status (from the cluster link) as
 * a JSON object. Returns bytes written, or -1 on overflow. When
 * clustering is disabled this is just {"enabled":false}. */
static int cluster_status_json(char *out, size_t cap) {
    picohost_cluster_status_t s;
    if (picohost_cluster_link_status(&s) != 0)
        return snprintf(out, cap, "{\"enabled\":false}");
    char node_e[160] = "", lead_e[160] = "";
    (void)json_escape(s.node_id, node_e, sizeof node_e);
    (void)json_escape(s.leader_id, lead_e, sizeof lead_e);
    int n = snprintf(out, cap,
        "{\"enabled\":true,\"node_id\":\"%s\",\"role\":\"%s\",\"term\":%llu,"
        "\"leader\":\"%s\",\"have_quorum\":%s,\"commit_index\":%llu,"
        "\"applied_index\":%llu,\"last_log_index\":%llu,\"snapshot_index\":%llu,"
        "\"cluster_id\":\"%016llx\",\"voter_count\":%d,\"member_count\":%d,\"members\":[",
        node_e, picohost_cluster_role_name(s.role), (unsigned long long)s.term,
        lead_e, s.have_quorum ? "true" : "false",
        (unsigned long long)s.commit_index, (unsigned long long)s.applied_index,
        (unsigned long long)s.last_log_index, (unsigned long long)s.snapshot_index,
        (unsigned long long)s.cluster_id, s.voter_count, s.member_count);
    if (n < 0 || (size_t)n >= cap) return -1;
    size_t off = (size_t)n;
    for (int i = 0; i < s.member_count && i < PICOHOST_CLUSTER_MAX_MEMBERS; i++) {
        char mid[160] = "";
        (void)json_escape(s.members[i].node_id, mid, sizeof mid);
        int m = snprintf(out + off, cap - off,
            "%s{\"node_id\":\"%s\",\"voter\":%s,\"reachable\":%s,\"match_index\":%llu}",
            i ? "," : "", mid, s.members[i].voter ? "true" : "false",
            s.members[i].reachable ? "true" : "false",
            (unsigned long long)s.members[i].match_index);
        if (m < 0 || off + (size_t)m + 2 >= cap) break;
        off += (size_t)m;
    }
    int t = snprintf(out + off, cap - off, "]}");
    if (t < 0 || off + (size_t)t >= cap) return -1;
    return (int)(off + (size_t)t);
}

static void handle_cluster_status(int fd) {
    char out[8192];
    if (cluster_status_json(out, sizeof out) < 0) { send_500(fd, "cluster json"); return; }
    send_json(fd, 200, "OK", out);
}

static void handle_nodes_list(int fd) {
    picohost_gossip_member_view_t members[GOSSIP_MAX_MEMBERS];
    int count = 0;
    char owner[GOSSIP_NODE_ID_MAX + 1] = {0};
    bool enabled = picohost_gossip_snapshot(members, GOSSIP_MAX_MEMBERS, &count, owner) == 0;

    char owner_e[GOSSIP_NODE_ID_MAX * 2 + 4];
    if (json_escape(owner, owner_e, sizeof owner_e) < 0) owner_e[0] = '\0';

    char out[16384];
    int n = snprintf(out, sizeof out, "{\"enabled\":%s,\"bootstrap_owner\":\"%s\",\"nodes\":[",
                     enabled ? "true" : "false", owner_e);
    if (n < 0 || (size_t)n >= sizeof out) { send_500(fd, "nodes json overflow"); return; }
    size_t off = (size_t)n;

    for (int i = 0; i < count; i++) {
        const picohost_gossip_member_view_t *m = &members[i];
        char node_e[GOSSIP_NODE_ID_MAX * 2 + 4], addr_e[GOSSIP_ADDRESS_MAX * 2 + 4];
        if (json_escape(m->node_id, node_e, sizeof node_e) < 0) continue;
        if (json_escape(m->address, addr_e, sizeof addr_e) < 0) continue;
        char one[512];
        int one_len = snprintf(one, sizeof one,
            "%s{\"node_id\":\"%s\",\"address\":\"%s\",\"gossip_port\":%u,"
            "\"repl_port\":%u,\"incarnation\":%u,\"age_seconds\":%u,"
            "\"state\":\"%s\",\"self\":%s}",
            i == 0 ? "" : ",", node_e, addr_e, m->gossip_port, m->repl_port,
            m->incarnation, m->age_seconds, gossip_state_text(m->state),
            m->is_self ? "true" : "false");
        if (one_len < 0 || off + (size_t)one_len + 3 > sizeof out) break;
        memcpy(out + off, one, (size_t)one_len);
        off += (size_t)one_len;
    }
    /* Append the local raft status so operators see leadership/term/
     * quorum alongside gossip membership in one call. */
    if (off + 14 > sizeof out) { send_500(fd, "nodes json overflow"); return; }
    out[off++] = ']';
    memcpy(out + off, ",\"cluster\":", 11); off += 11;
    int cn = cluster_status_json(out + off, sizeof out - off - 2);
    if (cn < 0) { send_500(fd, "nodes json overflow"); return; }
    off += (size_t)cn;
    out[off++] = '}'; out[off++] = '\n'; out[off] = '\0';
    send_json(fd, 200, "OK", out);
}

static void handle_placement_get(int fd, const char *name) {
    uint32_t cid = capsule_card_id(name);
    uint8_t buf[4096];
    uint32_t got = 0;
    picowal_api_status_t st = picowal_client_get(g_state, PICOHOST_PACK_PLACEMENTS,
                                                 cid, buf, sizeof buf, &got);
    if (st == PICOWAL_API_NOT_FOUND) { send_404(fd); return; }
    if (st != PICOWAL_API_OK) { send_500(fd, "get placement"); return; }
    placement_t p;
    if (placement_decode(buf, got, &p) != 0 || strcmp(p.capsule, name) != 0) {
        send_500(fd, "decode placement");
        return;
    }
    char out[4096];
    if (placement_to_json(&p, out, sizeof out) < 0) {
        send_500(fd, "placement json");
        return;
    }
    send_json(fd, 200, "OK", out);
}

static void handle_placement_put(int fd, const char *name,
                                 const uint8_t *body, size_t blen) {
    placement_t p;
    if (placement_decode(body, blen, &p) != 0) {
        send_400(fd, "decode placement");
        return;
    }
    if (strcmp(p.capsule, name) != 0) {
        send_400(fd, "name in URL does not match placement");
        return;
    }
    uint32_t cid = capsule_card_id(name);
    uint8_t capsule_buf[4096];
    uint32_t capsule_len = 0;
    if (picowal_client_get(g_state, PICOHOST_PACK_CAPSULES, cid, capsule_buf,
                           sizeof capsule_buf, &capsule_len) != PICOWAL_API_OK) {
        send_404(fd);
        return;
    }
    capsule_t capsule;
    if (capsule_decode(capsule_buf, capsule_len, &capsule) != 0 ||
        strcmp(capsule.name, name) != 0) {
        send_404(fd);
        return;
    }
    picowal_leader_hint_t hint;
    picowal_api_status_t st = picowal_client_put_ex(g_state, PICOHOST_PACK_PLACEMENTS,
                                                    cid, body, (uint32_t)blen, &hint);
    if (handled_write_redirect(fd, st, &hint)) return;
    if (st != PICOWAL_API_OK) {
        send_500(fd, "put placement");
        return;
    }
    char out[4096];
    if (placement_to_json(&p, out, sizeof out) < 0) {
        send_500(fd, "placement json");
        return;
    }
    send_json(fd, 200, "OK", out);
}

static void handle_placement_delete(int fd, const char *name) {
    uint32_t cid = capsule_card_id(name);
    picowal_leader_hint_t hint;
    picowal_api_status_t st = picowal_client_delete_ex(g_state,
                                                       PICOHOST_PACK_PLACEMENTS, cid, &hint);
    if (handled_write_redirect(fd, st, &hint)) return;
    if (st == PICOWAL_API_NOT_FOUND) { send_404(fd); return; }
    if (st != PICOWAL_API_OK) { send_500(fd, "delete placement"); return; }
    send_text(fd, 200, "OK", "deleted\n");
}

/* ------------------------------------------------------------------ */
/* Data-group assignments (read-only over the control API; the reconciler
 * owns writes). */
/* ------------------------------------------------------------------ */

static int datagroup_to_json(const datagroup_t *d, char *out, size_t cap) {
    char grp[160], pn[160], ph[160];
    (void)json_escape(d->group, grp, sizeof grp);
    (void)json_escape(d->primary_node, pn, sizeof pn);
    (void)json_escape(d->primary_host, ph, sizeof ph);
    int n = snprintf(out, cap,
        "{\"group\":\"%s\",\"epoch\":%llu,\"assigned\":%s,\"primary_node\":\"%s\","
        "\"primary_host\":\"%s\",\"primary_port\":%u,\"repl_prefix\":\"%s\",\"followers\":[",
        grp, (unsigned long long)d->epoch,
        (d->flags & DATAGROUP_FLAG_ASSIGNED) ? "true" : "false",
        pn, ph, d->primary_port, d->repl_prefix);
    if (n < 0 || (size_t)n >= cap) return -1;
    size_t off = (size_t)n;
    for (uint8_t i = 0; i < d->num_followers; i++) {
        char fn[160], fh[160];
        (void)json_escape(d->followers[i].node_id, fn, sizeof fn);
        (void)json_escape(d->followers[i].host, fh, sizeof fh);
        int m = snprintf(out + off, cap - off, "%s{\"node_id\":\"%s\",\"host\":\"%s\"}",
                         i ? "," : "", fn, fh);
        if (m < 0 || off + (size_t)m + 3 >= cap) return -1;
        off += (size_t)m;
    }
    int t = snprintf(out + off, cap - off, "]}\n");
    if (t < 0 || off + (size_t)t >= cap) return -1;
    return (int)(off + (size_t)t);
}

static void handle_datagroups_list(int fd) {
    uint32_t ids[1024];
    uint32_t n = 0;
    picowal_client_list(g_state, PICOHOST_PACK_DATAGROUPS, ids, 1024, &n);
    char out[16384];
    size_t off = 0;
    out[off++] = '[';
    bool first = true;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t buf[512];
        uint32_t got = 0;
        if (picowal_client_get(g_state, PICOHOST_PACK_DATAGROUPS, ids[i],
                               buf, sizeof buf, &got) != PICOWAL_API_OK)
            continue;
        datagroup_t d;
        if (datagroup_decode(buf, got, &d) != 0) continue;
        char one[2048];
        if (datagroup_to_json(&d, one, sizeof one) < 0) continue;
        size_t ol = strlen(one);
        if (ol && one[ol - 1] == '\n') ol--;
        if (off + ol + 3 > sizeof out) break;
        if (!first) out[off++] = ',';
        first = false;
        memcpy(out + off, one, ol);
        off += ol;
    }
    if (off + 3 > sizeof out) { send_500(fd, "datagroup json overflow"); return; }
    out[off++] = ']';
    out[off++] = '\n';
    out[off] = '\0';
    send_json(fd, 200, "OK", out);
}

static void handle_datagroup_get(int fd, const char *name) {
    uint32_t cid = datagroup_card_id(name);
    uint8_t buf[512];
    uint32_t got = 0;
    picowal_api_status_t st = picowal_client_get(g_state, PICOHOST_PACK_DATAGROUPS,
                                                 cid, buf, sizeof buf, &got);
    if (st == PICOWAL_API_NOT_FOUND) { send_404(fd); return; }
    if (st != PICOWAL_API_OK) { send_500(fd, "get datagroup"); return; }
    datagroup_t d;
    if (datagroup_decode(buf, got, &d) != 0 || strcmp(d.group, name) != 0) {
        send_500(fd, "decode datagroup");
        return;
    }
    char out[2048];
    if (datagroup_to_json(&d, out, sizeof out) < 0) { send_500(fd, "datagroup json"); return; }
    send_json(fd, 200, "OK", out);
}

/* ------------------------------------------------------------------ */
/* Connection dispatch                                                */
/* ------------------------------------------------------------------ */

static void dispatch_conn(int fd) {
    uint8_t head[CAP_HEAD_MAX + 1];
    size_t  hlen = 0;
    while (hlen < CAP_HEAD_MAX) {
        ssize_t r = read(fd, head + hlen, CAP_HEAD_MAX - hlen);
        if (r < 0) { if (errno == EINTR) continue; return; }
        if (r == 0) break;
        hlen += (size_t)r;
        if (memmem(head, hlen, "\r\n\r\n", 4)) break;
    }
    if (hlen == 0) return;
    head[hlen] = '\0';

    req_t r;
    if (parse_request((char *)head, hlen, &r) != 0) {
        send_400(fd, "parse"); return;
    }

    /* Read body if needed. Pre-buffered bytes after headers stay in `head`. */
    uint8_t body[CAP_BODY_MAX];
    size_t  blen = 0;
    if (r.content_length) {
        size_t prefetched = hlen - r.header_bytes;
        if (prefetched > r.content_length) prefetched = r.content_length;
        memcpy(body, head + r.header_bytes, prefetched);
        blen = prefetched;
        size_t still = r.content_length - blen;
        if (still) {
            ssize_t got = read_full(fd, body + blen, still);
            if (got != (ssize_t)still) { send_400(fd, "body"); return; }
            blen += still;
        }
    }

    /* Routing. */
    if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/healthz") == 0) {
        send_text(fd, 200, "OK", "ok\n");
        return;
    }
    if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/version") == 0) {
        char buf[128];
        snprintf(buf, sizeof buf,
            "{\"name\":\"picohost\",\"version\":\"%d.%d.%d\"}\n",
            PICOHOST_VERSION_MAJOR, PICOHOST_VERSION_MINOR, PICOHOST_VERSION_PATCH);
        send_json(fd, 200, "OK", buf);
        return;
    }
    if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/capsules") == 0) {
        handle_capsules_list(fd);
        return;
    }
    if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/placements") == 0) {
        handle_placements_list(fd);
        return;
    }
    if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/datagroups") == 0) {
        handle_datagroups_list(fd);
        return;
    }
    if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/nodes") == 0) {
        handle_nodes_list(fd);
        return;
    }
    if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/cluster") == 0) {
        handle_cluster_status(fd);
        return;
    }

    /* /capsules/<name> */
    const char *prefix = "/capsules/";
    size_t plen = strlen(prefix);
    if (strncmp(r.path, prefix, plen) == 0 && r.path[plen]) {
        const char *name = r.path + plen;
        if (strchr(name, '/')) { send_404(fd); return; }
        /* Bounds check name length and characters. */
        if (strlen(name) > CAPSULE_NAME_MAX) { send_400(fd, "name too long"); return; }
        if (!*name || strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789-") != strlen(name)) {
            send_400(fd, "bad name"); return;
        }
        if (strcmp(r.method, "GET")    == 0) { handle_capsule_get(fd, name);    return; }
        if (strcmp(r.method, "PUT")    == 0) { handle_capsule_put(fd, name, body, blen); return; }
        if (strcmp(r.method, "DELETE") == 0) { handle_capsule_delete(fd, name); return; }
        send_text(fd, 405, "Method Not Allowed", "method not allowed\n");
        return;
    }

    prefix = "/placements/";
    plen = strlen(prefix);
    if (strncmp(r.path, prefix, plen) == 0 && r.path[plen]) {
        const char *name = r.path + plen;
        if (strchr(name, '/')) { send_404(fd); return; }
        if (strlen(name) > CAPSULE_NAME_MAX ||
            !*name ||
            strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789-") != strlen(name)) {
            send_400(fd, "bad name");
            return;
        }
        if (strcmp(r.method, "GET") == 0) {
            handle_placement_get(fd, name);
            return;
        }
        if (strcmp(r.method, "PUT") == 0) {
            handle_placement_put(fd, name, body, blen);
            return;
        }
        if (strcmp(r.method, "DELETE") == 0) {
            handle_placement_delete(fd, name);
            return;
        }
        send_text(fd, 405, "Method Not Allowed", "method not allowed\n");
        return;
    }

    prefix = "/datagroups/";
    plen = strlen(prefix);
    if (strncmp(r.path, prefix, plen) == 0 && r.path[plen]) {
        const char *name = r.path + plen;
        if (strchr(name, '/')) { send_404(fd); return; }
        if (strlen(name) > CAPSULE_NAME_MAX ||
            !*name ||
            strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789-") != strlen(name)) {
            send_400(fd, "bad name");
            return;
        }
        if (strcmp(r.method, "GET") == 0) {
            handle_datagroup_get(fd, name);
            return;
        }
        send_text(fd, 405, "Method Not Allowed", "method not allowed\n");
        return;
    }

    send_404(fd);
}

/* ------------------------------------------------------------------ */
/* Worker thread                                                       */
/* ------------------------------------------------------------------ */

static void *control_thread(void *arg) {
    (void)arg;
    struct pollfd pfd[2] = {
        { .fd = g_listen_fd, .events = POLLIN },
        { .fd = g_stopfd[0], .events = POLLIN },
    };
    while (g_running) {
        int n = poll(pfd, 2, 1000);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfd[1].revents & POLLIN) break;
        if (!(pfd[0].revents & POLLIN)) continue;

        int cfd = accept4(g_listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            break;
        }
        struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        dispatch_conn(cfd);
        close(cfd);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Start / stop                                                       */
/* ------------------------------------------------------------------ */

int picohost_control_start(picowal_client_t *state, const char *sock_path) {
    if (!state || !sock_path) return -1;
    if (strlen(sock_path) >= sizeof g_sock_path) return -1;
    strcpy(g_sock_path, sock_path);
    g_state = state;

    /* Best-effort directory create. */
    char dir[256];
    snprintf(dir, sizeof dir, "%s", sock_path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) { *slash = '\0'; (void)mkdir(dir, 0750); }

    unlink(sock_path);

    g_listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (g_listen_fd < 0) return -1;

    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, sock_path, sizeof sa.sun_path - 1);

    if (bind(g_listen_fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        int err = errno; close(g_listen_fd); g_listen_fd = -1; errno = err; return -1;
    }
    chmod(sock_path, 0660);
    if (listen(g_listen_fd, 16) != 0) {
        int err = errno;
        close(g_listen_fd); g_listen_fd = -1;
        unlink(sock_path);
        errno = err; return -1;
    }

    if (pipe2(g_stopfd, O_NONBLOCK | O_CLOEXEC) != 0) {
        int err = errno;
        close(g_listen_fd); g_listen_fd = -1;
        unlink(sock_path);
        errno = err; return -1;
    }

    g_running = 1;
    if (pthread_create(&g_thread, NULL, control_thread, NULL) != 0) {
        g_running = 0;
        close(g_listen_fd); g_listen_fd = -1;
        close(g_stopfd[0]); close(g_stopfd[1]);
        g_stopfd[0] = g_stopfd[1] = -1;
        unlink(sock_path);
        return -1;
    }
    return 0;
}

void picohost_control_stop(void) {
    if (!g_running) return;
    g_running = 0;
    if (g_stopfd[1] >= 0) { char c = 0; (void)!write(g_stopfd[1], &c, 1); }
    pthread_join(g_thread, NULL);
    if (g_listen_fd >= 0) { close(g_listen_fd); g_listen_fd = -1; }
    if (g_stopfd[0] >= 0) { close(g_stopfd[0]); close(g_stopfd[1]);
                            g_stopfd[0] = g_stopfd[1] = -1; }
    if (g_sock_path[0]) unlink(g_sock_path);
}
