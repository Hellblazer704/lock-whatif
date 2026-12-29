#!/bin/sh
# Slowdown caused by recording, for one thread at several lock rates. Usage: overhead.sh BIN_DIR
set -eu
bin=$(cd "$1" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
median() { sort -n | awk '{v[NR]=$1} END {print v[int((NR+1)/2)]}'; }
echo "locks/s   alone ns   recorded ns   slowdown"
for rounds in 0 400 1600 8000 40000; do
  : > "$tmp/a"; : > "$tmp/b"
  for _ in 1 2 3 4 5; do
    "$bin/lwi-overhead" $rounds >> "$tmp/a"
    mkdir "$tmp/t"
    LD_PRELOAD=$bin/liblockwhatif.so LOCK_WHATIF_DIR=$tmp/t "$bin/lwi-overhead" $rounds >> "$tmp/b"
    rm -r "$tmp/t"
  done
  awk -v a="$(median < "$tmp/a")" -v b="$(median < "$tmp/b")" \
    'BEGIN { printf "%-9.0f %8.1f %13.1f %9.1f%%\n", 1e9/a, a, b, (b/a-1)*100 }'
done
