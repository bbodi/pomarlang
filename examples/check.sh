#!/bin/sh
# Builds every numbered example and compares its stdout with expected/<name>.out.
# Run from anywhere; the examples run from this folder so their data/ paths work.
# WASM=1 ./check.sh builds for wasm32 and runs each example under node.
cd "$(dirname "$0")"
target=""; run=""
if [ -n "$WASM" ]; then target="--target wasm"; run="node --stack-size=7800 ../rt/wasm/host.mjs"; fi
pass=0; fail=0
for f in [0-9]*.pmr; do
	n=$(echo "$f" | sed 's/^[0-9]*_//; s/\.pmr$//')
	exp="expected/$n.out"
	[ -f "$exp" ] || continue
	# the GPU games need OpenGL, which the wasm host does not provide
	if [ -n "$WASM" ] && grep -q 'import "vendor/gl"' "$f"; then echo "skip $f: needs OpenGL"; continue; fi
	if ! ../build/pomar build "$f" --quiet $target -o "/tmp/pomar_ex_$n" 2>/tmp/pomar_ex_err; then echo "FAIL $f: does not compile"; head -5 /tmp/pomar_ex_err; fail=$((fail+1)); continue; fi
	args=""
	[ -f "data/$n.args" ] && args=$(cat "data/$n.args")
	if [ -f "data/$n.stdin" ]; then $run "/tmp/pomar_ex_$n" $args < "data/$n.stdin" > "/tmp/pomar_ex_$n.out" 2>/dev/null
	else $run "/tmp/pomar_ex_$n" $args > "/tmp/pomar_ex_$n.out" 2>/dev/null; fi
	if cmp -s "/tmp/pomar_ex_$n.out" "$exp"; then pass=$((pass+1)); else echo "FAIL $f: output differs"; diff "$exp" "/tmp/pomar_ex_$n.out" | head -5; fail=$((fail+1)); fi
done
echo "$pass examples match, $fail differ"
[ $fail = 0 ]
