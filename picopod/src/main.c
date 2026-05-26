/*
 * picopod - tiny rootfs runner for picocluster capsules.
 *
 * This intentionally implements only the small slice picocluster needs:
 *   - unpack a store-only .zip bundle into a rootfs directory
 *   - run one process in user/pid/mount/uts/ipc namespaces rooted there
 *
 * No OCI, no registry, no layers, no Containerfile, no external runtime.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define MARKER_NAME ".picopod_zip"

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0]
        | ((uint32_t)p[1] << 8)
        | ((uint32_t)p[2] << 16)
        | ((uint32_t)p[3] << 24);
}

static int read_at(int fd, off_t off, void *buf, size_t n) {
    uint8_t *p = buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, p + got, n - got, off + (off_t)got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int write_file(const char *path, const char *s) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int rc = write_all(fd, s, strlen(s));
    int e = errno;
    close(fd);
    errno = e;
    return rc;
}

static int mkdir_p(const char *path, mode_t mode) {
    if (!path || path[0] != '/') { errno = EINVAL; return -1; }
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof tmp, "%s", path) >= (int)sizeof tmp) {
        errno = ENAMETOOLONG; return -1;
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int mkdir_parent(const char *path) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof tmp, "%s", path) >= (int)sizeof tmp) {
        errno = ENAMETOOLONG; return -1;
    }
    char *slash = strrchr(tmp, '/');
    if (!slash || slash == tmp) return 0;
    *slash = '\0';
    return mkdir_p(tmp, 0755);
}

static int safe_zip_name(const char *name, size_t n) {
    if (n == 0 || n >= PATH_MAX) return 0;
    if (name[0] == '/' || name[0] == '\\') return 0;
    if (memchr(name, '\0', n)) return 0;
    size_t seg = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f || c == '\\') return 0;
        if (c == '/') {
            if (seg == 2 && name[i - 2] == '.' && name[i - 1] == '.') return 0;
            if (seg == 0) return 0;
            seg = 0;
        } else {
            seg++;
        }
    }
    if (seg == 2 && n >= 2 && name[n - 2] == '.' && name[n - 1] == '.') return 0;
    return 1;
}

static int rootfs_empty_or_current(const char *rootfs, const char *sig) {
    DIR *d = opendir(rootfs);
    if (!d) {
        if (errno == ENOENT) return 0;
        return -1;
    }

    int entries = 0;
    int current = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        entries++;
        if (strcmp(de->d_name, MARKER_NAME) == 0) {
            char p[PATH_MAX], buf[256] = {0};
            snprintf(p, sizeof p, "%s/%s", rootfs, MARKER_NAME);
            int fd = open(p, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                ssize_t r = read(fd, buf, sizeof buf - 1);
                close(fd);
                if (r > 0) {
                    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r'))
                        buf[--r] = '\0';
                    if (strcmp(buf, sig) == 0) current = 1;
                }
            }
        }
    }
    closedir(d);
    if (current) return 1;
    return entries == 0 ? 0 : -1;
}

static int write_marker(const char *rootfs, const char *sig) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", rootfs, MARKER_NAME) >= (int)sizeof path) {
        errno = ENAMETOOLONG; return -1;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    int rc = write_all(fd, sig, strlen(sig));
    if (rc == 0) rc = write_all(fd, "\n", 1);
    int e = errno;
    close(fd);
    errno = e;
    return rc;
}

static int copy_stored_entry(int zfd, off_t data_off, uint32_t size,
                             const char *out_path, mode_t mode) {
    if (mkdir_parent(out_path) != 0) return -1;
    int ofd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
                   mode ? mode : 0644);
    if (ofd < 0) return -1;
    uint8_t buf[32768];
    uint32_t left = size;
    off_t off = data_off;
    while (left) {
        size_t chunk = left < sizeof buf ? left : sizeof buf;
        if (read_at(zfd, off, buf, chunk) != 0) {
            int e = errno; close(ofd); errno = e; return -1;
        }
        if (write_all(ofd, buf, chunk) != 0) {
            int e = errno; close(ofd); errno = e; return -1;
        }
        off += (off_t)chunk;
        left -= (uint32_t)chunk;
    }
    if (fchmod(ofd, mode ? mode : 0644) != 0) {
        int e = errno; close(ofd); errno = e; return -1;
    }
    close(ofd);
    return 0;
}

static int unpack_zip(const char *zip, const char *rootfs) {
    struct stat st;
    if (stat(zip, &st) != 0 || !S_ISREG(st.st_mode)) {
        fprintf(stderr, "picopod: zip not a regular file: %s\n", zip);
        return 1;
    }
    char sig[256];
    snprintf(sig, sizeof sig, "zip dev=%llu ino=%llu size=%llu mtime=%llu",
             (unsigned long long)st.st_dev,
             (unsigned long long)st.st_ino,
             (unsigned long long)st.st_size,
             (unsigned long long)st.st_mtime);

    int cur = rootfs_empty_or_current(rootfs, sig);
    if (cur == 1) return 0;
    if (cur < 0) {
        fprintf(stderr, "picopod: rootfs exists and is not from this bundle: %s\n", rootfs);
        return 1;
    }
    if (mkdir_p(rootfs, 0755) != 0) {
        fprintf(stderr, "picopod: mkdir %s: %s\n", rootfs, strerror(errno));
        return 1;
    }

    int fd = open(zip, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "picopod: open %s: %s\n", zip, strerror(errno));
        return 1;
    }

    size_t tail = st.st_size < 66000 ? (size_t)st.st_size : 66000;
    uint8_t *buf = malloc(tail);
    if (!buf) { close(fd); return 1; }
    off_t tail_off = st.st_size - (off_t)tail;
    if (read_at(fd, tail_off, buf, tail) != 0) {
        fprintf(stderr, "picopod: read eocd: %s\n", strerror(errno));
        free(buf); close(fd); return 1;
    }

    ssize_t eocd = -1;
    for (ssize_t i = (ssize_t)tail - 22; i >= 0; i--) {
        if (rd32(buf + i) == 0x06054b50u) { eocd = i; break; }
    }
    if (eocd < 0) {
        fprintf(stderr, "picopod: not a zip (missing EOCD)\n");
        free(buf); close(fd); return 1;
    }
    uint16_t entries = rd16(buf + eocd + 10);
    uint32_t cd_size = rd32(buf + eocd + 12);
    uint32_t cd_off  = rd32(buf + eocd + 16);
    free(buf);
    (void)cd_size;

    off_t off = (off_t)cd_off;
    for (uint16_t i = 0; i < entries; i++) {
        uint8_t h[46];
        if (read_at(fd, off, h, sizeof h) != 0 || rd32(h) != 0x02014b50u) {
            fprintf(stderr, "picopod: bad central directory\n");
            close(fd); return 1;
        }
        uint16_t flags = rd16(h + 8);
        uint16_t method = rd16(h + 10);
        uint32_t csize = rd32(h + 20);
        uint32_t usize = rd32(h + 24);
        uint16_t nlen = rd16(h + 28);
        uint16_t xlen = rd16(h + 30);
        uint16_t clen = rd16(h + 32);
        uint32_t ext_attr = rd32(h + 38);
        uint32_t lhoff = rd32(h + 42);
        if (nlen == 0 || nlen >= PATH_MAX) {
            fprintf(stderr, "picopod: invalid zip entry name\n");
            close(fd); return 1;
        }
        char name[PATH_MAX];
        if (read_at(fd, off + 46, name, nlen) != 0) {
            close(fd); return 1;
        }
        name[nlen] = '\0';
        off += 46 + nlen + xlen + clen;

        if (!safe_zip_name(name, nlen)) {
            fprintf(stderr, "picopod: unsafe zip path: %s\n", name);
            close(fd); return 1;
        }
        if ((flags & 1u) || method != 0 || csize != usize) {
            fprintf(stderr, "picopod: unsupported zip entry (stored only): %s\n", name);
            close(fd); return 1;
        }

        char out[PATH_MAX];
        if (snprintf(out, sizeof out, "%s/%s", rootfs, name) >= (int)sizeof out) {
            errno = ENAMETOOLONG; close(fd); return 1;
        }
        int is_dir = name[nlen - 1] == '/';
        mode_t mode = (mode_t)((ext_attr >> 16) & 0777u);
        if (is_dir) {
            if (mkdir_p(out, mode ? mode : 0755) != 0) {
                fprintf(stderr, "picopod: mkdir %s: %s\n", out, strerror(errno));
                close(fd); return 1;
            }
            continue;
        }

        uint8_t lh[30];
        if (read_at(fd, (off_t)lhoff, lh, sizeof lh) != 0 || rd32(lh) != 0x04034b50u) {
            fprintf(stderr, "picopod: bad local header: %s\n", name);
            close(fd); return 1;
        }
        uint16_t ln = rd16(lh + 26);
        uint16_t lx = rd16(lh + 28);
        off_t data = (off_t)lhoff + 30 + ln + lx;
        if (copy_stored_entry(fd, data, usize, out, mode ? mode : 0644) != 0) {
            fprintf(stderr, "picopod: extract %s: %s\n", out, strerror(errno));
            close(fd); return 1;
        }
    }
    close(fd);
    if (write_marker(rootfs, sig) != 0) {
        fprintf(stderr, "picopod: marker: %s\n", strerror(errno));
        return 1;
    }
    return 0;
}

static int write_id_maps(uid_t uid, gid_t gid) {
    char buf[128];
    if (write_file("/proc/self/setgroups", "deny\n") != 0 && errno != ENOENT)
        return -1;
    snprintf(buf, sizeof buf, "0 %lu 1\n", (unsigned long)uid);
    if (write_file("/proc/self/uid_map", buf) != 0) return -1;
    snprintf(buf, sizeof buf, "0 %lu 1\n", (unsigned long)gid);
    if (write_file("/proc/self/gid_map", buf) != 0) return -1;
    return 0;
}

static int ensure_dir(const char *p, mode_t mode) {
    if (mkdir(p, mode) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int pivot_into_root(const char *rootfs) {
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
        return -1;
    if (mount(rootfs, rootfs, NULL, MS_BIND | MS_REC, NULL) != 0)
        return -1;
    if (chdir(rootfs) != 0)
        return -1;
    if (mkdir(".picopod_oldroot", 0700) != 0 && errno != EEXIST)
        return -1;
    if (syscall(SYS_pivot_root, ".", ".picopod_oldroot") != 0)
        return -1;
    if (chdir("/") != 0)
        return -1;
    if (umount2("/.picopod_oldroot", MNT_DETACH) != 0)
        return -1;
    (void)rmdir("/.picopod_oldroot");
    (void)ensure_dir("/proc", 0555);
    (void)mount("proc", "/proc", "proc", MS_NOSUID | MS_NOEXEC | MS_NODEV, NULL);
    return 0;
}

static int run_rootfs(const char *rootfs, const char *workdir,
                      const char *name, char **cmd) {
    if (!rootfs || rootfs[0] != '/' || !cmd || !cmd[0] || cmd[0][0] != '/') {
        fprintf(stderr, "picopod: run requires absolute --rootfs and absolute command\n");
        return 2;
    }
    struct stat st;
    if (stat(rootfs, &st) != 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "picopod: rootfs missing: %s\n", rootfs);
        return 1;
    }

    uid_t uid = getuid();
    gid_t gid = getgid();
    int flags = CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWUTS |
                CLONE_NEWIPC | CLONE_NEWPID;
    if (unshare(flags) != 0) {
        fprintf(stderr, "picopod: unshare: %s\n", strerror(errno));
        return 1;
    }
    if (write_id_maps(uid, gid) != 0) {
        fprintf(stderr, "picopod: uid/gid maps: %s\n", strerror(errno));
        return 1;
    }
    (void)signal(SIGCHLD, SIG_DFL);

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "picopod: fork: %s\n", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        (void)prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0);
        if (getppid() == 1) _exit(127);
        if (name && name[0]) {
            int ignored = sethostname(name, strlen(name));
            (void)ignored;
        }
        if (pivot_into_root(rootfs) != 0) {
            fprintf(stderr, "picopod: pivot_root %s: %s\n", rootfs, strerror(errno));
            _exit(127);
        }
        if (workdir && workdir[0] && chdir(workdir) != 0) {
            fprintf(stderr, "picopod: chdir %s: %s\n", workdir, strerror(errno));
            _exit(127);
        }
        (void)prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
        execve(cmd[0], cmd, environ);
        fprintf(stderr, "picopod: exec %s: %s\n", cmd[0], strerror(errno));
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return 1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

static void usage(FILE *f) {
    fputs(
        "usage:\n"
        "  picopod unpack --zip BUNDLE.zip --rootfs DIR\n"
        "  picopod run --rootfs DIR [--workdir DIR] [--name NAME] -- /abs/exec [args...]\n"
        "\n"
        "Notes:\n"
        "  unpack supports store-only ZIP entries (zip -0), no compression.\n"
        "  run creates user, pid, mount, uts and ipc namespaces and fails closed.\n",
        f);
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        usage(argc < 2 ? stderr : stdout);
        return argc < 2 ? 2 : 0;
    }
    if (strcmp(argv[1], "unpack") == 0) {
        const char *zip = NULL, *rootfs = NULL;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--zip") == 0 && i + 1 < argc) zip = argv[++i];
            else if (strcmp(argv[i], "--rootfs") == 0 && i + 1 < argc) rootfs = argv[++i];
            else { usage(stderr); return 2; }
        }
        if (!zip || !rootfs || rootfs[0] != '/') { usage(stderr); return 2; }
        return unpack_zip(zip, rootfs);
    }
    if (strcmp(argv[1], "run") == 0) {
        const char *rootfs = NULL, *workdir = "/", *name = "picopod";
        int i = 2;
        for (; i < argc; i++) {
            if (strcmp(argv[i], "--") == 0) { i++; break; }
            if (strcmp(argv[i], "--rootfs") == 0 && i + 1 < argc) rootfs = argv[++i];
            else if (strcmp(argv[i], "--workdir") == 0 && i + 1 < argc) workdir = argv[++i];
            else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) name = argv[++i];
            else { usage(stderr); return 2; }
        }
        if (!rootfs || i >= argc) { usage(stderr); return 2; }
        return run_rootfs(rootfs, workdir, name, argv + i);
    }
    usage(stderr);
    return 2;
}
