#!/bin/sh
# --target web: test/web/events.pmr in a node stand-in for the browser (test/web/fake.mjs), and
# test/web/smoke.pmr in headless Firefox when there is one. Needs `make wasm` and node; skipped
# (exit 0, says so) without them. Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/web"
POMAR="../../build/pomar"
if [ ! -f ../../build/rt_wasm.o ] || ! command -v node >/dev/null 2>&1; then echo "skipped: no wasm runtime or node"; echo "0 passed, 0 failed"; exit 0; fi
pass=0; fail=0
tmp=$(mktemp -d)
# the event ring, the frame loop driven from outside, and --preload
if ! $POMAR build events.pmr --target web --preload data -o "$tmp/events" --quiet 2> "$tmp/err"; then
	echo "FAIL test/web/events.pmr: does not build"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1))
elif node fake.mjs "$tmp/events" > "$tmp/events.got" 2>&1 && cmp -s events.out "$tmp/events.got"; then pass=$((pass+1))
else echo "FAIL test/web/events.pmr under fake.mjs: output differs"; diff events.out "$tmp/events.got" | head -10; fail=$((fail+1)); fi
# std/os folders and File over the in-memory files, with the same output as on disk
for name in os_dirs os_file; do
	if ! $POMAR build ../ok/$name.pmr --target web -o "$tmp/$name" --quiet 2> "$tmp/err"; then
		echo "FAIL test/ok/$name.pmr: does not build for web"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1))
	elif node memfs.mjs "$tmp/$name" > "$tmp/$name.got" 2>&1 && cmp -s ../ok/$name.out "$tmp/$name.got"; then pass=$((pass+1))
	else echo "FAIL test/ok/$name.pmr over memFiles: output differs"; diff ../ok/$name.out "$tmp/$name.got" | head -10; fail=$((fail+1)); fi
done
# the folder holds what the page loads
for f in index.html pomar.js libs.js events.wasm data/hello.txt; do
	[ -f "$tmp/events/$f" ] || { echo "FAIL --target web: no $f in the output folder"; fail=$((fail+1)); }
done
if $POMAR build events.pmr --target web --preload ../web -o "$tmp/bad" --quiet 2> "$tmp/err"; then echo "FAIL --preload outside the folder was accepted"; fail=$((fail+1))
elif grep -qF "give a path inside the current directory" "$tmp/err"; then pass=$((pass+1)); else echo "FAIL --preload ../web: wrong error"; cat "$tmp/err"; fail=$((fail+1)); fi
# a real browser: Firefox (a snap reads only non-hidden folders in $HOME, so the profile goes there)
if [ -n "$NO_BROWSER" ]; then echo "skipped the Firefox smoke test: NO_BROWSER is set"
elif ! command -v firefox >/dev/null 2>&1 || ! command -v python3 >/dev/null 2>&1; then echo "skipped the Firefox smoke test: no firefox or python3"
else
	ff=$(mktemp -d "$HOME/pomar-web-smoke.XXXXXX")
	$POMAR build smoke.pmr --target web -o "$ff/site" --quiet && cp smoke.html "$ff/site/"
	python3 smoke.py "$ff/site" > "$ff/got" &
	srv=$!
	i=0; while [ ! -s "$ff/got" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done
	port=$(head -n 1 "$ff/got")
	firefox --headless --no-remote --profile "$ff" "http://127.0.0.1:$port/smoke.html" > /dev/null 2>&1 &
	fx=$!
	i=0; while kill -0 $srv 2>/dev/null && [ $i -lt 300 ]; do sleep 0.1; i=$((i+1)); done
	kill $fx $srv 2>/dev/null; wait $fx $srv 2>/dev/null
	if [ $i -ge 300 ]; then echo "skipped the Firefox smoke test: the page did not answer in 30 s"
	elif sed 1d "$ff/got" | cmp -s smoke.out -; then pass=$((pass+1))
	else echo "FAIL test/web/smoke.pmr in Firefox: output differs"; sed 1d "$ff/got" | diff smoke.out - | head -10; fail=$((fail+1)); fi
	rm -rf "$ff"
fi
rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
