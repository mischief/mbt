#!/bin/sh
# Run the test suite in a coverage build and report library coverage.
# Requires: meson, ninja, gcc, gcovr. The report is in build-cov/meson-logs.
set -e

cd "$(dirname "$0")"

if [ ! -d build-cov ]; then
	meson setup build-cov -Db_coverage=true -Dbuildtype=debug "$@"
fi
ninja -C build-cov
# Counts and reports from a past run would mix with this one.
find build-cov -name '*.gcda' -exec rm -f {} +
rm -rf build-cov/meson-logs/coverage*
# A failed test still gives a report, but the script fails at the end.
rv=0
meson test -C build-cov --num-processes "$(nproc 2>/dev/null || sysctl -n hw.ncpu)" || rv=$?

# One report at a time: the gcovr runs share the .gcda files.
ninja -C build-cov coverage-html
ninja -C build-cov coverage-text

echo "--- library only (no fuzz, tools or tests) ---"
gcovr -r . build-cov -e 'fuzz/' -e 'tools/' -e 'test/' -e 'build-cov/' \
    --exclude-unreachable-branches --print-summary \
    -o build-cov/meson-logs/coverage-lib.txt
echo "per file: build-cov/meson-logs/coverage-lib.txt"
echo "html: build-cov/meson-logs/coveragereport/index.html"
if [ "$rv" -ne 0 ]; then
	echo "some tests failed: the counts are low" >&2
	exit "$rv"
fi
