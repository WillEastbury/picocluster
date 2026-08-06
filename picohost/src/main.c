/*
 * picohost — supervisor + control plane for picocluster.
 *
 * picohost never opens the cluster state.db file. picowald is the
 * sole owner/writer of cluster state; picohost reaches capsule and
 * placement cards exclusively through picowald's Unix-domain state
 * API (see picowal_client.h / --state-sock). It also exposes its own
 * Unix-socket REST control plane for capsule CRUD (picoctl), and
 * supervises capsule processes toward the desired state.
 */

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "picowald.h"
#include "picowal_client.h"
#include "picohost.h"
#include "cluster_bootstrap.h"
#include "cluster_ctrl.h"
#include "cluster_link.h"
#include "control.h"
#include "datagroup_reconcile.h"
#include "dns_registration.h"
#include "fence_proto.h"
#include "gossip.h"
#include "node_identity.h"
#include "supervisor.h"

static volatile sig_atomic_t g_shutdown = 0;
static void on_signal(int s) { (void)s; g_shutdown = 1; }

/* Read the picowal replication token from a 0600 file into `out`
 * (NUL-terminated, trailing whitespace stripped). Returns 0 on success,
 * -1 on failure. The token is never logged or placed on any argv. */
static int read_token_file(const char *path, char *out, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { close(fd); return -1; }
    if (st.st_mode & 0077)
        fprintf(stderr, "picohost: warning: repl token file %s is group/other-accessible; "
                "chmod 600 recommended\n", path);
    char buf[256];
    ssize_t r = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (r <= 0) return -1;
    buf[r] = '\0';
    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r' ||
                     buf[r - 1] == ' ' || buf[r - 1] == '\t'))
        buf[--r] = '\0';
    if (r <= 0 || (size_t)r >= cap) return -1;
    memcpy(out, buf, (size_t)r + 1);
    return 0;
}

static void print_help(FILE *f, const char *argv0) {
    fprintf(f,
        "picohost %d.%d.%d — picocluster supervisor + control plane\n"
        "\n"
        "Usage: %s [options]\n"
        "\n"
        "Options:\n"
        "  --state-sock PATH    picowald's Unix-domain state API socket\n"
        "                       (default: %s)\n"
        "  --data PATH          Deprecated alias: no longer opens a file —\n"
        "                       only used to derive <PATH>.node-id when\n"
        "                       --node-id is not given (default: %s)\n"
        "  --sock PATH          Control-plane Unix socket (default: %s)\n"
        "  --node-id ID         Node identity (default: persisted beside --data)\n"
        "  --dns-api URL        picodns API base URL (http://IP:port)\n"
        "  --dns-name NAME      DNS record name (default: <node-id>.cluster.internal)\n"
        "  --dns-address IP     Advertised IPv4 or IPv6 address\n"
        "  --dns-bearer-file P  0600 picoSTS bearer-token file\n"
        "  --dns-refresh SEC    Re-register interval (default: 30)\n"
        "\n"
        "Membership-gossip cluster bootstrap (disabled unless every field\n"
        "below plus --dns-api/--dns-bearer-file above is present):\n"
        "  --cluster-domain NAME       Cluster name/domain, e.g. cluster.internal\n"
        "  --cluster-dns-resolver IP   Numeric picodns resolver address\n"
        "  --cluster-dns-resolver-port PORT  (default: 53)\n"
        "  --cluster-gossip-address IP Numeric gossip advertise/bind address\n"
        "                              (also used as this node's --dns-address\n"
        "                              unless --dns-address is set explicitly)\n"
        "  --cluster-gossip-port PORT  (default: %d)\n"
        "  --cluster-gossip-key-file P 0600 shared HMAC key for gossip packets\n"
        "  --cluster-repl-port PORT    Local picowald raft transport port,\n"
        "                              advertised to peers via gossip so this\n"
        "                              node's replica is reachable\n"
        "  --cluster-picowald-sock P   Local picowald control socket\n"
        "                              (default: %s)\n"
        "\n"
        "Data-plane (clustered picoweb):\n"
        "  --fence-sock PATH           Local picowald data-fence socket handed to\n"
        "                              clustered picoweb primaries (default: %s)\n"
        "  --repl-token-file PATH      0600 file with the picowal replication token;\n"
        "                              injected into clustered picoweb capsules via\n"
        "                              PICOWAL_WRITE_TOKEN (never argv/log). Env:\n"
        "                              PICOCLUSTER_REPL_TOKEN_FILE\n"
        "\n"
        "  --version, -V        Print version and exit\n"
        "  --help,    -h        Print this help and exit\n",
        PICOHOST_VERSION_MAJOR, PICOHOST_VERSION_MINOR, PICOHOST_VERSION_PATCH,
        argv0, PICOWALD_STATE_SOCK_DEFAULT, PICOHOST_DEFAULT_DATA, PICOHOST_DEFAULT_SOCK,
        GOSSIP_DEFAULT_PORT, PCLUSTER_CTRL_SOCK_DEFAULT, PICOWALD_FENCE_SOCK_DEFAULT);
}

int main(int argc, char **argv) {
    const char *data_path = PICOHOST_DEFAULT_DATA;
    const char *sock_path = PICOHOST_DEFAULT_SOCK;
    const char *state_sock_path = PICOWALD_STATE_SOCK_DEFAULT;
    const char *node_id_override = NULL;
    /* Data-plane: fence socket handed to clustered picoweb primaries, and
     * the picowal replication token file (0600) whose contents are
     * injected into clustered picoweb capsules via PICOWAL_WRITE_TOKEN. */
    const char *fence_sock = PICOWALD_FENCE_SOCK_DEFAULT;
    const char *repl_token_file = getenv("PICOCLUSTER_REPL_TOKEN_FILE");
    {
        const char *env = getenv("PICOCLUSTER_FENCE_SOCK");
        if (env && env[0]) fence_sock = env;
    }
    char repl_token[128] = {0};
    const char *dns_api = getenv("PICODNS_API_URL");
    const char *dns_name = getenv("PICODNS_NAME");
    const char *dns_address = getenv("PICODNS_ADDRESS");
    const char *dns_bearer_file = getenv("PICOSTS_BEARER_FILE");
    uint32_t dns_refresh = 0;
    const char *dns_refresh_env = getenv("PICODNS_REFRESH_SECONDS");
    if (dns_refresh_env && dns_refresh_env[0]) {
        char *end = NULL;
        unsigned long value = strtoul(dns_refresh_env, &end, 10);
        if (!end || *end || value > UINT32_MAX) {
            fprintf(stderr, "picohost: invalid PICODNS_REFRESH_SECONDS\n");
            return 2;
        }
        dns_refresh = (uint32_t)value;
    }

    const char *cluster_domain = getenv("PICOCLUSTER_DOMAIN");
    const char *cluster_dns_resolver = getenv("PICOCLUSTER_DNS_RESOLVER");
    const char *cluster_gossip_address = getenv("PICOCLUSTER_GOSSIP_ADDRESS");
    const char *cluster_gossip_key_file = getenv("PICOCLUSTER_GOSSIP_KEY_FILE");
    const char *cluster_picowald_sock = getenv("PICOCLUSTER_PICOWALD_SOCK");
    if (!cluster_picowald_sock || !cluster_picowald_sock[0])
        cluster_picowald_sock = PCLUSTER_CTRL_SOCK_DEFAULT;
    uint16_t cluster_dns_resolver_port = 53;
    uint16_t cluster_gossip_port = GOSSIP_DEFAULT_PORT;
    uint16_t cluster_repl_port = 0;
    {
        const char *env;
        if ((env = getenv("PICOCLUSTER_REPL_PORT")) && env[0]) {
            char *end = NULL;
            unsigned long value = strtoul(env, &end, 10);
            if (!end || *end || value == 0 || value > 65535) {
                fprintf(stderr, "picohost: invalid PICOCLUSTER_REPL_PORT\n");
                return 2;
            }
            cluster_repl_port = (uint16_t)value;
        }
    }
    {
        const char *env;
        if ((env = getenv("PICOCLUSTER_DNS_RESOLVER_PORT")) && env[0]) {
            char *end = NULL;
            unsigned long value = strtoul(env, &end, 10);
            if (!end || *end || value == 0 || value > 65535) {
                fprintf(stderr, "picohost: invalid PICOCLUSTER_DNS_RESOLVER_PORT\n");
                return 2;
            }
            cluster_dns_resolver_port = (uint16_t)value;
        }
        if ((env = getenv("PICOCLUSTER_GOSSIP_PORT")) && env[0]) {
            char *end = NULL;
            unsigned long value = strtoul(env, &end, 10);
            if (!end || *end || value == 0 || value > 65535) {
                fprintf(stderr, "picohost: invalid PICOCLUSTER_GOSSIP_PORT\n");
                return 2;
            }
            cluster_gossip_port = (uint16_t)value;
        }
    }

    static const struct option longopts[] = {
        {"data",        required_argument, 0, 'd'},
        {"state-sock",  required_argument, 0, 'S'},
        {"sock",        required_argument, 0, 's'},
        {"node-id",     required_argument, 0, 'n'},
        {"dns-api", required_argument, 0, 1000},
        {"dns-name", required_argument, 0, 1001},
        {"dns-address", required_argument, 0, 1002},
        {"dns-bearer-file", required_argument, 0, 1003},
        {"dns-refresh", required_argument, 0, 1004},
        {"cluster-domain", required_argument, 0, 1010},
        {"cluster-dns-resolver", required_argument, 0, 1011},
        {"cluster-dns-resolver-port", required_argument, 0, 1012},
        {"cluster-gossip-address", required_argument, 0, 1013},
        {"cluster-gossip-port", required_argument, 0, 1014},
        {"cluster-gossip-key-file", required_argument, 0, 1015},
        {"cluster-repl-port", required_argument, 0, 1016},
        {"cluster-picowald-sock", required_argument, 0, 1017},
        {"fence-sock", required_argument, 0, 1018},
        {"repl-token-file", required_argument, 0, 1019},
        {"version", no_argument,       0, 'V'},
        {"help",    no_argument,       0, 'h'},
        {0,0,0,0},
    };
    int opt, idx;
    while ((opt = getopt_long(argc, argv, "Vh", longopts, &idx)) != -1) {
        switch (opt) {
        case 'd': data_path = optarg; break;
        case 'S': state_sock_path = optarg; break;
        case 's': sock_path = optarg; break;
        case 'n': node_id_override = optarg; break;
        case 1000: dns_api = optarg; break;
        case 1001: dns_name = optarg; break;
        case 1002: dns_address = optarg; break;
        case 1003: dns_bearer_file = optarg; break;
        case 1004: {
            char *end = NULL;
            unsigned long value = strtoul(optarg, &end, 10);
            if (!end || *end || value > UINT32_MAX) {
                fprintf(stderr, "picohost: invalid --dns-refresh\n");
                return 2;
            }
            dns_refresh = (uint32_t)value;
            break;
        }
        case 1010: cluster_domain = optarg; break;
        case 1011: cluster_dns_resolver = optarg; break;
        case 1012: {
            char *end = NULL;
            unsigned long value = strtoul(optarg, &end, 10);
            if (!end || *end || value == 0 || value > 65535) {
                fprintf(stderr, "picohost: invalid --cluster-dns-resolver-port\n");
                return 2;
            }
            cluster_dns_resolver_port = (uint16_t)value;
            break;
        }
        case 1013: cluster_gossip_address = optarg; break;
        case 1014: {
            char *end = NULL;
            unsigned long value = strtoul(optarg, &end, 10);
            if (!end || *end || value == 0 || value > 65535) {
                fprintf(stderr, "picohost: invalid --cluster-gossip-port\n");
                return 2;
            }
            cluster_gossip_port = (uint16_t)value;
            break;
        }
        case 1015: cluster_gossip_key_file = optarg; break;
        case 1016: {
            char *end = NULL;
            unsigned long value = strtoul(optarg, &end, 10);
            if (!end || *end || value == 0 || value > 65535) {
                fprintf(stderr, "picohost: invalid --cluster-repl-port\n");
                return 2;
            }
            cluster_repl_port = (uint16_t)value;
            break;
        }
        case 1017: cluster_picowald_sock = optarg; break;
        case 1018: fence_sock = optarg; break;
        case 1019: repl_token_file = optarg; break;
        case 'V':
            printf("picohost %d.%d.%d\n",
                   PICOHOST_VERSION_MAJOR, PICOHOST_VERSION_MINOR,
                   PICOHOST_VERSION_PATCH);
            return 0;
        case 'h': print_help(stdout, argv[0]); return 0;
        case '?':
        default:  print_help(stderr, argv[0]); return 2;
        }
    }
    if (optind < argc) {
        fprintf(stderr, "picohost: unexpected argument: %s\n", argv[optind]);
        return 2;
    }

    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    /* Block SIGCHLD on all threads BEFORE any are created. The
     * supervisor's signalfd then receives it deterministically. */
    if (picohost_supervisor_pre_thread_init() != 0) {
        fprintf(stderr, "picohost: failed to install signal mask\n");
        return 1;
    }

    picowal_client_t *state = picowal_client_connect(state_sock_path);
    if (!state) {
        fprintf(stderr, "picohost: failed to reach picowald state API %s: %s\n",
                state_sock_path, strerror(errno));
        return 1;
    }

    char node_id[PLACEMENT_NODE_MAX + 1];
    if (pico_node_id_resolve(data_path, node_id_override, node_id) != 0) {
        fprintf(stderr, "picohost: failed to resolve node identity: %s\n",
                strerror(errno));
        picowal_client_close(state);
        return 1;
    }

    char default_dns_name[PICOHOST_DNS_NAME_MAX + 1];
    picohost_dns_registration_config_t dns_config = {0};
    bool dns_enabled = dns_api && dns_api[0];

    picohost_cluster_config_t cluster_cfg = {0};
    cluster_cfg.domain = cluster_domain;
    cluster_cfg.node_id = node_id;
    cluster_cfg.dns_api_url = dns_api;
    cluster_cfg.dns_bearer_file = dns_bearer_file;
    cluster_cfg.dns_resolver_addr = cluster_dns_resolver;
    cluster_cfg.dns_resolver_port = cluster_dns_resolver_port;
    cluster_cfg.gossip_address = cluster_gossip_address;
    cluster_cfg.gossip_port = cluster_gossip_port;
    cluster_cfg.repl_port = cluster_repl_port;
    cluster_cfg.gossip_key_file = cluster_gossip_key_file;
    bool cluster_enabled = (picohost_cluster_validate(&cluster_cfg) == 0);
    bool cluster_flags_present = (cluster_domain && cluster_domain[0]) ||
                                 (cluster_dns_resolver && cluster_dns_resolver[0]) ||
                                 (cluster_gossip_address && cluster_gossip_address[0]) ||
                                 (cluster_gossip_key_file && cluster_gossip_key_file[0]);
    if (!cluster_enabled && cluster_flags_present) {
        fprintf(stderr, "picohost: cluster bootstrap disabled: incomplete configuration "
                        "(need --dns-api, --dns-bearer-file, --cluster-domain, "
                        "--cluster-dns-resolver, --cluster-gossip-address, "
                        "--cluster-gossip-key-file)\n");
    }

    if (dns_enabled) {
        if (!dns_address || !dns_address[0]) {
            if (cluster_enabled) dns_address = cluster_gossip_address;
        }
        if (!dns_name || !dns_name[0]) {
            const char *suffix = cluster_enabled ? cluster_domain : "cluster.internal";
            int n = snprintf(default_dns_name, sizeof default_dns_name,
                             "%s.%s", node_id, suffix);
            if (n <= 0 || (size_t)n >= sizeof default_dns_name) {
                fprintf(stderr, "picohost: default DNS name is too long\n");
                picowal_client_close(state);
                return 2;
            }
            dns_name = default_dns_name;
        }
        dns_config.api_url = dns_api;
        dns_config.name = dns_name;
        dns_config.address = dns_address;
        dns_config.bearer_file = dns_bearer_file;
        dns_config.refresh_seconds = dns_refresh;
        if (picohost_dns_registration_validate(&dns_config) != 0) {
            fprintf(stderr, "picohost: invalid or incomplete DNS registration configuration\n");
            picowal_client_close(state);
            return 2;
        }
    }

    /* Load the picowal replication token (0600 file) for clustered
     * picoweb capsules. Optional: without it, clustered picoweb capsules
     * simply do not launch here (the supervisor logs and backs off). */
    if (repl_token_file && repl_token_file[0]) {
        if (read_token_file(repl_token_file, repl_token, sizeof repl_token) != 0) {
            fprintf(stderr, "picohost: failed to read repl token file %s: %s\n",
                    repl_token_file, strerror(errno));
            picowal_client_close(state);
            return 1;
        }
    }

    if (picohost_supervisor_start(state, node_id, fence_sock,
                                  repl_token[0] ? repl_token : NULL) != 0) {
        fprintf(stderr, "picohost: failed to start supervisor: %s\n",
                strerror(errno));
        picowal_client_close(state);
        return 1;
    }

    if (picohost_control_start(state, sock_path) != 0) {
        fprintf(stderr, "picohost: failed to bind control socket %s: %s\n",
                sock_path, strerror(errno));
        picohost_supervisor_stop();
        picowal_client_close(state);
        return 1;
    }

    bool dns_started = false;
    if (dns_enabled) {
        if (picohost_dns_registration_start(&dns_config) != 0) {
            fprintf(stderr, "picohost: DNS registration worker unavailable: %s\n",
                    strerror(errno));
        } else {
            dns_started = true;
        }
    }

    bool cluster_started = false;
    bool link_started = false;
    bool reconcile_started = false;
    if (cluster_enabled) {
        if (picohost_cluster_start(&cluster_cfg) != 0) {
            fprintf(stderr, "picohost: cluster bootstrap/gossip unavailable: %s\n",
                    strerror(errno));
        } else {
            cluster_started = true;
            fprintf(stderr, "picohost: cluster bootstrap active  domain=%s  gossip=%s:%u  repl-port=%u\n",
                    cluster_domain, cluster_gossip_address, cluster_gossip_port,
                    cluster_repl_port);
            /* Bridge gossip discovery to the local picowald replica:
             * publish peer routing hints and expose raft status. */
            if (picohost_cluster_link_start(cluster_picowald_sock) != 0)
                fprintf(stderr, "picohost: cluster link unavailable: %s\n", strerror(errno));
            else
                link_started = true;
            /* Data-group reconciler: assigns/repairs clustered picoweb
             * primary/follower topology. Self-gates to run only when this
             * node is the Raft leader with quorum. */
            if (link_started) {
                if (picohost_datagroup_reconcile_start(state, node_id) != 0)
                    fprintf(stderr, "picohost: data-group reconciler unavailable: %s\n",
                            strerror(errno));
                else
                    reconcile_started = true;
            }
        }
    }

    fprintf(stderr, "picohost: ready  node=%s  state-sock=%s  sock=%s\n",
            node_id, state_sock_path, sock_path);
    while (!g_shutdown) pause();
    fprintf(stderr, "picohost: shutdown requested\n");

    if (reconcile_started) picohost_datagroup_reconcile_stop();
    if (link_started) picohost_cluster_link_stop();
    if (cluster_started) picohost_cluster_stop();
    if (dns_started) picohost_dns_registration_stop();
    picohost_control_stop();
    picohost_supervisor_stop();
    picowal_client_close(state);
    return 0;
}
