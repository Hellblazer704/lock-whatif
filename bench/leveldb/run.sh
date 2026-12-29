#!/bin/sh
# Checks a prediction on LevelDB. Its block cache is split into 16 shards, each with a mutex.
# This builds LevelDB twice, once with a single shard and once as released, records the first,
# predicts "split 16 ways", and compares with the second.
#
#   bench/leveldb/run.sh BIN_DIR [WORK_DIR]
set -eu
bin=$(cd "$1" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
work=${2:-$(mktemp -d)}
commit=29465588d3dfdc80fba5e198037582b8fdb5dd60
runs=${RUNS:-7}
reads=${READS:-150000}
mkdir -p "$work"
cd "$work"
if [ ! -d leveldb ]; then
  git init -q leveldb
  git -C leveldb fetch -q --depth 1 https://github.com/google/leveldb "$commit"
  git -C leveldb checkout -q FETCH_HEAD
fi
for bits in 0 4; do
  if [ ! -x "read_bench_$bits" ]; then
    rm -rf "src_$bits"
    cp -r leveldb "src_$bits"
    # A shift by 32 is undefined, so a single shard needs its own case.
    sed -i "s/kNumShardBits = 4/kNumShardBits = $bits/
            s/return hash >> (32 - kNumShardBits);/return kNumShardBits == 0 ? 0 : hash >> (32 - kNumShardBits);/" \
      "src_$bits/util/cache.cc"
    cmake -S "src_$bits" -B "build_$bits" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DLEVELDB_BUILD_TESTS=OFF -DLEVELDB_BUILD_BENCHMARKS=OFF > /dev/null
    cmake --build "build_$bits" -j --target leveldb > /dev/null
    c++ -O2 -g -std=c++17 "-Isrc_$bits/include" "$here/read_bench.cc" \
      "build_$bits/libleveldb.a" -lpthread -o "read_bench_$bits"
  fi
done
[ -d db ] || ./read_bench_4 fill db

now() { date +%s%N; }
median() { sort -n | awk '{v[NR]=$1} END {print (NR%2) ? v[(NR+1)/2] : (v[NR/2]+v[NR/2+1])/2}'; }
printf '%-8s %9s %9s %9s %10s %7s\n' threads '1 shard' '16 shards' measured predicted error
for threads in ${THREADS:-2 4 8}; do
  : > one; : > sixteen
  i=0
  while [ $i -lt "$runs" ]; do
    a=$(now); ./read_bench_0 read db "$threads" "$reads"; b=$(now)
    ./read_bench_4 read db "$threads" "$reads"; c=$(now)
    echo $(( (b - a) / 1000 )) >> one
    echo $(( (c - b) / 1000 )) >> sixteen
    i=$((i + 1))
  done
  "$bin/lock-whatif" record -o trace -- ./read_bench_0 read db "$threads" "$reads" 2> /dev/null
  # The cache mutex is the one taken in ShardedLRUCache/LRUCache code, util/cache.cc.
  lock=$("$bin/lock-whatif" report trace | sed -n 's/^ *[0-9]*  \(lock in [A-Za-z]*\) (cache.cc.*/\1/p' | head -1)
  "$bin/lock-whatif" report trace > "report_$threads.txt"
  predicted=$("$bin/lock-whatif" predict trace --split "$lock=16" | sed -n 's/^Predicted speedup: \([0-9.]*\)x.*/\1/p')
  awk -v t="$threads" -v a="$(median < one)" -v b="$(median < sixteen)" -v p="$predicted" 'BEGIN {
    m = a / b; printf "%-8s %6.0f ms %6.0f ms %8.2fx %9.2fx %+6.1f%%\n", t, a/1000, b/1000, m, p, (p/m-1)*100 }'
done
