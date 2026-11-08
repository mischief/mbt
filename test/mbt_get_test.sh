#!/bin/sh
# usage: mbt_get_test.sh mbt-get mbt-torrent
# With -F, mbt-get adds no public trackers, so it announces to none.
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
echo "mbt_get: ok"
