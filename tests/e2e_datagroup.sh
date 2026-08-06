#!/bin/bash
# e2e_datagroup.sh — picoweb data-plane over the real control plane.
#
# Brings up a 3-node picocluster (picowald raft + picohost gossip + the
# data-fence socket) and a clustered picoweb data volume, then exercises
# the whole phase end to end:
#
#   1. bootstrap 3 voters + leader.
#   2. apply a picoweb-kind capsule (volume + placement on all 3 nodes);
#      the reconciler assigns a primary (co-located with the leader),
#      epoch 1, and two followers.
#   3. primary picoweb launches writable+fenced; followers launch
#      read-only (--picowal-replica-of). A write on the primary commits
#      and REPLICATES to a follower's read; a write on a follower is 503.
#   4. explicit fence rejections via a raw probe: stale epoch, a caller
#      that is not the primary, and a follower node (not the leader) are
#      all refused; the primary on the leader is authorized.
#   5. kill the primary/leader -> a new leader is elected, the reconciler
#      assigns a NEW primary and bumps the epoch; a write on the new
#      primary commits and is visible on the surviving follower.
#   6. restart the old primary -> it rejoins as a fenced, read-only
#      follower (writes 503), catches up to the post-failover data, and
#      its local fence probe fails closed (NOT_LEADER).
#   7. quorum loss (kill a second node) freezes assignments: the lone
#      survivor's fence fails closed and its picoweb refuses writes while
#      still serving reads.
set -u
cd /mnt/c/source/picocluster

PWEB=/mnt/c/source/picoweb/picoweb
if [ ! -x "$PWEB" ]; then echo "SKIP: picoweb not built at $PWEB"; exit 0; fi

RUN=dg-$$
D=/tmp/$RUN.d                    # dedicated socket dir (fence chmods its parent 0755)
VOLBASE=/tmp/$RUN.vol
WWW=/tmp/$RUN.www
KEYFILE=/tmp/$RUN.key
TOKEN=/tmp/$RUN.token            # DNS bearer
RTOKEN=/tmp/$RUN.repltoken       # picowal replication token (0600)
LOG=/tmp/$RUN.dnslog
MOCK_LOG=/tmp/$RUN.mock.log
DOMAIN="$RUN.cluster.internal"
PROBE=/tmp/$RUN.fence_probe

HTTP_PORT=$((19000 + (RANDOM % 3000)))
UDP_PORT=$((22000 + (RANDOM % 3000)))
GPORT=$((27000 + (RANDOM % 3000)))
REPL=$((30000 + (RANDOM % 3000)))
WALADMIN=$((31000 + (RANDOM % 2000)))
PWPORT=$((24000 + (RANDOM % 2000)))

declare -A WPID HPID DATA STATE SOCK CSOCK FSOCK RDIR ADDR WLOG HLOG
ADDR[a]=127.0.0.1; ADDR[b]=127.0.0.2; ADDR[c]=127.0.0.3
for n in a b c; do
  DATA[$n]=/tmp/$RUN-$n.db
  STATE[$n]=$D/$n.state.sock
  SOCK[$n]=$D/$n.sock
  CSOCK[$n]=$D/$n.cluster.sock
  FSOCK[$n]=$D/$n.fence.sock
  RDIR[$n]=/tmp/$RUN-$n.raft
  WLOG[$n]=/tmp/$RUN-$n.wald.log
  HLOG[$n]=/tmp/$RUN-$n.host.log
done

mkdir -p "$D" "$VOLBASE" "$WWW/_default"
printf '<html>db</html>\n' > "$WWW/_default/index.html"
printf '%s\n' 'dg-service-token'        > "$TOKEN";  chmod 600 "$TOKEN"
printf '%s\n' 'dg-shared-hmac-secret'   > "$KEYFILE"; chmod 600 "$KEYFILE"
printf '%s\n' 'dg-picowal-repl-secret'  > "$RTOKEN";  chmod 600 "$RTOKEN"
RTOK=$(cat "$RTOKEN")

cc -Ipicowald/include -o "$PROBE" tests/fence_probe.c || { echo "FAIL: build fence_probe"; exit 1; }

MOCK_PICODNS_TOKEN=dg-service-token \
  python3 tests/mock_picodns.py "$HTTP_PORT" "$LOG" "$UDP_PORT" >"$MOCK_LOG" 2>&1 &
DNS_PID=$!

cleanup() {
  for n in a b c; do
    [ -n "${HPID[$n]:-}" ] && kill "${HPID[$n]}" 2>/dev/null
    [ -n "${WPID[$n]:-}" ] && kill "${WPID[$n]}" 2>/dev/null
  done
  pkill -f "$PWEB .*--picowal-device=$VOLBASE" 2>/dev/null
  [ -n "${DNS_PID:-}" ] && kill "$DNS_PID" 2>/dev/null
  wait 2>/dev/null
  rm -rf /tmp/$RUN-*.raft "$D" "$VOLBASE" "$WWW"
  rm -f /tmp/$RUN-* "$KEYFILE" "$TOKEN" "$RTOKEN" "$LOG" "$MOCK_LOG" "$PROBE" 2>/dev/null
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
    --cluster-sock "${CSOCK[$n]}" --fence-sock "${FSOCK[$n]}" \
    --cluster-snap-threshold 8 $boot >"${WLOG[$n]}" 2>&1 &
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
    --fence-sock "${FSOCK[$n]}" --repl-token-file "$RTOKEN" \
    >"${HLOG[$n]}" 2>&1 &
  HPID[$n]=$!
  for j in $(seq 1 25); do [ -S "${SOCK[$n]}" ] && break; sleep 0.2; done
}

start_node() { start_wald "$1" "$2"; sleep 0.5; start_host "$1"; }

cfield() { ./bin/picoctl --sock "${SOCK[$1]}" cluster status 2>/dev/null \
    | python3 -c "import sys,json
try: d=json.load(sys.stdin)
except Exception: d={}
print(d.get('$2',''))"; }

dgfield() { ./bin/picoctl --sock "${SOCK[$1]}" datagroups get db 2>/dev/null \
    | python3 -c "import sys,json
try: d=json.load(sys.stdin)
except Exception: d={}
print(d.get('$2',''))"; }

leader_of() { for n in a b c; do [ "$(cfield $n role)" = "leader" ] && { echo "$n"; return; }; done; }
node_addr() { echo "${ADDR[$1]}"; }

# picoweb HTTP write/read against a node's own address.
pw_put() { curl -sS --max-time 4 -o /dev/null -w '%{http_code}' -X PUT \
    -H "X-PW-Write-Token: $RTOK" --data "$3" \
    "http://${ADDR[$1]}:$PWPORT/wal/12/$2" 2>/dev/null || echo 000; }
pw_get_code() { curl -sS --max-time 4 -o /dev/null -w '%{http_code}' \
    "http://${ADDR[$1]}:$PWPORT/wal/12/$2" 2>/dev/null || echo 000; }
pw_get_body() { curl -sS --max-time 4 "http://${ADDR[$1]}:$PWPORT/wal/12/$2" 2>/dev/null; }

fail() { echo "FAIL: $1"; shift
  for n in "$@"; do echo "--- node-$n wald ---"; tail -20 "${WLOG[$n]}" 2>/dev/null
    echo "--- node-$n host ---"; tail -25 "${HLOG[$n]}" 2>/dev/null; done
  echo "--- capsule db.log ---"; tail -30 /tmp/picocluster-logs/db.log 2>/dev/null
  exit 1; }

echo "=== 1. bootstrap 3-node cluster ==="
start_node a --cluster-bootstrap
sleep 2
grep -q "bootstrapped single-voter" "${WLOG[a]}" || fail "node-a did not bootstrap raft" a
start_node b ""
start_node c ""

ok=0
for t in $(seq 1 60); do
  [ "$(cfield a voter_count)" = "3" ] && [ -n "$(leader_of)" ] && { ok=1; break; }
  sleep 1
done
[ "$ok" = "1" ] || fail "cluster did not reach 3 voters/leader" a b c
LDR=$(leader_of)
echo "leader is node-$LDR (term $(cfield $LDR term))"

echo "=== 2. apply clustered picoweb capsule + placement ==="
./bin/picoctl --sock "${SOCK[$LDR]}" capsules apply db \
  --kind picoweb --uid 12000 --gid 12000 --www "$WWW" --exec "$PWEB" \
  --volume "$VOLBASE/%NODE%" --memory-bytes 2147483648 \
  --port "http:$PWPORT:db.local" >/dev/null \
  || fail "capsule apply failed" "$LDR"
./bin/picoctl --sock "${SOCK[$LDR]}" placements apply db \
  --target node-a=127.0.0.1 --target node-b=127.0.0.2 --target node-c=127.0.0.3 >/dev/null \
  || fail "placement apply failed" "$LDR"

echo "=== waiting for the reconciler to assign the data group ==="
ok=0
for t in $(seq 1 40); do
  P=$(dgfield "$LDR" primary_node); E=$(dgfield "$LDR" epoch)
  if [ "$P" = "node-$LDR" ] && [ "$E" = "1" ]; then ok=1; break; fi
  sleep 1
done
[ "$ok" = "1" ] || fail "data group not assigned to leader at epoch 1 (primary=$(dgfield $LDR primary_node) epoch=$(dgfield $LDR epoch))" a b c
echo "assignment: primary=$(dgfield $LDR primary_node) epoch=$(dgfield $LDR epoch)"
FOL=$(for n in a b c; do [ "$n" != "$LDR" ] && { echo "$n"; break; }; done)
FOL2=$(for n in a b c; do [ "$n" != "$LDR" ] && [ "$n" != "$FOL" ] && { echo "$n"; break; }; done)

echo "=== 3. primary write replicates to a follower; follower write is refused ==="
ok=0
for t in $(seq 1 40); do
  code=$(pw_put "$LDR" 1 '{"v":"one"}')
  [ "$code" = "204" ] && { ok=1; break; }
  sleep 1
done
[ "$ok" = "1" ] || fail "primary node-$LDR did not accept a fenced write (last code=$code)" "$LDR"
echo "primary write OK (204)"

ok=0
for t in $(seq 1 40); do
  body=$(pw_get_body "$FOL" 1)
  echo "$body" | grep -q '"v":"one"' && { ok=1; break; }
  sleep 1
done
[ "$ok" = "1" ] || fail "follower node-$FOL did not replicate the primary write (got '$body')" "$LDR" "$FOL"
echo "follower node-$FOL replicated the write (read-through)"

code=$(pw_put "$FOL" 2 '{"v":"nope"}')
[ "$code" = "503" ] || fail "follower node-$FOL did not refuse a local write (code=$code, want 503)" "$FOL"
echo "follower node-$FOL refused a local write (503)"

echo "=== 4. explicit fence rejections (raw probe) ==="
EP=$(dgfield "$LDR" epoch)
s=$("$PROBE" "${FSOCK[$LDR]}" db "$EP" "node-$LDR"); [ "$s" = "0" ] || fail "leader fence should authorize primary (got $s)" "$LDR"
s=$("$PROBE" "${FSOCK[$LDR]}" db 999 "node-$LDR"); [ "$s" = "4" ] || fail "stale epoch not rejected as EPOCH_STALE (got $s)" "$LDR"
s=$("$PROBE" "${FSOCK[$LDR]}" db "$EP" "node-$FOL"); [ "$s" = "5" ] || fail "wrong caller not rejected as NOT_PRIMARY (got $s)" "$LDR"
s=$("$PROBE" "${FSOCK[$FOL]}" db "$EP" "node-$FOL"); [ "$s" = "1" ] || fail "follower fence should be NOT_LEADER (got $s)" "$FOL"
echo "fence: primary=0 stale=4 wrong-caller=5 follower=1  (all correct)"

echo "=== 5. kill primary/leader node-$LDR; new primary + epoch bump ==="
kill "${HPID[$LDR]}" "${WPID[$LDR]}" 2>/dev/null; wait "${HPID[$LDR]}" "${WPID[$LDR]}" 2>/dev/null
OLD=$LDR; HPID[$LDR]=; WPID[$LDR]=
NEW=""
for t in $(seq 1 60); do
  for n in a b c; do [ "$n" != "$OLD" ] && [ "$(cfield $n role)" = "leader" ] && { NEW=$n; break; }; done
  [ -n "$NEW" ] && break; sleep 1
done
[ -n "$NEW" ] || fail "no new leader after killing node-$OLD" "$FOL" "$FOL2"
echo "new leader is node-$NEW"

ok=0
for t in $(seq 1 40); do
  P=$(dgfield "$NEW" primary_node); E=$(dgfield "$NEW" epoch)
  if [ "$P" = "node-$NEW" ] && [ "${E:-0}" -ge 2 ]; then ok=1; break; fi
  sleep 1
done
[ "$ok" = "1" ] || fail "new primary/epoch not assigned (primary=$(dgfield $NEW primary_node) epoch=$(dgfield $NEW epoch))" "$NEW"
echo "reassigned: primary=$(dgfield $NEW primary_node) epoch=$(dgfield $NEW epoch)"

ok=0
for t in $(seq 1 40); do
  code=$(pw_put "$NEW" 3 '{"v":"two"}')
  [ "$code" = "204" ] && { ok=1; break; }
  sleep 1
done
[ "$ok" = "1" ] || fail "new primary node-$NEW did not accept a write (code=$code)" "$NEW"
SURV=$(for n in a b c; do [ "$n" != "$OLD" ] && [ "$n" != "$NEW" ] && { echo "$n"; break; }; done)
ok=0
for t in $(seq 1 40); do
  pw_get_body "$SURV" 3 | grep -q '"v":"two"' && { ok=1; break; }; sleep 1
done
[ "$ok" = "1" ] || fail "survivor node-$SURV missing post-failover write" "$NEW" "$SURV"
echo "post-failover write committed on node-$NEW and replicated to node-$SURV"

echo "=== 6. restart old primary node-$OLD: fenced read-only follower that catches up ==="
start_node "$OLD" ""
# quorum restored (node-$NEW + node-$OLD + node-$SURV); old node must NOT lead.
sleep 3
ok=0
for t in $(seq 1 40); do
  # old node is now a follower for the data group and read-only.
  P=$(dgfield "$OLD" primary_node)
  if [ -n "$P" ] && [ "$P" != "node-$OLD" ]; then ok=1; break; fi
  sleep 1
done
[ "$ok" = "1" ] || fail "restarted node-$OLD not demoted to follower (primary=$(dgfield $OLD primary_node))" "$OLD" "$NEW"
s=$("$PROBE" "${FSOCK[$OLD]}" db "$(dgfield $OLD epoch)" "node-$OLD")
[ "$s" = "1" ] || [ "$s" = "5" ] || fail "restarted node-$OLD fence should fail closed (got $s)" "$OLD"
ok=0
for t in $(seq 1 40); do
  code=$(pw_put "$OLD" 4 '{"v":"x"}'); [ "$code" = "503" ] && { ok=1; break; }; sleep 1
done
[ "$ok" = "1" ] || fail "restarted node-$OLD accepted a write (code=$code, want 503)" "$OLD"
ok=0
for t in $(seq 1 40); do
  pw_get_body "$OLD" 3 | grep -q '"v":"two"' && { ok=1; break; }; sleep 1
done
[ "$ok" = "1" ] || fail "restarted node-$OLD did not catch up to post-failover data" "$OLD" "$NEW"
echo "node-$OLD rejoined fenced read-only and caught up"

echo "=== 7. quorum loss freezes writes; reads still served ==="
kill "${HPID[$SURV]}" "${WPID[$SURV]}" 2>/dev/null; wait "${HPID[$SURV]}" "${WPID[$SURV]}" 2>/dev/null
HPID[$SURV]=; WPID[$SURV]=
# Also kill node-$OLD's control plane so only node-$NEW's picowald is left
# (1 of 3 voters -> no majority). node-$NEW keeps its picoweb running.
kill "${HPID[$OLD]}" "${WPID[$OLD]}" 2>/dev/null; wait "${HPID[$OLD]}" "${WPID[$OLD]}" 2>/dev/null
HPID[$OLD]=; WPID[$OLD]=
sleep 6
s=$("$PROBE" "${FSOCK[$NEW]}" db "$(dgfield $NEW epoch)" "node-$NEW" 2>/dev/null)
[ "$s" = "2" ] || [ "$s" = "1" ] || fail "lone survivor fence should fail closed on quorum loss (got '$s')" "$NEW"
ok=0
for t in $(seq 1 20); do
  code=$(pw_put "$NEW" 5 '{"v":"blocked"}'); [ "$code" = "503" ] && { ok=1; break; }; sleep 1
done
[ "$ok" = "1" ] || fail "quorum-loss write not refused on node-$NEW (code=$code)" "$NEW"
pw_get_body "$NEW" 3 | grep -q '"v":"two"' || fail "node-$NEW cannot serve committed reads under quorum loss" "$NEW"
echo "quorum loss: fence closed (status $s), writes 503, reads still served"

echo "=== DATA PLANE OK ==="
