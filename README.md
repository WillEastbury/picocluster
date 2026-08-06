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
| `picowald`    | UDP write-ahead-log daemon (cards & packs), backed by one host file. The **sole owner and writer** of `state.db`; also exposes a Unix-domain state API (`--sock`, default `/run/picocluster/state.sock`) so no other process ever opens the file. Also ships as `libpicowal.a`. |
| `picoproxy`   | SNI/Host-aware HTTP/TLS forwarder, generic TCP/UDP edge proxy, and loopback-only control bridge, with optional TLS 1.3 offload using `libpwtls.a`. Reads capsule/placement cards through picowald's state API (`--state-sock`), never `state.db` directly. |
| `picohost`    | Root supervisor + HTTP control plane on a Unix socket. Spawns capsules, watches their PIDs. Reads/writes capsule and placement cards through picowald's state API (`--state-sock`), never `state.db` directly. |
| `picopod`     | Tiny store-only ZIP rootfs runner for scratch-style capsules (`unshare` + `pivot_root` + `execve`), built from the sibling [`../picopod`](https://github.com/WillEastbury/picopod) repo. |
| `picoctl`     | Command-line client for the control plane (apply / get / delete / logs), always going through picohost's control socket. |
| `picocert`    | Pure-C Ed25519 X.509 generator. Produces `server.crt` + PKCS#8 v1 `server.key` + `internal.spki` for pinning. |
| `libpicowal.a`| In-process picowal server (used only by `picowald`) plus `picowal_client_*`, the reusable Unix-domain state API client linked by `picohost` and `picoproxy`. |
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

## picowald is the sole owner of cluster state

`picowald` is the only process that ever opens `state.db`. `picohost`
and `picoproxy` reach capsule and placement cards exclusively through
picowald's Unix-domain state API — a small fixed-header binary
protocol (get / put / delete / list, bounds-checked pack/card ranges
and body sizes) over a socket at `--sock` (default
`/run/picocluster/state.sock`, mode `0660`). Neither `picohost` nor
`picoproxy` links against the file directly; both use the
`picowal_client_*` functions in `libpicowal.a`.

```sh
bin/picowald  --data /var/lib/picocluster/state.db \
              --sock /run/picocluster/state.sock &

bin/picohost  --state-sock /run/picocluster/state.sock \
              --sock /run/picocluster/api.sock &

bin/picoproxy --state-sock /run/picocluster/state.sock \
              --http 80 &
```

`--data` still exists on `picohost` and `picoproxy` as a deprecated
alias — it no longer opens a file, and is used only to derive this
host's persisted node identity (`<path>.node-id`) when `--node-id` is
not given. `picoctl` is unaffected: it has only ever talked to
`picohost`'s control socket.

---

## Node identity and placement

`picohost` and `picoproxy` share a durable node identity stored beside the
`--data` path as `<path>.node-id`. Pass `--node-id ID` to override it for
tests or explicitly provisioned hosts.

Capsule placement is stored separately from the capsule definition:

```sh
bin/picoctl --sock /run/picocluster/api.sock placements apply alpha \
  --target node-a=10.0.0.11 \
  --target node-b=10.0.0.12
```

A missing placement card preserves the original single-node behavior. Once
a placement exists, `picohost` runs the capsule only when its node id is
listed. `picoproxy` prefers a local target and otherwise connects to the
advertised remote host. An empty placement leaves the capsule unscheduled.

```sh
bin/picoctl placements ls
bin/picoctl placements get alpha
bin/picoctl placements rm alpha
```

Placement is the first cluster-control primitive. Membership discovery and
bootstrap-record ownership healing are handled by the membership-gossip
feature described below. Control-plane state (capsule and placement cards)
is safely **replicated** across nodes with a single fenced writer — see
"Control-plane replication" below.

---

## Optional node DNS registration

`picohost` can reconcile its node record through picodns's authenticated
external API:

```sh
sudo install -m 0600 /run/secrets/picosts-access-token \
  /etc/picocluster/picosts.token

sudo bin/picohost \
  --state-sock /run/picocluster/state.sock \
  --sock /run/picocluster/api.sock \
  --dns-api http://10.0.0.53:8053 \
  --dns-name node-a.cluster.internal \
  --dns-address 10.0.0.11 \
  --dns-bearer-file /etc/picocluster/picosts.token
```

The bearer token must identify a picoSTS principal with the
`dns.records.write` permission. The file must be a regular file owned by the
picohost user with no group/other permissions. It is re-read before every
registration, allowing an external picoSTS token refresher to rotate it.

Registration is disabled unless `--dns-api` is configured. When enabled,
picohost registers after its supervisor and control socket are ready,
periodically re-posts the owner-idempotent record to survive picodns restarts,
and best-effort deletes it during graceful shutdown. DNS or picoSTS outages do
not stop capsule supervision.

The API URL must use a numeric IPv4 address or bracketed IPv6 address. This
keeps registration and shutdown independent of DNS resolution and bounds each
network attempt to two seconds.

Equivalent environment variables are `PICODNS_API_URL`, `PICODNS_NAME`,
`PICODNS_ADDRESS`, `PICOSTS_BEARER_FILE`, and
`PICODNS_REFRESH_SECONDS`.

The current picoSTS reference implementation does not yet implement an OAuth
`client_credentials` grant. Picohost therefore consumes only an already-issued
service-principal bearer token; it does not accept or transmit long-lived
client secrets.

Both picodns registration and the current picoSTS integration use plaintext
HTTP. Keep them on loopback or a trusted service network until transport
protection is added.

---

## Cluster bootstrap: membership gossip

Beyond registering its own node record, `picohost` can discover and track
the rest of the cluster automatically: the first node to boot becomes the
cluster's DNS bootstrap point, later nodes find it through picodns, and
membership after that is maintained by a small authenticated UDP gossip
protocol. The whole feature is **disabled by default** and only turns on
when every one of the following is present (in addition to `--dns-api` and
`--dns-bearer-file` above):

```sh
sudo bin/picohost \
  --state-sock /run/picocluster/state.sock \
  --sock /run/picocluster/api.sock \
  --dns-api http://10.0.0.53:8053 \
  --dns-bearer-file /etc/picocluster/picosts.token \
  --cluster-domain cluster.internal \
  --cluster-dns-resolver 10.0.0.53 \
  --cluster-dns-resolver-port 53 \
  --cluster-gossip-address 10.0.0.11 \
  --cluster-gossip-port 7946 \
  --cluster-gossip-key-file /etc/picocluster/gossip.key
```

Equivalent environment variables: `PICOCLUSTER_DOMAIN`,
`PICOCLUSTER_DNS_RESOLVER`, `PICOCLUSTER_DNS_RESOLVER_PORT`,
`PICOCLUSTER_GOSSIP_ADDRESS`, `PICOCLUSTER_GOSSIP_PORT`,
`PICOCLUSTER_GOSSIP_KEY_FILE`. `--cluster-gossip-key-file` must point at a
0600 regular file owned by the picohost user — its raw bytes are the shared
HMAC-SHA256 key every gossip packet is authenticated with. Any partial
subset of these flags leaves the feature off (with a diagnostic on stderr)
and picohost behaves exactly as if none of this section existed.

**How it comes up**, once control and supervision are ready:

1. picohost registers its own unique record, `<node-id>.<cluster-domain>`,
   through picodns — reusing the same registration worker as standalone
   `--dns-name` above, defaulting its address to `--cluster-gossip-address`
   unless `--dns-address` is given explicitly.
2. It queries the stable bootstrap record, `bootstrap.<cluster-domain>`,
   directly against `--cluster-dns-resolver` over UDP (picodns's HTTP API
   has no GET for a record, and the system resolver is never used or
   trusted here) — bounded to one query per record type, ~2s each.
3. If the bootstrap record doesn't exist, picohost registers it pointing
   at itself (it is the first node). If picodns reports a conflict because
   another node just won the race, picohost re-queries once more and uses
   the winner's address as its gossip seed. If the record already existed,
   its address becomes the seed.
4. picohost starts its gossip worker (UDP, `--cluster-gossip-port`,
   default 7946), announcing itself to the seed (if any) and exchanging a
   small bounded "digest" of known members with a handful of peers every
   second so discovery propagates past the single seed. Every gossip
   packet carries the cluster identity, sender, its address/port,
   incarnation and per-sender sequence, and last-seen age, and is rejected
   outright if it is malformed, claims a different cluster, is stale or
   replayed, or fails HMAC-SHA256 verification against the shared key (see
   `pwtls`'s in-tree `hmac_sha256()` / metalserver's SHA-256 — no
   third-party crypto). Peers age from alive to suspect (5s of silence) to
   dead (12s), are never persisted to picowald, and are bounded to 64
   tracked peers / one fixed-size packet.
5. Among currently-alive members, the node with the lexicographically
   smallest node id is the deterministic bootstrap owner and periodically
   reconciles `bootstrap.<cluster-domain>` to its own address. When the
   original first node dies, the next-smallest surviving node takes over
   the pointer automatically — no manual failover step.

`GET /nodes` on the control socket (and `picoctl nodes ls`) returns the
local gossip membership snapshot: node ids, addresses, gossip ports,
incarnation, age, alive/suspect/dead state, and the currently-believed
bootstrap owner. No secrets are ever included. When cluster bootstrap is
disabled, it reports `{"enabled":false,"nodes":[]}`.

See `tests/e2e_membership_gossip.sh` for a worked example: three
picohost/picowald pairs on loopback aliases against a mock picodns
HTTP+UDP service, converging through gossip and failing bootstrap
ownership over after the first node is killed.

---

## Control-plane replication

Gossip discovers peers and detects failures, but it is **not** authority:
it never decides who may write cluster state. That job belongs to a small
[Raft](https://raft.github.io/) subset built into `picowald`
(`picowald/src/raft.c`). When clustering is enabled every state-API
mutation is replicated to a majority of voters and only then applied, so
the cluster always has exactly **one fenced writer** and survives node and
leader failure without split-brain.

What it guarantees:

- **One writer.** Only a leader holding a current, majority-backed term
  accepts `PUT`/`DELETE`. A follower rejects writes with a leader hint
  (state-API status `NOT_LEADER`; the control plane returns HTTP `421`
  with `{"leader","leader_address","leader_port","term"}`). Reads always
  return committed/applied state, from any node.
- **Majority commit.** A write returns success only once a majority of the
  committed voter set has the log entry durably and it has been applied to
  `state.db`. Lose quorum and writes are refused (`NO_QUORUM` → HTTP `503`)
  while committed reads keep working (degraded, not wedged).
- **No stale-primary resurrection / no dual writers.** Terms and votes are
  `fdatasync`'d before any vote is answered, a candidate must be at least
  as up-to-date as its voters, and **pre-vote** stops a partitioned node
  from disrupting a healthy leader.
- **Durable, compactable log.** The applied flat keyed-slot `state.db` is
  *not* the consensus log. A separate ordered log plus metadata (term,
  `voted_for`, commit index, node/cluster ids) lives under
  `--cluster-dir` (default `<data>.raft/`). The uncommitted suffix is
  truncatable; snapshots + install-snapshot bound the log and let a late
  joiner catch up.
- **Safe self-configuration.** The first node bootstraps as the sole
  voter. Nodes discovered via gossip join as non-voting **learners**; once
  a learner has caught up the leader commits a **single** voter addition at
  a time. Voters are **never** removed automatically on a gossip timeout —
  the cluster stays degraded on quorum loss instead. (Operator-driven
  voter removal is intentionally left as future work rather than shipping
  an unsafe automatic shrink.)

Transport is authenticated (HMAC-SHA256 over fixed length-prefixed TCP
frames, reusing the same in-tree crypto gossip uses), numeric addresses
only, with bounded buffers and timeouts and a hard cap of 7 members. The
legacy Pico UDP-WAL path is **disabled while clustered** so it can never
mutate replicated cluster packs.

`picohost` is the seam between discovery and consensus: it advertises each
node's raft port in the otherwise-reserved gossip field, publishes the
discovered peer set (node id + address + raft port) to its co-located
`picowald` over a local control socket, and exposes leadership/term/quorum
via `GET /cluster` (and inside `GET /nodes`) — see `picoctl cluster
status`.

```sh
# Shared 0600 HMAC key (reused for gossip and replication auth).
install -m600 /dev/stdin /etc/picocluster/cluster.key <<<"a-long-random-secret"

# First node forms the cluster; picowald owns consensus, picohost owns
# discovery. Both agree on the local control socket and raft port.
bin/picowald --data /var/lib/picocluster/state.db \
             --sock  /run/picocluster/state.sock \
             --cluster --node-id node-a \
             --cluster-listen 10.0.0.11:7000 \
             --cluster-key-file /etc/picocluster/cluster.key \
             --cluster-sock /run/picocluster/cluster.sock \
             --cluster-bootstrap &

bin/picohost --state-sock /run/picocluster/state.sock \
             --sock /run/picocluster/api.sock --node-id node-a \
             --dns-api http://10.0.0.1:8080 --dns-bearer-file /etc/picocluster/token \
             --cluster-domain cluster.internal \
             --cluster-dns-resolver 10.0.0.1 \
             --cluster-gossip-address 10.0.0.11 \
             --cluster-gossip-key-file /etc/picocluster/cluster.key \
             --cluster-repl-port 7000 \
             --cluster-picowald-sock /run/picocluster/cluster.sock &

# Additional nodes are identical but WITHOUT --cluster-bootstrap; they join
# as learners and are promoted to voters once caught up.

bin/picoctl --sock /run/picocluster/api.sock cluster status
```

Omit `--cluster` on `picowald` and the daemon behaves exactly as before —
standalone, single-node, UDP-WAL enabled, writing straight to `state.db`.

See `tests/e2e_control_replication.sh` for a tracked-PID, three-node worked
example: bootstrap, learner catch-up and promotion, a majority-committed
placement visible on all nodes, leader failover with continued writes, a
restarted stale leader that is fenced and catches up, and quorum-loss write
rejection.

### Clustered picoweb data plane (control-plane-fenced replication)

A **picoweb-kind** capsule that has a volume and a placement is
automatically turned into a replicated data group by the control plane:
one **write primary** (co-located with the Raft leader) plus read-only
**followers**, with a **mandatory per-write fence** so a partitioned
former primary cannot keep accepting writes. The reconciler assigns the
primary/followers deterministically from the live placement targets,
bumps an epoch on every primary change, and freezes on quorum loss;
picowald answers a local `check-data-fence(group, epoch, node)` that
succeeds only for the quorum-backed leader that is also the committed
primary. Read-only status is available via `picoctl datagroups ls|get`.

```sh
bin/picoctl --sock /run/picocluster/api.sock capsules apply db \
  --kind picoweb --uid 12000 --gid 12000 \
  --www /srv/db/www --exec /usr/local/bin/picoweb \
  --volume /var/lib/picocluster/db/%NODE% \
  --port http:18080:db.example
bin/picoctl --sock /run/picocluster/api.sock placements apply db \
  --target node-a=10.0.0.11 --target node-b=10.0.0.12 --target node-c=10.0.0.13
bin/picoctl --sock /run/picocluster/api.sock datagroups get db
```

picohost needs `--repl-token-file` (a 0600 file with the picowal
replication token, injected into capsules via `PICOWAL_WRITE_TOKEN`,
never on argv) and passes picowald's `--fence-sock` to primaries. See
[`docs/data-plane.md`](docs/data-plane.md) for the full design and
`tests/e2e_datagroup.sh` for a three-node worked example (assignment,
replicated write/read, primary failover + epoch bump, a restarted old
primary fenced read-only + caught up, and quorum-loss write freeze).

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
bin/picoproxy --state-sock /run/picocluster/state.sock \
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
bin/picoproxy --state-sock /run/picocluster/state.sock \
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
[picoweb](https://github.com/WillEastbury/picoweb) in a sibling directory
(`../picoweb`). The component Makefiles also accept the historical
`../metalserver` checkout name.

```sh
git clone https://github.com/WillEastbury/picoweb.git ../picoweb
git clone https://github.com/WillEastbury/picopod.git ../picopod
git clone https://github.com/WillEastbury/picocluster.git
cd picocluster
make             # builds bin/{picowald,picoproxy,picohost,picoctl,picocert,picopod}
                 # and lib/{libpicowal.a,libpwtls.a}
make test        # runs each component's fast checks; see Testing below
                 # for the full shell-driven e2e suites
sudo make install PREFIX=/usr/local
```

The top-level `Makefile` recurses into each picocluster component and builds
`lib/libpwtls.a` from picoweb's TLS + crypto sources. Build the picoweb
capsule binary in the sibling checkout with `make -C ../picoweb`.

---

## Quick start

```sh
# 1. Bring up picowald — the sole owner/writer of cluster state
sudo bin/picowald \
  --data /var/lib/picocluster/state.db \
  --sock /run/picocluster/state.sock &

# 2. Bring up the supervisor and local control plane
sudo bin/picohost \
  --state-sock /run/picocluster/state.sock \
  --sock /run/picocluster/api.sock &

# 3. Mint a cert and start the public proxy
sudo bin/picocert  --host www.example.com --out /etc/picocluster/tls/www.example.com
sudo bin/picoproxy \
  --state-sock /run/picocluster/state.sock \
  --tls-offload 443 --certs-dir /etc/picocluster/tls &

# 4. Define a capsule
bin/picoctl --sock /run/picocluster/api.sock capsules apply hello \
  --uid 12000 --gid 12000 \
  --www /srv/hello/www --exec /usr/local/bin/picoweb \
  --port https-offload:9001:www.example.com

# 5. Assign it to this host (use the id printed by picohost at startup)
bin/picoctl --sock /run/picocluster/api.sock placements apply hello \
  --target <node-id>=127.0.0.1

# 6. Visit https://www.example.com
```

---

## Testing

`make test` builds and runs each component's own fast checks (picowald's
state API round-trip/malformed-request/missing-card coverage in
`tests/test_state_api.c`, picohost's `tests/test_placement.c`, and
picopod's own suite). The eight shell-driven end-to-end suites under
`tests/e2e_*.sh` exercise full daemon bring-up (using `nc` and `openssl`
only as **test clients**, never as runtime deps) and are run together
with:

```sh
scripts/run-all-e2e.sh
```

Each suite starts its own `picowald` instance and passes its state socket
to `picohost`/`picoproxy` with `--state-sock`.

| Test                    | What it covers                                                   |
|-------------------------|--------------------------------------------------------------------|
| `e2e_artifact`          | Cards & packs round-trip through picowald.                       |
| `e2e_control_replication` | Three-node raft: bootstrap, learner promotion, majority-committed writes visible cluster-wide, leader failover + continued writes, fenced stale leader, quorum-loss rejection. |
| `e2e_datagroup`         | Three-node clustered picoweb data plane: control-plane assignment, fenced primary + read-only followers, replicated write/read, primary failover + epoch bump, restarted old primary fenced/caught-up, quorum-loss write freeze, explicit fence rejections. |
| `e2e_dns_registration`  | picohost's picodns registration/refresh/deregistration lifecycle. |
| `e2e_full`              | Full cluster bring-up, capsule lifecycle, HTTP traffic, backup/restore. |
| `e2e_membership_gossip` | Three picohost/picowald pairs vs. a mock picodns HTTP+UDP service: bootstrap creation, DNS discovery, gossip convergence, and ownership failover. |
| `e2e_offload`           | Real TLS 1.3 handshake (`openssl s_client`) through `picoproxy`. |
| `e2e_picoctl`           | CLI ↔ control-plane round-trip, survives a picohost restart.      |
| `e2e_picopod`           | picopod zip-rootfs capsule deploy through picohost.               |
| `e2e_proxy`             | SNI routing without TLS offload (pass-through).                   |
| `e2e_supervisor`        | picohost spawns / restarts / reaps capsules, node placement.      |

`tests/test_state_api.c` additionally covers the state API directly:
client round-trips (get/put/delete/list, missing-card behaviour),
out-of-range pack/card and oversized-body rejection, and malformed raw
requests (bad magic/version/op, truncated header) — verifying the
daemon stays responsive afterwards. Run it standalone with
`make -C picowald test`.

`tests/test_gossip.c` covers the gossip wire protocol directly against a
real running gossip instance: a correctly-signed packet from a new peer is
accepted, while wrong-key, wrong-cluster, stale-timestamp, and truncated
packets are all rejected without upsetting the daemon. Run it standalone
with `make -C picohost test`.

`tests/e2e_control_replication.sh` exercises the full replication stack
over the real DNS-bootstrap + gossip + raft path (three tracked
picohost/picowald pairs on loopback aliases). It asserts single-writer
fencing, majority commit, leader election, snapshot/log durability across a
restart, and quorum-loss behaviour.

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

Working end-to-end. All e2e suites pass, including three-node control-plane
replication (`e2e_control_replication`). TLS 1.3 offload uses metalserver's
pure-C engine with Ed25519 server certs. See [`docs/`](docs/) for deeper
write-ups.

---

## License

MIT.

---

## Related

- [picoweb / metalserver](https://github.com/WillEastbury/picoweb) —
  the HTTP server, TLS engine, and crypto primitives picocluster
  builds on.
