#!/bin/sh
# Install into a temporary directory, then build a program with only
# the installed headers and mbt.pc. The program has no HAVE_ macros.
set -eu
meson=$1
build=$2
shift 2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"$meson" install -C "$build" --no-rebuild --quiet --destdir "$tmp/root" >/dev/null
pc=$(find "$tmp/root" -name mbt.pc)
[ -n "$pc" ] || { echo "no mbt.pc"; exit 1; }
inc=$(dirname "$(find "$tmp/root" -path '*/include/mbt/mbt.h')")
{
	for h in "$inc"/*.h; do
		echo "#include <mbt/$(basename "$h")>"
	done
	cat <<'EOC'
int
main(void)
{
	struct mbt_ev *ev;

	if (mbt_ev_new_default(&ev) != 0)
		return 1;
	mbt_ev_destroy(ev);
	return 0;
}
EOC
} > "$tmp/prog.c"
export PKG_CONFIG_PATH="$(dirname "$pc")"
flags=$(pkg-config --define-prefix --cflags --libs mbt)
"$@" -o "$tmp/prog" "$tmp/prog.c" $flags
libdir=$(pkg-config --define-prefix --variable=libdir mbt)
LD_LIBRARY_PATH="$libdir" "$tmp/prog"
echo ok
