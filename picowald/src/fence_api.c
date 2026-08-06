/*
 * fence_api.c — picowald's data-fence check Unix socket server.
 *
 * See include/fence_proto.h for the wire protocol. A clustered picoweb
 * primary connects here before every picowal mutation and is authorized
 * only when ALL of the following hold on THIS node, checked together:
 *
 *   1. clustering is enabled (Raft running), and
 *   2. this picowald is the current Raft leader WITH majority contact
 *      (its lease) — picoraft_is_quorum_leader(), and
 *   3. the caller-supplied node id equals this node's id (the caller is
 *      genuinely co-located — the socket is local, and the supervisor
 *      hands the capsule this node's id), and
 *   4. the committed data-group assignment for `group` exists, its epoch
 *      equals the requested epoch, and its primary node is this node.
 *
 * A partitioned former primary either is no longer the leader, or is a
 * leader that has lost quorum, or holds a stale epoch — so it fails (2)
 * or (4) and is refused. Authority is never derived from gossip or local
 * files; it is read from Raft state + the committed (majority-applied)
 * assignment card at answer time.
 *
 * Single worker thread, one connection at a time (same shape as
 * state_api.c / raft_ctrl.c). Only started when clustering is enabled.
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

#include "picowald.h"
#include "internal.h"
#include "datagroup.h"
#include "fence_proto.h"
#include "raft.h"
#include "wire.h"

#define FENCE_IO_TIMEOUT_SEC 3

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

static void send_resp(int fd, uint8_t status, uint32_t lease_ms) {
    uint8_t out[PWFENCE_RESP_SIZE];
    wire_wr32(out, PWFENCE_MAGIC);
    out[4] = PWFENCE_VERSION;
    out[5] = status;
    out[6] = 0; out[7] = 0;
    wire_wr32(out + 8, lease_ms);
    (void)write_all(fd, out, sizeof out);
}

/* Evaluate the fence for (group, epoch, caller_node). Returns a
 * PWFENCE_* status. */
static uint8_t evaluate(const char *group, uint64_t epoch, const char *caller_node) {
    if (!picoraft_enabled()) return PWFENCE_DISABLED;

    char local[RAFT_NODE_ID_MAX + 1] = {0};
    if (!picoraft_is_quorum_leader(local, sizeof local)) {
        /* Distinguish "not leader" from "leader without quorum" only for
         * diagnostics; both fail closed. is_quorum_leader already folded
         * them, so re-derive a best-effort reason from status. */
        picoraft_status_t st;
        if (picoraft_get_status(&st) == 0 && st.role == RAFT_ROLE_LEADER)
            return PWFENCE_NO_QUORUM;
        return PWFENCE_NOT_LEADER;
    }

    /* The caller must be running on THIS node (its id must match ours).
     * The socket is already local; this binds the request to our
     * identity so a stale capsule that migrated cannot be authorized. */
    if (strncmp(caller_node, local, RAFT_NODE_ID_MAX + 1) != 0)
        return PWFENCE_NOT_PRIMARY;

    picowal_t *h = picowald_get_singleton();
    if (!h) return PWFENCE_NO_ASSIGN;

    uint8_t buf[512];
    uint32_t got = 0;
    picowal_api_status_t gs = picowal_get(h, (uint16_t)PICO_PACK_DATAGROUPS,
                                          datagroup_card_id(group),
                                          buf, sizeof buf, &got);
    if (gs != PICOWAL_API_OK) return PWFENCE_NO_ASSIGN;

    datagroup_t d;
    if (datagroup_decode(buf, got, &d) != 0) return PWFENCE_NO_ASSIGN;
    if (strcmp(d.group, group) != 0)         return PWFENCE_NO_ASSIGN;
    if (!(d.flags & DATAGROUP_FLAG_ASSIGNED)) return PWFENCE_NO_ASSIGN;
    if (d.epoch != epoch)                     return PWFENCE_EPOCH_STALE;
    if (strcmp(d.primary_node, local) != 0)   return PWFENCE_NOT_PRIMARY;

    return PWFENCE_OK;
}

static void dispatch_conn(int fd) {
    uint8_t req[PWFENCE_REQ_SIZE];
    if (read_all(fd, req, sizeof req) != 0) return;

    if (wire_rd32(req) != PWFENCE_MAGIC || req[4] != PWFENCE_VERSION ||
        req[5] != PWFENCE_OP_CHECK) {
        send_resp(fd, PWFENCE_PROTOCOL, 0);
        return;
    }
    uint64_t epoch = wire_rd64(req + 8);
    char group[PWFENCE_GROUP_SZ];
    char node[PWFENCE_NODE_SZ];
    memcpy(group, req + 16, PWFENCE_GROUP_SZ);
    group[PWFENCE_GROUP_SZ - 1] = '\0';
    memcpy(node, req + 16 + PWFENCE_GROUP_SZ, PWFENCE_NODE_SZ);
    node[PWFENCE_NODE_SZ - 1] = '\0';
    if (!group[0] || !node[0]) { send_resp(fd, PWFENCE_PROTOCOL, 0); return; }

    uint8_t status = evaluate(group, epoch, node);
    send_resp(fd, status, status == PWFENCE_OK ? PWFENCE_LEASE_MS : 0);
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
        struct timeval tv = { .tv_sec = FENCE_IO_TIMEOUT_SEC, .tv_usec = 0 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        dispatch_conn(cfd);
        close(cfd);
    }
    return NULL;
}

int picowald_fence_api_start(const char *sock_path) {
    if (!sock_path) { errno = EINVAL; return -1; }
    if (strlen(sock_path) >= sizeof g_sock_path) { errno = ENAMETOOLONG; return -1; }
    strcpy(g_sock_path, sock_path);

    /* Create the parent dir 0755 so a capsule running under its own
     * dedicated uid can traverse to the world-connectable fence socket
     * (the state/cluster sockets in the same dir stay 0660-protected). */
    char dir[256];
    snprintf(dir, sizeof dir, "%s", sock_path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = '\0';
        (void)mkdir(dir, 0755);
        (void)chmod(dir, 0755);
    }
    unlink(sock_path);

    g_listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (g_listen_fd < 0) return -1;
    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, sock_path, sizeof sa.sun_path - 1);
    if (bind(g_listen_fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        int e = errno; close(g_listen_fd); g_listen_fd = -1; errno = e; return -1;
    }
    if (chmod(sock_path, 0666) != 0 || listen(g_listen_fd, 16) != 0) {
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

void picowald_fence_api_stop(void) {
    if (!g_running) return;
    g_running = 0;
    if (g_stopfd[1] >= 0) { char c = 0; (void)!write(g_stopfd[1], &c, 1); }
    pthread_join(g_thread, NULL);
    if (g_stopfd[0] >= 0) { close(g_stopfd[0]); close(g_stopfd[1]); g_stopfd[0] = g_stopfd[1] = -1; }
    if (g_listen_fd >= 0) { close(g_listen_fd); g_listen_fd = -1; }
    unlink(g_sock_path);
}
