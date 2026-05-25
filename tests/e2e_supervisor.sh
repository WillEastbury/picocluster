#!/bin/bash
# e2e_supervisor.sh — exercise picokube's spawn/reconcile/terminate path
# with a fake capsule binary.

set -e
cd /mnt/c/source/picocluster

pkill -9 -f picokube 2>/dev/null || true
rm -f /tmp/pk.db /tmp/pk.sock
rm -rf /tmp/pkroot
mkdir -p /tmp/pkroot/alpha/www
mkdir -p /tmp/pkroot/beta/www
mkdir -p /tmp/picocluster-logs

cc -O2 -Wall tests/fake_capsule.c -o /tmp/fake_capsule
chmod 755 /tmp/fake_capsule

nohup ./bin/picokube --data /tmp/pk.db --sock /tmp/pk.sock >/tmp/picokube.log 2>&1 &
PK_PID=$!
disown
sleep 1
echo "=== picokube up pid=$PK_PID ==="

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
PIDS_BEFORE=$(pgrep -cf "fake_capsule" || echo 0)
if [ "$PIDS_BEFORE" -lt 1 ]; then
    echo "FAIL: no fake_capsule running"
    echo "--- picokube log ---"; cat /tmp/picokube.log
    echo "--- alpha log ---"; cat /tmp/picocluster-logs/alpha.log 2>/dev/null || true
    kill $PK_PID 2>/dev/null || true
    exit 1
fi
echo "alpha PIDs: $PIDS_BEFORE"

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
PIDS_AFTER=$(pgrep -cf "fake_capsule" || echo 0)
if [ "$PIDS_AFTER" -gt 0 ]; then
    echo "FAIL: $PIDS_AFTER fake_capsule still alive after disable"
    cat /tmp/picokube.log
    kill $PK_PID 2>/dev/null || true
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
PIDS_RESPAWN=$(pgrep -cf "fake_capsule" || echo 0)
if [ "$PIDS_RESPAWN" -lt 1 ]; then
    echo "FAIL: no respawn"
    cat /tmp/picokube.log
    kill $PK_PID 2>/dev/null || true
    exit 1
fi
echo "respawn ok"

echo "=== delete capsule card ==="
./bin/picoctl --sock /tmp/pk.sock capsules rm alpha
sleep 4
PIDS_FINAL=$(pgrep -cf "fake_capsule" || echo 0)
if [ "$PIDS_FINAL" -gt 0 ]; then
    echo "FAIL: $PIDS_FINAL still alive after card delete"
    kill $PK_PID 2>/dev/null || true
    exit 1
fi
echo "=== card-delete also stopped capsule ==="

echo "=== shutdown picokube ==="
kill $PK_PID
wait $PK_PID 2>/dev/null || true

echo "=== ALL OK ==="
