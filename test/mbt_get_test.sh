#!/bin/sh
# usage: mbt_get_test.sh mbt-get mbt-torrent
# mbt-get: -F adds no public trackers, and a short fetch shows its real rate.
set -u
GET=$1
TORRENT=$2
DIR=$(mktemp -d)
trap 'rm -rf "$DIR"' EXIT

fail() {
	echo "mbt_get: $1" >&2
	exit 1
}

echo data > "$DIR/file"
"$TORRENT" create -o "$DIR/file.torrent" "$DIR/file" >/dev/null 2>&1 || fail "create"
mkdir "$DIR/out"
timeout 3 "$GET" -d -F -L -q -o "$DIR/out" "$DIR/file.torrent" > "$DIR/log" 2>&1
grep -q "announcing to tracker" "$DIR/log" && fail "announced with -F"
grep -q "listening on port" "$DIR/log" || fail "no log: $(head -3 "$DIR/log")"

# A short fetch from a seed on this host. LSD finds the seed. The rate is
# over the time taken, not over the whole 10 s window.
mkdir "$DIR/seed" "$DIR/leech"
dd if=/dev/urandom of="$DIR/seed/pkg" bs=1024 count=1433 2>/dev/null
"$TORRENT" create -o "$DIR/pkg.torrent" "$DIR/seed/pkg" >/dev/null 2>&1 || fail "create pkg"
"$GET" -S -F -q -o "$DIR/seed" "$DIR/pkg.torrent" >/dev/null 2>&1 &
SEED=$!
trap 'kill $SEED 2>/dev/null; rm -rf "$DIR"' EXIT
sleep 1
timeout 30 "$GET" -F -o "$DIR/leech" "$DIR/pkg.torrent" 2>&1 | tr '\r' '\n' > "$DIR/fetch"
cmp -s "$DIR/seed/pkg" "$DIR/leech/pkg" || fail "fetch: $(tail -3 "$DIR/fetch")"
SUM=$(grep "download complete" "$DIR/fetch")
case $SUM in
*"pkg, 1433 KB in "*) ;;
*) fail "summary: $SUM" ;;
esac
# 1433 KB over the 10 s window shows 143 KB/s.
LAST=$(grep "pieces," "$DIR/fetch" | tail -1 | sed 's/.* \([0-9]*\) KB\/s.*/\1/')
[ "$LAST" -gt 300 ] || fail "meter: $LAST KB/s"
echo "mbt_get: ok"
