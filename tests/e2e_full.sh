#!/bin/bash
# e2e_full.sh — end-to-end smoke covering every shipped component.
#
# Boots picowald + picohost + picoproxy, deploys an artifact, applies
# two capsules, drives traffic through the proxy by Host header, kills
# a capsule and verifies the supervisor restarts it, restarts
# picohost and verifies state survives (picowald, not picohost, owns
# it), exercises picowald --check / --dump-pack / --backup, then
# validates that backup + restart yields the same routes.

set -e
cd /mnt/c/source/picocluster

rm -f  /tmp/pk.db /tmp/pk.db.bk /tmp/pk.db.lkg /tmp/pk.db.node-id /tmp/pk.sock /tmp/pk.state.sock
rm -rf /tmp/arts /tmp/pkroot /tmp/site /tmp/picocluster-logs
mkdir -p /tmp/pkroot /tmp/picocluster-logs /tmp/site
echo '<h1>alpha</h1>' > /tmp/site/index.html

cc -O2 -Wall tests/tiny_http.c -o /tmp/tiny_http
cat > /tmp/cap_alpha.sh <<'EOF'
#!/bin/bash
exec /tmp/tiny_http --name alpha "$@"
EOF
cat > /tmp/cap_beta.sh <<'EOF'
#!/bin/bash
exec /tmp/tiny_http --name beta "$@"
EOF
chmod 755 /tmp/cap_alpha.sh /tmp/cap_beta.sh

PW=
PK=
PX=
cleanup() {
    [ -n "$PK" ] && { kill "$PK" 2>/dev/null || true; wait "$PK" 2>/dev/null || true; }
    [ -n "$PX" ] && { kill "$PX" 2>/dev/null || true; wait "$PX" 2>/dev/null || true; }
    [ -n "$PW" ] && { kill "$PW" 2>/dev/null || true; wait "$PW" 2>/dev/null || true; }
}
trap cleanup EXIT

# ---- start daemons ----
./bin/picowald  --data /tmp/pk.db --sock /tmp/pk.state.sock        >/tmp/picowald.log   2>&1 &
PW=$!; sleep 1
./bin/picohost  --state-sock /tmp/pk.state.sock --data /tmp/pk.db --sock /tmp/pk.sock >/tmp/picohost.log  2>&1 &
PK=$!; sleep 1
./bin/picoproxy --state-sock /tmp/pk.state.sock --data /tmp/pk.db --http 18988         >/tmp/picoproxy.log 2>&1 &
PX=$!; sleep 1

MY_UID=$(id -u); MY_GID=$(id -g)
[ "$MY_UID" = "0" ] && MY_UID=12000 && MY_GID=12000

# ---- push an artifact and reference it from a capsule ----
echo '=== artifact ==='
DIGEST=$(./bin/picoctl --artifact-root /tmp/arts artifact push /tmp/site | head -1)
echo "digest=$DIGEST"
[ ${#DIGEST} -eq 64 ] || { echo FAIL; exit 1; }

./bin/picoctl --sock /tmp/pk.sock capsules apply alpha \
    --uid "$MY_UID" --gid "$MY_GID" --www /tmp/arts/$DIGEST \
    --exec /tmp/cap_alpha.sh --port http:18201:alpha.local >/dev/null
./bin/picoctl --sock /tmp/pk.sock capsules apply beta \
    --uid "$MY_UID" --gid "$MY_GID" --www /tmp/pkroot \
    --exec /tmp/cap_beta.sh  --port http:18202:beta.local  >/dev/null
sleep 3
kill -HUP $PX; sleep 1

# ---- traffic ----
echo '=== curl alpha via proxy ==='
A=$(curl -s -H 'Host: alpha.local' http://127.0.0.1:18988/)
echo "$A"
[[ "$A" == *"hello from alpha"* ]] || { echo FAIL alpha; exit 1; }

echo '=== curl beta via proxy ==='
B=$(curl -s -H 'Host: beta.local'  http://127.0.0.1:18988/)
echo "$B"
[[ "$B" == *"hello from beta"* ]] || { echo FAIL beta; exit 1; }

# ---- crash a capsule, verify supervisor restarts it ----
echo '=== crash alpha (SIGKILL its tiny_http) ==='
ALPHA_PID=$(pgrep -fo 'tiny_http --name alpha' || true)
[ -n "$ALPHA_PID" ] || { echo FAIL no alpha pid; exit 1; }
kill -9 $ALPHA_PID
sleep 3
NEW_PID=$(pgrep -fo 'tiny_http --name alpha' || true)
[ -n "$NEW_PID" ] && [ "$NEW_PID" != "$ALPHA_PID" ] || { echo "FAIL no restart (old=$ALPHA_PID new=$NEW_PID)"; exit 1; }
echo "restart ok: $ALPHA_PID -> $NEW_PID"

# ---- restart picohost, verify state survives in picowald ----
echo '=== restart picohost ==='
kill "$PK"; wait "$PK" 2>/dev/null || true
sleep 1
./bin/picohost --state-sock /tmp/pk.state.sock --data /tmp/pk.db --sock /tmp/pk.sock >/tmp/picohost2.log 2>&1 &
PK=$!; sleep 3

LS=$(./bin/picoctl --sock /tmp/pk.sock capsules ls)
echo "after-restart: $LS"
[[ "$LS" == *"\"name\":\"alpha\""* ]] || { echo FAIL alpha missing post-restart; exit 1; }
[[ "$LS" == *"\"name\":\"beta\""*  ]] || { echo FAIL beta missing post-restart; exit 1; }
PIDS=$(pgrep -cf tiny_http)
[ "$PIDS" -ge 2 ] || { echo "FAIL respawn count $PIDS"; exit 1; }

# ---- picowald mode coverage (one-shot modes, daemon stays up) ----
echo '=== picowald --check ==='
./bin/picowald --check --data /tmp/pk.db
echo '=== picowald --backup ==='
./bin/picowald --backup /tmp/pk.db.bk --data /tmp/pk.db
echo '=== picowald --dump-pack capsules ==='
./bin/picowald --dump-pack capsules --data /tmp/pk.db | head -c 200; echo

# ---- restore backup, verify same routes ----
# picowald is the sole owner of the state file, so it must be stopped
# before the file underneath it is swapped, then restarted so it
# picks up the restored content.
echo '=== stop picohost + picowald, swap to backup, restart ==='
kill "$PK"; wait "$PK" 2>/dev/null || true
kill "$PW"; wait "$PW" 2>/dev/null || true
cp /tmp/pk.db.bk /tmp/pk.db
./bin/picowald --data /tmp/pk.db --sock /tmp/pk.state.sock >/tmp/picowald2.log 2>&1 &
PW=$!; sleep 1
./bin/picohost --state-sock /tmp/pk.state.sock --data /tmp/pk.db --sock /tmp/pk.sock >/tmp/picohost3.log 2>&1 &
PK=$!; sleep 2
LS2=$(./bin/picoctl --sock /tmp/pk.sock capsules ls)
[[ "$LS2" == *"\"name\":\"alpha\""* ]] || { echo FAIL post-restore alpha; exit 1; }
echo "post-restore-ls: $LS2"

# ---- tls provisioning script ----
echo '=== tls provision ==='
./scripts/picohost-provision-tls gamma gamma.local /tmp/tls-gamma
[ -s /tmp/tls-gamma/server.crt ] && [ -s /tmp/tls-gamma/internal.spki ] || { echo FAIL tls; exit 1; }

echo '=== ALL OK ==='
