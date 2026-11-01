#!/bin/sh
# The library (src/api.c) starts over between runs. POMAR_CHECK_TWICE=1 pomar check runs the front end,
# resets it and runs it again in one process: the second run must equal the first, and print what a
# plain pomar check prints. Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
pass=0; fail=0
tmp=$(mktemp -d)
for f in test/ok/*.pmr test/err/*.pmr examples/*.pmr test/project test/project_*; do
	$POMAR check "$f" --quiet > /dev/null 2> "$tmp/one"
	POMAR_CHECK_TWICE=1 $POMAR check "$f" --quiet > /dev/null 2> "$tmp/two"
	code=$?
	if [ $code = 3 ] || [ $code -gt 128 ]; then echo "FAIL $f: exit $code"; head -5 "$tmp/two"; fail=$((fail+1)); continue; fi
	if ! cmp -s "$tmp/one" "$tmp/two"; then echo "FAIL $f: output differs"; diff "$tmp/one" "$tmp/two" | head -10; fail=$((fail+1)); continue; fi
	pass=$((pass+1))
done
rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
