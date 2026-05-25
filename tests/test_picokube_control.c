/*
 * test_picokube_control.c — round-trip a capsule via the control API.
 *
 * Connects to a running picokube on a Unix socket, encodes a capsule
 * card, PUTs it, GETs it, lists, deletes, and verifies a 404 after
 * delete.
 */

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "capsule.h"

static int connect_unix(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, path, sizeof sa.sun_path - 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        int e = errno; close(fd); errno = e; return -1;
    }
    return fd;
}

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (w == 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

/* Reads response until EOF. Returns status code, fills body buffer. */
static int do_request(const char *sock, const char *method, const char *path,
                      const uint8_t *body, size_t blen,
                      char *out, size_t out_cap, size_t *out_len)
{
    int fd = connect_unix(sock);
    if (fd < 0) { perror("connect"); return -1; }

    char hdr[512];
    int n = snprintf(hdr, sizeof hdr,
        "%s %s HTTP/1.0\r\nHost: x\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
        method, path, blen);
    if (n <= 0) { close(fd); return -1; }
    if (write_all(fd, hdr, (size_t)n) != 0) { close(fd); return -1; }
    if (blen && write_all(fd, body, blen) != 0) { close(fd); return -1; }

    char buf[8192]; size_t got = 0;
    for (;;) {
        ssize_t r = read(fd, buf + got, sizeof buf - got - 1);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) break;
        got += (size_t)r;
        if (got >= sizeof buf - 1) break;
    }
    close(fd);
    buf[got] = '\0';

    int code = 0;
    if (sscanf(buf, "HTTP/1.0 %d", &code) != 1) {
        if (sscanf(buf, "HTTP/1.1 %d", &code) != 1) return -1;
    }
    char *sep = strstr(buf, "\r\n\r\n");
    if (!sep) { if (out_len) *out_len = 0; return code; }
    sep += 4;
    size_t blen2 = got - (size_t)(sep - buf);
    if (blen2 >= out_cap) blen2 = out_cap > 0 ? out_cap - 1 : 0;
    if (blen2) memcpy(out, sep, blen2);
    out[blen2] = '\0';
    if (out_len) *out_len = blen2;
    return code;
}

int main(int argc, char **argv) {
    const char *sock = argc > 1 ? argv[1] : "/tmp/pk.sock";

    /* Build a capsule. */
    capsule_t c = {0};
    c.flags = CAPSULE_FLAG_ENABLED;
    c.uid   = 12000;
    c.gid   = 12000;
    strcpy(c.name,    "alpha");
    strcpy(c.wwwroot, "/var/lib/picocluster/alpha/www");
    strcpy(c.volume,  "/var/lib/picocluster/alpha/state.db");
    strcpy(c.exec,    "/usr/local/bin/picoweb");
    c.num_listeners = 2;
    c.listeners[0].proto = CAPSULE_PROTO_HTTP;
    c.listeners[0].port  = 18080;
    strcpy(c.listeners[0].host, "alpha.example.com");
    c.listeners[1].proto = CAPSULE_PROTO_HTTPS_OFFLOAD;
    c.listeners[1].port  = 18443;
    strcpy(c.listeners[1].host, "alpha.example.com");

    uint8_t enc[4096]; size_t elen = 0;
    if (capsule_encode(&c, enc, sizeof enc, &elen) != 0) {
        fprintf(stderr, "encode FAIL\n"); return 1;
    }
    printf("encoded capsule = %zu bytes\n", elen);

    char body[8192]; size_t blen = 0;

    /* PUT */
    int code = do_request(sock, "PUT", "/capsules/alpha", enc, elen, body, sizeof body, &blen);
    printf("PUT  /capsules/alpha   -> %d  body=%.*s", code, (int)blen, body);
    if (code != 200) { fprintf(stderr, "PUT FAIL\n"); return 1; }

    /* GET */
    code = do_request(sock, "GET", "/capsules/alpha", NULL, 0, body, sizeof body, &blen);
    printf("GET  /capsules/alpha   -> %d  body=%.*s", code, (int)blen, body);
    if (code != 200) { fprintf(stderr, "GET FAIL\n"); return 1; }
    if (!strstr(body, "\"name\":\"alpha\"")) { fprintf(stderr, "GET body missing name\n"); return 1; }

    /* LIST */
    code = do_request(sock, "GET", "/capsules", NULL, 0, body, sizeof body, &blen);
    printf("GET  /capsules         -> %d  body=%.*s", code, (int)blen, body);
    if (code != 200) { fprintf(stderr, "LIST FAIL\n"); return 1; }
    if (!strstr(body, "alpha")) { fprintf(stderr, "LIST missing alpha\n"); return 1; }

    /* PUT with mismatched name in URL should 400 */
    code = do_request(sock, "PUT", "/capsules/beta", enc, elen, body, sizeof body, &blen);
    printf("PUT  /capsules/beta    -> %d  body=%.*s", code, (int)blen, body);
    if (code != 400) { fprintf(stderr, "name-mismatch should 400\n"); return 1; }

    /* DELETE */
    code = do_request(sock, "DELETE", "/capsules/alpha", NULL, 0, body, sizeof body, &blen);
    printf("DEL  /capsules/alpha   -> %d  body=%.*s", code, (int)blen, body);
    if (code != 200) { fprintf(stderr, "DELETE FAIL\n"); return 1; }

    /* GET after delete -> 404 */
    code = do_request(sock, "GET", "/capsules/alpha", NULL, 0, body, sizeof body, &blen);
    printf("GET  /capsules/alpha   -> %d  body=%.*s", code, (int)blen, body);
    if (code != 404) { fprintf(stderr, "post-delete should 404\n"); return 1; }

    /* DELETE again -> 404 */
    code = do_request(sock, "DELETE", "/capsules/alpha", NULL, 0, body, sizeof body, &blen);
    printf("DEL  /capsules/alpha   -> %d  (idempotent check)\n", code);
    if (code != 404) { fprintf(stderr, "second DELETE should 404\n"); return 1; }

    printf("ALL OK\n");
    return 0;
}
