/*
 * tiny_http — a 50-line HTTP/1.0 server for picoproxy e2e tests.
 *
 * Listens on 127.0.0.1:<port> (port from --port http:PORT[:HOST]
 * which is the same arg format picokube passes capsules). Replies
 * "hello from <name>\n" to any request.
 */

#include <arpa/inet.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>

static volatile sig_atomic_t g_stop = 0;
static void on_signal(int s) { (void)s; g_stop = 1; }

int main(int argc, char **argv) {
    int port = 0;
    const char *name = "anon";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            const char *p = strchr(argv[++i], ':');
            port = p ? atoi(p + 1) : atoi(argv[i]);
        } else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            name = argv[++i];
        }
    }
    if (port == 0) { fprintf(stderr, "need --port\n"); return 1; }

    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    int s = socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    struct sockaddr_in sa4 = { .sin_family = AF_INET, .sin_port = htons(port),
                                .sin_addr.s_addr = htonl(0x7F000001) };
    if (bind(s, (struct sockaddr *)&sa4, sizeof sa4) < 0) { perror("bind"); return 1; }
    listen(s, 32);
    fprintf(stderr, "[tiny_http %s] listening 127.0.0.1:%d\n", name, port);

    while (!g_stop) {
        int c = accept(s, NULL, NULL);
        if (c < 0) continue;
        char req[2048];
        ssize_t n = recv(c, req, sizeof req - 1, 0);
        if (n < 0) n = 0;
        req[n] = 0;
        char body[128];
        int bl = snprintf(body, sizeof body, "hello from %s\n", name);
        char resp[256];
        int rl = snprintf(resp, sizeof resp,
            "HTTP/1.0 200 OK\r\nContent-Length: %d\r\nContent-Type: text/plain\r\n\r\n%s",
            bl, body);
        send(c, resp, rl, 0);
        close(c);
    }
    close(s);
    return 0;
}
