#!/bin/bash
# e2e_membership_gossip.sh — first-node bootstrap creation, later-node
# DNS discovery, three-node gossip convergence, and bootstrap-ownership
# failover, using a mock picodns HTTP+UDP service and three tracked
# picohost/picowald pairs on loopback aliases.
set -e
cd /mnt/c/source/picocluster

RUN=gossip-$$
DATA_A=/tmp/pk-$RUN-a.db
DATA_B=/tmp/pk-$RUN-b.db
DATA_C=/tmp/pk-$RUN-c.db
STATE_A=/tmp/pk-$RUN-a.state.sock
STATE_B=/tmp/pk-$RUN-b.state.sock
STATE_C=/tmp/pk-$RUN-c.state.sock
SOCK_A=/tmp/pk-$RUN-a.sock
SOCK_B=/tmp/pk-$RUN-b.sock
SOCK_C=/tmp/pk-$RUN-c.sock
TOKEN=/tmp/pk-$RUN.token
KEYFILE=/tmp/pk-$RUN.gossipkey
LOG=/tmp/pk-$RUN.dnslog
HOST_LOG_A=/tmp/pk-$RUN-host-a.log
HOST_LOG_B=/tmp/pk-$RUN-host-b.log
HOST_LOG_C=/tmp/pk-$RUN-host-c.log
WALD_LOG_A=/tmp/pk-$RUN-wald-a.log
WALD_LOG_B=/tmp/pk-$RUN-wald-b.log
WALD_LOG_C=/tmp/pk-$RUN-wald-c.log
MOCK_LOG=/tmp/pk-$RUN-mock.log

HTTP_PORT=$((19000 + (RANDOM % 3000)))
UDP_PORT=$((22000 + (RANDOM % 3000)))
GPORT=$((27000 + (RANDOM % 3000)))
DOMAIN="gossip-$$.cluster.internal"

rm -f "$DATA_A" "$DATA_A.node-id" "$DATA_B" "$DATA_B.node-id" "$DATA_C" "$DATA_C.node-id"
rm -f "$STATE_A" "$STATE_B" "$STATE_C" "$SOCK_A" "$SOCK_B" "$SOCK_C"
rm -f "$TOKEN" "$KEYFILE" "$LOG"
printf '%s\n' 'gossip-test-service-token' >"$TOKEN"
chmod 600 "$TOKEN"
printf '%s\n' 'gossip-test-shared-hmac-secret' >"$KEYFILE"
chmod 600 "$KEYFILE"

MOCK_PICODNS_TOKEN=gossip-test-service-token \
    python3 tests/mock_picodns.py "$HTTP_PORT" "$LOG" "$UDP_PORT" >"$MOCK_LOG" 2>&1 &
DNS_PID=$!

WALD_A_PID= WALD_B_PID= WALD_C_PID=
HOST_A_PID= HOST_B_PID= HOST_C_PID=
cleanup() {
    for pid in "$HOST_A_PID" "$HOST_B_PID" "$HOST_C_PID" \
               "$WALD_A_PID" "$WALD_B_PID" "$WALD_C_PID" "$DNS_PID"; do
        if [ -n "$pid" ]; then kill "$pid" 2>/dev/null || true; wait "$pid" 2>/dev/null || true; fi
    done
}
trap cleanup EXIT
sleep 1

start_node() {
    local letter="$1" addr="$2" data="$3" state="$4" sock="$5" \
          host_log="$6" wald_log="$7" admin_port="$8"
    local upper="${letter^^}"
    ./bin/picowald --data "$data" --sock "$state" --listen "127.0.0.1:$admin_port" >"$wald_log" 2>&1 &
    eval "WALD_${upper}_PID=$!"
    sleep 0.5
    ./bin/picohost \
        --state-sock "$state" --data "$data" --sock "$sock" --node-id "node-$letter" \
        --dns-api "http://127.0.0.1:$HTTP_PORT" \
        --dns-bearer-file "$TOKEN" \
        --dns-refresh 3 \
        --cluster-domain "$DOMAIN" \
        --cluster-dns-resolver 127.0.0.1 \
        --cluster-dns-resolver-port "$UDP_PORT" \
        --cluster-gossip-address "$addr" \
        --cluster-gossip-port "$GPORT" \
        --cluster-gossip-key-file "$KEYFILE" \
        >"$host_log" 2>&1 &
    eval "HOST_${upper}_PID=$!"
}

echo "=== node-a (first) ==="
start_node a 127.0.0.1 "$DATA_A" "$STATE_A" "$SOCK_A" "$HOST_LOG_A" "$WALD_LOG_A" "$((17500 + (RANDOM % 3000)))"
sleep 3
grep -q "cluster bootstrap bootstrap.$DOMAIN created" "$HOST_LOG_A" || {
    echo "FAIL: node-a did not create the bootstrap record"; cat "$HOST_LOG_A"; exit 1
}

echo "=== node-b (discovers node-a via DNS) ==="
start_node b 127.0.0.2 "$DATA_B" "$STATE_B" "$SOCK_B" "$HOST_LOG_B" "$WALD_LOG_B" "$((17500 + (RANDOM % 3000) + 1))"
sleep 3
grep -q "cluster bootstrap bootstrap.$DOMAIN -> 127.0.0.1 (seed)" "$HOST_LOG_B" || {
    echo "FAIL: node-b did not discover node-a's bootstrap record via DNS"; cat "$HOST_LOG_B"; exit 1
}

echo "=== node-c (discovers node-a via DNS) ==="
start_node c 127.0.0.3 "$DATA_C" "$STATE_C" "$SOCK_C" "$HOST_LOG_C" "$WALD_LOG_C" "$((17500 + (RANDOM % 3000) + 2))"
sleep 3
grep -q "cluster bootstrap bootstrap.$DOMAIN -> 127.0.0.1 (seed)" "$HOST_LOG_C" || {
    echo "FAIL: node-c did not discover node-a's bootstrap record via DNS"; cat "$HOST_LOG_C"; exit 1
}

echo "=== waiting for gossip convergence ==="
sleep 8

for s in "$SOCK_A" "$SOCK_B" "$SOCK_C"; do
    NODES_JSON=$(./bin/picoctl --sock "$s" nodes ls)
    echo "$NODES_JSON"
    for who in node-a node-b node-c; do
        echo "$NODES_JSON" | grep -q "\"node_id\":\"$who\"" || {
            echo "FAIL: $s does not know about $who yet: $NODES_JSON"; exit 1
        }
    done
    echo "$NODES_JSON" | grep -q '"bootstrap_owner":"node-a"' || {
        echo "FAIL: $s does not agree node-a is the bootstrap owner: $NODES_JSON"; exit 1
    }
done
echo "=== all three nodes converged, node-a is bootstrap owner ==="

echo "=== per-node DNS registration ==="
for who in node-a node-b node-c; do
    grep -q "\"name\":\"$who.$DOMAIN\"" "$LOG" || {
        echo "FAIL: $who never registered its own DNS record"; cat "$LOG"; exit 1
    }
done
echo "=== all three node records registered ==="

echo "=== tampered/wrong-key gossip rejection ==="
python3 tests/gossip_attack.py 127.0.0.2 "$GPORT" "$DOMAIN" wrong-key-entirely \
    node-attacker 127.0.0.9 "$GPORT"
sleep 2
./bin/picoctl --sock "$SOCK_B" nodes ls | grep -q "node-attacker" && {
    echo "FAIL: node-b accepted a gossip packet signed with the wrong key"; exit 1
}
echo "=== wrong-key packet correctly rejected ==="

echo "=== stopping node-a, waiting for bootstrap ownership to move ==="
kill "$HOST_A_PID"
wait "$HOST_A_PID" 2>/dev/null || true
HOST_A_PID=
sleep 24

NODES_B=$(./bin/picoctl --sock "$SOCK_B" nodes ls)
echo "$NODES_B"
echo "$NODES_B" | grep -q '"bootstrap_owner":"node-b"' || {
    echo "FAIL: bootstrap ownership did not move to node-b after node-a died: $NODES_B"; exit 1
}
grep -q "\"name\":\"bootstrap.$DOMAIN\".*\"address\":\"127.0.0.2\"" "$LOG" || {
    echo "FAIL: node-b never reconciled the bootstrap record to itself"; cat "$LOG"; exit 1
}

echo "=== MEMBERSHIP GOSSIP OK ==="
