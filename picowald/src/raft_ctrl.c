/*
 * raft_ctrl.c — picowald's local control/status Unix socket server.
 *
 * See include/cluster_ctrl.h for the wire protocol. picohost pushes
 * gossip-discovered peer routing hints here and reads back raft status.
 * Trust boundary is the socket's filesystem permissions (0660), the
 * same model as the state API socket; no HMAC on this local hop.
 *
 * Single worker thread, one connection at a time (same shape as
 * state_api.c). Only active when clustering is enabled.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <poll.h>

#include "internal.h"
#include "raft.h"
#include "cluster_ctrl.h"
#include "wire.h"

#define CTRL_IO_TIMEOUT_SEC 5

static pthread_t g_thread;
static int       g_listen_fd = -1;
static int       g_stopfd[2] = {-1, -1};
static volatile int g_running = 0;
static char      g_sock_path[256];

static int read_all(int fd, void *buf, size_t n) {
    uint8_t *p = buf; size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) { errno = EIO; return -1; }
        got += (size_t)r;
    }
    return 0;
}

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (w == 0) { errno = EPIPE; return -1; }
        p += (size_t)w; n -= (size_t)w;
    }
    return 0;
}

/* Copy a NUL-terminated id into a fixed 64-byte, zero-padded field. */
static void put_fixed_status(uint8_t *dst, const char *s) {
    size_t n = strnlen(s, PCLUSTER_CTRL_NODE_ID_SZ - 1);
    memcpy(dst, s, n);
    memset(dst + n, 0, PCLUSTER_CTRL_NODE_ID_SZ - n);
}

static void handle_peers(int fd, uint16_t count) {
    if (count > PCLUSTER_CTRL_MAX_PEERS) count = PCLUSTER_CTRL_MAX_PEERS;
    for (uint16_t i = 0; i < count; i++) {
        uint8_t rec[PCLUSTER_CTRL_PEER_REC];
        if (read_all(fd, rec, sizeof rec) != 0) return;
        char node_id[PCLUSTER_CTRL_NODE_ID_SZ];
        char addr[PCLUSTER_CTRL_ADDR_SZ];
        memcpy(node_id, rec, PCLUSTER_CTRL_NODE_ID_SZ);
        node_id[PCLUSTER_CTRL_NODE_ID_SZ - 1] = '\0';
        memcpy(addr, rec + PCLUSTER_CTRL_NODE_ID_SZ, PCLUSTER_CTRL_ADDR_SZ);
        addr[PCLUSTER_CTRL_ADDR_SZ - 1] = '\0';
        uint16_t port = wire_rd16(rec + PCLUSTER_CTRL_NODE_ID_SZ + PCLUSTER_CTRL_ADDR_SZ);
        if (node_id[0] && addr[0] && port)
            picoraft_set_peer_hint(node_id, addr, port);
    }
    uint8_t ok = 0;
    (void)write_all(fd, &ok, 1);
}

static void handle_status(int fd) {
    picoraft_status_t st;
    uint8_t out[PCLUSTER_CTRL_STATUS_MAX];
    if (picoraft_get_status(&st) != 0) {
        out[0] = 1;                      /* not enabled / error */
        (void)write_all(fd, out, 1);
        return;
    }
    size_t o = 0;
    out[o++] = 0;                        /* status ok */
    put_fixed_status(out + o, st.node_id); o += PCLUSTER_CTRL_NODE_ID_SZ;
    out[o++] = (uint8_t)st.role;
    out[o++] = st.degraded ? 1 : 0;      /* was reserved; now the degraded flag */
    wire_wr64(out + o, st.term); o += 8;
    put_fixed_status(out + o, st.leader_id); o += PCLUSTER_CTRL_NODE_ID_SZ;
    wire_wr64(out + o, st.commit_index);  o += 8;
    wire_wr64(out + o, st.applied_index); o += 8;
    wire_wr64(out + o, st.last_log_index);o += 8;
    wire_wr64(out + o, st.snapshot_index);o += 8;
    wire_wr64(out + o, st.cluster_id);    o += 8;
    out[o++] = st.have_quorum ? 1 : 0;
    out[o++] = (uint8_t)st.voter_count;
    out[o++] = (uint8_t)st.member_count;
    for (int i = 0; i < st.member_count && i < (int)PCLUSTER_CTRL_MAX_PEERS; i++) {
        put_fixed_status(out + o, st.members[i].node_id); o += PCLUSTER_CTRL_NODE_ID_SZ;
        out[o++] = st.members[i].voter ? 1 : 0;
        out[o++] = st.members[i].reachable ? 1 : 0;
        wire_wr64(out + o, st.members[i].match_index); o += 8;
    }
    (void)write_all(fd, out, o);
}

static void dispatch_conn(int fd) {
    uint8_t hdr[PCLUSTER_CTRL_REQ_HDR];
    if (read_all(fd, hdr, sizeof hdr) != 0) return;
    if (wire_rd32(hdr) != PCLUSTER_CTRL_MAGIC || hdr[4] != PCLUSTER_CTRL_VERSION) return;
    uint8_t op = hdr[5];
    uint16_t count = wire_rd16(hdr + 6);
    switch (op) {
    case PCLUSTER_CTRL_OP_PEERS:  handle_peers(fd, count); break;
    case PCLUSTER_CTRL_OP_STATUS: handle_status(fd); break;
    default: break;
    }
}

static void *worker_thread(void *arg) {
    (void)arg;
    struct pollfd pfd[2] = {
        { .fd = g_listen_fd, .events = POLLIN },
        { .fd = g_stopfd[0], .events = POLLIN },
    };
    while (g_running) {
        int n = poll(pfd, 2, 1000);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (n == 0) continue;
        if (pfd[1].revents & POLLIN) break;
        if (!(pfd[0].revents & POLLIN)) continue;
        int cfd = accept4(g_listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) { if (errno == EINTR) continue; continue; }
        struct timeval tv = { .tv_sec = CTRL_IO_TIMEOUT_SEC, .tv_usec = 0 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        dispatch_conn(cfd);
        close(cfd);
    }
    return NULL;
}

int picowald_cluster_ctrl_start(const char *sock_path) {
    if (!sock_path) { errno = EINVAL; return -1; }
    if (strlen(sock_path) >= sizeof g_sock_path) { errno = ENAMETOOLONG; return -1; }
    strcpy(g_sock_path, sock_path);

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
        int e = errno; close(g_listen_fd); g_listen_fd = -1; errno = e; return -1;
    }
    if (chmod(sock_path, 0660) != 0 || listen(g_listen_fd, 16) != 0) {
        int e = errno; close(g_listen_fd); g_listen_fd = -1; unlink(sock_path); errno = e; return -1;
    }
    if (pipe2(g_stopfd, O_NONBLOCK | O_CLOEXEC) != 0) {
        int e = errno; close(g_listen_fd); g_listen_fd = -1; unlink(sock_path); errno = e; return -1;
    }
    g_running = 1;
    if (pthread_create(&g_thread, NULL, worker_thread, NULL) != 0) {
        int e = errno; g_running = 0;
        close(g_stopfd[0]); close(g_stopfd[1]); g_stopfd[0] = g_stopfd[1] = -1;
        close(g_listen_fd); g_listen_fd = -1; unlink(sock_path); errno = e; return -1;
    }
    return 0;
}

void picowald_cluster_ctrl_stop(void) {
    if (!g_running) return;
    g_running = 0;
    if (g_stopfd[1] >= 0) { char c = 0; (void)!write(g_stopfd[1], &c, 1); }
    pthread_join(g_thread, NULL);
    if (g_stopfd[0] >= 0) { close(g_stopfd[0]); close(g_stopfd[1]); g_stopfd[0] = g_stopfd[1] = -1; }
    if (g_listen_fd >= 0) { close(g_listen_fd); g_listen_fd = -1; }
    unlink(g_sock_path);
}
