/*
 * dns_registration.c - optional picodns dynamic node registration.
 *
 * picodns owns authentication by forwarding the bearer token to picoSTS
 * /userinfo. This client therefore only reads an externally refreshed token
 * from a protected file and never handles long-lived service credentials.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "dns_registration.h"

#define DNS_HTTP_TIMEOUT_MS  2000
#define DNS_TOKEN_MAX        2048
#define DNS_REQUEST_MAX      4096
#define DNS_RESPONSE_MAX     4096
#define DNS_REFRESH_DEFAULT    30
#define DNS_REFRESH_MIN         1
#define DNS_REFRESH_MAX      3600
#define DNS_RETRY_MIN_SEC       2
#define DNS_RETRY_MAX_SEC      60

typedef struct {
    char host[256];
    char port[6];
} parsed_url_t;

typedef struct {
    char api_url[PICOHOST_DNS_URL_MAX + 1];
    char name[PICOHOST_DNS_NAME_MAX + 1];
    char address[PICOHOST_DNS_ADDRESS_MAX + 1];
    char bearer_file[PICOHOST_DNS_PATH_MAX + 1];
    uint32_t refresh_seconds;
    int address_family;
} registration_state_t;

static registration_state_t g_registration;
static pthread_t g_thread;
static int g_stopfd[2] = {-1, -1};
static volatile int g_running;

bool picohost_dns_name_valid(const char *name) {
    if (!name || !name[0]) return false;
    size_t n = strlen(name);
    if (n > PICOHOST_DNS_NAME_MAX) return false;
    size_t label_len = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c == '.') {
            if (label_len == 0 || label_len > 63) return false;
            label_len = 0;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return false;
        label_len++;
    }
    return label_len > 0 && label_len <= 63;
}
#define valid_dns_name picohost_dns_name_valid

static int parse_http_url(const char *url, parsed_url_t *out) {
    static const char prefix[] = "http://";
    if (!url || strncmp(url, prefix, sizeof prefix - 1) != 0) return -1;
    const char *authority = url + sizeof prefix - 1;
    if (!authority[0]) return -1;
    const char *end = strchr(authority, '/');
    if (end && strcmp(end, "/") != 0) return -1;
    if (!end) end = authority + strlen(authority);

    const char *host_start = authority;
    const char *host_end = end;
    const char *port_start = NULL;
    if (host_start < end && *host_start == '[') {
        host_start++;
        host_end = memchr(host_start, ']', (size_t)(end - host_start));
        if (!host_end) return -1;
        if (host_end + 1 < end) {
            if (host_end[1] != ':') return -1;
            port_start = host_end + 2;
        }
    } else {
        const char *colon = memchr(authority, ':', (size_t)(end - authority));
        if (colon) {
            if (memchr(colon + 1, ':', (size_t)(end - colon - 1))) return -1;
            host_end = colon;
            port_start = colon + 1;
        }
    }
    size_t host_len = (size_t)(host_end - host_start);
    if (host_len == 0 || host_len >= sizeof out->host) return -1;
    memcpy(out->host, host_start, host_len);
    out->host[host_len] = '\0';
    uint8_t numeric_address[sizeof(struct in6_addr)];
    if (inet_pton(AF_INET, out->host, numeric_address) != 1 &&
        inet_pton(AF_INET6, out->host, numeric_address) != 1)
        return -1;

    if (port_start) {
        size_t port_len = (size_t)(end - port_start);
        if (port_len == 0 || port_len >= sizeof out->port) return -1;
        memcpy(out->port, port_start, port_len);
        out->port[port_len] = '\0';
        char *port_end = NULL;
        long port = strtol(out->port, &port_end, 10);
        if (!port_end || *port_end || port <= 0 || port > 65535) return -1;
    } else {
        strcpy(out->port, "80");
    }
    return 0;
}

int picohost_dns_registration_validate(
    const picohost_dns_registration_config_t *config) {
    if (!config || !config->api_url || !config->name || !config->address ||
        !config->bearer_file)
        return -1;
    if (!config->api_url[0] || !config->name[0] || !config->address[0] ||
        !config->bearer_file[0])
        return -1;
    if (strlen(config->api_url) > PICOHOST_DNS_URL_MAX ||
        strlen(config->name) > PICOHOST_DNS_NAME_MAX ||
        strlen(config->address) > PICOHOST_DNS_ADDRESS_MAX ||
        strlen(config->bearer_file) > PICOHOST_DNS_PATH_MAX)
        return -1;
    parsed_url_t parsed;
    if (parse_http_url(config->api_url, &parsed) != 0) return -1;
    if (!valid_dns_name(config->name)) return -1;
    uint8_t address[sizeof(struct in6_addr)];
    if (inet_pton(AF_INET, config->address, address) != 1 &&
        inet_pton(AF_INET6, config->address, address) != 1)
        return -1;
    if (config->refresh_seconds &&
        (config->refresh_seconds < DNS_REFRESH_MIN ||
         config->refresh_seconds > DNS_REFRESH_MAX))
        return -1;
    return 0;
}

static int read_bearer_token(const char *bearer_file,
                             char token[DNS_TOKEN_MAX + 1]) {
    int fd = open(bearer_file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0077) != 0) {
        close(fd);
        errno = EACCES;
        return -1;
    }
    ssize_t n;
    do {
        n = read(fd, token, DNS_TOKEN_MAX + 1);
    } while (n < 0 && errno == EINTR);
    int saved = errno;
    close(fd);
    if (n <= 0 || n > DNS_TOKEN_MAX) {
        errno = n < 0 ? saved : EOVERFLOW;
        return -1;
    }
    while (n > 0 && (token[n - 1] == '\n' || token[n - 1] == '\r'))
        n--;
    if (n == 0) {
        errno = EINVAL;
        return -1;
    }
    for (ssize_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)token[i];
        if (c <= 0x20 || c == 0x7f) {
            errno = EINVAL;
            return -1;
        }
    }
    token[n] = '\0';
    return 0;
}

static int connect_with_timeout(const parsed_url_t *url) {
    struct addrinfo hints = {0};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
    struct addrinfo *res = NULL;
    if (getaddrinfo(url->host, url->port, &hints, &res) != 0) {
        errno = EHOSTUNREACH;
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *it = res; it; it = it->ai_next) {
        fd = socket(it->ai_family, it->ai_socktype | SOCK_CLOEXEC,
                    it->ai_protocol);
        if (fd < 0) continue;
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
            close(fd);
            fd = -1;
            continue;
        }
        if (connect(fd, it->ai_addr, it->ai_addrlen) != 0 &&
            errno != EINPROGRESS) {
            close(fd);
            fd = -1;
            continue;
        }
        struct pollfd pfd = {.fd = fd, .events = POLLOUT};
        int polled;
        do {
            polled = poll(&pfd, 1, DNS_HTTP_TIMEOUT_MS);
        } while (polled < 0 && errno == EINTR);
        if (polled <= 0) {
            if (polled == 0) errno = ETIMEDOUT;
            close(fd);
            fd = -1;
            continue;
        }
        int socket_error = 0;
        socklen_t error_len = sizeof socket_error;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &error_len) != 0 ||
            socket_error != 0) {
            if (socket_error) errno = socket_error;
            close(fd);
            fd = -1;
            continue;
        }
        if (fcntl(fd, F_SETFL, flags) != 0) {
            close(fd);
            fd = -1;
            continue;
        }
        struct timeval timeout = {
            .tv_sec = DNS_HTTP_TIMEOUT_MS / 1000,
            .tv_usec = (DNS_HTTP_TIMEOUT_MS % 1000) * 1000,
        };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
        break;
    }
    freeaddrinfo(res);
    return fd;
}

static int send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            errno = EPIPE;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int dns_request(const char *api_url, const char *name,
                       const char *address, int address_family,
                       const char *method, const char *token) {
    parsed_url_t url;
    if (parse_http_url(api_url, &url) != 0) {
        errno = EINVAL;
        return -1;
    }
    const char *type = address_family == AF_INET6 ? "AAAA" : "A";
    char body[512];
    int body_len = snprintf(body, sizeof body,
                            "{\"name\":\"%s\",\"type\":\"%s\","
                            "\"address\":\"%s\"}",
                            name, type, address);
    if (body_len <= 0 || (size_t)body_len >= sizeof body) {
        errno = EOVERFLOW;
        return -1;
    }
    char host_header[sizeof url.host + sizeof url.port + 4];
    int host_header_len;
    if (strchr(url.host, ':'))
        host_header_len = snprintf(host_header, sizeof host_header,
                                   "[%s]:%s", url.host, url.port);
    else
        host_header_len = snprintf(host_header, sizeof host_header,
                                   "%s:%s", url.host, url.port);
    if (host_header_len <= 0 ||
        (size_t)host_header_len >= sizeof host_header) {
        errno = EOVERFLOW;
        return -1;
    }
    char request[DNS_REQUEST_MAX];
    int request_len = snprintf(
        request, sizeof request,
        "%s /v1/records HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Authorization: Bearer %s\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n\r\n%s",
        method, host_header, token, body_len, body);
    if (request_len <= 0 || (size_t)request_len >= sizeof request) {
        errno = EOVERFLOW;
        return -1;
    }

    int fd = connect_with_timeout(&url);
    if (fd < 0) return -1;
    if (send_all(fd, request, (size_t)request_len) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }

    char response[DNS_RESPONSE_MAX + 1];
    size_t used = 0;
    while (used < DNS_RESPONSE_MAX) {
        ssize_t n = recv(fd, response + used, DNS_RESPONSE_MAX - used, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            int saved = errno;
            close(fd);
            errno = saved;
            return -1;
        }
        if (n == 0) break;
        used += (size_t)n;
    }
    close(fd);
    response[used] = '\0';
    int status = 0;
    if (sscanf(response, "HTTP/%*u.%*u %d", &status) != 1) {
        errno = EPROTO;
        return -1;
    }
    return status;
}

static uint32_t reconcile_delay(uint32_t seconds) {
    uint32_t hash = 2166136261u;
    for (const unsigned char *p =
             (const unsigned char *)g_registration.name; *p; p++) {
        hash ^= *p;
        hash *= 16777619u;
    }
    uint32_t jitter_max = seconds / 10u;
    return seconds + (jitter_max ? hash % (jitter_max + 1u) : 0u);
}

static int wait_for_stop(uint32_t seconds) {
    struct pollfd pfd = {.fd = g_stopfd[0], .events = POLLIN};
    int timeout_ms = seconds > (uint32_t)(INT32_MAX / 1000)
                   ? INT32_MAX : (int)(seconds * 1000u);
    int result;
    do {
        result = poll(&pfd, 1, timeout_ms);
    } while (result < 0 && errno == EINTR);
    return result > 0 && (pfd.revents & POLLIN);
}

static void *registration_thread(void *arg) {
    (void)arg;
    uint32_t retry = DNS_RETRY_MIN_SEC;
    while (g_running) {
        char token[DNS_TOKEN_MAX + 1];
        int status = -1;
        if (read_bearer_token(g_registration.bearer_file, token) == 0)
            status = dns_request(g_registration.api_url, g_registration.name,
                                 g_registration.address,
                                 g_registration.address_family,
                                 "POST", token);

        uint32_t delay;
        if (status == 200 || status == 201) {
            fprintf(stderr, "picohost: dns registered %s -> %s\n",
                    g_registration.name, g_registration.address);
            retry = DNS_RETRY_MIN_SEC;
            delay = reconcile_delay(g_registration.refresh_seconds);
        } else {
            if (status > 0)
                fprintf(stderr, "picohost: dns registration returned HTTP %d\n",
                        status);
            else
                fprintf(stderr, "picohost: dns registration failed: %s\n",
                        strerror(errno));
            delay = retry;
            if (retry < DNS_RETRY_MAX_SEC) {
                retry *= 2u;
                if (retry > DNS_RETRY_MAX_SEC) retry = DNS_RETRY_MAX_SEC;
            }
        }
        if (wait_for_stop(delay)) break;
    }

    char token[DNS_TOKEN_MAX + 1];
    if (read_bearer_token(g_registration.bearer_file, token) == 0) {
        int status = dns_request(g_registration.api_url, g_registration.name,
                                 g_registration.address,
                                 g_registration.address_family,
                                 "DELETE", token);
        if (status != 200 && status != 404 && status > 0)
            fprintf(stderr, "picohost: dns unregister returned HTTP %d\n",
                    status);
    }
    return NULL;
}

int picohost_dns_registration_start(
    const picohost_dns_registration_config_t *config) {
    if (g_running || picohost_dns_registration_validate(config) != 0) {
        errno = EINVAL;
        return -1;
    }
    memset(&g_registration, 0, sizeof g_registration);
    strcpy(g_registration.api_url, config->api_url);
    strcpy(g_registration.name, config->name);
    strcpy(g_registration.address, config->address);
    strcpy(g_registration.bearer_file, config->bearer_file);
    g_registration.refresh_seconds = config->refresh_seconds
                                   ? config->refresh_seconds
                                   : DNS_REFRESH_DEFAULT;
    uint8_t address[sizeof(struct in6_addr)];
    g_registration.address_family =
        inet_pton(AF_INET, config->address, address) == 1 ? AF_INET : AF_INET6;

    if (pipe2(g_stopfd, O_NONBLOCK | O_CLOEXEC) != 0) return -1;
    g_running = 1;
    int thread_error = pthread_create(&g_thread, NULL,
                                      registration_thread, NULL);
    if (thread_error != 0) {
        g_running = 0;
        close(g_stopfd[0]);
        close(g_stopfd[1]);
        g_stopfd[0] = g_stopfd[1] = -1;
        errno = thread_error;
        return -1;
    }
    return 0;
}

void picohost_dns_registration_stop(void) {
    if (!g_running) return;
    g_running = 0;
    if (g_stopfd[1] >= 0) {
        char byte = 0;
        (void)!write(g_stopfd[1], &byte, 1);
    }
    pthread_join(g_thread, NULL);
    close(g_stopfd[0]);
    close(g_stopfd[1]);
    g_stopfd[0] = g_stopfd[1] = -1;
}

int picohost_dns_reconcile(const char *api_url, const char *bearer_file,
                           const char *name, const char *address,
                           bool *out_conflict) {
    if (out_conflict) *out_conflict = false;
    if (!api_url || !bearer_file || !name || !address ||
        !api_url[0] || !bearer_file[0] || !name[0] || !address[0]) {
        errno = EINVAL;
        return -1;
    }
    if (strlen(api_url) > PICOHOST_DNS_URL_MAX ||
        strlen(name) > PICOHOST_DNS_NAME_MAX ||
        strlen(address) > PICOHOST_DNS_ADDRESS_MAX ||
        strlen(bearer_file) > PICOHOST_DNS_PATH_MAX) {
        errno = EINVAL;
        return -1;
    }
    parsed_url_t parsed_url;
    if (parse_http_url(api_url, &parsed_url) != 0) {
        errno = EINVAL;
        return -1;
    }
    if (!valid_dns_name(name)) {
        errno = EINVAL;
        return -1;
    }
    uint8_t addr_bytes[sizeof(struct in6_addr)];
    int family;
    if (inet_pton(AF_INET, address, addr_bytes) == 1) {
        family = AF_INET;
    } else if (inet_pton(AF_INET6, address, addr_bytes) == 1) {
        family = AF_INET6;
    } else {
        errno = EINVAL;
        return -1;
    }

    char token[DNS_TOKEN_MAX + 1];
    if (read_bearer_token(bearer_file, token) != 0) return -1;
    int status = dns_request(api_url, name, address, family, "POST", token);
    if (status > 0 && out_conflict) *out_conflict = (status == 409);
    return status;
}
