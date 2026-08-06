/*
 * picoctl — CLI for picohost's Unix-socket control plane.
 *
 * Usage:
 *   picoctl [--sock PATH|--url http://HOST:PORT] version
 *   picoctl [--sock PATH] capsules ls
 *   picoctl [--sock PATH] capsules get NAME
 *   picoctl [--sock PATH] capsules rm  NAME
 *   picoctl [--sock PATH] capsules apply NAME
 *       --uid N --gid N --www PATH --exec PATH [--volume PATH]
 *       [--disabled] [--memory-bytes N] [--cpu-millis N]
 *       [--storage-bytes N] [--needs LIST]
 *       [--bundle ZIP --rootfs DIR]
 *       [--quiesce-hook PATH] [--resume-hook PATH]
 *       [--port PROTO:PORT[:HOST[:BIND_PORT]]]...
 *     where PROTO is http|https-passthrough|https-offload|tcp|udp.
 *
 * Exits 0 on success, 2 on bad usage, 1 on transport / server error.
 */

#include <errno.h>
#include <getopt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netdb.h>
#include <unistd.h>

#include "capsule.h"
#include "placement.h"

#define PICOCTL_DEFAULT_SOCK "/run/picocluster/api.sock"

/* ------------------------------------------------------------------ */
/* HTTP-over-Unix helper                                              */
/* ------------------------------------------------------------------ */

static int connect_unix(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa = {0};
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, path, sizeof sa.sun_path - 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        int e = errno; close(fd); errno = e; return -1;
    }
    return fd;
}

static int connect_tcp_url(const char *url) {
    const char *p = url;
    if (strncmp(p, "http://", 7) == 0) p += 7;
    const char *colon = strrchr(p, ':');
    if (!colon || colon == p || colon[1] == '\0') { errno = EINVAL; return -1; }
    char host[256], port[16];
    size_t hl = (size_t)(colon - p);
    if (hl >= sizeof host || strlen(colon + 1) >= sizeof port) { errno = EINVAL; return -1; }
    memcpy(host, p, hl); host[hl] = '\0';
    strcpy(port, colon + 1);

    struct addrinfo hints = {0}, *res = NULL, *it;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    if (getaddrinfo(host, port, &hints, &res) != 0) { errno = EINVAL; return -1; }
    int fd = -1;
    for (it = res; it; it = it->ai_next) {
        fd = socket(it->ai_family, it->ai_socktype | SOCK_CLOEXEC, it->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, it->ai_addr, it->ai_addrlen) == 0) break;
        close(fd); fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (w == 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

/* Returns HTTP status code; body printed via *body / *body_len. */
static int do_req(const char *endpoint, int use_url, const char *method, const char *path,
                  const void *body, size_t blen,
                  char *resp, size_t resp_cap, size_t *resp_len)
{
    int fd = use_url ? connect_tcp_url(endpoint) : connect_unix(endpoint);
    if (fd < 0) {
        fprintf(stderr, "picoctl: connect %s: %s\n", endpoint, strerror(errno));
        return -1;
    }
    char hdr[512];
    int n = snprintf(hdr, sizeof hdr,
        "%s %s HTTP/1.0\r\nHost: x\r\nContent-Length: %zu\r\n"
        "Connection: close\r\n\r\n",
        method, path, blen);
    if (n <= 0) { close(fd); return -1; }
    if (write_all(fd, hdr, (size_t)n) != 0 ||
        (blen && write_all(fd, body, blen) != 0)) {
        close(fd); return -1;
    }

    char buf[65536]; size_t got = 0;
    for (;;) {
        ssize_t r = read(fd, buf + got, sizeof buf - got - 1);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) break;
        got += (size_t)r;
        if (got >= sizeof buf - 1) break;
    }
    close(fd);
    buf[got] = '\0';

    int code = 0;
    if (sscanf(buf, "HTTP/1.0 %d", &code) != 1
     && sscanf(buf, "HTTP/1.1 %d", &code) != 1) return -1;
    char *sep = strstr(buf, "\r\n\r\n");
    size_t bl = sep ? got - (size_t)((sep + 4) - buf) : 0;
    if (bl >= resp_cap) bl = resp_cap > 0 ? resp_cap - 1 : 0;
    if (bl) memcpy(resp, sep + 4, bl);
    resp[bl] = '\0';
    if (resp_len) *resp_len = bl;
    return code;
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

static int cmd_version(const char *endpoint, int use_url) {
    char body[1024]; size_t bl = 0;
    int code = do_req(endpoint, use_url, "GET", "/version", NULL, 0, body, sizeof body, &bl);
    if (code != 200) { fprintf(stderr, "picoctl: HTTP %d\n", code); return 1; }
    fputs(body, stdout);
    return 0;
}

static int cmd_ls(const char *endpoint, int use_url) {
    char body[65536]; size_t bl = 0;
    int code = do_req(endpoint, use_url, "GET", "/capsules", NULL, 0, body, sizeof body, &bl);
    if (code != 200) { fprintf(stderr, "picoctl: HTTP %d\n", code); return 1; }
    fputs(body, stdout);
    return 0;
}

static int cmd_get(const char *endpoint, int use_url, const char *name) {
    char path[320];
    snprintf(path, sizeof path, "/capsules/%s", name);
    char body[8192]; size_t bl = 0;
    int code = do_req(endpoint, use_url, "GET", path, NULL, 0, body, sizeof body, &bl);
    if (code == 404) { fprintf(stderr, "picoctl: no such capsule: %s\n", name); return 1; }
    if (code != 200) { fprintf(stderr, "picoctl: HTTP %d: %s", code, body); return 1; }
    fputs(body, stdout);
    return 0;
}

static int cmd_rm(const char *endpoint, int use_url, const char *name) {
    char path[320];
    snprintf(path, sizeof path, "/capsules/%s", name);
    char body[1024]; size_t bl = 0;
    int code = do_req(endpoint, use_url, "DELETE", path, NULL, 0, body, sizeof body, &bl);
    if (code == 404) { fprintf(stderr, "picoctl: no such capsule: %s\n", name); return 1; }
    if (code != 200) { fprintf(stderr, "picoctl: HTTP %d: %s", code, body); return 1; }
    fputs(body, stdout);
    return 0;
}

static int cmd_placement_ls(const char *endpoint, int use_url) {
    char body[65536];
    size_t bl = 0;
    int code = do_req(endpoint, use_url, "GET", "/placements", NULL, 0,
                      body, sizeof body, &bl);
    if (code != 200) {
        fprintf(stderr, "picoctl: HTTP %d: %s", code, body);
        return 1;
    }
    fputs(body, stdout);
    return 0;
}

static int cmd_datagroup_ls(const char *endpoint, int use_url) {
    char body[65536];
    size_t bl = 0;
    int code = do_req(endpoint, use_url, "GET", "/datagroups", NULL, 0,
                      body, sizeof body, &bl);
    if (code != 200) { fprintf(stderr, "picoctl: HTTP %d: %s", code, body); return 1; }
    fputs(body, stdout);
    return 0;
}

static int cmd_datagroup_get(const char *endpoint, int use_url, const char *name) {
    char path[320];
    snprintf(path, sizeof path, "/datagroups/%s", name);
    char body[8192];
    size_t bl = 0;
    int code = do_req(endpoint, use_url, "GET", path, NULL, 0, body, sizeof body, &bl);
    if (code == 404) {
        fprintf(stderr, "picoctl: no data-group assignment for: %s\n", name);
        return 1;
    }
    if (code != 200) { fprintf(stderr, "picoctl: HTTP %d: %s", code, body); return 1; }
    fputs(body, stdout);
    return 0;
}

static int cmd_placement_get(const char *endpoint, int use_url,
                             const char *name) {
    char path[320];
    snprintf(path, sizeof path, "/placements/%s", name);
    char body[8192];
    size_t bl = 0;
    int code = do_req(endpoint, use_url, "GET", path, NULL, 0,
                      body, sizeof body, &bl);
    if (code == 404) {
        fprintf(stderr, "picoctl: no placement for capsule: %s\n", name);
        return 1;
    }
    if (code != 200) {
        fprintf(stderr, "picoctl: HTTP %d: %s", code, body);
        return 1;
    }
    fputs(body, stdout);
    return 0;
}

static int cmd_placement_rm(const char *endpoint, int use_url,
                            const char *name) {
    char path[320];
    snprintf(path, sizeof path, "/placements/%s", name);
    char body[1024];
    size_t bl = 0;
    int code = do_req(endpoint, use_url, "DELETE", path, NULL, 0,
                      body, sizeof body, &bl);
    if (code == 404) {
        fprintf(stderr, "picoctl: no placement for capsule: %s\n", name);
        return 1;
    }
    if (code != 200) {
        fprintf(stderr, "picoctl: HTTP %d: %s", code, body);
        return 1;
    }
    fputs(body, stdout);
    return 0;
}

static int cmd_placement_apply(const char *endpoint, int use_url,
                               int argc, char **argv) {
    if (argc < 1) {
        fprintf(stderr, "picoctl: placement apply needs NAME\n");
        return 2;
    }
    placement_t p = {0};
    if (strlen(argv[0]) >= sizeof p.capsule) {
        fprintf(stderr, "picoctl: capsule name too long\n");
        return 2;
    }
    strcpy(p.capsule, argv[0]);

    static const struct option longs[] = {
        {"target", required_argument, 0, 't'},
        {0,0,0,0},
    };
    int new_argc = argc + 1;
    char **new_argv = calloc((size_t)new_argc + 1, sizeof *new_argv);
    if (!new_argv) return 1;
    new_argv[0] = (char *)"picoctl-placement-apply";
    for (int i = 0; i < argc; i++) new_argv[i + 1] = argv[i];

    optind = 1;
    int opt;
    while ((opt = getopt_long(new_argc, new_argv, "", longs, NULL)) != -1) {
        if (opt != 't') {
            free(new_argv);
            return 2;
        }
        if (p.num_targets >= PLACEMENT_TARGETS_MAX) {
            fprintf(stderr, "picoctl: too many placement targets\n");
            free(new_argv);
            return 2;
        }
        const char *eq = strchr(optarg, '=');
        if (!eq || eq == optarg || !eq[1]) {
            fprintf(stderr, "picoctl: target must be NODE=HOST\n");
            free(new_argv);
            return 2;
        }
        placement_target_t *target = &p.targets[p.num_targets];
        size_t node_len = (size_t)(eq - optarg);
        size_t host_len = strlen(eq + 1);
        if (node_len > PLACEMENT_NODE_MAX || host_len > PLACEMENT_HOST_MAX) {
            fprintf(stderr, "picoctl: placement target too long\n");
            free(new_argv);
            return 2;
        }
        memcpy(target->node_id, optarg, node_len);
        target->node_id[node_len] = '\0';
        strcpy(target->host, eq + 1);
        p.num_targets++;
    }
    free(new_argv);

    const char *err = placement_validate(&p);
    if (err) {
        fprintf(stderr, "picoctl: invalid placement: %s\n", err);
        return 2;
    }
    uint8_t enc[4096];
    size_t enc_len = 0;
    if (placement_encode(&p, enc, sizeof enc, &enc_len) != 0) {
        fprintf(stderr, "picoctl: placement encode failed\n");
        return 1;
    }
    char path[320];
    snprintf(path, sizeof path, "/placements/%s", p.capsule);
    char body[8192];
    size_t bl = 0;
    int code = do_req(endpoint, use_url, "PUT", path, enc, enc_len,
                      body, sizeof body, &bl);
    if (code != 200 && code != 201) {
        fprintf(stderr, "picoctl: HTTP %d: %s", code, body);
        return 1;
    }
    fputs(body, stdout);
    return 0;
}

/* parse PROTO:PORT[:HOST] */
static int parse_listener(const char *spec, capsule_listener_t *out) {
    const char *colon1 = strchr(spec, ':');
    if (!colon1) return -1;
    size_t plen = (size_t)(colon1 - spec);
    char proto[32] = {0};
    if (plen == 0 || plen >= sizeof proto) return -1;
    memcpy(proto, spec, plen);
    if      (strcmp(proto, "http") == 0)               out->proto = CAPSULE_PROTO_HTTP;
    else if (strcmp(proto, "https-passthrough") == 0)  out->proto = CAPSULE_PROTO_HTTPS_PASSTHRU;
    else if (strcmp(proto, "https-offload") == 0)      out->proto = CAPSULE_PROTO_HTTPS_OFFLOAD;
    else if (strcmp(proto, "tcp") == 0)                out->proto = CAPSULE_PROTO_TCP;
    else if (strcmp(proto, "udp") == 0)                out->proto = CAPSULE_PROTO_UDP;
    else return -1;

    const char *port_str = colon1 + 1;
    const char *colon2 = strchr(port_str, ':');
    const char *colon3 = colon2 ? strchr(colon2 + 1, ':') : NULL;
    char *end = NULL;
    long p = strtol(port_str, &end, 10);
    if (!end || (colon2 && end != colon2) || (!colon2 && *end) || p <= 0 || p > 65535)
        return -1;
    out->port = (uint16_t)p;
    out->bind_port = out->port;

    out->host[0] = '\0';
    if (colon2) {
        const char *host = colon2 + 1;
        size_t hlen = colon3 ? (size_t)(colon3 - host) : strlen(host);
        if (hlen > CAPSULE_NAME_MAX) return -1;
        memcpy(out->host, host, hlen);
        out->host[hlen] = '\0';
    }
    if (colon3) {
        if (out->proto != CAPSULE_PROTO_TCP && out->proto != CAPSULE_PROTO_UDP) return -1;
        long bp = strtol(colon3 + 1, &end, 10);
        if (!end || *end || bp <= 0 || bp > 65535) return -1;
        out->bind_port = (uint16_t)bp;
    }
    return 0;
}

static int parse_u32_arg(const char *s, uint32_t *out) {
    if (!s || !*s) return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno || !end || *end || v > UINT32_MAX) return -1;
    *out = (uint32_t)v;
    return 0;
}

static int parse_u64_arg(const char *s, uint64_t *out) {
    if (!s || !*s) return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno || !end || *end) return -1;
    *out = (uint64_t)v;
    return 0;
}

static int cmd_apply(const char *endpoint, int use_url, int argc, char **argv) {
    /* argv[0] is the capsule name; remaining are options. */
    if (argc < 1) { fprintf(stderr, "picoctl: apply needs NAME\n"); return 2; }
    const char *name = argv[0];

    capsule_t c = {0};
    c.flags = CAPSULE_FLAG_ENABLED;
    if (strlen(name) > CAPSULE_NAME_MAX) {
        fprintf(stderr, "picoctl: name too long\n"); return 2;
    }
    strcpy(c.name, name);

    static const struct option longs[] = {
        {"uid",      required_argument, 0, 'u'},
        {"gid",      required_argument, 0, 'g'},
        {"www",      required_argument, 0, 'w'},
        {"exec",     required_argument, 0, 'e'},
        {"volume",   required_argument, 0, 'v'},
        {"disabled", no_argument,       0, 'D'},
        {"port",     required_argument, 0, 'p'},
        {"cpu-millis",    required_argument, 0, 1000},
        {"memory-bytes",  required_argument, 0, 1001},
        {"storage-bytes", required_argument, 0, 1002},
        {"needs",         required_argument, 0, 1003},
        {"quiesce-hook",  required_argument, 0, 1004},
        {"resume-hook",   required_argument, 0, 1005},
        {"bundle",        required_argument, 0, 1006},
        {"rootfs",        required_argument, 0, 1007},
        {"kind",          required_argument, 0, 1008},
        {0,0,0,0},
    };

    /* getopt expects argv[0] to be a program name; shift in a dummy. */
    int new_argc = argc + 1;
    char **new_argv = calloc((size_t)new_argc + 1, sizeof *new_argv);
    if (!new_argv) return 1;
    new_argv[0] = (char *)"picoctl-apply";
    for (int i = 0; i < argc; i++) new_argv[i + 1] = argv[i];

    optind = 1;
    int opt, idx;
    while ((opt = getopt_long(new_argc, new_argv, "", longs, &idx)) != -1) {
        switch (opt) {
        case 'u':
            if (parse_u32_arg(optarg, &c.uid) != 0) { fprintf(stderr, "bad uid\n"); free(new_argv); return 2; }
            break;
        case 'g':
            if (parse_u32_arg(optarg, &c.gid) != 0) { fprintf(stderr, "bad gid\n"); free(new_argv); return 2; }
            break;
        case 'w':
            if (strlen(optarg) > CAPSULE_PATH_MAX) { fprintf(stderr, "www too long\n"); free(new_argv); return 2; }
            strcpy(c.wwwroot, optarg); break;
        case 'e':
            if (strlen(optarg) > CAPSULE_PATH_MAX) { fprintf(stderr, "exec too long\n"); free(new_argv); return 2; }
            strcpy(c.exec, optarg); break;
        case 'v':
            if (strlen(optarg) > CAPSULE_PATH_MAX) { fprintf(stderr, "volume too long\n"); free(new_argv); return 2; }
            strcpy(c.volume, optarg); break;
        case 'D': c.flags &= (uint8_t)~CAPSULE_FLAG_ENABLED; break;
        case 1000:
            if (parse_u32_arg(optarg, &c.cpu_millis) != 0) { fprintf(stderr, "bad cpu millis\n"); free(new_argv); return 2; }
            break;
        case 1001:
            if (parse_u64_arg(optarg, &c.memory_bytes) != 0) { fprintf(stderr, "bad memory bytes\n"); free(new_argv); return 2; }
            break;
        case 1002:
            if (parse_u64_arg(optarg, &c.storage_bytes) != 0) { fprintf(stderr, "bad storage bytes\n"); free(new_argv); return 2; }
            break;
        case 1003:
            if (strlen(optarg) > CAPSULE_NEEDS_MAX) { fprintf(stderr, "needs too long\n"); free(new_argv); return 2; }
            strcpy(c.needs, optarg); break;
        case 1004:
            if (strlen(optarg) > CAPSULE_PATH_MAX) { fprintf(stderr, "quiesce hook too long\n"); free(new_argv); return 2; }
            strcpy(c.quiesce_hook, optarg); break;
        case 1005:
            if (strlen(optarg) > CAPSULE_PATH_MAX) { fprintf(stderr, "resume hook too long\n"); free(new_argv); return 2; }
            strcpy(c.resume_hook, optarg); break;
        case 1006:
            if (strlen(optarg) > CAPSULE_PATH_MAX) { fprintf(stderr, "bundle too long\n"); free(new_argv); return 2; }
            strcpy(c.bundle_zip, optarg); break;
        case 1007:
            if (strlen(optarg) > CAPSULE_PATH_MAX) { fprintf(stderr, "rootfs too long\n"); free(new_argv); return 2; }
            strcpy(c.rootfs, optarg); break;
        case 1008:
            if (strcmp(optarg, "picoweb") == 0) c.kind = CAPSULE_KIND_PICOWEB;
            else if (strcmp(optarg, "generic") == 0) c.kind = CAPSULE_KIND_GENERIC;
            else { fprintf(stderr, "picoctl: --kind must be 'generic' or 'picoweb'\n"); free(new_argv); return 2; }
            break;
        case 'p':
            if (c.num_listeners >= CAPSULE_LISTENERS_MAX) {
                fprintf(stderr, "too many --port specs\n"); free(new_argv); return 2;
            }
            if (parse_listener(optarg, &c.listeners[c.num_listeners]) != 0) {
                fprintf(stderr, "bad --port spec: %s\n", optarg); free(new_argv); return 2;
            }
            c.num_listeners++;
            break;
        case '?':
        default: free(new_argv); return 2;
        }
    }
    free(new_argv);

    const char *err = capsule_validate(&c);
    if (err) { fprintf(stderr, "picoctl: invalid capsule: %s\n", err); return 2; }

    uint8_t enc[8192]; size_t elen = 0;
    if (capsule_encode(&c, enc, sizeof enc, &elen) != 0) {
        fprintf(stderr, "picoctl: encode failed\n"); return 1;
    }
    char path[320];
    snprintf(path, sizeof path, "/capsules/%s", name);
    char body[8192]; size_t bl = 0;
    int code = do_req(endpoint, use_url, "PUT", path, enc, elen, body, sizeof body, &bl);
    if (code != 200 && code != 201) {
        fprintf(stderr, "picoctl: HTTP %d: %s", code, body); return 1;
    }
    fputs(body, stdout);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Main                                                               */
/* ------------------------------------------------------------------ */
/* artifact push                                                       */
/* ------------------------------------------------------------------ */

#include <sys/wait.h>
#include <sys/stat.h>
#include <dirent.h>

#define ART_ROOT_DEFAULT "/var/lib/picocluster/artifacts"

static int sha256_hex_of_file(const char *path, char out[65]) {
    /* Shell out to sha256sum: zero deps, well tested. Parent reads the
     * first 64 hex chars from its stdout. */
    int p[2];
    if (pipe(p) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return -1; }
    if (pid == 0) {
        close(p[0]);
        dup2(p[1], 1); close(p[1]);
        execlp("sha256sum", "sha256sum", path, (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    char buf[128] = {0};
    ssize_t n = read(p[0], buf, sizeof buf - 1);
    close(p[0]);
    int st = 0; waitpid(pid, &st, 0);
    if (n < 64 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) return -1;
    memcpy(out, buf, 64); out[64] = 0;
    for (int i = 0; i < 64; i++) {
        char c = out[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return -1;
    }
    return 0;
}

static int run_tar_create(const char *dir, const char *out_path) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execlp("tar", "tar", "--sort=name", "--owner=0", "--group=0",
               "--mtime=@0", "--numeric-owner", "-cf", out_path,
               "-C", dir, ".", (char *)NULL);
        _exit(127);
    }
    int st = 0; waitpid(pid, &st, 0);
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static int run_tar_extract(const char *tarball, const char *dest) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execlp("tar", "tar", "-xf", tarball, "-C", dest, (char *)NULL);
        _exit(127);
    }
    int st = 0; waitpid(pid, &st, 0);
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static int mkdirs(const char *path, mode_t mode) {
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int cmd_artifact_push(const char *root, const char *src_dir) {
    struct stat st;
    if (stat(src_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "picoctl: not a directory: %s\n", src_dir);
        return 1;
    }
    if (mkdirs(root, 0755) != 0) {
        fprintf(stderr, "picoctl: mkdir %s: %s\n", root, strerror(errno));
        return 1;
    }

    char tmp_tar[1024];
    snprintf(tmp_tar, sizeof tmp_tar, "%s/.tmp.%d.tar", root, (int)getpid());
    if (run_tar_create(src_dir, tmp_tar) != 0) {
        fprintf(stderr, "picoctl: tar create failed\n");
        unlink(tmp_tar); return 1;
    }
    char digest[65];
    if (sha256_hex_of_file(tmp_tar, digest) != 0) {
        fprintf(stderr, "picoctl: sha256 failed\n");
        unlink(tmp_tar); return 1;
    }
    char final_tar[1024], final_dir[1024];
    snprintf(final_tar, sizeof final_tar, "%s/%s.tar", root, digest);
    snprintf(final_dir, sizeof final_dir, "%s/%s",     root, digest);

    /* Idempotent: if final_dir already exists, just point user at it. */
    if (stat(final_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
        unlink(tmp_tar);
        printf("%s\n%s\n", digest, final_dir);
        return 0;
    }
    if (rename(tmp_tar, final_tar) != 0) {
        fprintf(stderr, "picoctl: rename %s -> %s: %s\n",
                tmp_tar, final_tar, strerror(errno));
        unlink(tmp_tar); return 1;
    }
    char tmp_dir[1024];
    snprintf(tmp_dir, sizeof tmp_dir, "%s/.tmp.%d.d", root, (int)getpid());
    mkdir(tmp_dir, 0755);
    if (run_tar_extract(final_tar, tmp_dir) != 0) {
        fprintf(stderr, "picoctl: tar extract failed\n");
        return 1;
    }
    if (rename(tmp_dir, final_dir) != 0 && errno != ENOTEMPTY) {
        fprintf(stderr, "picoctl: rename %s -> %s: %s\n",
                tmp_dir, final_dir, strerror(errno));
        return 1;
    }
    printf("%s\n%s\n", digest, final_dir);
    return 0;
}

static int cmd_artifact_ls(const char *root) {
    /* List immediate subdirectories of root with names of length 64. */
    DIR *d = opendir(root);
    if (!d) {
        if (errno == ENOENT) return 0;
        fprintf(stderr, "picoctl: opendir %s: %s\n", root, strerror(errno));
        return 1;
    }
    struct dirent *de;
    while ((de = readdir(d))) {
        if (strlen(de->d_name) != 64) continue;
        char p[1024]; struct stat s2;
        snprintf(p, sizeof p, "%s/%s", root, de->d_name);
        if (stat(p, &s2) == 0 && S_ISDIR(s2.st_mode)) {
            printf("%s\n", de->d_name);
        }
    }
    closedir(d);
    return 0;
}

static int cmd_artifact_rm(const char *root, const char *digest) {
    if (strlen(digest) != 64) {
        fprintf(stderr, "picoctl: digest must be 64 hex chars\n");
        return 2;
    }
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", root, digest);
    pid_t pid = fork();
    if (pid == 0) { execlp("rm", "rm", "-rf", p, (char *)NULL); _exit(127); }
    int st = 0; waitpid(pid, &st, 0);
    snprintf(p, sizeof p, "%s/%s.tar", root, digest);
    unlink(p);
    return 0;
}

static int cmd_nodes_ls(const char *endpoint, int use_url) {
    char body[65536];
    size_t bl = 0;
    int code = do_req(endpoint, use_url, "GET", "/nodes", NULL, 0,
                      body, sizeof body, &bl);
    if (code != 200) {
        fprintf(stderr, "picoctl: HTTP %d: %s", code, body);
        return 1;
    }
    fputs(body, stdout);
    return 0;
}

static int cmd_cluster_status(const char *endpoint, int use_url) {
    char body[65536];
    size_t bl = 0;
    int code = do_req(endpoint, use_url, "GET", "/cluster", NULL, 0,
                      body, sizeof body, &bl);
    if (code != 200) {
        fprintf(stderr, "picoctl: HTTP %d: %s", code, body);
        return 1;
    }
    fputs(body, stdout);
    return 0;
}

/* ------------------------------------------------------------------ */
/* help                                                                */
/* ------------------------------------------------------------------ */

static void print_help(FILE *f) {
    fputs(
        "picoctl — picocluster control CLI\n"
        "\n"
        "Usage:\n"
        "  picoctl [--sock PATH|--url http://HOST:PORT] version\n"
        "  picoctl [--sock PATH|--url http://HOST:PORT] capsules ls\n"
        "  picoctl [--sock PATH|--url http://HOST:PORT] capsules get  NAME\n"
        "  picoctl [--sock PATH|--url http://HOST:PORT] capsules rm   NAME\n"
        "  picoctl [--sock PATH|--url http://HOST:PORT] capsules apply NAME\n"
        "         --uid N --gid N --www PATH --exec PATH\n"
        "         [--volume PATH] [--disabled]\n"
        "         [--cpu-millis N] [--memory-bytes N] [--storage-bytes N]\n"
        "         [--needs LIST] [--quiesce-hook PATH] [--resume-hook PATH]\n"
        "         [--bundle ZIP --rootfs DIR] [--kind generic|picoweb]\n"
        "         [--port PROTO:PORT[:HOST[:BIND_PORT]]]...\n"
        "         (--kind picoweb launches picoweb's real CLI: positional\n"
        "          PORT/WWWROOT + picowal/replication/fence flags; a picoweb\n"
        "          capsule with a volume + placement is auto-clustered by the\n"
        "          control plane into a fenced primary + read-only followers)\n"
        "\n"
        "  picoctl [--sock PATH|--url http://HOST:PORT] placements ls\n"
        "  picoctl [--sock PATH|--url http://HOST:PORT] placements get NAME\n"
        "  picoctl [--sock PATH|--url http://HOST:PORT] placements rm NAME\n"
        "  picoctl [--sock PATH|--url http://HOST:PORT] placements apply NAME\n"
        "         [--target NODE=HOST]...\n"
        "\n"
        "  picoctl [--sock PATH|--url http://HOST:PORT] datagroups ls\n"
        "  picoctl [--sock PATH|--url http://HOST:PORT] datagroups get NAME\n"
        "         (committed data-group assignment: epoch, primary, followers —\n"
        "          managed by the control plane, read-only here)\n"
        "\n"
        "  picoctl [--sock PATH|--url http://HOST:PORT] nodes ls\n"
        "         (local gossip membership: addresses, state, age, bootstrap owner)\n"
        "  picoctl [--sock PATH|--url http://HOST:PORT] cluster status\n"
        "         (replication: role, term, leader, quorum, committed membership)\n"
        "\n"
        "  picoctl [--artifact-root PATH] artifact push DIR\n"
        "  picoctl [--artifact-root PATH] artifact ls\n"
        "  picoctl [--artifact-root PATH] artifact rm DIGEST\n"
        "\n"
        "  PROTO is one of: http, https-passthrough, https-offload, tcp, udp\n",
        f);
}

int main(int argc, char **argv) {
    const char *sock = PICOCTL_DEFAULT_SOCK;
    const char *url = NULL;
    const char *artifact_root = ART_ROOT_DEFAULT;

    /* Pre-scan for --sock and --artifact-root. */
    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
            sock = argv[i + 1];
            url = NULL;
            i += 2;
        } else if (strcmp(argv[i], "--url") == 0 && i + 1 < argc) {
            url = argv[i + 1];
            i += 2;
        } else if (strcmp(argv[i], "--artifact-root") == 0 && i + 1 < argc) {
            artifact_root = argv[i + 1];
            i += 2;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_help(stdout); return 0;
        } else if (strcmp(argv[i], "-V") == 0 || strcmp(argv[i], "--version") == 0) {
            printf("picoctl 0.1.0\n"); return 0;
        } else {
            fprintf(stderr, "picoctl: unknown option: %s\n", argv[i]);
            print_help(stderr); return 2;
        }
    }

    if (i >= argc) { print_help(stderr); return 2; }
    const char *cmd = argv[i++];
    const char *endpoint = url ? url : sock;
    int use_url = url != NULL;

    if (strcmp(cmd, "version") == 0) return cmd_version(endpoint, use_url);
    if (strcmp(cmd, "capsules") == 0) {
        if (i >= argc) { print_help(stderr); return 2; }
        const char *sub = argv[i++];
        if (strcmp(sub, "ls") == 0)    return cmd_ls(endpoint, use_url);
        if (strcmp(sub, "get") == 0) {
            if (i >= argc) { print_help(stderr); return 2; }
            return cmd_get(endpoint, use_url, argv[i]);
        }
        if (strcmp(sub, "rm") == 0) {
            if (i >= argc) { print_help(stderr); return 2; }
            return cmd_rm(endpoint, use_url, argv[i]);
        }
        if (strcmp(sub, "apply") == 0) return cmd_apply(endpoint, use_url, argc - i, argv + i);
        fprintf(stderr, "picoctl: unknown subcommand: capsules %s\n", sub);
        return 2;
    }
    if (strcmp(cmd, "placements") == 0) {
        if (i >= argc) { print_help(stderr); return 2; }
        const char *sub = argv[i++];
        if (strcmp(sub, "ls") == 0)
            return cmd_placement_ls(endpoint, use_url);
        if (strcmp(sub, "get") == 0) {
            if (i >= argc) { print_help(stderr); return 2; }
            return cmd_placement_get(endpoint, use_url, argv[i]);
        }
        if (strcmp(sub, "rm") == 0) {
            if (i >= argc) { print_help(stderr); return 2; }
            return cmd_placement_rm(endpoint, use_url, argv[i]);
        }
        if (strcmp(sub, "apply") == 0)
            return cmd_placement_apply(endpoint, use_url, argc - i, argv + i);
        fprintf(stderr, "picoctl: unknown subcommand: placements %s\n", sub);
        return 2;
    }
    if (strcmp(cmd, "datagroups") == 0) {
        if (i >= argc) { print_help(stderr); return 2; }
        const char *sub = argv[i++];
        if (strcmp(sub, "ls") == 0) return cmd_datagroup_ls(endpoint, use_url);
        if (strcmp(sub, "get") == 0) {
            if (i >= argc) { print_help(stderr); return 2; }
            return cmd_datagroup_get(endpoint, use_url, argv[i]);
        }
        fprintf(stderr, "picoctl: unknown subcommand: datagroups %s\n", sub);
        return 2;
    }
    if (strcmp(cmd, "nodes") == 0) {
        if (i >= argc) { print_help(stderr); return 2; }
        const char *sub = argv[i++];
        if (strcmp(sub, "ls") == 0) return cmd_nodes_ls(endpoint, use_url);
        fprintf(stderr, "picoctl: unknown subcommand: nodes %s\n", sub);
        return 2;
    }
    if (strcmp(cmd, "cluster") == 0) {
        if (i >= argc) { print_help(stderr); return 2; }
        const char *sub = argv[i++];
        if (strcmp(sub, "status") == 0) return cmd_cluster_status(endpoint, use_url);
        fprintf(stderr, "picoctl: unknown subcommand: cluster %s\n", sub);
        return 2;
    }
    if (strcmp(cmd, "artifact") == 0) {
        if (i >= argc) { print_help(stderr); return 2; }
        const char *sub = argv[i++];
        if (strcmp(sub, "push") == 0) {
            if (i >= argc) { print_help(stderr); return 2; }
            return cmd_artifact_push(artifact_root, argv[i]);
        }
        if (strcmp(sub, "ls") == 0) return cmd_artifact_ls(artifact_root);
        if (strcmp(sub, "rm") == 0) {
            if (i >= argc) { print_help(stderr); return 2; }
            return cmd_artifact_rm(artifact_root, argv[i]);
        }
        fprintf(stderr, "picoctl: unknown subcommand: artifact %s\n", sub);
        return 2;
    }

    fprintf(stderr, "picoctl: unknown command: %s\n", cmd);
    print_help(stderr);
    return 2;
}
