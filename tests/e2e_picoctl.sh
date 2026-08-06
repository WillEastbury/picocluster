#!/bin/bash
set -e
cd /mnt/c/source/picocluster
rm -f /tmp/pk.db /tmp/pk.db.node-id /tmp/pk.sock /tmp/pk.state.sock

nohup ./bin/picowald --data /tmp/pk.db --sock /tmp/pk.state.sock >/tmp/picowald.log 2>&1 &
PW=$!
sleep 1

nohup ./bin/picohost --state-sock /tmp/pk.state.sock --data /tmp/pk.db --sock /tmp/pk.sock >/tmp/picohost.log 2>&1 &
PK=$!
sleep 1

cleanup() {
    kill "$PK" 2>/dev/null || true
    wait "$PK" 2>/dev/null || true
    kill "$PW" 2>/dev/null || true
    wait "$PW" 2>/dev/null || true
}
trap cleanup EXIT

echo '=== version ==='
./bin/picoctl --sock /tmp/pk.sock version

echo '=== ls (empty) ==='
./bin/picoctl --sock /tmp/pk.sock capsules ls

echo '=== apply alpha ==='
./bin/picoctl --sock /tmp/pk.sock capsules apply alpha \
    --uid 12000 --gid 12000 \
    --www /srv/alpha/www --exec /usr/local/bin/picoweb \
    --volume /srv/alpha/state.db \
    --port http:18080:alpha.example.com \
    --port https-offload:18443:alpha.example.com

echo '=== apply beta ==='
./bin/picoctl --sock /tmp/pk.sock capsules apply beta \
    --uid 12001 --gid 12001 \
    --www /srv/beta/www --exec /usr/local/bin/picoweb \
    --port http:19080

echo '=== ls ==='
./bin/picoctl --sock /tmp/pk.sock capsules ls

echo '=== get alpha ==='
./bin/picoctl --sock /tmp/pk.sock capsules get alpha

echo '=== place alpha ==='
./bin/picoctl --sock /tmp/pk.sock placements apply alpha \
    --target node-a=127.0.0.1 --target node-b=10.0.0.2
./bin/picoctl --sock /tmp/pk.sock placements get alpha
./bin/picoctl --sock /tmp/pk.sock placements ls

echo '=== rm beta ==='
./bin/picoctl --sock /tmp/pk.sock capsules rm beta

echo '=== ls after rm ==='
./bin/picoctl --sock /tmp/pk.sock capsules ls

echo '=== get missing ==='
./bin/picoctl --sock /tmp/pk.sock capsules get beta && echo BAD || echo "expected fail: exit=$?"

echo '=== restart picohost, persistence check ==='
kill "$PK"
wait "$PK" 2>/dev/null || true
sleep 1
nohup ./bin/picohost --state-sock /tmp/pk.state.sock --data /tmp/pk.db --sock /tmp/pk.sock >>/tmp/picohost.log 2>&1 &
PK=$!
sleep 1
./bin/picoctl --sock /tmp/pk.sock capsules get alpha

echo '=== ALL OK ==='
