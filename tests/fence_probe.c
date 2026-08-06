/*
 * fence_probe.c — tiny standalone client for picowald's data-fence
 * socket, used by the data-plane e2e to assert fence rejections
 * directly (stale epoch, wrong/follower caller, quorum loss) without
 * driving a whole picoweb primary.
 *
 * Usage:   fence_probe <sock> <group> <epoch> <node>
 * Prints:  the raw fence status byte (0 == authorized) to stdout, one
 *          line, and exits 0. Exits 2 on a transport failure.
 *
 * Speaks the fixed-frame protocol in picowald/include/fence_proto.h.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "fence_proto.h"

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF); p[3] = (uint8_t)((v >> 24) & 0xFF);
}
static void wr64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xFF);
}
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int main(int argc, char **argv) {
    if (argc != 5) {
        fprintf(stderr, "usage: %s <sock> <group> <epoch> <node>\n", argv[0]);
        return 2;
    }
    const char *sock = argv[1], *group = argv[2], *node = argv[4];
    uint64_t epoch = strtoull(argv[3], NULL, 10);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { perror("socket"); return 2; }
    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, sock, sizeof sa.sun_path - 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) { perror("connect"); return 2; }

    uint8_t req[PWFENCE_REQ_SIZE];
    memset(req, 0, sizeof req);
    wr32(req, PWFENCE_MAGIC);
    req[4] = PWFENCE_VERSION;
    req[5] = PWFENCE_OP_CHECK;
    wr64(req + 8, epoch);
    strncpy((char *)req + 16, group, PWFENCE_GROUP_SZ - 1);
    strncpy((char *)req + 16 + PWFENCE_GROUP_SZ, node, PWFENCE_NODE_SZ - 1);

    size_t off = 0;
    while (off < sizeof req) {
        ssize_t w = write(fd, req + off, sizeof req - off);
        if (w <= 0) { perror("write"); return 2; }
        off += (size_t)w;
    }

    uint8_t resp[PWFENCE_RESP_SIZE];
    off = 0;
    while (off < sizeof resp) {
        ssize_t r = read(fd, resp + off, sizeof resp - off);
        if (r <= 0) { perror("read"); return 2; }
        off += (size_t)r;
    }
    close(fd);
    if (rd32(resp) != PWFENCE_MAGIC) { fprintf(stderr, "bad magic\n"); return 2; }
    printf("%u\n", resp[5]);
    return 0;
}
