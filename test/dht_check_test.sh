#!/bin/sh
# usage: dht_check_test.sh mbt-dhtd mbt-dht-check
# A private node with a dead bootstrap address, so no public traffic.
# The name makes the resolver run under the sandbox of the node.
set -u
DHTD=$1
CHECK=$2
PORT=$((20000 + $$ % 20000))
A=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
B=bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb
C=cccccccccccccccccccccccccccccccccccccccc
LIST=$(mktemp)

"$DHTD" -p "$PORT" -b localhost:1 2>/dev/null &
NODE=$!
trap 'kill $NODE 2>/dev/null; rm -f "$LIST"' EXIT
sleep 0.3

fail() {
	echo "dht_check: $1" >&2
	exit 1
}

"$CHECK" "127.0.0.1:$PORT" "$A" >/dev/null && fail "unknown hash passed"
OUT=$("$CHECK" -a 7777 "127.0.0.1:$PORT" "$A" "$B") || fail "announce failed: $OUT"
case $OUT in
"checked 2: peers 2, no peers 0, no reply 0, announced 2, node stores 2") ;;
*) fail "announce summary: $OUT" ;;
esac

printf '# list\n%s\n\n%s\n%s\n' "$A" "$B" "$C" > "$LIST"
OUT=$("$CHECK" -v -f "$LIST" "127.0.0.1:$PORT") && fail "partial list passed"
case $OUT in
*"$A peers 1 nodes"*) ;;
*) fail "per hash line: $OUT" ;;
esac
case $OUT in
*"checked 3: peers 2, no peers 1, no reply 0, node stores 2") ;;
*) fail "list summary: $OUT" ;;
esac
OUT=$("$CHECK" "localhost:$PORT" "$A") || fail "host name: $OUT"

"$CHECK" "127.0.0.1:$PORT" nothex 2>/dev/null
[ $? -eq 2 ] || fail "bad hash status"
kill $NODE
# -t 300: with the default reply timeout of 5 s, the 3 s limit stops the run.
OUT=$(timeout 3 "$CHECK" -t 300 "127.0.0.1:$PORT" "$A") && fail "dead node passed"
case $OUT in
"checked 1: peers 0, no peers 0, no reply 1") ;;
*) fail "dead node summary: $OUT" ;;
esac
# A node that does not answer the first queries ends the run.
ERR=$(timeout 3 "$CHECK" -t 300 -j 1 -f "$LIST" "127.0.0.1:$PORT" 2>&1)
[ $? -eq 1 ] || fail "dead node list status: $ERR"
case $ERR in
*"no reply") ;;
*) fail "dead node list: $ERR" ;;
esac
"$CHECK" nosuch.invalid:1 "$A" 2>/dev/null
[ $? -eq 2 ] || fail "bad host status"
# A node with no bootstrap answers, and -n with -b is a usage error.
"$DHTD" -p "$PORT" -n 2>/dev/null &
NODE=$!
sleep 0.3
OUT=$("$CHECK" "127.0.0.1:$PORT" "$A") && fail "listen only passed"
case $OUT in
"checked 1: peers 0, no peers 1, no reply 0, node stores 0") ;;
*) fail "listen only: $OUT" ;;
esac
"$DHTD" -n -b localhost:1 2>/dev/null
[ $? -eq 1 ] || fail "-n with -b status"
# -n lists the nodes of find_node replies: the listen only node learns a second one.
PORT2=$((PORT + 1))
"$DHTD" -p "$PORT2" -b "127.0.0.1:$PORT" 2>/dev/null &
NODE2=$!
trap 'kill $NODE $NODE2 2>/dev/null; rm -f "$LIST"' EXIT
for _ in 1 2 3 4 5 6 7 8 9 10; do
	OUT=$("$CHECK" -n -t 500 "127.0.0.1:$PORT") || fail "-n status: $OUT"
	case $OUT in
	*"127.0.0.1:$PORT2"*) break ;;
	esac
	sleep 0.3
done
case $OUT in
*"127.0.0.1:$PORT2"*) ;;
*) fail "-n nodes: $OUT" ;;
esac
# Earlier runs of the check are nodes too. All of them are on loopback.
echo "$OUT" | grep -qv "^127\.0\.0\.1:[0-9]*$" && fail "-n other nodes: $OUT"
ERR=$("$CHECK" -n -t 300 "127.0.0.1:1" 2>&1)
[ $? -eq 1 ] || fail "-n dead node status: $ERR"
"$CHECK" -n "127.0.0.1:$PORT" "$A" 2>/dev/null
[ $? -eq 2 ] || fail "-n with a hash status"
echo "dht_check: ok"
