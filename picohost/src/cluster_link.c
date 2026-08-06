/*
 * cluster_link.c — see include/cluster_link.h.
 *
 * Publishes gossip-discovered peer routing hints to the local picowald
 * cluster socket and reads back raft status. One background thread,
 * short-lived connections, fixed buffers, bounded timeouts.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <poll.h>

#include "cluster_link.h"
#include "gossip.h"
#include "cluster_ctrl.h"
#include "wire.h"

#define LINK_PUSH_EVERY_MS 1000
#define LINK_IO_TIMEOUT_SEC 3

static pthread_t g_thread;
static int       g_stopfd[2] = {-1, -1};
static volatile int g_running = 0;
static char      g_sock_path[256];

static int connect_unix(const char *path) {
    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof sa.sun_path) { errno = ENAMETOOLONG; return -1; }
    memcpy(sa.sun_path, path, strlen(path));
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct timeval tv = { .tv_sec = LINK_IO_TIMEOUT_SEC, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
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
        if (w == 0) { errno = EPIPE; return -1; }
        p += (size_t)w; n -= (size_t)w;
    }
    return 0;
}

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

/* Publish the current gossip peer set as routing hints. */
static void push_peers(void) {
    picohost_gossip_member_view_t members[GOSSIP_MAX_MEMBERS];
    int count = 0;
    char owner[GOSSIP_NODE_ID_MAX + 1];
    if (picohost_gossip_snapshot(members, GOSSIP_MAX_MEMBERS, &count, owner) != 0)
        return;

    uint8_t hdr[PCLUSTER_CTRL_REQ_HDR];
    uint8_t body[PCLUSTER_CTRL_MAX_PEERS * PCLUSTER_CTRL_PEER_REC];
    uint16_t n = 0;
    size_t o = 0;
    for (int i = 0; i < count && n < PCLUSTER_CTRL_MAX_PEERS; i++) {
        const picohost_gossip_member_view_t *m = &members[i];
        if (m->is_self) continue;
        if (m->repl_port == 0) continue;              /* peer not clustered */
        if (m->state == GOSSIP_PEER_DEAD) continue;   /* don't route to the dead */
        memset(body + o, 0, PCLUSTER_CTRL_NODE_ID_SZ);
        memcpy(body + o, m->node_id, strnlen(m->node_id, PCLUSTER_CTRL_NODE_ID_SZ - 1));
        o += PCLUSTER_CTRL_NODE_ID_SZ;
        memset(body + o, 0, PCLUSTER_CTRL_ADDR_SZ);
        memcpy(body + o, m->address, strnlen(m->address, PCLUSTER_CTRL_ADDR_SZ - 1));
        o += PCLUSTER_CTRL_ADDR_SZ;
        wire_wr16(body + o, m->repl_port); o += 2;
        n++;
    }

    wire_wr32(hdr, PCLUSTER_CTRL_MAGIC);
    hdr[4] = PCLUSTER_CTRL_VERSION;
    hdr[5] = PCLUSTER_CTRL_OP_PEERS;
    wire_wr16(hdr + 6, n);

    int fd = connect_unix(g_sock_path);
    if (fd < 0) return;
    if (write_all(fd, hdr, sizeof hdr) == 0 && (o == 0 || write_all(fd, body, o) == 0)) {
        uint8_t status;
        (void)read_all(fd, &status, 1);
    }
    close(fd);
}

static void *link_thread(void *arg) {
    (void)arg;
    struct pollfd pfd = { .fd = g_stopfd[0], .events = POLLIN };
    while (g_running) {
        push_peers();
        int n = poll(&pfd, 1, LINK_PUSH_EVERY_MS);
        if (n > 0 && (pfd.revents & POLLIN)) break;
    }
    return NULL;
}

int picohost_cluster_link_start(const char *picowald_cluster_sock) {
    if (g_running) { errno = EALREADY; return -1; }
    if (!picowald_cluster_sock || !picowald_cluster_sock[0]) { errno = EINVAL; return -1; }
    if (strlen(picowald_cluster_sock) >= sizeof g_sock_path) { errno = ENAMETOOLONG; return -1; }
    strcpy(g_sock_path, picowald_cluster_sock);
    if (pipe2(g_stopfd, O_NONBLOCK | O_CLOEXEC) != 0) return -1;
    g_running = 1;
    if (pthread_create(&g_thread, NULL, link_thread, NULL) != 0) {
        int e = errno; g_running = 0;
        close(g_stopfd[0]); close(g_stopfd[1]); g_stopfd[0] = g_stopfd[1] = -1;
        errno = e; return -1;
    }
    return 0;
}

void picohost_cluster_link_stop(void) {
    if (!g_running) return;
    g_running = 0;
    if (g_stopfd[1] >= 0) { char c = 0; (void)!write(g_stopfd[1], &c, 1); }
    pthread_join(g_thread, NULL);
    if (g_stopfd[0] >= 0) { close(g_stopfd[0]); close(g_stopfd[1]); g_stopfd[0] = g_stopfd[1] = -1; }
}

int picohost_cluster_link_status(picohost_cluster_status_t *out) {
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (!g_running || !g_sock_path[0]) return -1;

    int fd = connect_unix(g_sock_path);
    if (fd < 0) return -1;
    uint8_t req[PCLUSTER_CTRL_REQ_HDR];
    wire_wr32(req, PCLUSTER_CTRL_MAGIC);
    req[4] = PCLUSTER_CTRL_VERSION;
    req[5] = PCLUSTER_CTRL_OP_STATUS;
    wire_wr16(req + 6, 0);
    if (write_all(fd, req, sizeof req) != 0) { close(fd); return -1; }

    uint8_t status;
    if (read_all(fd, &status, 1) != 0 || status != 0) { close(fd); return -1; }

    uint8_t fixed[PCLUSTER_CTRL_STATUS_FIXED];
    if (read_all(fd, fixed, sizeof fixed) != 0) { close(fd); return -1; }
    size_t o = 0;
    memcpy(out->node_id, fixed + o, 63); out->node_id[63] = '\0'; o += PCLUSTER_CTRL_NODE_ID_SZ;
    out->role = fixed[o++];
    o++;   /* reserved */
    out->term = wire_rd64(fixed + o); o += 8;
    memcpy(out->leader_id, fixed + o, 63); out->leader_id[63] = '\0'; o += PCLUSTER_CTRL_NODE_ID_SZ;
    out->commit_index   = wire_rd64(fixed + o); o += 8;
    out->applied_index  = wire_rd64(fixed + o); o += 8;
    out->last_log_index = wire_rd64(fixed + o); o += 8;
    out->snapshot_index = wire_rd64(fixed + o); o += 8;
    out->cluster_id     = wire_rd64(fixed + o); o += 8;
    out->have_quorum    = fixed[o++] != 0;
    out->voter_count    = fixed[o++];
    out->member_count   = fixed[o++];

    int mc = out->member_count;
    if (mc > PICOHOST_CLUSTER_MAX_MEMBERS) mc = PICOHOST_CLUSTER_MAX_MEMBERS;
    for (int i = 0; i < mc; i++) {
        uint8_t rec[PCLUSTER_CTRL_MEMBER_REC];
        if (read_all(fd, rec, sizeof rec) != 0) { close(fd); return -1; }
        memcpy(out->members[i].node_id, rec, 63);
        out->members[i].node_id[63] = '\0';
        out->members[i].voter = rec[PCLUSTER_CTRL_NODE_ID_SZ] != 0;
        out->members[i].reachable = rec[PCLUSTER_CTRL_NODE_ID_SZ + 1] != 0;
        out->members[i].match_index = wire_rd64(rec + PCLUSTER_CTRL_NODE_ID_SZ + 2);
    }
    close(fd);
    out->enabled = true;
    return 0;
}

const char *picohost_cluster_role_name(int role) {
    switch (role) {
    case 0: return "follower";
    case 1: return "precandidate";
    case 2: return "candidate";
    case 3: return "leader";
    default: return "unknown";
    }
}
