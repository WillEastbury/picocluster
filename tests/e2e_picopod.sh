#!/bin/bash
# e2e_picopod.sh — store-only zip rootfs deploy + picohost launch.

set -e
cd /mnt/c/source/picocluster

if ! unshare -Urmpf sh -c 'mount -t proc proc /proc' >/dev/null 2>&1; then
    echo "SKIP: user/mount/pid namespaces unavailable on this host"
    exit 0
fi

rm -rf /tmp/picopod-e2e /tmp/picocluster-logs/pod.log
mkdir -p /tmp/picopod-e2e/src/app /tmp/picopod-e2e/root-parent /tmp/picocluster-logs

cat >/tmp/picopod-e2e/payload.c <<'C'
#include <unistd.h>
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    const char msg[] = "picopod capsule alive\n";
    ssize_t ignored = write(1, msg, sizeof msg - 1);
    (void)ignored;
    for (;;) sleep(1);
    return 0;
}
C
cc -static -Os /tmp/picopod-e2e/payload.c -o /tmp/picopod-e2e/src/app/payload

python3 - <<'PY'
import os
import zipfile
with zipfile.ZipFile('/tmp/picopod-e2e/rootfs.zip', 'w', compression=zipfile.ZIP_STORED) as z:
    for root, dirs, files in os.walk('/tmp/picopod-e2e/src'):
        for f in files:
            p = os.path.join(root, f)
            z.write(p, os.path.relpath(p, '/tmp/picopod-e2e/src'))
PY

echo "=== direct picopod unpack ==="
./bin/picopod unpack --zip /tmp/picopod-e2e/rootfs.zip --rootfs /tmp/picopod-e2e/direct-root
test -x /tmp/picopod-e2e/direct-root/app/payload

rm -f /tmp/pod.db /tmp/pod.db.node-id /tmp/pod.sock /tmp/pod.state.sock /tmp/picohost-picopod.log /tmp/picowald-picopod.log

WALD_PID=
HOST_PID=
cleanup() {
    [ -n "$HOST_PID" ] && { kill "$HOST_PID" 2>/dev/null || true; wait "$HOST_PID" 2>/dev/null || true; }
    [ -n "$WALD_PID" ] && { kill "$WALD_PID" 2>/dev/null || true; wait "$WALD_PID" 2>/dev/null || true; }
}
trap cleanup EXIT

nohup ./bin/picowald --data /tmp/pod.db --sock /tmp/pod.state.sock \
    >/tmp/picowald-picopod.log 2>&1 &
WALD_PID=$!
sleep 1

PICOHOST_PICOPOD=/mnt/c/source/picocluster/bin/picopod \
    nohup ./bin/picohost --state-sock /tmp/pod.state.sock --data /tmp/pod.db --sock /tmp/pod.sock \
    >/tmp/picohost-picopod.log 2>&1 &
HOST_PID=$!
sleep 1

MY_UID=$(id -u)
MY_GID=$(id -g)
if [ "$MY_UID" = "0" ]; then MY_UID=12000; MY_GID=12000; fi

echo "=== apply picopod capsule ==="
./bin/picoctl --sock /tmp/pod.sock capsules apply pod \
    --uid "$MY_UID" --gid "$MY_GID" \
    --www / \
    --exec /app/payload \
    --bundle /tmp/picopod-e2e/rootfs.zip \
    --rootfs /tmp/picopod-e2e/root-parent/pod-root \
    --port http:18191:pod.local

sleep 4
if ! grep -q "picopod capsule alive" /tmp/picocluster-logs/pod.log; then
    echo "FAIL: capsule did not run from picopod rootfs"
    echo "--- picohost log ---"; cat /tmp/picohost-picopod.log
    echo "--- picowald log ---"; cat /tmp/picowald-picopod.log
    echo "--- pod log ---"; cat /tmp/picocluster-logs/pod.log 2>/dev/null || true
    exit 1
fi

echo "=== delete picopod capsule ==="
./bin/picoctl --sock /tmp/pod.sock capsules rm pod
sleep 7
if pgrep -f "/app/payload" >/dev/null; then
    echo "FAIL: payload still alive after capsule delete"
    exit 1
fi

echo "=== PICO POD OK ==="
