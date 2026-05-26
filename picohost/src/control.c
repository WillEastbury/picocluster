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
#include "picohost.h"
#include "capsule.h"
#include "control.h"

#define CAP_HEAD_MAX   2048
#define CAP_BODY_MAX   (16 * 1024)

static pthread_t g_thread;
static int       g_listen_fd = -1;
static int       g_stopfd[2] = {-1, -1};
static volatile int g_running = 0;
static char      g_sock_path[256];
static picowal_t *g_state;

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
        "{\"name\":\"%s\",\"uid\":%u,\"gid\":%u,\"enabled\":%s,"
        "\"wwwroot\":\"%s\",\"volume\":\"%s\",\"exec\":\"%s\","
        "\"bundle\":\"%s\",\"rootfs\":\"%s\","
        "\"resources\":{\"cpu_millis\":%u,\"memory_bytes\":%llu,"
        "\"storage_bytes\":%llu,\"needs\":\"%s\"},"
        "\"hooks\":{\"quiesce\":\"%s\",\"resume\":\"%s\"},"
        "\"listeners\":[",
        name_e, c->uid, c->gid,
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
    uint32_t n = picowal_list(g_state, PICOHOST_PACK_CAPSULES, ids, 1024);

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
        if (picowal_get(g_state, PICOHOST_PACK_CAPSULES, ids[i],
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
    picowal_api_status_t st = picowal_get(g_state, PICOHOST_PACK_CAPSULES, cid,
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
    picowal_api_status_t st = picowal_put(g_state, PICOHOST_PACK_CAPSULES,
                                          cid, body, (uint32_t)blen);
    if (st != PICOWAL_API_OK) { send_500(fd, "put"); return; }
    char out[4096];
    if (capsule_to_json(&c, out, sizeof out) < 0) { send_500(fd, "json"); return; }
    send_json(fd, 200, "OK", out);
}

static void handle_capsule_delete(int fd, const char *name) {
    uint32_t cid = capsule_card_id(name);
    picowal_api_status_t st = picowal_delete(g_state, PICOHOST_PACK_CAPSULES, cid);
    if (st == PICOWAL_API_NOT_FOUND) { send_404(fd); return; }
    if (st != PICOWAL_API_OK)        { send_500(fd, "delete"); return; }
    send_text(fd, 200, "OK", "deleted\n");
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

    /* /capsules/<name> */
    const char *prefix = "/capsules/";
    size_t plen = strlen(prefix);
    if (strncmp(r.path, prefix, plen) == 0 && r.path[plen]) {
        const char *name = r.path + plen;
        if (strchr(name, '/')) { send_404(fd); return; }
        /* Bounds check name length and characters. */
        capsule_t tmp = {0};
        if (strlen(name) > CAPSULE_NAME_MAX) { send_400(fd, "name too long"); return; }
        strcpy(tmp.name, name);
        if (!*name || strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789-") != strlen(name)) {
            send_400(fd, "bad name"); return;
        }
        if (strcmp(r.method, "GET")    == 0) { handle_capsule_get(fd, name);    return; }
        if (strcmp(r.method, "PUT")    == 0) { handle_capsule_put(fd, name, body, blen); return; }
        if (strcmp(r.method, "DELETE") == 0) { handle_capsule_delete(fd, name); return; }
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

int picohost_control_start(picowal_t *h, const char *sock_path) {
    if (!h || !sock_path) return -1;
    if (strlen(sock_path) >= sizeof g_sock_path) return -1;
    strcpy(g_sock_path, sock_path);
    g_state = h;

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
