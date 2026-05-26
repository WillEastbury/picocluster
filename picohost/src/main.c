/*
 * picohost — supervisor + control plane for picocluster.
 *
 * In this skeleton, picohost opens the cluster state.db in-process
 * via libpicowal.a, exposes a Unix-socket REST control plane for
 * capsule CRUD, and blocks on shutdown signals. Real spawn /
 * reconciliation arrive in later slices (picohost-spawn,
 * picohost-reconciler).
 */

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "picowald.h"
#include "picohost.h"
#include "control.h"
#include "supervisor.h"

static volatile sig_atomic_t g_shutdown = 0;
static void on_signal(int s) { (void)s; g_shutdown = 1; }

static void print_help(FILE *f, const char *argv0) {
    fprintf(f,
        "picohost %d.%d.%d — picocluster supervisor + control plane\n"
        "\n"
        "Usage: %s [options]\n"
        "\n"
        "Options:\n"
        "  --data PATH          State file (default: %s)\n"
        "  --sock PATH          Control-plane Unix socket (default: %s)\n"
        "  --version, -V        Print version and exit\n"
        "  --help,    -h        Print this help and exit\n",
        PICOHOST_VERSION_MAJOR, PICOHOST_VERSION_MINOR, PICOHOST_VERSION_PATCH,
        argv0, PICOHOST_DEFAULT_DATA, PICOHOST_DEFAULT_SOCK);
}

int main(int argc, char **argv) {
    const char *data_path = PICOHOST_DEFAULT_DATA;
    const char *sock_path = PICOHOST_DEFAULT_SOCK;

    static const struct option longopts[] = {
        {"data",    required_argument, 0, 'd'},
        {"sock",    required_argument, 0, 's'},
        {"version", no_argument,       0, 'V'},
        {"help",    no_argument,       0, 'h'},
        {0,0,0,0},
    };
    int opt, idx;
    while ((opt = getopt_long(argc, argv, "Vh", longopts, &idx)) != -1) {
        switch (opt) {
        case 'd': data_path = optarg; break;
        case 's': sock_path = optarg; break;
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

    picowal_t *h = picowal_open(data_path);
    if (!h) {
        fprintf(stderr, "picohost: failed to open %s: %s\n",
                data_path, strerror(errno));
        return 1;
    }

    if (picohost_supervisor_start(h) != 0) {
        fprintf(stderr, "picohost: failed to start supervisor: %s\n",
                strerror(errno));
        picowal_close(h);
        return 1;
    }

    if (picohost_control_start(h, sock_path) != 0) {
        fprintf(stderr, "picohost: failed to bind control socket %s: %s\n",
                sock_path, strerror(errno));
        picohost_supervisor_stop();
        picowal_close(h);
        return 1;
    }

    fprintf(stderr, "picohost: ready  data=%s  sock=%s\n", data_path, sock_path);
    while (!g_shutdown) pause();
    fprintf(stderr, "picohost: shutdown requested\n");

    picohost_control_stop();
    picohost_supervisor_stop();
    picowal_close(h);
    return 0;
}
