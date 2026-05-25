/*
 * control.h — picokube Unix-socket control plane.
 *
 * Very small HTTP/1.0-like surface (no chunked, no keep-alive) over
 * AF_UNIX so picoctl and other local callers can drive the cluster
 * without any TLS / auth — the socket's filesystem permissions are
 * the access boundary.
 *
 * Endpoints (v1 skeleton):
 *   GET  /healthz                       -> 200 "ok\n"
 *   GET  /version                       -> 200 JSON
 *   GET  /capsules                      -> 200 JSON array of names
 *   GET  /capsules/<name>               -> 200 JSON or 404
 *   PUT  /capsules/<name>  (body=card)  -> 201/200, body=card
 *   DELETE /capsules/<name>             -> 204 or 404
 *
 * The PUT body is the wire-format capsule_t blob (see capsule.h),
 * NOT JSON — keeps the daemon parser tiny and matches what picoctl
 * already serialises with the same encoder.
 */
#ifndef PICOKUBE_CONTROL_H
#define PICOKUBE_CONTROL_H

#include <stdint.h>

struct picowal;

/* Start the control plane on the given Unix socket path. The socket
 * is recreated (existing file unlinked) and chmod'd to 0660. Returns
 * 0 on success, -1 on bind/listen failure. */
int  picokube_control_start(struct picowal *h, const char *sock_path);
void picokube_control_stop(void);

#endif
