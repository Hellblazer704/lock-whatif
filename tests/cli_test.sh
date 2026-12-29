#!/bin/sh
# End to end: record, report, predict. Usage: cli_test.sh BIN_DIR
set -eu
bin=$1
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
fail() { echo "FAIL: $1"; exit 1; }

"$bin/lock-whatif" record -o "$tmp/t" -- "$bin/lwi-workloads" decoy before 2>/dev/null
"$bin/lock-whatif" report "$tmp/t" --html "$tmp/t.html" > "$tmp/report"
grep -q 'index_lock' "$tmp/report" || fail "report does not name index_lock"
grep -q 'Moving work out of .*index_lock.* helps most' "$tmp/report" || fail "wrong lock on top"
grep -q '</html>' "$tmp/t.html" || fail "no timeline"
"$bin/lock-whatif" predict "$tmp/t" --move-out index_lock=90% > "$tmp/predicted"
# How much the fix brings depends on how fast this machine hands a lock over; that it brings a
# good deal does not.
sed -n 's/^Predicted speedup: \([0-9.]*\)x.*/\1/p' "$tmp/predicted" |
  awk '{ ok = $1 >= 1.2 && $1 <= 3 } END { exit !ok }' || { cat "$tmp/predicted"; fail "prediction out of range"; }
"$bin/lock-whatif" predict "$tmp/t" --cores 1 --shorten index_lock=80% | grep -q 'Predicted speedup' || fail "--cores"

# Without symbols, different locks must still be told apart.
if command -v strip > /dev/null; then
  strip -o "$tmp/stripped" "$bin/lwi-workloads"
  "$bin/lock-whatif" record -o "$tmp/s" -- "$tmp/stripped" decoy before 2>/dev/null
  [ "$("$bin/lock-whatif" report "$tmp/s" | grep -c '^ *[0-9]*  lock at stripped+0x')" = 2 ] || {
    "$bin/lock-whatif" report "$tmp/s"
    fail "stripped locks merged"
  }
fi

expect() { # status, then arguments
  want=$1; shift
  got=0; "$bin/lock-whatif" "$@" >/dev/null 2>&1 || got=$?
  [ "$got" = "$want" ] || fail "'$*' exited with $got, not $want"
}
expect 2
expect 0 --help
expect 2 nonsense
expect 2 record
expect 127 record -o "$tmp/x" /no/such/program
expect 3 record -o "$tmp/x" -- sh -c 'exit 3'
expect 1 report "$tmp/missing"
expect 2 predict "$tmp/t"
expect 2 predict "$tmp/t" --split nolock=4
expect 2 predict "$tmp/t" --split index_lock=1
expect 2 predict "$tmp/t" --shorten index_lock=200%
expect 2 predict "$tmp/t" --shorten _lock=50%
mkdir "$tmp/mine"; echo keep > "$tmp/mine/file"
expect 1 record -o "$tmp/mine" true
[ -f "$tmp/mine/file" ] || fail "record deleted a foreign directory"
echo "ok"
