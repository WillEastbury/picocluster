/*
 * picowald — Linux picowal daemon, entry point.
 *
 * Usage:
 *   picowald [options]
 *
 *   --data PATH             Backing file (default: ./state.db)
 *   --slot-size N           Slot size in bytes when creating a new
 *                           state file (default: probe via statvfs).
 *                           Must be a power of two in [512, 65536].
 *                           Ignored if the state file already exists.
 *   --sock PATH             Unix-domain state API socket (default:
 *                           /run/picocluster/state.sock) — the only
 *                           supported way picohost/picoproxy reach
 *                           cluster state.
 *   --listen IP:PORT        Admin HTTP bind (default: 127.0.0.1:17500)
 *   --wal-port PORT         UDP WAL bind (default: 8002, on 127.0.0.1)
 *   --wal-addr IP           UDP WAL bind addr (default: 127.0.0.1)
 *
 *   --check                 Validate state file and exit (rc 0 = clean)
 *   --repair                Attempt best-effort repair and exit
 *   --dump-pack NAME|ID     Dump all cards in a pack as JSON to stdout
 *   --backup PATH           Atomic snapshot copy of state file
 *
 *   --version, -V           Print version and exit
 *   --help,    -h           Print this help and exit
 *
 * Exit codes:
 *   0  success
 *   1  generic error
 *   2  bad arguments
 *   3  state file unreadable / corrupt (after --check)
 *   4  IO error during --backup
 */

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "picowald.h"
#include "internal.h"
#include "raft.h"
#include "cluster_ctrl.h"
#include "fence_proto.h"

static const char *DEFAULT_DATA       = "./state.db";
static const char *DEFAULT_ADMIN_BIND = "127.0.0.1:17500";
static const char *DEFAULT_WAL_ADDR   = "127.0.0.1";
static const uint16_t DEFAULT_WAL_PORT = 8002;

static volatile sig_atomic_t g_shutdown_requested = 0;

static void on_signal(int sig) {
    (void)sig;
    g_shutdown_requested = 1;
}

static void print_help(FILE *f, const char *argv0) {
    fprintf(f,
        "picowald %d.%d.%d — Linux picowal daemon\n"
        "\n"
        "Usage: %s [options]\n"
        "\n"
        "Run modes:\n"
        "  (default)              Run daemon: UDP WAL + admin HTTP\n"
        "  --check                Validate state file and exit\n"
        "  --repair               Attempt best-effort repair and exit\n"
        "  --dump-pack NAME|ID    Dump pack contents as JSON and exit\n"
        "  --backup PATH          Atomic snapshot copy of state file\n"
        "\n"
        "Options:\n"
        "  --data PATH            Backing file (default: %s)\n"
        "  --slot-size N          Slot size in bytes when creating a new state\n"
        "                         file (power of 2 in [512, 65536]; default:\n"
        "                         probe via statvfs). Ignored if file exists.\n"
        "  --sock PATH            Unix-domain state API socket (default: %s)\n"
        "  --listen IP:PORT       Admin HTTP bind (default: %s)\n"
        "  --wal-addr IP          UDP WAL bind addr (default: %s)\n"
        "  --wal-port PORT        UDP WAL bind port (default: %u)\n"
        "\n"
        "Control-plane replication (clustering — off unless --cluster and the\n"
        "fields below are given; the legacy UDP WAL is disabled while clustered\n"
        "so it can never mutate replicated cluster packs):\n"
        "  --cluster              Enable replicated control state (raft)\n"
        "  --node-id ID           This node's stable identity (required)\n"
        "  --cluster-listen IP:PORT   Raft transport bind/advertise (required)\n"
        "  --cluster-key-file P   0600 shared HMAC key for replication auth\n"
        "  --cluster-dir PATH     Raft meta/log/snapshot dir (default: <data>.raft)\n"
        "  --cluster-sock PATH    Local control/status socket (default: %s)\n"
        "  --fence-sock PATH      Data-fence check socket (default: %s)\n"
        "  --cluster-bootstrap    Form a fresh single-voter cluster if no state\n"
        "  --cluster-snap-threshold N  Log entries before compaction (default 512)\n"
        "  --version, -V          Print version and exit\n"
        "  --help,    -h          Print this help and exit\n",
        PICOWALD_VERSION_MAJOR, PICOWALD_VERSION_MINOR, PICOWALD_VERSION_PATCH,
        argv0,
        DEFAULT_DATA, PICOWALD_STATE_SOCK_DEFAULT, DEFAULT_ADMIN_BIND, DEFAULT_WAL_ADDR, DEFAULT_WAL_PORT,
        PCLUSTER_CTRL_SOCK_DEFAULT, PICOWALD_FENCE_SOCK_DEFAULT);
}

static int parse_bind(const char *s, char *out_ip, size_t ip_cap,
                      uint16_t *out_port) {
    const char *colon = strrchr(s, ':');
    if (!colon || colon == s) return -1;
    size_t n = (size_t)(colon - s);
    if (n + 1 > ip_cap) return -1;
    memcpy(out_ip, s, n);
    out_ip[n] = '\0';
    char *end = NULL;
    long p = strtol(colon + 1, &end, 10);
    if (!end || *end != '\0' || p <= 0 || p > 65535) return -1;
    *out_port = (uint16_t)p;
    return 0;
}

enum cli_mode {
    CLI_RUN,
    CLI_CHECK,
    CLI_REPAIR,
    CLI_DUMP,
    CLI_BACKUP,
};

int main(int argc, char **argv) {
    const char *data_path        = DEFAULT_DATA;
    uint32_t slot_size_override  = 0;          /* 0 = probe / use stored */
    const char *sock_path        = PICOWALD_STATE_SOCK_DEFAULT;
    char admin_ip[64]            = "127.0.0.1";
    uint16_t admin_port          = 17500;
    char wal_addr[64]            = "127.0.0.1";
    uint16_t wal_port            = DEFAULT_WAL_PORT;
    enum cli_mode mode           = CLI_RUN;
    const char *dump_pack        = NULL;
    const char *backup_path      = NULL;

    /* Clustering (control-plane replication). Off unless --cluster. */
    bool        cluster_enabled  = false;
    bool        cluster_bootstrap= false;
    const char *node_id          = NULL;
    char        cl_ip[64]        = "";
    uint16_t    cl_port          = 0;
    const char *cluster_key_file = NULL;
    const char *cluster_dir      = NULL;
    const char *cluster_sock     = PCLUSTER_CTRL_SOCK_DEFAULT;
    const char *fence_sock       = PICOWALD_FENCE_SOCK_DEFAULT;
    uint32_t    snap_threshold   = 0;

    /* Default admin bind parses from DEFAULT_ADMIN_BIND so we keep
     * the literal in exactly one place. */
    if (parse_bind(DEFAULT_ADMIN_BIND, admin_ip, sizeof admin_ip,
                   &admin_port) != 0) {
        fprintf(stderr, "internal: bad default admin bind\n");
        return 1;
    }

    static const struct option longopts[] = {
        {"data",      required_argument, 0, 'd'},
        {"slot-size", required_argument, 0, 'S'},
        {"sock",      required_argument, 0, 's'},
        {"listen",    required_argument, 0, 'l'},
        {"wal-addr",  required_argument, 0, 'A'},
        {"wal-port",  required_argument, 0, 'P'},
        {"check",     no_argument,       0, 'C'},
        {"repair",    no_argument,       0, 'R'},
        {"dump-pack", required_argument, 0, 'D'},
        {"backup",    required_argument, 0, 'B'},
        {"cluster",             no_argument,       0, 300},
        {"node-id",             required_argument, 0, 301},
        {"cluster-listen",      required_argument, 0, 302},
        {"cluster-key-file",    required_argument, 0, 303},
        {"cluster-dir",         required_argument, 0, 304},
        {"cluster-sock",        required_argument, 0, 305},
        {"cluster-bootstrap",   no_argument,       0, 306},
        {"cluster-snap-threshold", required_argument, 0, 307},
        {"fence-sock",          required_argument, 0, 308},
        {"version",   no_argument,       0, 'V'},
        {"help",      no_argument,       0, 'h'},
        {0,0,0,0},
    };

    int opt, idx;
    while ((opt = getopt_long(argc, argv, "Vh", longopts, &idx)) != -1) {
        switch (opt) {
        case 'd': data_path = optarg; break;
        case 'S': {
            char *end = NULL;
            long n = strtol(optarg, &end, 10);
            if (!end || *end != '\0' || n < 512 || n > 65536
                || (n & (n - 1)) != 0) {
                fprintf(stderr, "picowald: --slot-size must be a power of "
                                "two in [512, 65536]: %s\n", optarg);
                return 2;
            }
            slot_size_override = (uint32_t)n;
            break;
        }
        case 's': sock_path = optarg; break;
        case 'l':
            if (parse_bind(optarg, admin_ip, sizeof admin_ip,
                           &admin_port) != 0) {
                fprintf(stderr, "picowald: bad --listen value: %s\n", optarg);
                return 2;
            }
            break;
        case 'A':
            if (strlen(optarg) >= sizeof wal_addr) {
                fprintf(stderr, "picowald: --wal-addr too long\n");
                return 2;
            }
            strncpy(wal_addr, optarg, sizeof wal_addr - 1);
            wal_addr[sizeof wal_addr - 1] = '\0';
            break;
        case 'P': {
            char *end = NULL;
            long p = strtol(optarg, &end, 10);
            if (!end || *end != '\0' || p <= 0 || p > 65535) {
                fprintf(stderr, "picowald: bad --wal-port: %s\n", optarg);
                return 2;
            }
            wal_port = (uint16_t)p;
            break;
        }
        case 'C': mode = CLI_CHECK; break;
        case 'R': mode = CLI_REPAIR; break;
        case 'D': mode = CLI_DUMP;   dump_pack = optarg; break;
        case 'B': mode = CLI_BACKUP; backup_path = optarg; break;
        case 300: cluster_enabled = true; break;
        case 301: node_id = optarg; break;
        case 302:
            if (parse_bind(optarg, cl_ip, sizeof cl_ip, &cl_port) != 0) {
                fprintf(stderr, "picowald: bad --cluster-listen value: %s\n", optarg);
                return 2;
            }
            break;
        case 303: cluster_key_file = optarg; break;
        case 304: cluster_dir = optarg; break;
        case 305: cluster_sock = optarg; break;
        case 306: cluster_bootstrap = true; break;
        case 307: {
            char *end = NULL;
            unsigned long v = strtoul(optarg, &end, 10);
            if (!end || *end != '\0' || v == 0 || v > UINT32_MAX) {
                fprintf(stderr, "picowald: bad --cluster-snap-threshold: %s\n", optarg);
                return 2;
            }
            snap_threshold = (uint32_t)v;
            break;
        }
        case 308: fence_sock = optarg; break;
        case 'V':
            printf("picowald %d.%d.%d\n",
                   PICOWALD_VERSION_MAJOR, PICOWALD_VERSION_MINOR,
                   PICOWALD_VERSION_PATCH);
            return 0;
        case 'h':
            print_help(stdout, argv[0]);
            return 0;
        case '?':
        default:
            print_help(stderr, argv[0]);
            return 2;
        }
    }

    if (optind < argc) {
        fprintf(stderr, "picowald: unexpected argument: %s\n", argv[optind]);
        return 2;
    }

    /* One-shot modes dispatch and exit. */
    switch (mode) {
    case CLI_CHECK:  return picowald_mode_check(data_path);
    case CLI_REPAIR: return picowald_mode_repair(data_path);
    case CLI_DUMP:   return picowald_mode_dump(data_path, dump_pack);
    case CLI_BACKUP: return picowald_mode_backup(data_path, backup_path);
    case CLI_RUN:    break;
    }

    /* Daemon mode. */
    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    picowal_t *h = picowal_open_ex(data_path, slot_size_override);
    if (!h) {
        fprintf(stderr, "picowald: failed to open state file %s: %s\n",
                data_path, strerror(errno));
        return 1;
    }

    /* Stash the singleton for daemon-only protocol code (udp_wal /
     * admin_http / state_api) to reach without plumbing the handle
     * everywhere. */
    picowald_set_singleton(h);

    /* Clustering: bring up replication before anything that serves
     * mutations. While clustered the legacy UDP WAL stays down so it
     * can never write authoritative (replicated) cluster packs. */
    bool cluster_started = false;
    bool ctrl_started = false;
    bool fence_started = false;
    char default_cluster_dir[600];
    if (cluster_enabled) {
        if (!node_id || !node_id[0] || cl_port == 0 || !cl_ip[0] ||
            !cluster_key_file || !cluster_key_file[0]) {
            fprintf(stderr, "picowald: --cluster requires --node-id, "
                            "--cluster-listen IP:PORT and --cluster-key-file\n");
            picowal_close(h);
            return 2;
        }
        if (!cluster_dir) {
            snprintf(default_cluster_dir, sizeof default_cluster_dir, "%s.raft", data_path);
            cluster_dir = default_cluster_dir;
        }
        picoraft_config_t rcfg = {
            .node_id = node_id, .listen_addr = cl_ip, .listen_port = cl_port,
            .key_file = cluster_key_file, .dir = cluster_dir,
            .bootstrap = cluster_bootstrap, .snap_threshold = snap_threshold, .sm = h,
        };
        if (picoraft_start(&rcfg) != 0) {
            fprintf(stderr, "picowald: failed to start replication: %s\n", strerror(errno));
            picowal_close(h);
            return 1;
        }
        cluster_started = true;
        if (picowald_cluster_ctrl_start(cluster_sock) != 0)
            fprintf(stderr, "picowald: cluster control socket unavailable: %s\n",
                    strerror(errno));
        else
            ctrl_started = true;
        if (picowald_fence_api_start(fence_sock) != 0)
            fprintf(stderr, "picowald: data-fence socket unavailable: %s\n",
                    strerror(errno));
        else
            fence_started = true;
    } else {
        if (picowald_udp_wal_start(wal_addr, wal_port) != 0) {
            fprintf(stderr, "picowald: failed to bind UDP WAL on %s:%u: %s\n",
                    wal_addr, wal_port, strerror(errno));
            picowal_close(h);
            return 1;
        }
    }

    if (picowald_admin_http_start(admin_ip, admin_port) != 0) {
        fprintf(stderr, "picowald: failed to bind admin HTTP on %s:%u: %s\n",
                admin_ip, admin_port, strerror(errno));
        if (cluster_started) { if (fence_started) picowald_fence_api_stop(); if (ctrl_started) picowald_cluster_ctrl_stop(); picoraft_stop(); }
        else picowald_udp_wal_stop();
        picowal_close(h);
        return 1;
    }

    if (picowald_state_api_start(sock_path) != 0) {
        fprintf(stderr, "picowald: failed to bind state API socket %s: %s\n",
                sock_path, strerror(errno));
        picowald_admin_http_stop();
        if (cluster_started) { if (fence_started) picowald_fence_api_stop(); if (ctrl_started) picowald_cluster_ctrl_stop(); picoraft_stop(); }
        else picowald_udp_wal_stop();
        picowal_close(h);
        return 1;
    }

    if (cluster_started)
        fprintf(stderr, "picowald: ready  data=%s  sock=%s  cluster=%s:%u  node=%s  admin=%s:%u\n",
                data_path, sock_path, cl_ip, cl_port, node_id, admin_ip, admin_port);
    else
        fprintf(stderr, "picowald: ready  data=%s  sock=%s  wal=%s:%u  admin=%s:%u\n",
                data_path, sock_path, wal_addr, wal_port, admin_ip, admin_port);

    /* Main loop — components run on their own threads; this thread
     * just waits for shutdown. */
    while (!g_shutdown_requested) {
        pause();
    }

    fprintf(stderr, "picowald: shutdown requested\n");
    picowald_state_api_stop();
    picowald_admin_http_stop();
    if (cluster_started) {
        if (fence_started) picowald_fence_api_stop();
        if (ctrl_started) picowald_cluster_ctrl_stop();
        picoraft_stop();
    } else {
        picowald_udp_wal_stop();
    }
    picowal_close(h);
    return 0;
}
