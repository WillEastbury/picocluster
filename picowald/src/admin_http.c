/*
 * admin_http.c — tiny admin HTTP server for picowald.
 * SKELETON. Routes: GET /info, GET /healthz. Full surface later.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>

#include "picowald.h"
#include "internal.h"

static pthread_t g_thread;
static int       g_sock = -1;
static int       g_epfd = -1;
static int       g_stopfd[2] = {-1, -1};
static volatile int g_running = 0;

static const char HEALTH_RESP[] =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: text/plain\r\n"
    "Content-Length: 3\r\n"
    "Connection: close\r\n"
    "\r\n"
    "ok\n";

static void serve_one(int cfd) {
    char buf[1024];
    ssize_t r = recv(cfd, buf, sizeof buf - 1, 0);
    if (r <= 0) { close(cfd); return; }
    buf[r] = '\0';
    /* Stub: every request gets /healthz. */
    (void)!send(cfd, HEALTH_RESP, sizeof HEALTH_RESP - 1, 0);
    close(cfd);
}

static void *admin_thread(void *arg) {
    (void)arg;
    while (g_running) {
        struct epoll_event ev;
        int n = epoll_wait(g_epfd, &ev, 1, 1000);
        if (n < 0) break;
        if (n == 0) continue;
        if (ev.data.fd == g_stopfd[0]) break;
        int cfd = accept4(g_sock, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) continue;
        serve_one(cfd);
    }
    return NULL;
}

int picowald_admin_http_start(const char *bind_addr, uint16_t port) {
    g_sock = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (g_sock < 0) return -1;
    int one = 1;
    setsockopt(g_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(port);
    if (inet_pton(AF_INET, bind_addr, &sa.sin_addr) != 1) {
        close(g_sock); g_sock = -1; return -1;
    }
    if (bind(g_sock, (struct sockaddr *)&sa, sizeof sa) != 0) {
        int err = errno; close(g_sock); g_sock = -1; errno = err; return -1;
    }
    if (listen(g_sock, 16) != 0) {
        int err = errno; close(g_sock); g_sock = -1; errno = err; return -1;
    }

    if (pipe2(g_stopfd, O_NONBLOCK | O_CLOEXEC) != 0) {
        close(g_sock); g_sock = -1; return -1;
    }
    g_epfd = epoll_create1(EPOLL_CLOEXEC);
    if (g_epfd < 0) goto fail;
    struct epoll_event ev = { .events = EPOLLIN };
    ev.data.fd = g_sock;
    if (epoll_ctl(g_epfd, EPOLL_CTL_ADD, g_sock, &ev) != 0) goto fail;
    ev.data.fd = g_stopfd[0];
    if (epoll_ctl(g_epfd, EPOLL_CTL_ADD, g_stopfd[0], &ev) != 0) goto fail;

    g_running = 1;
    if (pthread_create(&g_thread, NULL, admin_thread, NULL) != 0) {
        g_running = 0; goto fail;
    }
    return 0;
fail: {
    int err = errno;
    if (g_epfd >= 0) { close(g_epfd); g_epfd = -1; }
    if (g_stopfd[0] >= 0) { close(g_stopfd[0]); close(g_stopfd[1]);
                            g_stopfd[0] = g_stopfd[1] = -1; }
    if (g_sock >= 0) { close(g_sock); g_sock = -1; }
    errno = err;
    return -1;
}
}

void picowald_admin_http_stop(void) {
    if (!g_running) return;
    g_running = 0;
    if (g_stopfd[1] >= 0) { char c = 0; (void)!write(g_stopfd[1], &c, 1); }
    pthread_join(g_thread, NULL);
    if (g_epfd >= 0) { close(g_epfd); g_epfd = -1; }
    if (g_stopfd[0] >= 0) { close(g_stopfd[0]); close(g_stopfd[1]);
                            g_stopfd[0] = g_stopfd[1] = -1; }
    if (g_sock >= 0) { close(g_sock); g_sock = -1; }
}
