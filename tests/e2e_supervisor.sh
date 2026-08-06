#!/bin/bash
# e2e_supervisor.sh — exercise picohost's spawn/reconcile/terminate path
# with a fake capsule binary.

set -e
cd /mnt/c/source/picocluster

rm -f /tmp/pk.db /tmp/pk.db.node-id /tmp/pk.sock /tmp/pk.state.sock
rm -rf /tmp/pkroot
mkdir -p /tmp/pkroot/alpha/www
mkdir -p /tmp/pkroot/beta/www
mkdir -p /tmp/picocluster-logs

cc -O2 -Wall tests/fake_capsule.c -o /tmp/fake_capsule
chmod 755 /tmp/fake_capsule

nohup ./bin/picowald --data /tmp/pk.db --sock /tmp/pk.state.sock >/tmp/picowald.log 2>&1 &
PW_PID=$!
sleep 1
echo "=== picowald up pid=$PW_PID ==="

nohup ./bin/picohost --state-sock /tmp/pk.state.sock --data /tmp/pk.db --sock /tmp/pk.sock --node-id node-a >/tmp/picohost.log 2>&1 &
PK_PID=$!
sleep 1
echo "=== picohost up pid=$PK_PID ==="

cleanup() {
    kill "$PK_PID" 2>/dev/null || true
    wait "$PK_PID" 2>/dev/null || true
    kill "$PW_PID" 2>/dev/null || true
    wait "$PW_PID" 2>/dev/null || true
}
trap cleanup EXIT

MY_UID=$(id -u)
MY_GID=$(id -g)
if [ "$MY_UID" = "0" ]; then MY_UID=12000; MY_GID=12000; fi

echo "=== apply alpha ==="
./bin/picoctl --sock /tmp/pk.sock capsules apply alpha \
    --uid "$MY_UID" --gid "$MY_GID" \
    --www /tmp/pkroot/alpha/www \
    --exec /tmp/fake_capsule \
    --port http:18080:alpha.local

sleep 4
echo "=== check alpha is running ==="
pgrep -f "fake_capsule" | head -5 || true
PIDS_BEFORE=$(pgrep -cf "fake_capsule" || true)
PIDS_BEFORE=${PIDS_BEFORE:-0}
if [ "$PIDS_BEFORE" -lt 1 ]; then
    echo "FAIL: no fake_capsule running"
    echo "--- picowald log ---"; cat /tmp/picowald.log
    echo "--- picohost log ---"; cat /tmp/picohost.log
    echo "--- alpha log ---"; cat /tmp/picocluster-logs/alpha.log 2>/dev/null || true
    exit 1
fi
echo "alpha PIDs: $PIDS_BEFORE"

echo "=== move alpha away from node-a ==="
./bin/picoctl --sock /tmp/pk.sock placements apply alpha \
    --target node-b=127.0.0.1
sleep 4
PIDS_REMOTE=$(pgrep -cf "fake_capsule" || true)
PIDS_REMOTE=${PIDS_REMOTE:-0}
if [ "$PIDS_REMOTE" -gt 0 ]; then
    echo "FAIL: capsule still running after remote placement"
    cat /tmp/picohost.log
    exit 1
fi

echo "=== move alpha back to node-a ==="
./bin/picoctl --sock /tmp/pk.sock placements apply alpha \
    --target node-a=127.0.0.1
sleep 4
PIDS_LOCAL=$(pgrep -cf "fake_capsule" || true)
PIDS_LOCAL=${PIDS_LOCAL:-0}
if [ "$PIDS_LOCAL" -lt 1 ]; then
    echo "FAIL: capsule did not restart after local placement"
    cat /tmp/picohost.log
    exit 1
fi

echo "=== capsule log ==="
cat /tmp/picocluster-logs/alpha.log

echo "=== disable alpha ==="
./bin/picoctl --sock /tmp/pk.sock capsules apply alpha \
    --uid "$MY_UID" --gid "$MY_GID" \
    --www /tmp/pkroot/alpha/www \
    --exec /tmp/fake_capsule \
    --port http:18080:alpha.local \
    --disabled
sleep 4
PIDS_AFTER=$(pgrep -cf "fake_capsule" || true)
PIDS_AFTER=${PIDS_AFTER:-0}
if [ "$PIDS_AFTER" -gt 0 ]; then
    echo "FAIL: $PIDS_AFTER fake_capsule still alive after disable"
    cat /tmp/picohost.log
    exit 1
fi
echo "=== alpha terminated correctly ==="

echo "=== re-enable, verify respawn ==="
./bin/picoctl --sock /tmp/pk.sock capsules apply alpha \
    --uid "$MY_UID" --gid "$MY_GID" \
    --www /tmp/pkroot/alpha/www \
    --exec /tmp/fake_capsule \
    --port http:18080:alpha.local
sleep 4
PIDS_RESPAWN=$(pgrep -cf "fake_capsule" || true)
PIDS_RESPAWN=${PIDS_RESPAWN:-0}
if [ "$PIDS_RESPAWN" -lt 1 ]; then
    echo "FAIL: no respawn"
    cat /tmp/picohost.log
    exit 1
fi
echo "respawn ok"

echo "=== delete capsule card ==="
./bin/picoctl --sock /tmp/pk.sock capsules rm alpha
sleep 4
PIDS_FINAL=$(pgrep -cf "fake_capsule" || true)
PIDS_FINAL=${PIDS_FINAL:-0}
if [ "$PIDS_FINAL" -gt 0 ]; then
    echo "FAIL: $PIDS_FINAL still alive after card delete"
    exit 1
fi
echo "=== card-delete also stopped capsule ==="

echo "=== ALL OK ==="
