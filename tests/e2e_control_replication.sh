#!/bin/bash
# e2e_control_replication.sh — full-stack control-plane replication over
# the real DNS-bootstrap + authenticated-gossip + picowald-raft path.
#
# Scenarios (tracked PIDs throughout):
#   1. node-a bootstraps a single-voter cluster; b/c join as learners.
#   2. Learners catch up and are promoted one-at-a-time to 3 voters.
#   3. A capsule + placement applied at the leader is majority-committed
#      and becomes visible (committed reads) on all three nodes.
#   4. A write aimed at a follower is rejected/redirected (HTTP 421).
#   5. The leader is killed; a new leader is elected among the survivors.
#   6. A write at the new leader commits and is visible on the follower.
#   7. The old leader is restarted; it rejoins as a follower, cannot
#      write (fenced), and catches up to the post-failover state
#      (persistence across restart).
#   8. A second node is killed (quorum lost); the remaining node rejects
#      writes.
set -u
cd /mnt/c/source/picocluster

RUN=ctlrep-$$
KEYFILE=/tmp/pk-$RUN.key
TOKEN=/tmp/pk-$RUN.token
LOG=/tmp/pk-$RUN.dnslog
MOCK_LOG=/tmp/pk-$RUN.mock.log
DOMAIN="ctlrep-$$.cluster.internal"

HTTP_PORT=$((19000 + (RANDOM % 3000)))
UDP_PORT=$((22000 + (RANDOM % 3000)))
GPORT=$((27000 + (RANDOM % 3000)))
REPL=$((30000 + (RANDOM % 3000)))
WALADMIN=$((31000 + (RANDOM % 2000)))

declare -A WPID HPID DATA STATE SOCK CSOCK RDIR ADDR WLOG HLOG
i=0
for n in a b c; do
  DATA[$n]=/tmp/pk-$RUN-$n.db
  STATE[$n]=/tmp/pk-$RUN-$n.state.sock
  SOCK[$n]=/tmp/pk-$RUN-$n.sock
  CSOCK[$n]=/tmp/pk-$RUN-$n.cluster.sock
  RDIR[$n]=/tmp/pk-$RUN-$n.raft
  WLOG[$n]=/tmp/pk-$RUN-$n.wald.log
  HLOG[$n]=/tmp/pk-$RUN-$n.host.log
  i=$((i+1))
done
ADDR[a]=127.0.0.1; ADDR[b]=127.0.0.2; ADDR[c]=127.0.0.3

printf '%s\n' 'ctlrep-service-token' > "$TOKEN"; chmod 600 "$TOKEN"
printf '%s\n' 'ctlrep-shared-hmac-secret' > "$KEYFILE"; chmod 600 "$KEYFILE"
rm -rf /tmp/pk-$RUN-*.raft
rm -f "${DATA[@]}" "${STATE[@]}" "${SOCK[@]}" "${CSOCK[@]}"
for n in a b c; do rm -f "${DATA[$n]}.node-id"; done

MOCK_PICODNS_TOKEN=ctlrep-service-token \
  python3 tests/mock_picodns.py "$HTTP_PORT" "$LOG" "$UDP_PORT" >"$MOCK_LOG" 2>&1 &
DNS_PID=$!

cleanup() {
  for n in a b c; do
    [ -n "${HPID[$n]:-}" ] && kill "${HPID[$n]}" 2>/dev/null
    [ -n "${WPID[$n]:-}" ] && kill "${WPID[$n]}" 2>/dev/null
  done
  [ -n "${DNS_PID:-}" ] && kill "$DNS_PID" 2>/dev/null
  wait 2>/dev/null
  rm -rf /tmp/pk-$RUN-*.raft
  rm -f /tmp/pk-$RUN-* "$KEYFILE" "$TOKEN" "$LOG" "$MOCK_LOG" 2>/dev/null
}
trap cleanup EXIT
sleep 1

start_wald() {
  local n="$1"; local boot="$2"
  local wa=$((WALADMIN + $(printf '%d' "'${n}") - 97))
  ./bin/picowald --data "${DATA[$n]}" --sock "${STATE[$n]}" \
    --listen "127.0.0.1:$wa" \
    --cluster --node-id "node-$n" --cluster-listen "${ADDR[$n]}:$REPL" \
    --cluster-key-file "$KEYFILE" --cluster-dir "${RDIR[$n]}" \
    --cluster-sock "${CSOCK[$n]}" --cluster-snap-threshold 4 $boot >"${WLOG[$n]}" 2>&1 &
  WPID[$n]=$!
  for j in $(seq 1 25); do [ -S "${STATE[$n]}" ] && break; sleep 0.2; done
}

start_host() {
  local n="$1"
  ./bin/picohost \
    --state-sock "${STATE[$n]}" --data "${DATA[$n]}" --sock "${SOCK[$n]}" --node-id "node-$n" \
    --dns-api "http://127.0.0.1:$HTTP_PORT" --dns-bearer-file "$TOKEN" --dns-refresh 3 \
    --cluster-domain "$DOMAIN" \
    --cluster-dns-resolver 127.0.0.1 --cluster-dns-resolver-port "$UDP_PORT" \
    --cluster-gossip-address "${ADDR[$n]}" --cluster-gossip-port "$GPORT" \
    --cluster-gossip-key-file "$KEYFILE" \
    --cluster-repl-port "$REPL" --cluster-picowald-sock "${CSOCK[$n]}" \
    >"${HLOG[$n]}" 2>&1 &
  HPID[$n]=$!
  for j in $(seq 1 25); do [ -S "${SOCK[$n]}" ] && break; sleep 0.2; done
}

start_node() { start_wald "$1" "$2"; sleep 0.5; start_host "$1"; }

cfield() { # <node> <json-key>
  ./bin/picoctl --sock "${SOCK[$1]}" cluster status 2>/dev/null \
    | python3 -c "import sys,json
try: d=json.load(sys.stdin)
except Exception: d={}
print(d.get('$2',''))"
}

fail() { echo "FAIL: $1"; echo "--- node-$2 wald ---"; tail -15 "${WLOG[$2]}" 2>/dev/null; echo "--- node-$2 host ---"; tail -15 "${HLOG[$2]}" 2>/dev/null; exit 1; }

echo "=== 1. bootstrap node-a ==="
start_node a --cluster-bootstrap
sleep 2
grep -q "bootstrapped single-voter" "${WLOG[a]}" || fail "node-a did not bootstrap raft" a

echo "=== 2. join node-b, node-c ==="
start_node b ""
start_node c ""

echo "=== waiting for gossip + raft to reach 3 voters with a leader ==="
ok=0
for t in $(seq 1 60); do
  V=$(cfield a voter_count); R=$(cfield a role)
  if [ "$V" = "3" ] && [ "$R" = "leader" ]; then ok=1; break; fi
  sleep 1
done
[ "$ok" = "1" ] || fail "cluster did not reach 3 voters/leader (voters=$(cfield a voter_count) role=$(cfield a role))" a
echo "leader=$(cfield a leader) voters=$(cfield a voter_count) term=$(cfield a term)"

# Identify the current leader node letter.
leader_of() { for n in a b c; do [ "$(cfield $n role)" = "leader" ] && { echo "$n"; return; }; done; }
LDR=$(leader_of)
echo "leader is node-$LDR"

echo "=== 3. apply capsule + placement at the leader (majority-committed) ==="
./bin/picoctl --sock "${SOCK[$LDR]}" capsules apply web \
  --uid 12000 --gid 12000 --www /tmp --exec /bin/true --disabled >/dev/null \
  || fail "capsule apply at leader failed" "$LDR"
./bin/picoctl --sock "${SOCK[$LDR]}" placements apply web \
  --target node-a=127.0.0.1 --target node-b=127.0.0.2 >/dev/null \
  || fail "placement apply at leader failed" "$LDR"

echo "=== verify capsule visible (committed) on all three nodes ==="
sleep 2
for n in a b c; do
  ./bin/picoctl --sock "${SOCK[$n]}" capsules get web 2>/dev/null | grep -q '"name":"web"' \
    || fail "node-$n does not have the replicated capsule" "$n"
  ./bin/picoctl --sock "${SOCK[$n]}" placements get web 2>/dev/null | grep -q '"capsule":"web"' \
    || fail "node-$n does not have the replicated placement" "$n"
done
echo "capsule + placement committed and visible on a, b, c"

echo "=== log compaction: nodes have taken snapshots (bounded log) ==="
SNAP=$(cfield a snapshot_index)
echo "leader snapshot_index=$SNAP applied=$(cfield a applied_index)"
[ "${SNAP:-0}" -gt 0 ] || fail "leader never compacted its log into a snapshot" a

echo "=== 4. write at a follower must be redirected (HTTP 421) ==="
FOLLOWER=$(for n in a b c; do [ "$n" != "$LDR" ] && { echo "$n"; break; }; done)
OUT=$(./bin/picoctl --sock "${SOCK[$FOLLOWER]}" capsules apply web2 \
        --uid 1 --gid 1 --www /tmp --exec /bin/true --disabled 2>&1)
RC=$?
echo "follower write rc=$RC: $(echo "$OUT" | head -1)"
[ "$RC" != "0" ] || fail "follower node-$FOLLOWER accepted a write" "$FOLLOWER"
echo "$OUT" | grep -qi "421\|not leader" || fail "follower did not redirect (got: $OUT)" "$FOLLOWER"

echo "=== 5. kill the leader node-$LDR, expect a new leader ==="
kill "${HPID[$LDR]}" "${WPID[$LDR]}" 2>/dev/null
wait "${HPID[$LDR]}" "${WPID[$LDR]}" 2>/dev/null
HPID[$LDR]=; WPID[$LDR]=
NEW=""
for t in $(seq 1 60); do
  for n in a b c; do
    [ "$n" = "$LDR" ] && continue
    [ "$(cfield $n role)" = "leader" ] && { NEW=$n; break; }
  done
  [ -n "$NEW" ] && break
  sleep 1
done
[ -n "$NEW" ] || { echo "FAIL: no new leader after killing node-$LDR"; for n in a b c; do [ "$n" != "$LDR" ] && echo "node-$n: $(./bin/picoctl --sock ${SOCK[$n]} cluster status)"; done; exit 1; }
echo "new leader is node-$NEW"

echo "=== 6. continued write at the new leader, visible on the follower ==="
./bin/picoctl --sock "${SOCK[$NEW]}" capsules apply after \
  --uid 1 --gid 1 --www /tmp --exec /bin/true --disabled >/dev/null \
  || fail "post-failover write failed at node-$NEW" "$NEW"
SURV=$(for n in a b c; do [ "$n" != "$LDR" ] && [ "$n" != "$NEW" ] && { echo "$n"; break; }; done)
sleep 2
./bin/picoctl --sock "${SOCK[$SURV]}" capsules get after 2>/dev/null | grep -q '"name":"after"' \
  || fail "survivor node-$SURV missing post-failover write" "$SURV"
echo "post-failover write committed and visible on node-$SURV"

echo "=== 7. quorum loss: kill the survivor, leaving 1 of 3 voters ==="
# After scenarios 5-6 only node-$NEW (leader) and node-$SURV are alive.
# Killing node-$SURV leaves a single live voter out of three committed
# voters, so no node can assemble a majority: writes must be refused
# while committed reads keep working.
kill "${HPID[$SURV]}" "${WPID[$SURV]}" 2>/dev/null
wait "${HPID[$SURV]}" "${WPID[$SURV]}" 2>/dev/null
HPID[$SURV]=; WPID[$SURV]=
sleep 5
OUT=$(./bin/picoctl --sock "${SOCK[$NEW]}" capsules apply web4 \
        --uid 1 --gid 1 --www /tmp --exec /bin/true --disabled 2>&1)
RC=$?
echo "quorum-loss write rc=$RC: $(echo "$OUT" | head -1)"
[ "$RC" != "0" ] || fail "write accepted despite quorum loss on node-$NEW" "$NEW"
./bin/picoctl --sock "${SOCK[$NEW]}" capsules get web 2>/dev/null | grep -q '"name":"web"' \
  || fail "degraded node-$NEW cannot serve committed reads" "$NEW"
echo "quorum-loss writes rejected; committed reads still served"

echo "=== 8. restart old leader node-$LDR: restores quorum, rejoins fenced + caught up ==="
start_node "$LDR" ""
# node-$NEW + node-$LDR now form a 2/3 majority; the stale old leader must
# NOT win (its log is behind), and must catch up to committed state.
NL=""
for t in $(seq 1 60); do
  R=$(cfield "$NEW" role)
  if [ "$R" = "leader" ]; then NL="$NEW"; break; fi
  R=$(cfield "$LDR" role)
  [ "$R" = "leader" ] && { NL="$LDR"; break; }
  sleep 1
done
[ -n "$NL" ] || fail "quorum not restored after restarting node-$LDR" "$LDR"
echo "leader after quorum restore: node-$NL (expected node-$NEW)"
[ "$NL" = "$NEW" ] || fail "stale old leader node-$LDR wrongly became leader" "$LDR"
sleep 2
# The restarted old leader has the post-failover data it never saw before
# dying (catch-up) and the pre-failover data (persistence across restart).
./bin/picoctl --sock "${SOCK[$LDR]}" capsules get after 2>/dev/null | grep -q '"name":"after"' \
  || fail "restarted node-$LDR did not catch up to committed data" "$LDR"
./bin/picoctl --sock "${SOCK[$LDR]}" capsules get web 2>/dev/null | grep -q '"name":"web"' \
  || fail "restarted node-$LDR lost persisted data" "$LDR"
# And it is a fenced follower: it cannot accept writes.
OUT=$(./bin/picoctl --sock "${SOCK[$LDR]}" capsules apply web5 \
        --uid 1 --gid 1 --www /tmp --exec /bin/true --disabled 2>&1)
[ "$?" != "0" ] || fail "restarted old leader node-$LDR accepted a write" "$LDR"
echo "node-$LDR rejoined as a fenced follower and caught up"

echo "=== CONTROL REPLICATION OK ==="
