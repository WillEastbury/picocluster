# picocluster

> A tiny, Kubernetes-shaped single-node cluster for Linux. No heavyweight
> containers, no YAML, no third-party runtime dependencies. Just processes, UIDs,
> and a write-ahead log.

picocluster runs HTTP/HTTPS and generic TCP/UDP workloads ("capsules") on one Linux host
behind a single proxy layer. Each capsule is an isolated
Linux process running as its own numeric UID — not a container — with
optional persistent storage backed by a single-file write-ahead log.

The whole stack is built in plain C against the
[picoweb / metalserver](https://github.com/WillEastbury/picoweb) tree.
No OpenSSL. No mbedTLS. No libuv. No Docker. No runc. No containerd.
No etcd. Everything links statically.

---

## Components

| Binary        | Role                                                                    |
|---------------|-------------------------------------------------------------------------|
| `picowald`    | UDP write-ahead-log daemon (cards & packs), backed by one host file. Also ships as `libpicowal.a`. |
| `picoproxy`   | SNI/Host-aware HTTP/TLS forwarder, generic TCP/UDP edge proxy, and loopback-only control bridge, with optional TLS 1.3 offload using `libpwtls.a`. |
| `picohost`    | Root supervisor + HTTP control plane on a Unix socket. Spawns capsules, watches their PIDs. |
| `picopod`     | Tiny store-only ZIP rootfs runner for scratch-style capsules (`unshare` + `pivot_root` + `execve`), built from the sibling [`../picopod`](https://github.com/WillEastbury/picopod) repo. |
| `picoctl`     | Command-line client for the control plane (apply / get / delete / logs). |
| `picocert`    | Pure-C Ed25519 X.509 generator. Produces `server.crt` + PKCS#8 v1 `server.key` + `internal.spki` for pinning. |
| `libpicowal.a`| In-process picowal client/server for embedding.                        |
| `libpwtls.a`  | metalserver's TLS 1.3 engine + crypto, built as a static library for `picoproxy`. |

---

## What a capsule is

A **capsule** is one HTTP workload on the node. It is **not** a container.
It is:

- one dedicated Linux numeric UID, allocated from a reserved range
  (`/etc/passwd` is never mutated),
- one [picoweb](https://github.com/WillEastbury/picoweb) process running
  as that UID,
- a per-capsule `wwwroot/` directory,
- an optional file-as-volume backed by `libpicowal.a`,
- optional per-capsule TLS material under `/var/lib/picocluster/<name>/tls/`,
- `setrlimit` / `PR_SET_NO_NEW_PRIVS` / `setresuid` / own process-group
  hardening applied before `execve`.

By default there are no namespaces, no cgroups, no overlay filesystems,
and no image registry. A capsule is exactly what `ps` shows: a process
tree owned by a UID.

If you need a scratch-style root filesystem, `picopod` is the narrow
exception: it runs one process from a prebuilt store-only ZIP bundle in
user/pid/mount/uts/ipc namespaces. There is still no OCI image model,
registry, layered filesystem, Containerfile build, or external runtime.

---

## Capsule definitions are cards (not YAML)

picocluster stores capsule definitions as **cards in a deck inside
picowald**. The cluster is self-hosting — it persists its own desired
state in its own database.

```
deck:    capsules
card:    <capsule-name>
fields:  image, listen_port, picowal_volume, env, replicas, ...
```

`picoctl apply` writes cards into picowald. `picohost` watches the deck
and reconciles processes to match. Card size matches the host filesystem
sector size by default (typically 4 KiB on Linux ext4/xfs) so each
record is a single sector write — atomic and crash-safe.

---

## Swarmhost-style capsule metadata

Capsule cards remain the source of truth, but they can now carry a small
Swarmhost-style manifest tail for resource hints, lifecycle hooks, and
non-HTTP ingress. Existing v1 cards continue to decode because the new
fields are appended as optional extensions.

```sh
bin/picoctl --sock /run/picohost.sock capsules apply alpha \
  --uid 12000 --gid 12000 \
  --www /srv/alpha/www \
  --exec /srv/alpha/bin/alpha \
  --memory-bytes 268435456 \
  --cpu-millis 500 \
  --storage-bytes 1073741824 \
  --needs "gpu,2.5gbe" \
  --quiesce-hook /srv/alpha/bin/quiesce \
  --resume-hook /srv/alpha/bin/resume \
  --port http:18080:alpha.example.com \
  --port tcp:15432:127.0.0.1:5432 \
  --port udp:19000:127.0.0.1:9000
```

`memory_bytes` is enforced with `RLIMIT_AS` when the capsule is spawned.
`cpu_millis`, `storage_bytes`, `needs`, `quiesce_hook`, and `resume_hook`
are recorded in the card and exported to the process environment for
placement/failover tooling; they are intentionally metadata in this slice.

For TCP/UDP listeners, the grammar is `proto:target_port:bind_host:bind_port`.
The proxy listens on `bind_host:bind_port` and forwards to the capsule's
loopback `target_port`.

---

## picopod zip-rootfs capsules

`picopod` is the pico-style subset of podman/runc that picocluster
actually needs: unpack a **store-only ZIP** into a rootfs directory and
run one absolute executable from that rootfs. The bundle is already built;
there is no build stage, no image pull, no layers, and no OCI metadata.

The implementation lives in its own repo:
[`WillEastbury/picopod`](https://github.com/WillEastbury/picopod).
Keep it checked out next to picocluster as `../picopod`; the top-level
picocluster `Makefile` builds that sibling into `bin/picopod`.

```sh
# Create a store-only zip (compression is intentionally unsupported).
(cd rootfs && zip -0 -r ../app.zip .)

bin/picoctl --sock /run/picohost.sock capsules apply worker \
  --uid 12000 --gid 12000 \
  --www / \
  --exec /app/worker \
  --bundle /srv/bundles/worker.zip \
  --rootfs /var/lib/picocluster/rootfs/worker \
  --port http:18080:worker.example.com
```

On reconcile, `picohost` calls `picopod unpack --zip ... --rootfs ...`
if the rootfs is not already marked as current for that bundle, then
spawns `picopod run --rootfs ... -- /app/worker ...`. `picopod run`
fails closed if user, pid, mount, uts or ipc namespaces are unavailable.

Current v1 limitations:

- ZIP entries must be **stored** (`zip -0`), not deflated. This avoids a
  bundled inflate implementation and keeps runtime dependencies at zero.
- Updating an already-populated rootfs with a different bundle fails
  safely; remove or rotate the rootfs directory first.
- No network namespace: the process listens on loopback and `picoproxy`
  remains the ingress layer.
- No `/dev` population beyond inherited stdio; scratch binaries should be
  static and self-contained.

---

## Proxy-only external edge

`picoproxy` is the only component that needs to listen outside the host. In
addition to HTTP/TLS, it can expose raw TCP/UDP routes declared in capsule
cards:

```sh
bin/picoproxy --data /var/lib/picocluster/state.db \
  --http 80 \
  --tls-offload 443 --certs-dir /etc/picocluster/tls \
  --tcp 127.0.0.1:5432 \
  --udp 127.0.0.1:9000
```

> ⚠️ **UDP forwarding is single-flight per packet** in v1: the
> listener `socket()`s a fresh upstream socket per inbound datagram,
> waits up to 250 ms for one reply, then closes it. Concurrent UDP
> flows can interfere and replies are dropped if the upstream takes
> longer than 250 ms. Use it for tiny request/response protocols
> (DNS-style) only. A proper per-flow socket map is a planned
> follow-up.

The control plane can also be reached through the proxy, but the bridge is
loopback-only until an authenticated remote control scheme exists:

```sh
bin/picoproxy --data /var/lib/picocluster/state.db \
  --control 127.0.0.1:17070=/run/picohost.sock

bin/picoctl --url http://127.0.0.1:17070 capsules list
```

> ⚠️ **The control bridge has no authentication.** Any local
> process that can reach `127.0.0.1:17070` gets full capsule-control
> rights. Restrict access at the host firewall (or skip the bridge
> entirely and use `--sock` directly). `picoproxy` emits a warning
> log line at startup as a reminder.

---

## TLS offload

`picoproxy` can terminate TLS 1.3 at the edge using the in-tree
`libpwtls.a` engine. **Zero third-party crypto.** All primitives —
Ed25519, X25519, ChaCha20-Poly1305, AES-GCM, SHA-256 (with SHA-NI),
SHA-512, HKDF — come from metalserver's `userspace/crypto`.

```sh
# Mint an Ed25519 server cert for alpha.local
bin/picocert --host alpha.local --out /etc/picocluster/tls/alpha.local

# Start the proxy with TLS offload on :443
bin/picoproxy --tls-offload 443 --certs-dir /etc/picocluster/tls
```

### `--certs-dir` layout

One subdirectory per SNI host:

```
/etc/picocluster/tls/
├── alpha.local/
│   ├── server.crt
│   └── server.key
└── beta.local/
    ├── server.crt
    └── server.key
```

### Connection flow

1. Client TCP-connects to `picoproxy` on `:443`.
2. picoproxy peeks the ClientHello and extracts SNI.
3. SNI host is looked up in the routing table (cards in `picowald`).
4. Cert + Ed25519 key are loaded for the SNI host.
5. A pooled TLS engine drives the handshake to `PW_TLS_ST_APP`.
6. Plaintext is shuttled bidirectionally between the engine and the
   upstream capsule's listening socket.

Verified end-to-end against `openssl s_client` in
[`tests/e2e_offload.sh`](tests/e2e_offload.sh).

---

## Build

Linux only. Uses `epoll`, `SO_REUSEPORT`, `splice`, `setresuid`,
`PR_SET_NO_NEW_PRIVS`, `closefrom`. Tested on glibc and musl, kernel
≥ 5.10. Builds against a checkout of
[picoweb / metalserver](https://github.com/WillEastbury/picoweb) in a
sibling directory (`../metalserver`).

```sh
git clone https://github.com/WillEastbury/picoweb.git ../metalserver
git clone https://github.com/WillEastbury/picopod.git ../picopod
git clone https://github.com/WillEastbury/picocluster.git
cd picocluster
make             # builds bin/{picowald,picoproxy,picohost,picoctl,picocert,picopod}
                 # and lib/{libpicowal.a,libpwtls.a}
make test        # runs all six e2e suites
sudo make install PREFIX=/usr/local
```

The top-level `Makefile` recurses into each component, builds
`lib/libpwtls.a` from the metalserver TLS + crypto sources, and then
builds the `picoweb` capsule binary from `../metalserver` with the
`api_picowal` hook enabled.

---

## Quick start

```sh
# 1. Bring up the WAL and the supervisor
sudo bin/picowald  --state /var/lib/picocluster/state.db &
sudo bin/picohost  --picowald 127.0.0.1:7777 &

# 2. Mint a cert and start the public proxy
sudo bin/picocert  --host www.example.com --out /etc/picocluster/tls/www.example.com
sudo bin/picoproxy --tls-offload 443 --certs-dir /etc/picocluster/tls &

# 3. Define a capsule
bin/picoctl apply --name hello --listen 9001 --wwwroot /srv/hello/www

# 4. Visit https://www.example.com
```

---

## Testing

All six end-to-end suites run on a clean Linux host with no
external dependencies (other than `nc` and `openssl` as **test
clients**, never as runtime deps):

```sh
make test
```

| Test               | What it covers                                                   |
|--------------------|------------------------------------------------------------------|
| `e2e_artifact`     | Cards & packs round-trip through picowald.                       |
| `e2e_full`         | Full cluster bring-up, capsule lifecycle, HTTP traffic.          |
| `e2e_offload`      | Real TLS 1.3 handshake (`openssl s_client`) through `picoproxy`. |
| `e2e_picoctl`      | CLI ↔ control-plane round-trip.                                 |
| `e2e_proxy`        | SNI routing without TLS offload (pass-through).                  |
| `e2e_supervisor`   | picohost spawns / restarts / reaps capsules.                     |

---

## Design principles

1. **No containers.** A capsule is a UID and a process.
2. **No YAML.** Desired state is cards in picowald.
3. **No third-party runtime deps.** No OpenSSL, no libuv, no etcd.
4. **No image registry.** Capsules are binaries on the host filesystem.
5. **Self-hosting.** picocluster's own config lives in picowald.
6. **Crash-safe by default.** Card size = FS sector size = atomic write.
7. **One static binary per role.** Easy to read, easy to ship.
8. **Linux only.** It uses the good Linux syscalls without apology.

---

## Status

Working end-to-end. All six e2e suites pass. TLS 1.3 offload uses
metalserver's pure-C engine with Ed25519 server certs. See
[`docs/`](docs/) for deeper write-ups.

---

## License

MIT.

---

## Related

- [picoweb / metalserver](https://github.com/WillEastbury/picoweb) —
  the HTTP server, TLS engine, and crypto primitives picocluster
  builds on.
