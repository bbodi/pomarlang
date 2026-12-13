#!/bin/sh
# The std/tui demos in a pseudo-terminal (test/tui/drive.pmr): keys in xterm's and kitty's encodings, resizes, quit.
# A pty on linux and macos, ConPTY on windows. Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
tmp=$(mktemp -d)
fail=0
for name in markdown groceries tasks spinners install fire compose gallery forms widgets editor editor_anim \
	shader fluid ridgeline koi globe logs shooter image; do
	if ! $POMAR build examples/tui/$name.pmr --quiet --flag no_memreport -o "$tmp/$name" 2> "$tmp/err"; then
		echo "FAIL examples/tui/$name.pmr: does not build"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1))
	fi
done
for name in poll catch_up; do
	if ! $POMAR build test/tui/$name.pmr --quiet --flag no_memreport -o "$tmp/$name" 2> "$tmp/err"; then
		echo "FAIL test/tui/$name.pmr: does not build"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1))
	fi
done
if ! $POMAR build test/tui/drive.pmr --quiet -o "$tmp/drive" 2> "$tmp/err"; then
	echo "FAIL test/tui/drive.pmr: does not build"; sed 's/^/    /' "$tmp/err" | head -10
	rm -rf "$tmp"; echo "0 passed, $((fail+1)) failed"; exit 0
fi
"$tmp/drive" "$tmp" > "$tmp/out" 2>&1
sed '$d' "$tmp/out"
last=$(tail -n 1 "$tmp/out")
p=${last%% passed*}; f=${last#*, }; f=${f%% failed*}
case "$p$f" in *[!0-9]*|"") echo "FAIL test/tui/drive.pmr: no summary line"; cat "$tmp/out" | head; p=0; f=1 ;; esac
rm -rf "$tmp"
echo "$p passed, $((f + fail)) failed"
