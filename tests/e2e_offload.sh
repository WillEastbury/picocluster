#!/bin/bash
# e2e_offload — end-to-end TLS 1.3 offload test.
# Mint Ed25519 cert with picocert, deploy a plaintext capsule under
# picohost, point picoproxy --tls-offload at it, and verify a real
# openssl s_client handshake reaches the upstream plaintext server.
set -euo pipefail
cd "$(dirname "$0")/.."

BIN=$PWD/bin
TMP=$(mktemp -d /tmp/pcoffload.XXXXXX)
DB=$TMP/state.db
STATE_SOCK=$TMP/pk.state.sock
SOCK=$TMP/pk.sock
LOG=$TMP/proxy.log
PKLOG=$TMP/pk.log
PWLOG=$TMP/wald.log

cleanup() {
  set +e
  [ -n "${PROXY_PID:-}" ] && kill $PROXY_PID 2>/dev/null
  [ -n "${PK_PID:-}" ]    && kill $PK_PID    2>/dev/null
  [ -n "${PW_PID:-}" ]    && kill $PW_PID    2>/dev/null
  pkill -f "$TMP/cap_gamma.sh" 2>/dev/null
  pkill -f "nc -l -p 18301"    2>/dev/null
  sleep 0.3
  rm -rf "$TMP"
}
trap cleanup EXIT

# --- mint Ed25519 cert ---
mkdir -p "$TMP/tls"
"$BIN/picocert" gamma gamma.local "$TMP/tls" >/dev/null
[ -s "$TMP/tls/gamma.local/server.crt" ] || {
  # picocert writes to flat dir; cert_store expects <host>/server.{crt,key}
  mkdir -p "$TMP/tls/gamma.local"
  mv "$TMP/tls/server.crt" "$TMP/tls/server.key" "$TMP/tls/gamma.local/"
}

# --- capsule script: plaintext HTTP on $PICOWEB_PORT (default 18301) ---
cat > "$TMP/cap_gamma.sh" <<'EOF'
#!/bin/bash
PORT="${PICOWEB_PORT:-18301}"
while true; do
  RESP=$'HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 17\r\nConnection: close\r\n\r\nhello from gamma\n'
  printf '%s' "$RESP" | nc -l -p "$PORT" -q 1 -w 5 >/dev/null
done
EOF
chmod +x "$TMP/cap_gamma.sh"
mkdir -p "$TMP/pkroot"

# --- start picowald + picohost ---
"$BIN/picowald" --data "$DB" --sock "$STATE_SOCK" >"$PWLOG" 2>&1 &
PW_PID=$!
sleep 1

"$BIN/picohost" --state-sock "$STATE_SOCK" --data "$DB" --sock "$SOCK" >"$PKLOG" 2>&1 &
PK_PID=$!
sleep 1

MY_UID=$(id -u); MY_GID=$(id -g)

# Register capsule. Listener proto is https-offload — picoproxy will
# terminate TLS for this host and forward plaintext to 127.0.0.1:18301.
"$BIN/picoctl" --sock "$SOCK" capsules apply gamma \
    --uid "$MY_UID" --gid "$MY_GID" \
    --www "$TMP/pkroot" --exec "$TMP/cap_gamma.sh" \
    --port https-offload:18301:gamma.local >/dev/null

sleep 2

# --- start picoproxy with TLS offload on :18443 ---
"$BIN/picoproxy" --state-sock "$STATE_SOCK" --data "$DB" --tls-offload 18443 --certs-dir "$TMP/tls" \
    >"$LOG" 2>&1 &
PROXY_PID=$!
sleep 1

# Sanity: capsule plaintext upstream is alive.
echo "=== plaintext upstream sanity ==="
PLAIN=$(curl -s --max-time 3 -H 'Host: gamma.local' http://127.0.0.1:18301/ || true)
echo "  $PLAIN"
[[ "$PLAIN" == *"hello from gamma"* ]] || {
  echo "FAIL: capsule plaintext upstream not responding"
  echo "--- pk log ---"; tail -30 "$PKLOG"; exit 1; }

# Capsule will need to be re-launched because the test consumed its
# single accept. Wait for the supervisor restart.
sleep 1

echo "=== TLS handshake via openssl s_client ==="
REQ=$'GET / HTTP/1.1\r\nHost: gamma.local\r\nConnection: close\r\n\r\n'
RESP=$(printf '%s' "$REQ" | \
       openssl s_client -connect 127.0.0.1:18443 \
                        -servername gamma.local \
                        -CAfile "$TMP/tls/gamma.local/server.crt" \
                        -verify_return_error \
                        -quiet -ign_eof 2>"$TMP/sclient.err" || true)
echo "--- response ---"
echo "$RESP" | tail -3
if echo "$RESP" | grep -q 'hello from gamma'; then
  echo "=== TLS OFFLOAD OK ==="
  exit 0
fi
echo "=== FAIL ==="
echo "--- s_client stderr ---"; tail -20 "$TMP/sclient.err"
echo "--- picoproxy log ---";   tail -30 "$LOG"
echo "--- picohost log ---";    tail -20 "$PKLOG"
echo "--- picowald log ---";    tail -20 "$PWLOG"
exit 1
