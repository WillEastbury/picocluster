#!/bin/bash
set -e
cd /mnt/c/source/picocluster
make 2>&1 | tail -3
for t in tests/e2e_*.sh; do
  echo "=== $t ==="
  bash "$t" 2>&1 | tail -3
done
