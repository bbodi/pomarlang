#!/bin/sh
# The std/tui demos in a pseudo-terminal (test/tui/drive.py): keys in xterm's and kitty's encodings, resizes, quit.
# Needs python3 and a pty; skipped without them. Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
# Windows has a python3 that only opens the Store; running it tells
if ! python3 -c pass >/dev/null 2>&1 || [ "$(uname -s)" = Windows_NT ]; then echo "skipped: no python3"; echo "0 passed, 0 failed"; exit 0; fi
tmp=$(mktemp -d)
fail=0
for name in markdown groceries tasks spinners install fire compose gallery forms; do
	if ! $POMAR build examples/tui/$name.pmr --quiet -o "$tmp/$name" 2> "$tmp/err"; then
		echo "FAIL examples/tui/$name.pmr: does not build"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1))
	fi
done
python3 -B test/tui/drive.py "$tmp" > "$tmp/out" 2>&1
sed '$d' "$tmp/out"
last=$(tail -n 1 "$tmp/out")
p=${last%% passed*}; f=${last#*, }; f=${f%% failed*}
case "$p$f" in *[!0-9]*|"") echo "FAIL test/tui/drive.py: no summary line"; cat "$tmp/out" | head; p=0; f=1 ;; esac
rm -rf "$tmp"
echo "$p passed, $((f + fail)) failed"
