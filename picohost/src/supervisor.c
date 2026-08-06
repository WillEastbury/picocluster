/*
 * supervisor.c — picohost fork+exec+reap reconciler.
 *
 * Lifecycle states per slot:
 *   EMPTY       — slot free
 *   BACKING_OFF — waiting for backoff_until_ms before next spawn
 *   RUNNING     — pid is alive
 *   TERMINATING — SIGTERM sent, waiting for exit (then SIGKILL after grace)
 *
 * Card change detection: we hash the encoded card bytes (FNV1a 64).
 * Any hash change while enabled triggers terminate + respawn. Enable
 * and disable transitions are explicit. Generation counter increments
 * on every desired-state change for a slot so a late SIGCHLD on a
 * stale pid can't overwrite newer state.
 *
 * Adopted rubber-duck findings (R1..R15 of the spawn critique):
 *   - prctl(NO_NEW_PRIVS) BEFORE drop priv (R3)
 *   - setgroups(0,NULL) before setresgid (R2)
 *   - log fd opened in parent with O_NOFOLLOW|O_CLOEXEC, fchown'd,
 *     dup2'd in child BEFORE close-fds sweep (R1, R6)
 *   - close-on-exec error pipe so we can distinguish setup/exec
 *     failure from successful spawn (R4)
 *   - SIGCHLD blocked on every thread, drained via signalfd in
 *     supervisor loop, plus unconditional waitpid(-1, WNOHANG) (R5)
 *   - process-group kill (kill(-pid, ...)) since we setsid() (R11)
 *   - CLOCK_MONOTONIC for all timing (R13)
 *   - exec/wwwroot/volume validated before fork (R12)
 *   - explicit TERMINATING state (R8) + generation counter (R10)
 */

#define _DEFAULT_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/poll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <grp.h>
#include <limits.h>
#include <stdarg.h>

#include "picowald.h"
#include "picowal_client.h"
#include "picohost.h"
#include "capsule.h"
#include "placement.h"
#include "datagroup.h"
#include "supervisor.h"

/* How the supervisor launches a capsule. A GENERIC capsule keeps the
 * historical --www/--port contract; picoweb-kind capsules launch with
 * picoweb's real CLI (positional PORT WWWROOT + picowal/repl/fence
 * flags). PW_WAIT means "clustered picoweb whose committed data-group
 * assignment does not (yet) place this node" — do not run. */
typedef enum {
    LK_NONE = 0,        /* unreadable / invalid card */
    LK_GENERIC,
    LK_PW_STANDALONE,   /* picoweb, no placement -> single-node, writable, unfenced */
    LK_PW_PRIMARY,      /* picoweb, committed primary for its data group */
    LK_PW_FOLLOWER,     /* picoweb, committed follower (read replica) */
    LK_PW_WAIT,         /* picoweb clustered but not assigned to this node yet */
} launch_kind_t;

typedef struct {
    launch_kind_t kind;
    uint64_t      hash;                       /* capsule (+assignment) bytes */
    datagroup_t   dg;                         /* valid for PRIMARY/FOLLOWER */
    char          bind_addr[DATAGROUP_ADDR_MAX + 1]; /* local node host (clustered) */
} launch_plan_t;

#define MAX_PROCS               64
#define RECONCILE_INTERVAL_MS 2000
#define TERM_GRACE_MS         5000
#define BACKOFF_MIN_MS        1000
#define BACKOFF_MAX_MS       60000
#define UPTIME_RESET_MS      60000
#define LOG_DIR              "/tmp/picocluster-logs"   /* overridable later */

typedef enum {
    SLOT_EMPTY = 0,
    SLOT_BACKING_OFF,
    SLOT_RUNNING,
    SLOT_TERMINATING,
} slot_state_t;

typedef struct {
    slot_state_t state;
    uint32_t     card_id;
    uint64_t     generation;          /* bumped on every desired change   */
    uint64_t     card_hash;           /* hash of last encoded card bytes  */
    pid_t        pid;                 /* 0 unless RUNNING or TERMINATING  */
    pid_t        pgid;                /* process group for descendant cleanup */
    char         name[CAPSULE_NAME_MAX + 1];
    uint64_t     start_ms;            /* CLOCK_MONOTONIC                  */
    uint64_t     backoff_until_ms;
    uint64_t     terminate_deadline_ms;
    int          restart_count;
    int          last_exit_status;    /* WIFEXITED -> WEXITSTATUS, else -signum */
    uint64_t     last_exit_ms;
} proc_slot_t;

static proc_slot_t   g_procs[MAX_PROCS];
static pthread_mutex_t g_procs_mu = PTHREAD_MUTEX_INITIALIZER;

static pthread_t  g_thread;
static int        g_signalfd  = -1;
static int        g_stopfd[2] = {-1, -1};
static volatile int g_running = 0;
static picowal_client_t *g_state;
static char g_node_id[PLACEMENT_NODE_MAX + 1];
/* Clustered picoweb launch inputs (set at start). g_repl_token is the
 * picowal replication secret injected via env, never argv/log. */
static char g_fence_sock[256];
static char g_repl_token[128];

/* ------------------------------------------------------------------ */
/* Utility                                                            */
/* ------------------------------------------------------------------ */

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint64_t fnv1a64(const void *buf, size_t n) {
    uint64_t h = 1469598103934665603ull;
    const uint8_t *p = buf;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static proc_slot_t *slot_find_by_card(uint32_t card_id) {
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i].state != SLOT_EMPTY && g_procs[i].card_id == card_id)
            return &g_procs[i];
    }
    return NULL;
}

static proc_slot_t *slot_find_by_pid(pid_t pid) {
    if (pid <= 0) return NULL;
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i].pid == pid && g_procs[i].state != SLOT_EMPTY)
            return &g_procs[i];
    }
    return NULL;
}

static proc_slot_t *slot_alloc(void) {
    for (int i = 0; i < MAX_PROCS; i++)
        if (g_procs[i].state == SLOT_EMPTY) return &g_procs[i];
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Pre-spawn validation                                               */
/* ------------------------------------------------------------------ */

static int validate_runtime(const capsule_t *c, char *err, size_t errcap) {
    struct stat st;
    if (c->rootfs[0]) {
        if (c->bundle_zip[0]) {
            if (stat(c->bundle_zip, &st) != 0 || !S_ISREG(st.st_mode)) {
                snprintf(err, errcap, "bundle %s: missing/not file", c->bundle_zip); return -1;
            }
            char parent[CAPSULE_PATH_MAX + 1];
            snprintf(parent, sizeof parent, "%s", c->rootfs);
            char *slash = strrchr(parent, '/');
            if (slash && slash != parent) {
                *slash = '\0';
                if (stat(parent, &st) != 0 || !S_ISDIR(st.st_mode)) {
                    snprintf(err, errcap, "rootfs parent %s: missing", parent); return -1;
                }
            }
        } else if (stat(c->rootfs, &st) != 0 || !S_ISDIR(st.st_mode)) {
            snprintf(err, errcap, "rootfs %s: missing/not dir", c->rootfs); return -1;
        }
    } else {
        if (stat(c->exec, &st) != 0) {
            snprintf(err, errcap, "exec %s: %s", c->exec, strerror(errno)); return -1;
        }
        if (!S_ISREG(st.st_mode)) {
            snprintf(err, errcap, "exec %s: not a regular file", c->exec); return -1;
        }
        if (access(c->exec, X_OK) != 0) {
            snprintf(err, errcap, "exec %s: not executable", c->exec); return -1;
        }
    }
    if (!c->rootfs[0]) {
        if (stat(c->wwwroot, &st) != 0) {
            snprintf(err, errcap, "wwwroot %s: %s", c->wwwroot, strerror(errno)); return -1;
        }
        if (!S_ISDIR(st.st_mode)) {
            snprintf(err, errcap, "wwwroot %s: not a directory", c->wwwroot); return -1;
        }
    }
    if (c->volume[0]) {
        /* Volume need not exist (capsule may create it), but its parent
         * must. Walk back to parent dir. */
        char tmp[CAPSULE_PATH_MAX + 1];
        snprintf(tmp, sizeof tmp, "%s", c->volume);
        char *slash = strrchr(tmp, '/');
        if (slash && slash != tmp) {
            *slash = '\0';
            if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) {
                snprintf(err, errcap, "volume parent %s: missing", tmp); return -1;
            }
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Log file open (parent side, root)                                  */
/* ------------------------------------------------------------------ */

static int open_log_for(const capsule_t *c) {
    (void)mkdir(LOG_DIR, 0750);
    char path[512];
    snprintf(path, sizeof path, "%s/%s.log", LOG_DIR, c->name);
    int fd = open(path,
                  O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW,
                  0640);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd); return -1;
    }
    if (fchown(fd, (uid_t)c->uid, (gid_t)c->gid) != 0) {
        /* Non-fatal if we're not root — keep going. */
    }
    return fd;
}

/* ------------------------------------------------------------------ */
/* Child setup + exec                                                 */
/* ------------------------------------------------------------------ */

/* Write errno to err_fd then _exit. */
static void child_die(int err_fd, const char *tag, int e) {
    char buf[128];
    int n = snprintf(buf, sizeof buf, "%s:%d\n", tag, e);
    if (n > 0) (void)!write(err_fd, buf, (size_t)n);
    _exit(127);
}

static void close_extra_fds(int keep_log_fd, int keep_err_fd) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) {
        for (int fd = 3; fd < 1024; fd++) {
            if (fd != keep_log_fd && fd != keep_err_fd) (void)close(fd);
        }
        return;
    }
    struct dirent *de;
    int dfd = dirfd(d);
    while ((de = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        int fd = atoi(de->d_name);
        if (fd <= 2) continue;
        if (fd == dfd) continue;
        if (fd == keep_log_fd || fd == keep_err_fd) continue;
        (void)close(fd);
    }
    closedir(d);
}

static int resolve_picopod_path(char *out, size_t cap) {
    const char *env = getenv("PICOHOST_PICOPOD");
    if (env && env[0]) {
        if (env[0] != '/' || strlen(env) >= cap) return -1;
        strcpy(out, env);
        return access(out, X_OK) == 0 ? 0 : -1;
    }

    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0 || (size_t)n >= sizeof exe) return -1;
    exe[n] = '\0';
    char *slash = strrchr(exe, '/');
    if (!slash) return -1;
    *slash = '\0';
    if (snprintf(out, cap, "%s/picopod", exe) >= (int)cap) return -1;
    return access(out, X_OK) == 0 ? 0 : -1;
}

static int wait_child(pid_t pid) {
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static int ensure_rootfs_unpacked(const capsule_t *c, char *err, size_t errcap) {
    if (!c->bundle_zip[0]) return 0;
    char picopod[PATH_MAX];
    if (resolve_picopod_path(picopod, sizeof picopod) != 0) {
        snprintf(err, errcap, "resolve picopod: %s", strerror(errno));
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        snprintf(err, errcap, "fork picopod unpack: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        execl(picopod, picopod, "unpack", "--zip", c->bundle_zip,
              "--rootfs", c->rootfs, (char *)NULL);
        _exit(127);
    }
    if (wait_child(pid) != 0) {
        snprintf(err, errcap, "picopod unpack failed");
        return -1;
    }
    return 0;
}

/* malloc a formatted string (child-side; freed by execve). */
static char *dupf(const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    return strdup(tmp);
}

/* picoweb's positional listen port: first listener's port, else 8080. */
static uint16_t pw_port(const capsule_t *c) {
    if (c->num_listeners > 0 && c->listeners[0].port) return c->listeners[0].port;
    return 8080;
}

/* Expand a "%NODE%" token in a capsule volume path to this node's id, so
 * a single shared picoweb card gives every node its OWN local replica
 * directory (each node keeps its own copy of the replicated data). In
 * place, bounded; a no-op when the token is absent. */
static void subst_node_token(char *path, size_t cap, const char *node) {
    const char *tok = "%NODE%";
    char *pos = strstr(path, tok);
    if (!pos) return;
    size_t toklen = strlen(tok), nodelen = strlen(node), plen = strlen(path);
    if (plen - toklen + nodelen >= cap) return;   /* would overflow: leave as-is */
    size_t tail = plen - (size_t)(pos - path) - toklen;
    memmove(pos + nodelen, pos + toklen, tail + 1);   /* include NUL */
    memcpy(pos, node, nodelen);
}

/* True if s is a bare dotted-quad IPv4 literal (safe for PICOWEB_LISTEN_ADDR). */
static bool is_ipv4_literal(const char *s) {
    if (!s || !s[0]) return false;
    int dots = 0;
    for (const char *p = s; *p; p++) {
        if (*p == '.') dots++;
        else if (*p < '0' || *p > '9') return false;
    }
    return dots == 3;
}

/* Build argv. Returns NULL-terminated array; caller frees the array
 * but not the strings (which leak into the child since exec replaces
 * the address space). */
static char **build_argv(const capsule_t *c, const launch_plan_t *plan,
                         const char *picopod) {
    static const int MAXV = 40 + 2 * CAPSULE_LISTENERS_MAX;
    char **argv = calloc((size_t)MAXV, sizeof *argv);
    if (!argv) return NULL;
    int n = 0;

    if (plan->kind == LK_PW_STANDALONE || plan->kind == LK_PW_PRIMARY ||
        plan->kind == LK_PW_FOLLOWER) {
        /* picoweb's real CLI: positional PORT WWWROOT, then flags. */
        argv[n++] = (char *)c->exec;
        argv[n++] = dupf("%u", pw_port(c));
        argv[n++] = (char *)c->wwwroot;
        if (c->volume[0]) {
            argv[n++] = dupf("--picowal-device=%s", c->volume);
            argv[n++] = (char *)"--picowal-format";
        }
        if (plan->kind == LK_PW_PRIMARY) {
            argv[n++] = (char *)"--picowal-repl";
            argv[n++] = dupf("--picowal-repl-prefix=%s", plan->dg.repl_prefix);
            argv[n++] = (char *)"--picowal-cluster";
            argv[n++] = dupf("--picowal-fence-sock=%s", g_fence_sock);
            argv[n++] = dupf("--picowal-fence-group=%s", plan->dg.group);
            argv[n++] = dupf("--picowal-fence-epoch=%llu",
                             (unsigned long long)plan->dg.epoch);
            argv[n++] = dupf("--picowal-fence-node=%s", g_node_id);
        } else if (plan->kind == LK_PW_FOLLOWER) {
            argv[n++] = (char *)"--picowal-cluster";
            argv[n++] = dupf("--picowal-replica-of=http://%s:%u%s",
                             plan->dg.primary_host, plan->dg.primary_port,
                             plan->dg.repl_prefix);
        }
        argv[n] = NULL;
        return argv;
    }

    /* Generic capsule: historical --www/--port contract. */
    if (c->rootfs[0]) {
        argv[n++] = (char *)picopod;
        argv[n++] = (char *)"run";
        argv[n++] = (char *)"--rootfs";
        argv[n++] = (char *)c->rootfs;
        argv[n++] = (char *)"--workdir";
        argv[n++] = (char *)c->wwwroot;
        argv[n++] = (char *)"--name";
        argv[n++] = (char *)c->name;
        argv[n++] = (char *)"--";
    }
    argv[n++] = (char *)c->exec;
    argv[n++] = (char *)"--www";
    argv[n++] = (char *)c->wwwroot;
    if (c->volume[0]) {
        argv[n++] = (char *)"--volume";
        argv[n++] = (char *)c->volume;
    }
    for (uint8_t i = 0; i < c->num_listeners; i++) {
        const capsule_listener_t *l = &c->listeners[i];
        const char *proto = (l->proto == CAPSULE_PROTO_HTTP) ? "http"
                          : (l->proto == CAPSULE_PROTO_HTTPS_PASSTHRU) ? "https-passthrough"
                          : (l->proto == CAPSULE_PROTO_HTTPS_OFFLOAD) ? "https-offload"
                          : (l->proto == CAPSULE_PROTO_TCP) ? "tcp"
                          : "udp";
        char *buf = l->host[0] ? dupf("%s:%u:%s", proto, l->port, l->host)
                               : dupf("%s:%u", proto, l->port);
        if (!buf) { free(argv); return NULL; }
        argv[n++] = (char *)"--port";
        argv[n++] = buf;
    }
    argv[n] = NULL;
    return argv;
}

static char **build_envp(const capsule_t *c, const launch_plan_t *plan) {
    /* 12 base vars + up to 2 clustered picoweb vars (write token, bind addr). */
    static const int N = 14;
    char **e = calloc((size_t)N + 1, sizeof *e);
    if (!e) return NULL;
    char *path = strdup("PATH=/usr/local/bin:/usr/bin:/bin");
    char *home = malloc(CAPSULE_PATH_MAX + 8);
    char *user = malloc(64), *logname = malloc(64), *shell = strdup("SHELL=/bin/sh");
    char *tz   = strdup("TZ=UTC");
    char *cpu = malloc(64), *mem = malloc(64), *storage = malloc(64);
    char *needs = malloc(CAPSULE_NEEDS_MAX + 32);
    char *quiesce = malloc(CAPSULE_PATH_MAX + 32);
    char *resume = malloc(CAPSULE_PATH_MAX + 32);
    if (!path || !home || !user || !logname || !shell || !tz ||
        !cpu || !mem || !storage || !needs || !quiesce || !resume) {
        free(path); free(home); free(user); free(logname); free(shell); free(tz);
        free(cpu); free(mem); free(storage); free(needs); free(quiesce); free(resume);
        free(e);
        return NULL;
    }
    snprintf(home,    CAPSULE_PATH_MAX + 8, "HOME=%s", c->wwwroot);
    snprintf(user,    64, "USER=cap-%u", c->uid);
    snprintf(logname, 64, "LOGNAME=cap-%u", c->uid);
    snprintf(cpu,     64, "PICO_CPU_MILLIS=%u", c->cpu_millis);
    snprintf(mem,     64, "PICO_MEMORY_BYTES=%llu",
             (unsigned long long)(c->memory_bytes ? c->memory_bytes : CAPSULE_MEMORY_DEFAULT_BYTES));
    snprintf(storage, 64, "PICO_STORAGE_BYTES=%llu", (unsigned long long)c->storage_bytes);
    snprintf(needs,   CAPSULE_NEEDS_MAX + 32, "PICO_NEEDS=%s", c->needs);
    snprintf(quiesce, CAPSULE_PATH_MAX + 32, "PICO_QUIESCE_HOOK=%s", c->quiesce_hook);
    snprintf(resume,  CAPSULE_PATH_MAX + 32, "PICO_RESUME_HOOK=%s", c->resume_hook);
    int n = 0;
    e[n++] = path; e[n++] = home; e[n++] = user;
    e[n++] = logname; e[n++] = shell; e[n++] = tz;
    e[n++] = cpu; e[n++] = mem; e[n++] = storage;
    e[n++] = needs; e[n++] = quiesce; e[n++] = resume;

    /* Clustered picoweb: pass the replication token via env (never argv/
     * log), and pin the listen address to this node's own address so
     * primary + followers can share a port on distinct per-node
     * addresses of one host. */
    bool clustered = (plan->kind == LK_PW_PRIMARY || plan->kind == LK_PW_FOLLOWER);
    if (clustered && g_repl_token[0]) {
        char *tok = dupf("PICOWAL_WRITE_TOKEN=%s", g_repl_token);
        if (tok) e[n++] = tok;
    }
    if (clustered && is_ipv4_literal(plan->bind_addr)) {
        char *addr = dupf("PICOWEB_LISTEN_ADDR=%s", plan->bind_addr);
        if (addr) e[n++] = addr;
    }
    e[n] = NULL;
    return e;
}

static pid_t spawn_capsule(const capsule_t *c, const launch_plan_t *plan,
                           char *err, size_t errcap) {
    /* Clustered picoweb pre-flight: a primary needs both the fence
     * socket and the replication token; a follower needs the token to
     * authenticate to the primary's feed. Refuse (back off) if missing,
     * rather than launch an unfenced/broken instance. */
    if (plan->kind == LK_PW_PRIMARY) {
        if (!g_fence_sock[0]) { snprintf(err, errcap, "picoweb primary needs --fence-sock"); return -1; }
        if (!g_repl_token[0]) { snprintf(err, errcap, "picoweb primary needs --repl-token-file"); return -1; }
    } else if (plan->kind == LK_PW_FOLLOWER) {
        if (!g_repl_token[0]) { snprintf(err, errcap, "picoweb follower needs --repl-token-file"); return -1; }
    }

    char vbuf[256];
    if (validate_runtime(c, vbuf, sizeof vbuf) != 0) {
        snprintf(err, errcap, "%s", vbuf);
        return -1;
    }
    if (ensure_rootfs_unpacked(c, err, errcap) != 0) {
        return -1;
    }
    char picopod_path[PATH_MAX] = {0};
    if (c->rootfs[0] && resolve_picopod_path(picopod_path, sizeof picopod_path) != 0) {
        snprintf(err, errcap, "resolve picopod: %s", strerror(errno));
        return -1;
    }

    int log_fd = open_log_for(c);
    if (log_fd < 0) {
        snprintf(err, errcap, "open log: %s", strerror(errno));
        return -1;
    }
    int errp[2];
    if (pipe2(errp, O_CLOEXEC) != 0) {
        snprintf(err, errcap, "pipe2: %s", strerror(errno));
        close(log_fd); return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        snprintf(err, errcap, "fork: %s", strerror(errno));
        close(log_fd); close(errp[0]); close(errp[1]);
        return -1;
    }

    if (pid == 0) {
        /* ---------------- child ---------------- */
        close(errp[0]);
        int efd = errp[1];

        if (setsid() < 0) child_die(efd, "setsid", errno);

        /* dup the log fd to stdin(null)/stdout/stderr first, before
         * the sweep closes everything. */
        int dn = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (dn < 0)             child_die(efd, "open_devnull", errno);
        if (dup2(dn, 0) < 0)    child_die(efd, "dup2_stdin",  errno);
        if (dup2(log_fd, 1) < 0) child_die(efd, "dup2_stdout", errno);
        if (dup2(log_fd, 2) < 0) child_die(efd, "dup2_stderr", errno);
        close(dn); close(log_fd);

        /* Unblock signals — child inherits the parent's blocked mask. */
        sigset_t empty; sigemptyset(&empty);
        if (sigprocmask(SIG_SETMASK, &empty, NULL) != 0)
            child_die(efd, "sigprocmask", errno);

        /* Apply rlimits before privilege drop so RLIMIT_NPROC counts
         * against the new real UID. RLIMIT_NPROC bounds the capsule's
         * task count: a real capsule is a multi-worker server (picoweb
         * spawns one worker thread per CPU plus background/replication
         * threads), so this is generous enough for many-core hosts while
         * still capping runaway fork/thread bombs. */
        struct rlimit rl;
        rl.rlim_cur = rl.rlim_max = 0;            setrlimit(RLIMIT_CORE,  &rl);
        rl.rlim_cur = rl.rlim_max = 1024;          setrlimit(RLIMIT_NOFILE, &rl);
        rl.rlim_cur = rl.rlim_max = 512;           setrlimit(RLIMIT_NPROC,  &rl);
        uint64_t mem_limit = c->memory_bytes ? c->memory_bytes : CAPSULE_MEMORY_DEFAULT_BYTES;
        rl.rlim_cur = rl.rlim_max = (rlim_t)mem_limit; setrlimit(RLIMIT_AS,  &rl);
        rl.rlim_cur = rl.rlim_max = 1ul<<30;       setrlimit(RLIMIT_FSIZE,  &rl);

        /* PR_SET_NO_NEW_PRIVS before drop priv (R3). */
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0)
            child_die(efd, "no_new_privs", errno);

        /* Clear supplementary groups (R2). Best-effort if not root. */
        (void)setgroups(0, NULL);

        if (setresgid((gid_t)c->gid, (gid_t)c->gid, (gid_t)c->gid) != 0) {
            if (errno != EPERM) child_die(efd, "setresgid", errno);
        }
        if (setresuid((uid_t)c->uid, (uid_t)c->uid, (uid_t)c->uid) != 0) {
            if (errno != EPERM) child_die(efd, "setresuid", errno);
        }

        if (!c->rootfs[0] && chdir(c->wwwroot) != 0)
            child_die(efd, "chdir", errno);

        /* Close anything else we still have (the error pipe stays
         * because it's O_CLOEXEC and will close automatically on
         * successful execve). */
        close_extra_fds(-1, efd);

        char **argv = build_argv(c, plan, picopod_path);
        char **envp = build_envp(c, plan);
        if (!argv || !envp) child_die(efd, "argv_envp", ENOMEM);

        execve(c->rootfs[0] ? picopod_path : c->exec, argv, envp);
        child_die(efd, "execve", errno);
    }

    /* ---------------- parent ---------------- */
    close(errp[1]);
    close(log_fd);

    /* Best-effort: drain any immediate child error within 100 ms. */
    struct pollfd pf = { .fd = errp[0], .events = POLLIN };
    int pr = poll(&pf, 1, 100);
    if (pr > 0 && (pf.revents & POLLIN)) {
        char buf[256];
        ssize_t r = read(errp[0], buf, sizeof buf - 1);
        if (r > 0) {
            buf[r] = '\0';
            /* strip trailing newline */
            while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r')) buf[--r] = '\0';
            snprintf(err, errcap, "child setup: %s", buf);
            /* Reap the failed child synchronously so it doesn't
             * surface later as a stale SIGCHLD. */
            int st = 0;
            waitpid(pid, &st, 0);
            close(errp[0]);
            return -1;
        }
    }
    close(errp[0]);
    return pid;
}

/* ------------------------------------------------------------------ */
/* Termination                                                        */
/* ------------------------------------------------------------------ */

static void slot_send_term(proc_slot_t *s) {
    pid_t target = s->pgid > 0 ? s->pgid : s->pid;
    if (target <= 0) return;
    /* setsid() in the child made pid the pgid leader, so a negative
     * pid signals the whole group (R11). */
    (void)kill(-target, SIGTERM);
    s->state = SLOT_TERMINATING;
    s->terminate_deadline_ms = now_ms() + TERM_GRACE_MS;
}

static void slot_force_kill(proc_slot_t *s) {
    pid_t target = s->pgid > 0 ? s->pgid : s->pid;
    if (target <= 0) return;
    (void)kill(-target, SIGKILL);
}

/* ------------------------------------------------------------------ */
/* Reconcile                                                          */
/* ------------------------------------------------------------------ */

static void note_exit(proc_slot_t *s, int wstatus) {
    if (s->pgid > 0) {
        (void)kill(-s->pgid, SIGKILL);
    }
    s->last_exit_ms = now_ms();
    s->last_exit_status = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus)
                       : (WIFSIGNALED(wstatus) ? -WTERMSIG(wstatus) : -1);
    /* Backoff math: if it ran for > UPTIME_RESET_MS, reset count;
     * otherwise grow it. */
    uint64_t lifetime = (s->start_ms && s->last_exit_ms > s->start_ms)
                      ? s->last_exit_ms - s->start_ms : 0;
    if (lifetime > UPTIME_RESET_MS) s->restart_count = 0;
    else                            s->restart_count++;

    uint64_t backoff = BACKOFF_MIN_MS;
    for (int i = 1; i < s->restart_count && backoff < BACKOFF_MAX_MS; i++)
        backoff *= 2;
    if (backoff > BACKOFF_MAX_MS) backoff = BACKOFF_MAX_MS;
    s->backoff_until_ms = s->last_exit_ms + backoff;

    s->pid = 0;
    s->pid = 0;
    s->state = SLOT_BACKING_OFF;
    s->start_ms = 0;
    s->terminate_deadline_ms = 0;
    s->generation++;
}

static void reap_zombies(void) {
    for (;;) {
        int st = 0;
        pid_t pid = waitpid(-1, &st, WNOHANG);
        if (pid <= 0) break;
        pthread_mutex_lock(&g_procs_mu);
        proc_slot_t *s = slot_find_by_pid(pid);
        if (s) note_exit(s, st);
        pthread_mutex_unlock(&g_procs_mu);
        if (!s) {
            fprintf(stderr, "picohost: reaped unknown pid %d status=%d\n",
                    (int)pid, st);
        }
    }
}

static bool placement_allows_local(uint32_t card_id) {
    uint8_t buf[4096];
    uint32_t got = 0;
    picowal_api_status_t st = picowal_client_get(g_state, PICOHOST_PACK_PLACEMENTS,
                                                 card_id, buf, sizeof buf, &got);
    if (st == PICOWAL_API_NOT_FOUND) return true;
    if (st != PICOWAL_API_OK) {
        fprintf(stderr, "picohost: placement read failed for card %u\n", card_id);
        return false;
    }
    placement_t p;
    if (placement_decode(buf, got, &p) != 0 ||
        capsule_card_id(p.capsule) != card_id) {
        fprintf(stderr, "picohost: invalid placement card %u\n", card_id);
        return false;
    }
    return placement_contains_node(&p, g_node_id);
}

/* Resolve how a capsule should be launched on this node. Loads the
 * capsule card (filling *out and the change-detection hash) and, for
 * picoweb-kind capsules, consults placement + the committed data-group
 * assignment to pick GENERIC / STANDALONE / PRIMARY / FOLLOWER / WAIT.
 * The assignment bytes are folded into the hash so an epoch or topology
 * change triggers a graceful restart with fresh args. */
static void resolve_launch(uint32_t card_id, capsule_t *out, launch_plan_t *plan) {
    memset(plan, 0, sizeof *plan);
    uint8_t buf[4096]; uint32_t got = 0;
    if (picowal_client_get(g_state, PICOHOST_PACK_CAPSULES, card_id,
                           buf, sizeof buf, &got) != PICOWAL_API_OK ||
        capsule_decode(buf, got, out) != 0) {
        out->flags = 0; out->name[0] = '\0';
        plan->kind = LK_NONE; plan->hash = 0;
        return;
    }
    plan->hash = fnv1a64(buf, got);

    if (out->kind != CAPSULE_KIND_PICOWEB) { plan->kind = LK_GENERIC; return; }

    /* picoweb: clustered iff a placement with >=1 target exists. */
    uint8_t pbuf[4096]; uint32_t plen = 0;
    placement_t p;
    bool clustered = picowal_client_get(g_state, PICOHOST_PACK_PLACEMENTS, card_id,
                                        pbuf, sizeof pbuf, &plen) == PICOWAL_API_OK &&
                     placement_decode(pbuf, plen, &p) == 0 &&
                     strcmp(p.capsule, out->name) == 0 && p.num_targets > 0;
    if (!clustered) { plan->kind = LK_PW_STANDALONE; return; }

    uint8_t dbuf[512]; uint32_t dlen = 0;
    if (picowal_client_get(g_state, PICO_PACK_DATAGROUPS, card_id,
                           dbuf, sizeof dbuf, &dlen) != PICOWAL_API_OK ||
        datagroup_decode(dbuf, dlen, &plan->dg) != 0 ||
        strcmp(plan->dg.group, out->name) != 0) {
        plan->kind = LK_PW_WAIT;   /* no assignment yet — wait */
        return;
    }
    /* Mix the assignment into the change-detection hash. */
    plan->hash = plan->hash * 1099511628211ull ^ fnv1a64(dbuf, dlen);
    for (uint8_t i = 0; i < p.num_targets; i++)
        if (strcmp(p.targets[i].node_id, g_node_id) == 0 &&
            strlen(p.targets[i].host) <= DATAGROUP_ADDR_MAX)
            snprintf(plan->bind_addr, sizeof plan->bind_addr, "%s", p.targets[i].host);

    if (datagroup_is_primary(&plan->dg, g_node_id))       plan->kind = LK_PW_PRIMARY;
    else if (datagroup_is_follower(&plan->dg, g_node_id)) plan->kind = LK_PW_FOLLOWER;
    else                                                  plan->kind = LK_PW_WAIT;
}

static void reconcile(void) {
    uint32_t ids[256];
    uint32_t n = 0;
    picowal_client_list(g_state, PICOHOST_PACK_CAPSULES, ids, 256, &n);

    /* Track which slots are still desired, so we can GC the rest. */
    bool slot_seen[MAX_PROCS] = {0};
    uint64_t now = now_ms();

    pthread_mutex_lock(&g_procs_mu);

    for (uint32_t i = 0; i < n; i++) {
        capsule_t c;
        launch_plan_t plan;
        resolve_launch(ids[i], &c, &plan);
        if (!c.name[0]) continue;   /* unreadable / invalid card */
        /* Per-node volume path for picoweb capsules (each node keeps its
         * own local replica of the data). */
        if (plan.kind == LK_PW_PRIMARY || plan.kind == LK_PW_FOLLOWER ||
            plan.kind == LK_PW_STANDALONE)
            subst_node_token(c.volume, sizeof c.volume, g_node_id);
        uint64_t hash = plan.hash;

        proc_slot_t *s = slot_find_by_card(ids[i]);
        /* Whether this node should run the capsule. Generic/standalone
         * honour placement; a clustered picoweb runs only in the role its
         * committed assignment gives it (PRIMARY/FOLLOWER), and waits
         * (does not run) while unassigned. */
        bool enabled = (c.flags & CAPSULE_FLAG_ENABLED) != 0;
        bool desired;
        switch (plan.kind) {
        case LK_PW_PRIMARY:
        case LK_PW_FOLLOWER:  desired = enabled; break;
        case LK_PW_WAIT:
        case LK_NONE:         desired = false; break;
        default:              desired = enabled && placement_allows_local(ids[i]); break;
        }

        if (!s) {
            if (!desired) continue;
            s = slot_alloc();
            if (!s) {
                fprintf(stderr, "picohost: out of proc slots\n"); continue;
            }
            memset(s, 0, sizeof *s);
            s->state = SLOT_BACKING_OFF;
            s->card_id = ids[i];
            strncpy(s->name, c.name, sizeof s->name - 1);
            s->card_hash = hash;
            s->generation = 1;
        }
        slot_seen[s - g_procs] = true;

        if (!desired) {
            /* Card present but disabled / unassigned. Kill if running. */
            if (s->state == SLOT_RUNNING) slot_send_term(s);
            continue;
        }

        if (s->state == SLOT_RUNNING) {
            if (s->card_hash != hash) {
                /* Config/topology/epoch changed -> graceful restart. */
                s->card_hash = hash;
                s->generation++;
                slot_send_term(s);
            }
            continue;
        }
        if (s->state == SLOT_TERMINATING) {
            if (now >= s->terminate_deadline_ms) slot_force_kill(s);
            continue;
        }
        if (s->state == SLOT_BACKING_OFF) {
            if (now < s->backoff_until_ms) continue;
            char err[256] = {0};
            s->card_hash = hash;
            pid_t pid = spawn_capsule(&c, &plan, err, sizeof err);
            if (pid <= 0) {
                fprintf(stderr, "picohost: spawn %s failed: %s\n",
                        c.name, err[0] ? err : "unknown");
                s->restart_count++;
                uint64_t b = BACKOFF_MIN_MS;
                for (int k = 1; k < s->restart_count && b < BACKOFF_MAX_MS; k++) b *= 2;
                if (b > BACKOFF_MAX_MS) b = BACKOFF_MAX_MS;
                s->backoff_until_ms = now + b;
                continue;
            }
            s->pid = pid;
            s->pgid = pid;
            s->state = SLOT_RUNNING;
            s->start_ms = now;
            fprintf(stderr, "picohost: spawned %s pid=%d\n", c.name, (int)pid);
        }
    }

    /* GC: slots whose cards are gone */
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_slot_t *s = &g_procs[i];
        if (s->state == SLOT_EMPTY) continue;
        if (slot_seen[i]) continue;
        if (s->state == SLOT_RUNNING) slot_send_term(s);
        else if (s->state == SLOT_TERMINATING) {
            if (now >= s->terminate_deadline_ms) slot_force_kill(s);
        } else {
            if (s->pgid > 0) (void)kill(-s->pgid, SIGKILL);
            /* BACKING_OFF + card gone -> free slot. */
            fprintf(stderr, "picohost: forgetting %s (card removed)\n", s->name);
            memset(s, 0, sizeof *s);
        }
    }

    pthread_mutex_unlock(&g_procs_mu);
}

/* ------------------------------------------------------------------ */
/* Thread main                                                        */
/* ------------------------------------------------------------------ */

static void *sup_thread(void *arg) {
    (void)arg;
    struct pollfd pfds[2] = {
        { .fd = g_signalfd, .events = POLLIN },
        { .fd = g_stopfd[0], .events = POLLIN },
    };
    while (g_running) {
        int r = poll(pfds, 2, RECONCILE_INTERVAL_MS);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (pfds[1].revents & POLLIN) break;
        if (pfds[0].revents & POLLIN) {
            struct signalfd_siginfo si;
            while (read(g_signalfd, &si, sizeof si) == (ssize_t)sizeof si) {
                /* drain; we'll waitpid below */
            }
        }
        reap_zombies();
        reconcile();
    }
    /* Shutdown: terminate every live capsule. */
    pthread_mutex_lock(&g_procs_mu);
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i].state == SLOT_RUNNING) slot_send_term(&g_procs[i]);
    }
    pthread_mutex_unlock(&g_procs_mu);
    /* Give them up to TERM_GRACE_MS then SIGKILL + reap. */
    uint64_t deadline = now_ms() + TERM_GRACE_MS;
    while (now_ms() < deadline) {
        reap_zombies();
        pthread_mutex_lock(&g_procs_mu);
        int alive = 0;
        for (int i = 0; i < MAX_PROCS; i++)
            if (g_procs[i].state == SLOT_TERMINATING || g_procs[i].state == SLOT_RUNNING) alive++;
        pthread_mutex_unlock(&g_procs_mu);
        if (!alive) break;
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 100000000 };
        nanosleep(&ts, NULL);
    }
    pthread_mutex_lock(&g_procs_mu);
    for (int i = 0; i < MAX_PROCS; i++) {
        if (g_procs[i].pid > 0) slot_force_kill(&g_procs[i]);
    }
    pthread_mutex_unlock(&g_procs_mu);
    reap_zombies();
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Public start/stop                                                  */
/* ------------------------------------------------------------------ */

int picohost_supervisor_pre_thread_init(void) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    if (pthread_sigmask(SIG_BLOCK, &mask, NULL) != 0) return -1;
    return 0;
}

int picohost_supervisor_start(picowal_client_t *state, const char *node_id,
                              const char *fence_sock, const char *repl_token) {
    if (!state || !node_id || strlen(node_id) > PLACEMENT_NODE_MAX) return -1;
    g_state = state;
    strcpy(g_node_id, node_id);
    g_fence_sock[0] = '\0';
    g_repl_token[0] = '\0';
    if (fence_sock && fence_sock[0] && strlen(fence_sock) < sizeof g_fence_sock)
        strcpy(g_fence_sock, fence_sock);
    if (repl_token && repl_token[0] && strlen(repl_token) < sizeof g_repl_token)
        strcpy(g_repl_token, repl_token);
    memset(g_procs, 0, sizeof g_procs);

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    g_signalfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (g_signalfd < 0) return -1;

    if (pipe2(g_stopfd, O_NONBLOCK | O_CLOEXEC) != 0) {
        close(g_signalfd); g_signalfd = -1; return -1;
    }

    g_running = 1;
    if (pthread_create(&g_thread, NULL, sup_thread, NULL) != 0) {
        g_running = 0;
        close(g_signalfd); g_signalfd = -1;
        close(g_stopfd[0]); close(g_stopfd[1]);
        g_stopfd[0] = g_stopfd[1] = -1;
        return -1;
    }
    return 0;
}

void picohost_supervisor_stop(void) {
    if (!g_running) return;
    g_running = 0;
    if (g_stopfd[1] >= 0) { char c = 0; (void)!write(g_stopfd[1], &c, 1); }
    pthread_join(g_thread, NULL);
    if (g_signalfd >= 0) { close(g_signalfd); g_signalfd = -1; }
    if (g_stopfd[0] >= 0) { close(g_stopfd[0]); close(g_stopfd[1]);
                            g_stopfd[0] = g_stopfd[1] = -1; }
}

int picohost_supervisor_running_count(void) {
    int n = 0;
    pthread_mutex_lock(&g_procs_mu);
    for (int i = 0; i < MAX_PROCS; i++)
        if (g_procs[i].state == SLOT_RUNNING) n++;
    pthread_mutex_unlock(&g_procs_mu);
    return n;
}
