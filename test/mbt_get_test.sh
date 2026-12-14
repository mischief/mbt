#!/bin/sh
# usage: mbt_get_test.sh mbt-get mbt-torrent
# mbt-get: -F adds no public trackers, a short fetch shows its real rate, and
# -m fetches only the metadata. mbt-torrent create -H makes the golden torrent
# of the pirateface packing standard.
set -u
GET=$1
TORRENT=$2
DIR=$(mktemp -d)
trap 'rm -rf "$DIR"' EXIT

fail() {
	echo "mbt_get: $1" >&2
	exit 1
}

mkdir -p "$DIR/golden/a"
head -c 16385 /dev/zero | tr '\0' x > "$DIR/golden/a/b"
printf hello > "$DIR/golden/a.txt"
"$TORRENT" create -H -o "$DIR/golden.torrent" "$DIR/golden" >/dev/null 2>&1 || fail "create -H"
MAG=$("$TORRENT" magnet "$DIR/golden.torrent" | tr A-F a-f)
case $MAG in
"magnet:?xt=urn:btih:d43217e5af66216a8e48ce8c10d05fd9d2aa1909&xt=urn:btmh:1220d32a8c1e6387e894af6f1edea849b007500cd690e549a847f52abc1355b2df98&dn=golden") ;;
*) fail "create -H: $MAG" ;;
esac
"$TORRENT" create -H -p 64 "$DIR/golden" >/dev/null 2>&1 && fail "create -H took -p"
"$TORRENT" create -2 -o "$DIR/golden2.torrent" "$DIR/golden" >/dev/null 2>&1 || fail "create -2"
"$TORRENT" show "$DIR/golden2.torrent" | grep -q "(v2 only)" || fail "create -2: not v2-only"

echo data > "$DIR/file"
"$TORRENT" create -o "$DIR/file.torrent" "$DIR/file" >/dev/null 2>&1 || fail "create"
mkdir "$DIR/out"
timeout 1 "$GET" -d -F -L -q -o "$DIR/out" "$DIR/file.torrent" > "$DIR/log" 2>&1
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

# -m: only the metadata, from the seed, as <infohash>.torrent.
mkdir "$DIR/meta"
MAG=$("$TORRENT" magnet "$DIR/pkg.torrent")
IH=$(echo "$MAG" | sed "s/.*btih:\([0-9A-Fa-f]*\).*/\1/")
OUT=$(timeout 30 "$GET" -m -F -q -o "$DIR/meta" "$IH" 2>"$DIR/metalog") ||
	fail "-m: $(tail -3 "$DIR/metalog")"
[ "$OUT" = "$DIR/meta/$IH.torrent" ] || fail "-m printed $OUT"
[ "$("$TORRENT" magnet "$OUT")" = "$MAG" ] || fail "-m: other metadata"
[ -z "$(ls "$DIR/meta" | grep -v torrent)" ] || fail "-m wrote data"
"$GET" -m -F -q -o "$DIR/meta" "$DIR/pkg.torrent" 2>/dev/null && fail "-m took a .torrent"
echo "mbt_get: ok"
