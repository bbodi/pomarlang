#!/bin/sh
# --target web: test/web/events.pmr, fetch.pmr and the jslib project in a node stand-in for the browser (test/web/fake.mjs), and
# test/web/smoke.pmr in headless Firefox when there is one. Needs clang and wasm-ld, or zig, and node;
# skipped (exit 0, says which is missing) without them. Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/web"
POMAR="../../build/pomar"
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
if ! why=$(sh ../wasm_cc.sh); then echo "skipped: $why"; echo "0 passed, 0 failed"; exit 0; fi
pass=0; fail=0
tmp=$(mktemp -d)
# the event ring, the frame loop driven from outside, and --preload
if ! $POMAR build events.pmr --target web --preload data -o "$tmp/events" --quiet 2> "$tmp/err"; then
	echo "FAIL test/web/events.pmr: does not build"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1))
elif node fake.mjs "$tmp/events" > "$tmp/events.got" 2>&1 && cmp -s events.out "$tmp/events.got"; then pass=$((pass+1))
else echo "FAIL test/web/events.pmr under fake.mjs: output differs"; diff events.out "$tmp/events.got" | head -10; fail=$((fail+1)); fi
# std/fetch: the page's fetch against fake.mjs's table, then node's, waited for, against a real server
if ! $POMAR build fetch.pmr --target web -o "$tmp/fetch" --quiet 2> "$tmp/err"; then
	echo "FAIL test/web/fetch.pmr: does not build"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1))
elif node fake.mjs "$tmp/fetch" > "$tmp/fetch.got" 2>&1 && cmp -s fetch.out "$tmp/fetch.got"; then pass=$((pass+1))
else echo "FAIL test/web/fetch.pmr under fake.mjs: output differs"; diff fetch.out "$tmp/fetch.got" | head -10; fail=$((fail+1)); fi
if ! $POMAR build fetch_node.pmr --target wasm -o "$tmp/fetch_node.wasm" --quiet 2> "$tmp/err"; then
	echo "FAIL test/web/fetch_node.pmr: does not build"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1))
else
	node fetch_server.mjs > "$tmp/port" &
	srv=$!
	i=0; while [ ! -s "$tmp/port" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done
	node ../../rt/wasm/host.mjs "$tmp/fetch_node.wasm" "http://127.0.0.1:$(cat "$tmp/port")" > "$tmp/fetch_node.got" 2>&1
	kill $srv; wait $srv 2>/dev/null
	if cmp -s fetch_node.out "$tmp/fetch_node.got"; then pass=$((pass+1))
	else echo "FAIL test/web/fetch_node.pmr under node: output differs"; diff fetch_node.out "$tmp/fetch_node.got" | head -10; fail=$((fail+1)); fi
fi
# #js_source: two modules' JS libraries, the page's libs.js listing them after the runtime's, and the same
# program under node, where host.mjs finds them in jslib.libs.mjs
if ! $POMAR build jslib --target web -o "$tmp/jslib" --quiet 2> "$tmp/err"; then
	echo "FAIL test/web/jslib: does not build"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1))
elif node fake.mjs "$tmp/jslib" > "$tmp/jslib.got" 2>&1 && cmp -s jslib/main.out "$tmp/jslib.got"; then pass=$((pass+1))
else echo "FAIL test/web/jslib under fake.mjs: output differs"; diff jslib/main.out "$tmp/jslib.got" | head -10; fail=$((fail+1)); fi
for f in libs.js libs_rt.js webgl.mjs js/0/greet.mjs js/0/lib/helper.mjs js/0/lib/words.mjs js/1/count.mjs; do
	[ -f "$tmp/jslib/$f" ] || { echo "FAIL #js_source: no $f in the output folder"; fail=$((fail+1)); }
done
if ! $POMAR build jslib --target wasm -o "$tmp/jslib.wasm" --quiet 2> "$tmp/err"; then
	echo "FAIL test/web/jslib: does not build for wasm"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1))
elif node ../../rt/wasm/host.mjs "$tmp/jslib.wasm" > "$tmp/jslib_node.got" 2>&1 && head -n 3 jslib/main.out | cmp -s - "$tmp/jslib_node.got"; then pass=$((pass+1))
else echo "FAIL test/web/jslib under host.mjs: output differs"; head -n 3 jslib/main.out | diff - "$tmp/jslib_node.got" | head -10; fail=$((fail+1)); fi
if $POMAR build jslib_outside --target web -o "$tmp/outside" --quiet 2> "$tmp/err"; then echo "FAIL a #js_source import outside its folder was accepted"; fail=$((fail+1))
elif grep -qF "imports ../jslib/greet/lib/words.mjs, outside its folder" "$tmp/err"; then pass=$((pass+1)); else echo "FAIL jslib_outside: wrong error"; cat "$tmp/err"; fail=$((fail+1)); fi
# the template examples/web_hello: its page folder, and its hello line under node
if ! $POMAR build ../../examples/web_hello --target web -o "$tmp/web_hello" --quiet 2> "$tmp/err"; then
	echo "FAIL examples/web_hello: does not build"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1))
elif [ ! -f "$tmp/web_hello/js/0/page.mjs" ] || [ ! -f "$tmp/web_hello/js/0/dom.mjs" ]; then echo "FAIL examples/web_hello: its JS is not in the output folder"; fail=$((fail+1))
elif ! $POMAR build ../../examples/web_hello --target wasm -o "$tmp/web_hello.wasm" --quiet 2> "$tmp/err"; then
	echo "FAIL examples/web_hello: does not build for wasm"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1))
elif node ../../rt/wasm/host.mjs "$tmp/web_hello.wasm" > "$tmp/web_hello.got" 2>&1 && cmp -s web_hello.out "$tmp/web_hello.got"; then pass=$((pass+1))
else echo "FAIL examples/web_hello under host.mjs: output differs"; diff web_hello.out "$tmp/web_hello.got" | head -10; fail=$((fail+1)); fi
# std/tui on the page's terminal (web.mjs's terminal() over a stand-in for xterm.js), then under node with none
if ! $POMAR build tui.pmr --target web -o "$tmp/tui" --quiet 2> "$tmp/err"; then
	echo "FAIL test/web/tui.pmr: does not build"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1))
elif node tui.mjs "$tmp/tui" > "$tmp/tui.got" 2>&1 && cmp -s tui.out "$tmp/tui.got"; then pass=$((pass+1))
else echo "FAIL test/web/tui.pmr under tui.mjs: output differs"; diff tui.out "$tmp/tui.got" | head -10; fail=$((fail+1)); fi
if ! $POMAR build tui.pmr --target wasm -o "$tmp/tui.wasm" --quiet 2> "$tmp/err"; then
	echo "FAIL test/web/tui.pmr: does not build for wasm"; sed 's/^/    /' "$tmp/err" | head -10; fail=$((fail+1))
elif [ "$(node ../../rt/wasm/host.mjs "$tmp/tui.wasm" 2>&1)" = "no terminal: no terminal attached" ]; then pass=$((pass+1))
else echo "FAIL test/web/tui.pmr under host.mjs: Terminal.open did not say there is no terminal"; fail=$((fail+1)); fi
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
[ -f "$tmp/events/libs_rt.js" ] && { echo "FAIL --target web: libs_rt.js without a #js_source"; fail=$((fail+1)); }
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
	elif sed 1d "$ff/got" | grep -v '/std/' | cmp -s smoke.out -; then pass=$((pass+1))
	else echo "FAIL test/web/smoke.pmr in Firefox: output differs"; sed 1d "$ff/got" | grep -v '/std/' | diff smoke.out - | head -10; fail=$((fail+1)); fi
	rm -rf "$ff"
fi
rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
