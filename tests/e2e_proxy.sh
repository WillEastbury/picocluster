#!/bin/bash
# e2e_proxy.sh — full data-flow: picohost spawns two HTTP capsules,
# picoproxy routes by Host: header. Curl hits proxy, sees both
# distinct responses depending on the Host header.

set -e
cd /mnt/c/source/picocluster

rm -f /tmp/pk.db /tmp/pk.db.node-id /tmp/pk.sock /tmp/pk.state.sock
rm -rf /tmp/pkroot
mkdir -p /tmp/pkroot /tmp/picocluster-logs

cc -O2 -Wall tests/tiny_http.c -o /tmp/tiny_http
# wrapper that injects --name so the capsule identifies itself
cat > /tmp/cap_alpha.sh <<'EOF'
#!/bin/bash
exec /tmp/tiny_http --name alpha "$@"
EOF
cat > /tmp/cap_beta.sh <<'EOF'
#!/bin/bash
exec /tmp/tiny_http --name beta "$@"
EOF
chmod 755 /tmp/cap_alpha.sh /tmp/cap_beta.sh

nohup ./bin/picowald --data /tmp/pk.db --sock /tmp/pk.state.sock >/tmp/picowald.log 2>&1 &
PW=$!; sleep 1
nohup ./bin/picohost  --state-sock /tmp/pk.state.sock --data /tmp/pk.db --sock /tmp/pk.sock --node-id node-b >/tmp/picohost.log  2>&1 &
PK=$!; sleep 1
nohup ./bin/picoproxy --state-sock /tmp/pk.state.sock --data /tmp/pk.db --node-id node-a --http 18888 >/tmp/picoproxy.log 2>&1 &
PX=$!; sleep 1

cleanup() {
    kill "$PK" "$PX" 2>/dev/null || true
    wait "$PK" "$PX" 2>/dev/null || true
    kill "$PW" 2>/dev/null || true
    wait "$PW" 2>/dev/null || true
}
trap cleanup EXIT

MY_UID=$(id -u); MY_GID=$(id -g)
[ "$MY_UID" = "0" ] && MY_UID=12000 && MY_GID=12000

./bin/picoctl --sock /tmp/pk.sock capsules apply alpha \
    --uid "$MY_UID" --gid "$MY_GID" --www /tmp/pkroot \
    --exec /tmp/cap_alpha.sh --port http:18101:alpha.local
./bin/picoctl --sock /tmp/pk.sock capsules apply beta \
    --uid "$MY_UID" --gid "$MY_GID" --www /tmp/pkroot \
    --exec /tmp/cap_beta.sh  --port http:18102:beta.local
./bin/picoctl --sock /tmp/pk.sock placements apply alpha --target node-b=localhost
./bin/picoctl --sock /tmp/pk.sock placements apply beta  --target node-b=localhost

sleep 4

# Force refresh
kill -HUP $PX
sleep 1

echo "=== curl alpha ==="
A=$(curl -s -H 'Host: alpha.local' http://127.0.0.1:18888/)
echo "$A"
echo "=== curl beta ==="
B=$(curl -s -H 'Host: beta.local'  http://127.0.0.1:18888/)
echo "$B"

ok=1
[[ "$A" == *"hello from alpha"* ]] || { echo "FAIL alpha"; ok=0; }
[[ "$B" == *"hello from beta"*  ]] || { echo "FAIL beta";  ok=0; }

echo "=== curl unknown host (expect connection close, empty body) ==="
U=$(curl -s -m 6 -H 'Host: nope.local' http://127.0.0.1:18888/ || true)
[ -z "$U" ] || { echo "FAIL: unknown host got body: $U"; ok=0; }

if [ "$ok" = "1" ]; then echo "=== ALL OK ==="; exit 0; fi
echo "--- picoproxy log ---"; cat /tmp/picoproxy.log
echo "--- picohost log ---";  cat /tmp/picohost.log
echo "--- picowald log ---";  cat /tmp/picowald.log
exit 1
