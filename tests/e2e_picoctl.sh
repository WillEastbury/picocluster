#!/bin/bash
set -e
cd /mnt/c/source/picocluster
pkill -9 -f picokube 2>/dev/null || true
rm -f /tmp/pk.db /tmp/pk.sock
nohup ./bin/picokube --data /tmp/pk.db --sock /tmp/pk.sock >/tmp/picokube.log 2>&1 &
disown
sleep 1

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

echo '=== rm beta ==='
./bin/picoctl --sock /tmp/pk.sock capsules rm beta

echo '=== ls after rm ==='
./bin/picoctl --sock /tmp/pk.sock capsules ls

echo '=== get missing ==='
./bin/picoctl --sock /tmp/pk.sock capsules get beta && echo BAD || echo "expected fail: exit=$?"

echo '=== restart, persistence check ==='
pkill -9 -f picokube
sleep 1
nohup ./bin/picokube --data /tmp/pk.db --sock /tmp/pk.sock >>/tmp/picokube.log 2>&1 &
disown
sleep 1
./bin/picoctl --sock /tmp/pk.sock capsules get alpha

pkill -9 -f picokube
echo '=== ALL OK ==='
