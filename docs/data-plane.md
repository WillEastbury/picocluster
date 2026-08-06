# picoweb data plane — control-plane-fenced replication

This document describes the `picoweb-data-plane` phase: how a clustered
picoweb capsule's **data volume** is replicated across nodes under a
control-plane-assigned primary/follower topology, with a **mandatory
control-plane fence** so a partitioned former primary cannot keep
accepting writes.

It builds directly on the control-plane replication described in
[`control-replication.md`](control-replication.md): picowald is the sole
state-machine owner, and every authoritative decision here is a card
committed through that Raft log.

Scope: **whole-volume** primary/followers only. There is deliberately no
HRW sharding or per-key rebalance — one picoweb capsule = one data group
= one write primary + N read followers.

## Pieces

```
              picohost (each node)                      picowald (each node)
   ┌───────────────────────────────────┐        ┌──────────────────────────────┐
   │ datagroup reconciler (leader only) │  put   │ state API  ── raft ── state.db│
   │   placement ∩ gossip-alive         │───────▶│  PICO_PACK_DATAGROUPS card    │
   │   pick primary = leader, followers │        │                               │
   │ supervisor: launch picoweb         │  get   │ fence socket:                 │
   │   primary  → writable + fence flags │◀───────│  check-data-fence(group,      │
   │   follower → --picowal-replica-of  │        │    epoch, node)               │
   └───────────────┬───────────────────┘        └───────────────▲──────────────┘
                   │ fork/exec                                   │ per-write
                   ▼                                             │ (leased)
             picoweb capsule ── picowal_db writes ──────────────┘
             (primary: fenced;  follower: read-only replica)
```

- **Data-group assignment card** (`picowald/include/datagroup.h`,
  `PICO_PACK_DATAGROUPS = 4`): versioned TLV card identifying the group
  (== capsule name), `epoch`, primary node id + address + port, the
  replication feed prefix, and the follower set. Contains **no secret**.
- **Reconciler** (`picohost/src/datagroup_reconcile.c`): converges those
  cards; runs only on the quorum-backed leader.
- **Supervisor** (`picohost/src/supervisor.c`): launches picoweb per the
  committed assignment.
- **Fence** (`picowald/src/fence_api.c` + `picoweb/src/picowal_fence.c`):
  the mandatory per-write authorization.
- **Proxy** (`picoproxy/src/main.c`): points all traffic at the current
  primary.

## The data-group assignment card

One card per clustered picoweb capsule, keyed by
`datagroup_card_id(group)` (same FNV-1a-into-22-bits derivation as the
capsule card, so the group name is the capsule name). Fields:

| field           | meaning                                             |
|-----------------|-----------------------------------------------------|
| `epoch`         | monotonic; **bumped whenever the primary changes**  |
| `primary_node`  | node id of the current write primary                |
| `primary_host`  | numeric address of the primary (for follower pulls) |
| `primary_port`  | picoweb listener/replication port                   |
| `repl_prefix`   | replication feed path, e.g. `/repl/`                |
| `followers[]`   | remaining live placed nodes (node id + address)     |

CRUD/status is read-only over the control API (`GET /datagroups`,
`GET /datagroups/<name>`) and `picoctl datagroups ls|get` — the
reconciler owns writes.

## Reconciler — how the topology is chosen

The reconciler runs one background thread on every node but **acts only
when the local picowald is the current Raft leader with quorum**
(checked via the cluster link). On each tick, for each **enabled,
picoweb-kind capsule that has a volume and ≥1 placement target**:

1. Compute the candidate set = placement targets **∩ gossip-alive**
   members whose address fits the card. Gossip-dead nodes are never
   assigned.
2. Choose the primary deterministically:
   - keep the current committed primary if it is still alive **and still
     the leader** (avoid churn);
   - else the leader's own node, if it is a live placement target;
   - else the lexicographically smallest live placement target.
3. Followers = the remaining live placed nodes.
4. Bump `epoch` iff the primary node changed.
5. Commit the card through the state API (i.e. through Raft) only when it
   differs from what is committed.

Orphan assignments (capsule gone / not picoweb / disabled / no volume /
no placement) are deleted.

**Quorum loss freezes everything:** a node that is not the quorum-backed
leader does nothing, so the last committed assignments stand and no new
primary is issued.

### Why the primary is co-located with the leader

The fence (below) is answered **locally** by each node's picowald and
requires the asking node to *be* the current quorum-backed leader.
Therefore a writable primary must be that leader — otherwise it could
never prove itself and its writes would be refused. Co-locating the
primary with the leader keeps fencing **forwarding-free** (no cross-host
fence RPC) while remaining sound: a partitioned ex-primary is, by
definition, no longer the leader (or has lost quorum), so its local
fence fails closed. In the normal deployment (clustered picoweb volumes
placed on the control nodes) the leader is always a valid primary; the
lexicographic fallback only applies to a misconfiguration where the
leader is not a placement target, and yields reads/replication without a
writable primary until leadership moves onto a placed node.

## Supervisor — launching picoweb correctly

The capsule card gains an explicit **runtime `kind`** (TLV, default
`generic` so every existing card is unchanged):

- **generic** — historical contract, unchanged:
  `exec --www <dir> --port <proto:port:host> …`
- **picoweb** — picoweb's real CLI: positional `PORT WWWROOT`, then:
  - **standalone** (no placement): `--picowal-device=<vol> --picowal-format`
    (writable, unfenced — existing single-node behavior);
  - **primary** (assignment names this node): additionally
    `--picowal-repl --picowal-repl-prefix=… --picowal-cluster
    --picowal-fence-sock=… --picowal-fence-group=… --picowal-fence-epoch=…
    --picowal-fence-node=…`;
  - **follower**: `--picowal-cluster
    --picowal-replica-of=http://<primary_host>:<port><prefix>`;
  - **unassigned** clustered node: not launched (waits for an assignment).

Topology/epoch changes are folded into the supervisor's per-slot change
hash, so a new epoch or a role change triggers a **graceful restart**
with fresh arguments.

Two supporting mechanisms:

- **Per-node volumes.** A shared card names one volume path; the
  supervisor expands a `%NODE%` token in it to the node id, so every node
  keeps its **own local replica** directory.
- **Per-node bind address.** The supervisor sets `PICOWEB_LISTEN_ADDR`
  to the node's own placement address (when numeric), so a primary and
  followers can share one port on distinct per-node addresses of one
  host, and followers reach the primary at its advertised address.

## Secrets

The picowal replication token is read by picohost from a **0600 file**
(`--repl-token-file`) and passed to picoweb via the inherited
`PICOWAL_WRITE_TOKEN` env — **never on argv or in logs**. The data-group
card carries no secret.

## The fence — mandatory per-write authorization

Every picowal mutation on a clustered primary must be authorized by the
local control plane before it touches the log. This is the whole point
of the phase.

- **picoweb side** (`picowal_fence.c`): a tiny fixed-frame Unix-socket
  client (no third-party deps). `picowal_db`'s three mutation entry
  points (`put`/`delete`/`txn_begin`) call it **before** appending; a
  denial fails closed (`errno=EROFS`, surfaced as HTTP 503). A bounded,
  **monotonic** lease (≤ 500 ms, never > 1 s) caches an authorization so
  the hot path does not pay a socket round-trip per write. The lease is
  only ever granted by the quorum-backed leader and expires on
  `CLOCK_MONOTONIC` — there is no wall-clock signed-lease guessing.
- **picowald side** (`fence_api.c`, `check-data-fence(group, epoch,
  node)`): returns success **only** when, checked together:
  1. clustering is enabled, and
  2. this picowald is the current Raft leader **with current majority
     contact** (its lease — `picoraft_is_quorum_leader()`), and
  3. the caller-supplied node id equals this node's id (the caller is
     genuinely co-located; the socket is already local), and
  4. the committed data-group assignment for `group` exists, its `epoch`
     equals the requested epoch, and its `primary_node` is this node.

  Anything else is a fail-closed status (`NOT_LEADER`, `NO_QUORUM`,
  `NO_ASSIGN`, `EPOCH_STALE`, `NOT_PRIMARY`, `DISABLED`). The check reads
  Raft state + the committed (majority-applied) assignment at answer
  time — **never gossip or a local file.**

The fence socket is created world-connectable (0666) inside a
world-traversable directory: the answer leaks nothing (it only ever says
"yes" on the node that genuinely is the quorum-backed leader *and* the
committed primary, which a caller cannot forge), and a capsule runs under
its own dedicated uid that is not in picowald's group.

### picoweb refuses unfenced clustered writes

`--picowal-cluster` marks a volume as control-plane-managed:

- **autonomous gossip promotion is rejected** (`--picowal-followers` /
  `--picowal-node-id`) — the control plane is the *only* primary
  selector; picoweb's own gossip election is never configured;
- **writable startup requires the fence** (all of `--picowal-fence-sock`
  / `-group` / `-epoch` / `-node`), else picoweb refuses to start —
  it will not accept clustered writes without a control-plane fence.

When these flags are **absent**, picoweb behaves exactly as before
(standalone, optional gossip), so existing deployments are unaffected.

## Routing

`picoproxy` reads the committed assignment and points **all** traffic for
a clustered picoweb capsule at the current primary (127.0.0.1 when the
primary is local). Follower instances are read-only, so routing reads to
them is unsafe in general; the phase therefore routes everything to the
primary and lets the next refresh follow a primary change. Writes always
land on the fenced primary; a follower that receives a stray write
answers 503.

## Failure story (exercised by `tests/e2e_datagroup.sh`)

| Situation                              | Behaviour                                                                 |
|----------------------------------------|--------------------------------------------------------------------------|
| Steady state                           | primary = leader; writes committed + fenced; followers replicate reads.  |
| Write on a follower                    | 503 (read-only replica).                                                 |
| Stale/wrong-epoch fence request        | `EPOCH_STALE` — refused.                                                 |
| Fence request naming a non-primary     | `NOT_PRIMARY` — refused.                                                 |
| Fence request on a follower's socket   | `NOT_LEADER` — refused.                                                  |
| Primary/leader dies                    | new leader elected → reconciler assigns new primary, **epoch bumped** → writes continue on the new primary and replicate. |
| Old primary restarts                   | rejoins as a **fenced, read-only follower**, catches up; its local fence fails closed. |
| Quorum loss                            | assignments frozen; the lone survivor's fence fails closed → writes 503, committed reads still served. |
