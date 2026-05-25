/*
 * picoproxy TLS offload — terminates TLS 1.3 on the client side using
 * the metalserver TLS engine (statically linked from libpwtls.a) and
 * forwards plaintext to the capsule's upstream (typically the capsule's
 * http listener on 127.0.0.1).
 *
 * Zero third-party deps: cert/key generation is picocert (Ed25519),
 * TLS engine is metalserver/userspace/tls (BearSSL-style passive
 * state machine + RFC reference crypto in metalserver/userspace/crypto).
 *
 * Lifecycle:
 *   tls_offload_init(certs_dir)
 *       loads <certs_dir>/<host>/server.{crt,key} for each capsule.
 *       The same on-disk layout cert_store_t accepts in picoweb.
 *   tls_offload_handle(client_fd, upstream_fd, sni)
 *       acquires an engine from the pool, configures it for the SNI
 *       host's cert, runs the handshake to APP state, then shuttles
 *       plaintext both ways. Releases the engine on close.
 *
 * The handshake driver here is intentionally simple: it polls the
 * client socket, pushes any inbound ciphertext into the engine's RX
 * buffer, calls pw_tls_step, drains TX onto the wire. As soon as the
 * engine reports state == APP we attach the upstream and start the
 * plaintext shuttle. Once the engine is in APP, we additionally drain
 * APP_IN to the upstream and seal upstream bytes into APP_OUT.
 */

#include "tls_offload.h"

#include "../../metalserver/userspace/tls/engine.h"
#include "../../metalserver/userspace/tls/engine_pool.h"
#include "../../metalserver/userspace/tls/cert.h"
#include "../../metalserver/userspace/tls/handshake.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#define ARENA_BYTES      (256u * 1024u)
#define ENGINE_POOL_N    16u
#define HANDSHAKE_TIMEOUT_MS 5000
#define IDLE_TIMEOUT_MS  120000

static cert_store_t          g_cert_store;
static uint8_t               g_cert_arena[ARENA_BYTES];
static pw_tls_engine_pool_t  g_engine_pool;
static uint8_t               g_engine_storage[PW_TLS_ENGINE_POOL_BYTES(ENGINE_POOL_N)];
static int                   g_inited;

static int rng_cb(void *user, uint8_t *dst, size_t n) {
    (void)user;
    size_t got = 0;
    while (got < n) {
        ssize_t r = getrandom(dst + got, n - got, 0);
        if (r <= 0) { if (errno == EINTR) continue; return -1; }
        got += (size_t)r;
    }
    return 0;
}

int tls_offload_init(const char *certs_dir) {
    if (g_inited) return 0;
    if (cert_store_init(&g_cert_store, g_cert_arena, sizeof g_cert_arena) != 0) return -1;
    if (cert_store_load(&g_cert_store, certs_dir) < 0) {
        fprintf(stderr, "[picoproxy] tls offload: cert_store_load(%s) failed\n", certs_dir);
        return -1;
    }
    if (pw_tls_engine_pool_init(&g_engine_pool, g_engine_storage, ENGINE_POOL_N) != 0) return -1;
    g_inited = 1;
    fprintf(stderr, "[picoproxy] tls offload ready: certs_dir=%s pool=%u\n",
            certs_dir, ENGINE_POOL_N);
    return 0;
}

static int set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

/* Drain engine TX to client. Returns 0 ok / -1 fatal. */
static int drain_tx(pw_tls_engine_t *eng, int cfd) {
    for (;;) {
        size_t len = 0;
        const uint8_t *p = pw_tls_tx_buf(eng, &len);
        if (len == 0) return 0;
        ssize_t w = send(cfd, p, len, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            return -1;
        }
        pw_tls_tx_ack(eng, (size_t)w);
        if ((size_t)w < len) return 0; /* socket full, try later */
    }
}

/* Pull ciphertext from client into engine RX. Returns bytes read or
 * -1 on EOF/fatal, 0 if would-block. */
static int pump_rx(pw_tls_engine_t *eng, int cfd) {
    size_t cap = 0;
    uint8_t *p = pw_tls_rx_buf(eng, &cap);
    if (cap == 0) return 0;
    ssize_t r = recv(cfd, p, cap, 0);
    if (r == 0) return -1;
    if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return -1;
    }
    pw_tls_rx_ack(eng, (size_t)r);
    return (int)r;
}

/* ---- handshake-only drive loop until state==APP or failure ---- */
static int drive_handshake(pw_tls_engine_t *eng, int cfd) {
    struct pollfd pfd = { .fd = cfd, .events = POLLIN };
    int waited = 0;
    while (pw_tls_state(eng) == PW_TLS_ST_HANDSHAKE) {
        int prc = poll(&pfd, 1, 200);
        if (prc < 0) { if (errno == EINTR) continue; return -1; }
        waited += 200;
        if (waited > HANDSHAKE_TIMEOUT_MS) return -1;
        if (prc > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
            int r = pump_rx(eng, cfd);
            if (r < 0) return -1;
        }
        if (pw_tls_step(eng) < 0) return -1;
        if (drain_tx(eng, cfd) < 0) return -1;
        if (pw_tls_state(eng) == PW_TLS_ST_FAILED) return -1;
    }
    /* Drain anything queued from the last step (server Finished / NST). */
    if (drain_tx(eng, cfd) < 0) return -1;
    return 0;
}

/* ---- app-data shuttle: client<->engine<->upstream ---- */
static void app_shuttle(pw_tls_engine_t *eng, int cfd, int ufd) {
    set_nonblock(cfd);
    set_nonblock(ufd);
    int client_closed = 0, upstream_closed = 0;
    while (!(client_closed && upstream_closed) &&
           pw_tls_state(eng) == PW_TLS_ST_APP) {
        struct pollfd pfd[2] = {
            { .fd = client_closed   ? -1 : cfd, .events = POLLIN },
            { .fd = upstream_closed ? -1 : ufd, .events = POLLIN },
        };
        int prc = poll(pfd, 2, IDLE_TIMEOUT_MS);
        if (prc <= 0) break;

        if (pfd[0].revents & (POLLIN | POLLHUP)) {
            int r = pump_rx(eng, cfd);
            if (r < 0) { client_closed = 1; shutdown(ufd, SHUT_WR); }
        }
        if (pw_tls_step(eng) < 0) break;

        /* Drain decrypted plaintext to upstream. */
        for (;;) {
            size_t in_len = 0;
            const uint8_t *in = pw_tls_app_in_buf(eng, &in_len);
            if (in_len == 0) break;
            ssize_t w = send(ufd, in, in_len, MSG_NOSIGNAL);
            if (w <= 0) {
                if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                upstream_closed = 1; shutdown(cfd, SHUT_WR); break;
            }
            pw_tls_app_in_ack(eng, (size_t)w);
            if ((size_t)w < in_len) break;
        }

        /* Pull plaintext from upstream and seal into engine. */
        if (pfd[1].revents & (POLLIN | POLLHUP)) {
            uint8_t buf[16384];
            ssize_t r = recv(ufd, buf, sizeof buf, 0);
            if (r == 0) { upstream_closed = 1; shutdown(cfd, SHUT_WR); }
            else if (r < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    upstream_closed = 1; shutdown(cfd, SHUT_WR);
                }
            } else {
                pw_iov_t iov = { .base = buf, .len = (size_t)r };
                if (pw_tls_app_out_push(eng, &iov, 1) != 0) break;
                if (pw_tls_step(eng) < 0) break;
            }
        }
        if (drain_tx(eng, cfd) < 0) break;
    }
    /* Best-effort flush + close_notify. */
    pw_tls_close(eng);
    (void)pw_tls_step(eng);
    (void)drain_tx(eng, cfd);
}

int tls_offload_handle(int client_fd, int upstream_fd, const char *sni) {
    if (!g_inited) return -1;

    char host[CERT_HOSTNAME_MAX + 1];
    size_t hl = strnlen(sni, sizeof host - 1);
    memcpy(host, sni, hl); host[hl] = 0;
    for (size_t i = 0; i < hl; i++) host[i] = (char)tolower((unsigned char)host[i]);
    if (cert_normalize_hostname(host, &hl) != 0) return -1;

    const cert_entry_t *e = cert_store_lookup(&g_cert_store, host, hl);
    if (!e) {
        fprintf(stderr, "[picoproxy] tls offload: no cert for %s\n", host);
        return -1;
    }
    if (e->key_type != CERT_KEY_ED25519) {
        fprintf(stderr, "[picoproxy] tls offload: only Ed25519 supported (%s)\n", host);
        return -1;
    }

    uint8_t seed[32];
    if (cert_extract_ed25519_seed(e, seed) != 0) {
        fprintf(stderr, "[picoproxy] tls offload: bad pkcs8 for %s\n", host);
        return -1;
    }

    pw_tls_engine_t *eng = pw_tls_engine_pool_acquire(&g_engine_pool);
    if (!eng) {
        fprintf(stderr, "[picoproxy] tls offload: engine pool exhausted\n");
        return -1;
    }
    pw_tls_engine_init(eng);

    int rc = pw_tls_engine_configure_server(
        eng, rng_cb, NULL,
        TLS13_SIG_SCHEME_ED25519, seed,
        e->key_der, e->key_der_len,
        e->chain_der, e->cert_lens, (unsigned)e->cert_count);
    /* Wipe local seed copy as soon as engine has its own. */
    memset(seed, 0, sizeof seed);
    if (rc != 0) {
        fprintf(stderr, "[picoproxy] tls offload: configure_server failed (%s)\n", host);
        pw_tls_engine_pool_release(&g_engine_pool, eng);
        return -1;
    }

    set_nonblock(client_fd);
    if (drive_handshake(eng, client_fd) != 0) {
        fprintf(stderr, "[picoproxy] tls offload: handshake failed host=%s err=%d\n",
                host, (int)pw_tls_last_error(eng));
        pw_tls_engine_pool_release(&g_engine_pool, eng);
        return -1;
    }

    app_shuttle(eng, client_fd, upstream_fd);
    pw_tls_engine_pool_release(&g_engine_pool, eng);
    return 0;
}
