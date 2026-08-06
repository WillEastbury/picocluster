# Control-plane replication (raft)

picowald is picocluster's sole state-machine owner. This document
describes how its **applied** state (the flat keyed-slot `state.db`
handled by `kv_file.c`) is safely replicated across nodes with exactly
one fenced writer, using a small [Raft](https://raft.github.io/) subset
in `picowald/src/raft.c`.

It is opt-in: without `--cluster`, picowald runs exactly as before
(standalone, single node, UDP-WAL enabled, writing straight to
`state.db`). Gossip (in picohost) does discovery and failure detection
only — it never confers write authority.

## Why not gossip-as-authority?

Gossip is eventually-consistent and has no notion of a committed
majority. Deriving "who may write" from gossip health invites
split-brain (two partitions each believing they own state) and stale
primaries. So authority lives in a replicated log with majority commit,
persisted terms/votes, and an up-to-date check — the standard Raft
safety argument.

## Layers

```
            state API (PUT/DELETE)                 reads (GET/LIST)
                     |                                    |
                     v                                    v
   +----------------------------------+        committed/applied
   |  raft: propose -> replicate ->   |   ---> state.db (kv_file.c)
   |  majority commit -> apply        |
   +----------------------------------+
        |            ^        ^
        v            |        |
   control log   meta file  snapshot     (all under --cluster-dir)
```

- **Applied state**: `state.db`. NOT the consensus log.
- **Control log** (`<dir>/log`): append-only records
  `[magic][index][term][type][pack][card][vlen][val][crc]`. The
  uncommitted suffix is truncatable; a torn tail is dropped on load.
- **Metadata** (`<dir>/meta`): two 256-byte slots written alternately
  (torn-write safe) carrying `currentTerm`, `voted_for`, `commit_index`,
  snapshot index/term, and the node/cluster ids. `fdatasync`'d before
  any vote is answered or term advanced.
- **Snapshot** (`<dir>/snapshot`): the full applied card set at a
  committed index, plus the committed membership. Used to compact the
  log and to catch a late joiner up (chunked InstallSnapshot).

Entry types: `NOOP` (leader's current-term no-op), `PUT`, `DELETE`,
`CONFIG` (membership).

## Safety invariants

1. **Single fenced writer.** `picoraft_propose_*` appends only on a
   leader and returns success only after a majority of the committed
   voter set has the entry and it is applied. A follower returns
   `NOT_LEADER` with a leader hint; the state API surfaces this as a
   distinct wire status and the control plane as HTTP `421`.
2. **Majority commit before ack.** `commit_index` advances to index `N`
   only when `term(N) == currentTerm` and a voter majority reports
   `matchIndex >= N`. Prior-term entries commit indirectly, behind the
   leader's current-term `NOOP`.
3. **No stale-primary resurrection / no dual writers.** `currentTerm`
   and `voted_for` are persisted before replying to a vote; a candidate
   must be at least as up-to-date (last log term/index) as a voter; a
   leader that cannot reach a voter majority within an election timeout
   steps down. **Pre-vote** prevents a partitioned node from forcing
   disruptive elections.
4. **Bounded log.** Snapshots compact applied entries; a follower whose
   `nextIndex` falls at or below the snapshot index is caught up with a
   chunked InstallSnapshot instead of unbounded AppendEntries history.

## Membership

- **Bootstrap**: `--cluster-bootstrap` on a fresh node forms a
  single-voter cluster (it appends a `CONFIG{self:voter}` + `NOOP` and
  commits them immediately, being the sole voter).
- **Learners**: a node discovered via gossip (picohost publishes its
  node id + address + raft port to the local picowald) is added by the
  leader as a **non-voting learner** in a committed `CONFIG` entry.
  Learners receive the log but do not count toward quorum, so adding one
  is always safe.
- **Promotion**: once a learner's `matchIndex` reaches the leader's
  commit index, the leader commits a **single** voter promotion. Only
  one membership change is in flight at a time (the previous `CONFIG`
  entry must be committed first).
- **Removal**: voters are **never** removed automatically — not on a
  gossip timeout, not on suspicion. On quorum loss the cluster stays
  **degraded** (writes refused, committed reads served) rather than
  shrinking itself into a smaller, forkable quorum.

### Operator-driven voter removal — future work

Safe removal of a voter (e.g. a decommissioned node) requires either
full joint consensus or the single-server-change rule applied to a
*removal*, plus an operator command surface and guards against removing
the current leader or the last healthy voter. That is deliberately **not
implemented** here: an automatic shrink is the classic way to turn a
transient partition into permanent data loss. Until an explicit,
operator-gated `remove-voter` path exists, a dead voter simply remains
in the configuration and the cluster runs degraded if it cannot reach a
majority. This is the intended, conservative behaviour.

## Transport

- Authenticated: HMAC-SHA256 over each fixed-header, length-prefixed TCP
  frame, using the same in-tree crypto (`pwtls`/metalserver) gossip
  uses. The key is a required 0600 file (`--cluster-key-file`); it may be
  the same file as the gossip key.
- Cluster-id fencing: a fresh node adopts the cluster id from the first
  authenticated RPC (the HMAC already proved shared-key possession) and
  requires a match thereafter.
- Bounded everywhere: numeric addresses only, `SO_RCVTIMEO`/`SNDTIMEO`
  and `TCP_NODELAY`, a hard cap of 7 members, fixed per-connection
  buffers, chunked snapshots. One accept-loop server thread, one
  election/commit tick thread, and one replicator thread per peer.

## Legacy UDP-WAL isolation

While `--cluster` is set, picowald does **not** bind the legacy Pico
UDP-WAL listener, so that fire-and-forget path can never mutate
authoritative (replicated) cluster packs. Standalone picowald keeps the
UDP-WAL enabled unchanged.

## picohost <-> picowald integration

picohost owns discovery; picowald owns consensus. The seam:

- picohost advertises its local picowald's raft port in the previously
  reserved per-entry gossip field (still HMAC-authenticated), so every
  node learns every peer's raft address without a second, unauthenticated
  discovery channel.
- A background link thread publishes the gossip peer set (node id +
  numeric address + raft port) to the local picowald over a
  filesystem-permission-protected Unix control socket
  (`--cluster-sock` on picowald, `--cluster-picowald-sock` on picohost;
  see `picowald/include/cluster_ctrl.h`).
- picowald returns raft status (role, term, leader, commit/applied,
  quorum, committed membership) over that same socket; picohost surfaces
  it via `GET /cluster` and inside `GET /nodes` (`picoctl cluster
  status`).

## Failure handling (exercised by `tests/e2e_control_replication.sh`)

| Situation                         | Behaviour                                        |
|-----------------------------------|--------------------------------------------------|
| Leader crash after append, pre-commit | New leader re-commits behind its NOOP; idempotent client retry. |
| Follower restart                  | Reloads snapshot + committed log; re-applies (idempotent). |
| Divergent uncommitted suffix      | AppendEntries conflict truncates the follower's suffix and rewrites its log. |
| Late join / far-behind follower   | InstallSnapshot (chunked), then normal AppendEntries. |
| Quorum loss                       | Leader steps down; writes refused (`NO_QUORUM`/`NOT_LEADER`); committed reads still served. |
| Stale old leader returns          | Higher term / up-to-date check keeps it a follower; its writes are refused. |
