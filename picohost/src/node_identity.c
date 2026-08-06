#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

#include "node_identity.h"

bool pico_node_id_valid(const char *node_id) {
    if (!node_id || !node_id[0]) return false;
    size_t n = strlen(node_id);
    if (n > PLACEMENT_NODE_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)node_id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' ||
              c == '.' || c == ':'))
            return false;
    }
    return true;
}

static int read_identity(const char *path,
                         char out[PLACEMENT_NODE_MAX + 1]) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char buf[PLACEMENT_NODE_MAX + 3];
    ssize_t n;
    do {
        n = read(fd, buf, sizeof buf - 1);
    } while (n < 0 && errno == EINTR);
    int saved = errno;
    close(fd);
    if (n <= 0 || (size_t)n >= sizeof buf) {
        errno = n < 0 ? saved : EINVAL;
        return -1;
    }
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = '\0';
    if (!pico_node_id_valid(buf)) {
        errno = EINVAL;
        return -1;
    }
    strcpy(out, buf);
    return 0;
}

static int random_identity(char out[PLACEMENT_NODE_MAX + 1]) {
    uint8_t bytes[16];
    size_t off = 0;
    while (off < sizeof bytes) {
        ssize_t n = getrandom(bytes + off, sizeof bytes - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof bytes; i++) {
        out[i * 2] = hex[bytes[i] >> 4];
        out[i * 2 + 1] = hex[bytes[i] & 0x0f];
    }
    out[sizeof bytes * 2] = '\0';
    return 0;
}

int pico_node_id_resolve(const char *data_path, const char *override,
                         char out[PLACEMENT_NODE_MAX + 1]) {
    if (!data_path || !out) {
        errno = EINVAL;
        return -1;
    }
    if (override) {
        if (!pico_node_id_valid(override)) {
            errno = EINVAL;
            return -1;
        }
        strcpy(out, override);
        return 0;
    }

    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s.node-id", data_path) >= (int)sizeof path) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (read_identity(path, out) == 0) return 0;
    if (errno != ENOENT) return -1;

    char generated[PLACEMENT_NODE_MAX + 1];
    if (random_identity(generated) != 0) return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno == EEXIST) return read_identity(path, out);
        return -1;
    }
    char line[PLACEMENT_NODE_MAX + 2];
    int line_len = snprintf(line, sizeof line, "%s\n", generated);
    size_t written = 0;
    while (written < (size_t)line_len) {
        ssize_t n = write(fd, line + written, (size_t)line_len - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            int saved = errno;
            close(fd);
            unlink(path);
            errno = saved;
            return -1;
        }
        written += (size_t)n;
    }
    if (fdatasync(fd) != 0) {
        int saved = errno;
        close(fd);
        unlink(path);
        errno = saved;
        return -1;
    }
    close(fd);
    strcpy(out, generated);
    return 0;
}
