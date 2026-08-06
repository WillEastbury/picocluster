#!/bin/bash
set -e
cd /mnt/c/source/picocluster
rm -rf /tmp/arts /tmp/site /tmp/site2
mkdir -p /tmp/site
echo '<h1>hello</h1>' > /tmp/site/index.html
echo 'body{}' > /tmp/site/main.css

echo '=== push (first time) ==='
OUT=$(./bin/picoctl --artifact-root /tmp/arts artifact push /tmp/site)
echo "$OUT"
DIGEST=$(echo "$OUT" | head -1)
[ ${#DIGEST} -eq 64 ] || { echo FAIL bad digest; exit 1; }

echo '=== push (idempotent, same content) ==='
OUT2=$(./bin/picoctl --artifact-root /tmp/arts artifact push /tmp/site)
DIGEST2=$(echo "$OUT2" | head -1)
[ "$DIGEST" = "$DIGEST2" ] || { echo FAIL not idempotent; exit 1; }

echo '=== verify extracted contents ==='
diff -r /tmp/site /tmp/arts/$DIGEST || { echo FAIL contents differ; exit 1; }

echo '=== different content produces different digest ==='
cp -r /tmp/site /tmp/site2
echo 'change' >> /tmp/site2/index.html
OUT3=$(./bin/picoctl --artifact-root /tmp/arts artifact push /tmp/site2)
DIGEST3=$(echo "$OUT3" | head -1)
[ "$DIGEST" != "$DIGEST3" ] || { echo FAIL same digest for different content; exit 1; }

echo '=== ls shows both ==='
./bin/picoctl --artifact-root /tmp/arts artifact ls | sort

echo '=== capsule can reference artifact wwwroot ==='
rm -f /tmp/pk.db /tmp/pk.db.node-id /tmp/pk.sock /tmp/pk.state.sock
./bin/picowald --data /tmp/pk.db --sock /tmp/pk.state.sock >/tmp/pk-wald.log 2>&1 &
PW=$!
sleep 1
./bin/picohost --state-sock /tmp/pk.state.sock --data /tmp/pk.db --sock /tmp/pk.sock >/tmp/pk.log 2>&1 &
PK=$!
sleep 1
./bin/picoctl --sock /tmp/pk.sock capsules apply web \
    --uid 1000 --gid 1000 --www /tmp/arts/$DIGEST --exec /bin/true \
    --port http:18180:web.local >/dev/null
./bin/picoctl --sock /tmp/pk.sock capsules get web
kill $PK 2>/dev/null
wait $PK 2>/dev/null || true
kill $PW 2>/dev/null
wait $PW 2>/dev/null || true

echo '=== rm ==='
./bin/picoctl --artifact-root /tmp/arts artifact rm $DIGEST
./bin/picoctl --artifact-root /tmp/arts artifact rm $DIGEST3
N=$(./bin/picoctl --artifact-root /tmp/arts artifact ls | wc -l)
[ "$N" = "0" ] || { echo FAIL not empty after rm; exit 1; }

echo '=== ALL OK ==='
