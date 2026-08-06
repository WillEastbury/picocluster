#!/bin/bash
set -e
cd /mnt/c/source/picocluster

DATA=/tmp/pk-dns.db
STATE_SOCK=/tmp/pk-dns.state.sock
SOCK=/tmp/pk-dns.sock
TOKEN=/tmp/pk-dns.token
LOG=/tmp/pk-dns.log
PORT=18053
rm -f "$DATA" "$DATA.node-id" "$SOCK" "$STATE_SOCK" "$TOKEN" "$LOG"
printf '%s\n' 'test-service-token' >"$TOKEN"
chmod 600 "$TOKEN"

MOCK_PICODNS_TOKEN=test-service-token \
    python3 tests/mock_picodns.py "$PORT" "$LOG" >/tmp/pk-dns-mock.log 2>&1 &
DNS_PID=$!
PW_PID=
PK_PID=
cleanup() {
    if [ -n "$PK_PID" ]; then kill "$PK_PID" 2>/dev/null || true; wait "$PK_PID" 2>/dev/null || true; fi
    if [ -n "$PW_PID" ]; then kill "$PW_PID" 2>/dev/null || true; wait "$PW_PID" 2>/dev/null || true; fi
    kill "$DNS_PID" 2>/dev/null || true
    wait "$DNS_PID" 2>/dev/null || true
}
trap cleanup EXIT
sleep 1

./bin/picowald --data "$DATA" --sock "$STATE_SOCK" >/tmp/pk-dns-wald.log 2>&1 &
PW_PID=$!
sleep 1

./bin/picohost \
    --state-sock "$STATE_SOCK" --data "$DATA" --sock "$SOCK" --node-id node-a \
    --dns-api "http://127.0.0.1:$PORT" \
    --dns-name node-a.cluster.internal \
    --dns-address 10.20.30.40 \
    --dns-bearer-file "$TOKEN" \
    --dns-refresh 1 >/tmp/pk-dns-host.log 2>&1 &
PK_PID=$!

sleep 4
POSTS=$(grep -c '^POST /v1/records auth_ok=true' "$LOG" || true)
if [ "$POSTS" -lt 2 ]; then
    echo "FAIL: expected startup registration and refresh"
    cat "$LOG" 2>/dev/null || true
    exit 1
fi
grep -q '"name":"node-a.cluster.internal"' "$LOG"
grep -q '"address":"10.20.30.40"' "$LOG"

kill "$PK_PID"
wait "$PK_PID"
PK_PID=
sleep 1
grep -q '^DELETE /v1/records auth_ok=true' "$LOG"

echo "=== DNS REGISTRATION OK ==="
