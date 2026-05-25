#ifndef PICOPROXY_TLS_OFFLOAD_H
#define PICOPROXY_TLS_OFFLOAD_H

/* picoproxy TLS offload — see tls_offload.c for the full contract. */

int tls_offload_init(const char *certs_dir);
int tls_offload_handle(int client_fd, int upstream_fd, const char *sni);

#endif
