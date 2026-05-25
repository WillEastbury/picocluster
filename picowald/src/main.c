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
        "  --listen IP:PORT       Admin HTTP bind (default: %s)\n"
        "  --wal-addr IP          UDP WAL bind addr (default: %s)\n"
        "  --wal-port PORT        UDP WAL bind port (default: %u)\n"
        "  --version, -V          Print version and exit\n"
        "  --help,    -h          Print this help and exit\n",
        PICOWALD_VERSION_MAJOR, PICOWALD_VERSION_MINOR, PICOWALD_VERSION_PATCH,
        argv0,
        DEFAULT_DATA, DEFAULT_ADMIN_BIND, DEFAULT_WAL_ADDR, DEFAULT_WAL_PORT);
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
    char admin_ip[64]            = "127.0.0.1";
    uint16_t admin_port          = 17500;
    char wal_addr[64]            = "127.0.0.1";
    uint16_t wal_port            = DEFAULT_WAL_PORT;
    enum cli_mode mode           = CLI_RUN;
    const char *dump_pack        = NULL;
    const char *backup_path      = NULL;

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
        {"listen",    required_argument, 0, 'l'},
        {"wal-addr",  required_argument, 0, 'A'},
        {"wal-port",  required_argument, 0, 'P'},
        {"check",     no_argument,       0, 'C'},
        {"repair",    no_argument,       0, 'R'},
        {"dump-pack", required_argument, 0, 'D'},
        {"backup",    required_argument, 0, 'B'},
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
     * admin_http) to reach without plumbing the handle everywhere. */
    picowald_set_singleton(h);

    if (picowald_udp_wal_start(wal_addr, wal_port) != 0) {
        fprintf(stderr, "picowald: failed to bind UDP WAL on %s:%u: %s\n",
                wal_addr, wal_port, strerror(errno));
        picowal_close(h);
        return 1;
    }

    if (picowald_admin_http_start(admin_ip, admin_port) != 0) {
        fprintf(stderr, "picowald: failed to bind admin HTTP on %s:%u: %s\n",
                admin_ip, admin_port, strerror(errno));
        picowald_udp_wal_stop();
        picowal_close(h);
        return 1;
    }

    fprintf(stderr, "picowald: ready  data=%s  wal=%s:%u  admin=%s:%u\n",
            data_path, wal_addr, wal_port, admin_ip, admin_port);

    /* Main loop — components run on their own threads; this thread
     * just waits for shutdown. */
    while (!g_shutdown_requested) {
        pause();
    }

    fprintf(stderr, "picowald: shutdown requested\n");
    picowald_admin_http_stop();
    picowald_udp_wal_stop();
    picowal_close(h);
    return 0;
}
