/*
 * picocert — self-signed Ed25519 X.509 v3 certificate generator.
 *
 * Pure C, zero third-party deps. Uses metalserver's Ed25519 + SHA-512
 * implementations (statically linked) — both are RFC reference impls
 * in plain C in the same monorepo.
 *
 * Output (mirrors the previous openssl-CLI wrapper layout):
 *   <out_dir>/server.crt    PEM-wrapped X.509 (client-facing)
 *   <out_dir>/server.key    PEM-wrapped PKCS#8 Ed25519 (mode 0600)
 *   <out_dir>/internal.crt  PEM cert for capsule
 *   <out_dir>/internal.key  PEM key  for capsule  (mode 0600)
 *   <out_dir>/internal.spki SHA-256 of internal SPKI DER, hex
 *
 * The cert is the metalserver TLS engine's accepted shape:
 * AlgorithmIdentifier = id-Ed25519 (RFC 8410, 1.3.101.112),
 * SubjectPublicKeyInfo carries the 32-byte raw pubkey in a BIT STRING,
 * signatureValue = Ed25519 over the TBSCertificate DER.
 *
 * Private key encoded as PKCS#8 v1 per RFC 8410:
 *   SEQUENCE { INTEGER 0, SEQUENCE { OID 1.3.101.112 },
 *              OCTET STRING { OCTET STRING <32-byte seed> } }
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "ed25519.h"

/* ----- random + sha256 (sha256 only used for the SPKI pin) ----- */

static void must_random(uint8_t *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = getrandom(buf + got, n - got, 0);
        if (r <= 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "getrandom: %s\n", strerror(errno));
            exit(1);
        }
        got += (size_t)r;
    }
}

static const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2,
};
#define ROR32(x,n) (((x)>>(n))|((x)<<(32-(n))))
static void sha256_block(uint32_t h[8], const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[i*4]<<24 | (uint32_t)p[i*4+1]<<16 |
               (uint32_t)p[i*4+2]<<8 | (uint32_t)p[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR32(w[i-15],7) ^ ROR32(w[i-15],18) ^ (w[i-15]>>3);
        uint32_t s1 = ROR32(w[i-2],17) ^ ROR32(w[i-2],19)  ^ (w[i-2]>>10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR32(e,6)^ROR32(e,11)^ROR32(e,25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = hh + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ROR32(a,2)^ROR32(a,13)^ROR32(a,22);
        uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + mj;
        hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
}
static void sha256(const uint8_t *m, size_t n, uint8_t out[32]) {
    uint32_t h[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                      0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
    uint8_t blk[64]; size_t i;
    for (i = 0; i + 64 <= n; i += 64) sha256_block(h, m + i);
    size_t rem = n - i;
    memcpy(blk, m + i, rem);
    blk[rem++] = 0x80;
    if (rem > 56) { memset(blk + rem, 0, 64 - rem); sha256_block(h, blk); rem = 0; }
    memset(blk + rem, 0, 56 - rem);
    uint64_t bits = (uint64_t)n * 8;
    for (int k = 0; k < 8; k++) blk[56 + k] = (uint8_t)(bits >> (56 - k*8));
    sha256_block(h, blk);
    for (int k = 0; k < 8; k++) {
        out[k*4]   = (uint8_t)(h[k] >> 24);
        out[k*4+1] = (uint8_t)(h[k] >> 16);
        out[k*4+2] = (uint8_t)(h[k] >> 8);
        out[k*4+3] = (uint8_t)(h[k]);
    }
}

/* ----- DER encoder, tail-fill so inner length is known ----- */

typedef struct { uint8_t *buf; size_t cap; size_t off; } der_t;
static uint8_t *dptr(der_t *d) { return d->buf + d->cap - d->off; }

static void dpush(der_t *d, const uint8_t *p, size_t n) {
    if (d->off + n > d->cap) { fprintf(stderr, "der overflow\n"); exit(1); }
    d->off += n;
    memcpy(dptr(d), p, n);
}
static void dpush1(der_t *d, uint8_t b) { dpush(d, &b, 1); }

static void dlen(der_t *d, size_t len) {
    if (len < 128) { dpush1(d, (uint8_t)len); return; }
    uint8_t tmp[8]; int n = 0;
    while (len) { tmp[n++] = (uint8_t)(len & 0xff); len >>= 8; }
    /* Write the length octets in big-endian order (tail-fill semantics:
     * later push appears earlier in the resulting stream). */
    for (int i = 0; i < n; i++) dpush1(d, tmp[i]);
    dpush1(d, (uint8_t)(0x80 | n));
}

static void dwrap(der_t *d, uint8_t tag, size_t inner_len) {
    dlen(d, inner_len);
    dpush1(d, tag);
}

static void dprim(der_t *d, uint8_t tag, const uint8_t *p, size_t n) {
    dpush(d, p, n);
    dwrap(d, tag, n);
}

static void d_integer_nonneg(der_t *d, const uint8_t *bytes, size_t n) {
    while (n > 1 && bytes[0] == 0) { bytes++; n--; }
    int needs_zero = (bytes[0] & 0x80) != 0;
    dpush(d, bytes, n);
    if (needs_zero) { uint8_t z = 0; dpush(d, &z, 1); }
    dwrap(d, 0x02, n + (needs_zero ? 1 : 0));
}
static void d_integer_u8(der_t *d, uint8_t v) {
    if (v & 0x80) { uint8_t b[2] = { 0, v }; dpush(d, b, 2); dwrap(d, 0x02, 2); }
    else          { dpush1(d, v); dwrap(d, 0x02, 1); }
}

static const uint8_t OID_ED25519[] = { 0x2b, 0x65, 0x70 };
static const uint8_t OID_CN[]      = { 0x55, 0x04, 0x03 };
static const uint8_t OID_EXT_BC[]  = { 0x55, 0x1d, 0x13 };
static const uint8_t OID_EXT_KU[]  = { 0x55, 0x1d, 0x0f };
static const uint8_t OID_EXT_EKU[] = { 0x55, 0x1d, 0x25 };
static const uint8_t OID_EXT_SAN[] = { 0x55, 0x1d, 0x11 };
static const uint8_t OID_EKU_SRV[] = { 0x2b, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x01 };
static const uint8_t OID_EKU_CLI[] = { 0x2b, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x02 };

static void d_oid(der_t *d, const uint8_t *oid, size_t n) {
    dprim(d, 0x06, oid, n);
}

/* Ed25519 AlgorithmIdentifier (RFC 8410 §3): SEQUENCE { OID } — no params. */
static void d_algid_ed25519(der_t *d) {
    size_t start = d->off;
    d_oid(d, OID_ED25519, sizeof OID_ED25519);
    dwrap(d, 0x30, d->off - start);
}

/* Name = SEQUENCE OF RDN; one RDN with CN. */
static void d_name_cn(der_t *d, const char *cn) {
    size_t s_name = d->off;
    size_t s_rdn  = d->off;
    size_t s_atv  = d->off;
    dprim(d, 0x0c, (const uint8_t *)cn, strlen(cn));
    d_oid(d, OID_CN, sizeof OID_CN);
    dwrap(d, 0x30, d->off - s_atv);
    dwrap(d, 0x31, d->off - s_rdn);
    dwrap(d, 0x30, d->off - s_name);
}

static void d_utctime(der_t *d, time_t t) {
    struct tm g; gmtime_r(&t, &g);
    char s[16];
    int yy = g.tm_year % 100; if (yy < 0) yy += 100;
    snprintf(s, sizeof s, "%02d%02d%02d%02d%02d%02dZ",
             yy, (g.tm_mon + 1) & 0x7f, g.tm_mday & 0x7f,
             g.tm_hour & 0x7f, g.tm_min & 0x7f, g.tm_sec & 0x7f);
    dprim(d, 0x17, (const uint8_t *)s, 13);
}

static void d_validity(der_t *d, time_t nb, time_t na) {
    size_t s = d->off;
    d_utctime(d, na);
    d_utctime(d, nb);
    dwrap(d, 0x30, d->off - s);
}

/* SPKI for Ed25519: SEQ { AlgID, BIT STRING { 0x00 || <32 pubkey> } }. */
static void d_spki(der_t *d, const uint8_t pk[32]) {
    size_t s = d->off;
    dpush(d, pk, 32);
    uint8_t zero = 0; dpush(d, &zero, 1);
    dwrap(d, 0x03, 33);
    d_algid_ed25519(d);
    dwrap(d, 0x30, d->off - s);
}

static void d_san_value(der_t *d, const char *host) {
    size_t s = d->off;
    uint8_t ip[4] = { 127, 0, 0, 1 };
    dprim(d, 0x87, ip, 4);                  /* [7] IP */
    dprim(d, 0x82, (const uint8_t *)"localhost", 9);
    dprim(d, 0x82, (const uint8_t *)host, strlen(host));
    dwrap(d, 0x30, d->off - s);
}

static void d_extension(der_t *d, const uint8_t *oid, size_t oid_len,
                        int critical, const uint8_t *val, size_t val_len) {
    size_t s = d->off;
    dprim(d, 0x04, val, val_len);
    if (critical) { uint8_t t = 0xff; dprim(d, 0x01, &t, 1); }
    d_oid(d, oid, oid_len);
    dwrap(d, 0x30, d->off - s);
}

/* Construct extension `val` blobs in tiny scratch buffers because they
 * need their own DER-encoded value, then pass into d_extension. */
static void d_extensions(der_t *d, const char *host) {
    size_t s_outer = d->off;
    size_t s_seq   = d->off;

    /* basicConstraints: empty SEQUENCE => cA = FALSE (default). */
    {
        uint8_t bc[2] = { 0x30, 0x00 };
        d_extension(d, OID_EXT_BC, sizeof OID_EXT_BC, 1, bc, 2);
    }
    /* keyUsage: digitalSignature(bit 0) + keyEncipherment(bit 2) =
     * 1010 0000 with 5 unused bits => BIT STRING 03 02 05 A0. */
    {
        uint8_t ku[4] = { 0x03, 0x02, 0x05, 0xa0 };
        d_extension(d, OID_EXT_KU, sizeof OID_EXT_KU, 1, ku, sizeof ku);
    }
    /* EKU: SEQUENCE OF { serverAuth, clientAuth } */
    {
        uint8_t val[64];
        der_t td = { val, sizeof val, 0 };
        size_t s = td.off;
        d_oid(&td, OID_EKU_CLI, sizeof OID_EKU_CLI);
        d_oid(&td, OID_EKU_SRV, sizeof OID_EKU_SRV);
        dwrap(&td, 0x30, td.off - s);
        d_extension(d, OID_EXT_EKU, sizeof OID_EXT_EKU, 0, dptr(&td), td.off);
    }
    /* SAN */
    {
        uint8_t val[512];
        der_t td = { val, sizeof val, 0 };
        d_san_value(&td, host);
        d_extension(d, OID_EXT_SAN, sizeof OID_EXT_SAN, 0, dptr(&td), td.off);
    }

    dwrap(d, 0x30, d->off - s_seq);
    dwrap(d, 0xa3, d->off - s_outer);
}

static void d_tbs(der_t *d, const char *cn, const char *host,
                  const uint8_t pk[32], const uint8_t serial[16],
                  time_t now, time_t expiry)
{
    size_t s = d->off;
    d_extensions(d, host);
    d_spki(d, pk);
    d_name_cn(d, cn);
    d_validity(d, now, expiry);
    d_name_cn(d, cn);
    d_algid_ed25519(d);
    d_integer_nonneg(d, serial, 16);
    {
        size_t vs = d->off;
        d_integer_u8(d, 2);
        dwrap(d, 0xa0, d->off - vs);
    }
    dwrap(d, 0x30, d->off - s);
}

/* Build full Certificate. Writes DER to the front of out_buf. */
static void build_cert(uint8_t *out_buf, size_t out_cap, size_t *out_len,
                       const char *cn, const char *host,
                       const uint8_t seed[32], const uint8_t pk[32])
{
    uint8_t tbs_buf[4096];
    der_t td = { tbs_buf, sizeof tbs_buf, 0 };
    uint8_t serial[16]; must_random(serial, 16);
    serial[0] &= 0x7f;
    time_t now = time(NULL);
    time_t expiry = now + (time_t)10 * 365 * 24 * 3600;
    d_tbs(&td, cn, host, pk, serial, now, expiry);
    size_t tbs_len = td.off;
    const uint8_t *tbs = dptr(&td);

    uint8_t sig[64];
    ed25519_sign(sig, tbs, tbs_len, seed, pk);

    der_t cd = { out_buf, out_cap, 0 };
    /* BIT STRING wrap of sig (65 bytes content: 0x00 unused-bits + 64 sig). */
    dpush(&cd, sig, 64);
    uint8_t z = 0; dpush(&cd, &z, 1);
    dwrap(&cd, 0x03, 65);
    d_algid_ed25519(&cd);
    /* Copy TBS verbatim (it's already DER) — must NOT re-wrap. */
    dpush(&cd, tbs, tbs_len);
    /* Outer Certificate SEQUENCE wraps everything we just pushed. */
    dwrap(&cd, 0x30, cd.off);

    *out_len = cd.off;
    memmove(out_buf, dptr(&cd), cd.off);
}

static void build_pkcs8_ed25519(uint8_t out[48], const uint8_t seed[32]) {
    static const uint8_t prefix[16] = {
        0x30, 0x2e,
        0x02, 0x01, 0x00,
        0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70,
        0x04, 0x22, 0x04, 0x20,
    };
    memcpy(out, prefix, 16);
    memcpy(out + 16, seed, 32);
}

static size_t build_spki_der(uint8_t out[44], const uint8_t pk[32]) {
    static const uint8_t hdr[12] = {
        0x30, 0x2a,
        0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70,
        0x03, 0x21, 0x00,
    };
    memcpy(out, hdr, 12);
    memcpy(out + 12, pk, 32);
    return 44;
}

/* ----- PEM ----- */

static const char B64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void pem_write(FILE *f, const char *label, const uint8_t *der, size_t n) {
    fprintf(f, "-----BEGIN %s-----\n", label);
    size_t i = 0, col = 0;
    while (i < n) {
        uint32_t v = (uint32_t)der[i] << 16;
        size_t pad = 0;
        if (i + 1 < n) v |= (uint32_t)der[i+1] << 8; else pad++;
        if (i + 2 < n) v |= (uint32_t)der[i+2];      else pad++;
        char c[4] = {
            B64[(v >> 18) & 63],
            B64[(v >> 12) & 63],
            pad > 1 ? '=' : B64[(v >> 6) & 63],
            pad > 0 ? '=' : B64[v & 63],
        };
        fwrite(c, 1, 4, f);
        col += 4;
        if (col >= 64) { fputc('\n', f); col = 0; }
        i += 3;
    }
    if (col) fputc('\n', f);
    fprintf(f, "-----END %s-----\n", label);
}

static int mkdirs(const char *path, mode_t mode) {
    char tmp[1024]; snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, mode); *p = '/'; }
    }
    mkdir(tmp, mode);
    return 0;
}

static int write_pair(const char *out_dir, const char *prefix,
                      const char *cn, const char *host,
                      uint8_t spki_out[44])
{
    uint8_t seed[32]; must_random(seed, 32);
    uint8_t pk[32];   ed25519_pubkey_from_seed(pk, seed);

    uint8_t cert_der[4096]; size_t cert_len;
    build_cert(cert_der, sizeof cert_der, &cert_len, cn, host, seed, pk);

    uint8_t pkcs8[48];
    build_pkcs8_ed25519(pkcs8, seed);

    char path[1024];
    snprintf(path, sizeof path, "%s/%s.crt", out_dir, prefix);
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); return -1; }
    pem_write(f, "CERTIFICATE", cert_der, cert_len);
    fclose(f); chmod(path, 0644);

    snprintf(path, sizeof path, "%s/%s.key", out_dir, prefix);
    int kfd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (kfd < 0) { perror(path); return -1; }
    f = fdopen(kfd, "w");
    pem_write(f, "PRIVATE KEY", pkcs8, sizeof pkcs8);
    fclose(f);

    if (spki_out) build_spki_der(spki_out, pk);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr,
            "usage: picocert <capsule-name> <hostname> <out_dir>\n"
            "  emits server.{crt,key} (CN=<hostname>),\n"
            "         internal.{crt,key} (CN=<name>.internal),\n"
            "         internal.spki (SHA-256 of internal SPKI DER, hex).\n");
        return 2;
    }
    const char *name = argv[1], *host = argv[2], *out = argv[3];

    mkdirs(out, 0750);

    if (write_pair(out, "server", host, host, NULL) != 0) return 1;

    uint8_t spki_der[44];
    char internal_cn[256];
    snprintf(internal_cn, sizeof internal_cn, "%s.internal", name);
    if (write_pair(out, "internal", internal_cn, host, spki_der) != 0) return 1;

    uint8_t pin[32]; sha256(spki_der, 44, pin);
    char path[1024]; snprintf(path, sizeof path, "%s/internal.spki", out);
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); return 1; }
    for (int i = 0; i < 32; i++) fprintf(f, "%02x", pin[i]);
    fputc('\n', f);
    fclose(f);

    char spki_hex[65];
    for (int i = 0; i < 32; i++) snprintf(spki_hex + i*2, 3, "%02x", pin[i]);
    spki_hex[64] = 0;

    printf("capsule=%s host=%s out=%s spki=%s\n", name, host, out, spki_hex);
    return 0;
}
