#!/bin/sh
# Builds every numbered example and compares its stdout with expected/<name>.out.
# Run from anywhere; the examples run from this folder so their data/ paths work.
# WASM=1 ./check.sh builds for wasm32 and runs each example under node.
# POMAR names the compiler. Prints failures, then a last line "N passed, M failed".
POMAR="${POMAR:-$(dirname "$0")/../build/pomar}"
case "$POMAR" in /*|[A-Za-z]:*) ;; *) POMAR="$PWD/$POMAR" ;; esac   # the examples run from another folder
cd "$(dirname "$0")"
target=""; run=""
if [ -n "$WASM" ]; then target="--target wasm"; run="node --stack-size=7800 ../rt/wasm/host.mjs"; fi
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# a window needs a display: on Linux without one the OpenGL examples are skipped
display=1
[ "$(uname -s)" = Linux ] && [ -z "$DISPLAY$WAYLAND_DISPLAY" ] && display=0
pass=0; fail=0
for f in [0-9]*.pmr; do
	n=$(echo "$f" | sed 's/^[0-9]*_//; s/\.pmr$//')
	exp="expected/$n.out"
	[ -f "$exp" ] || continue
	# the GPU games need OpenGL, which the wasm host does not provide
	if grep -q 'import "vendor/gl"' "$f"; then
		if [ -n "$WASM" ]; then echo "skip $f: needs OpenGL"; continue; fi
		if [ $display = 0 ]; then echo "skip $f: needs a display"; continue; fi
	fi
	# the doom example's map is not in the repository (README.md says where it comes from)
	if [ "$n" = mini_doom ] && [ ! -f data/freedoom1-e1m1.wad ]; then echo "skip $f: needs data/freedoom1-e1m1.wad"; continue; fi
	if ! "$POMAR" build "$f" --quiet $target -o "$tmp/$n" > "$tmp/err" 2>&1; then   # MSVC's link reports on stdout
		# a library that is not installed is not this example's failure
		if grep -q -e 'cannot find -l' -e 'library not found' -e "library '.*' not found" -e 'unable to find library' -e "LNK1181: cannot open input file '.*\.lib'" "$tmp/err"; then echo "skip $f: its library is not installed"; continue; fi
		echo "FAIL $f: does not compile"; head -5 "$tmp/err"; fail=$((fail+1)); continue
	fi
	args=""
	[ -f "data/$n.args" ] && args=$(cat "data/$n.args")
	if [ -f "data/$n.stdin" ]; then $run "$tmp/$n" $args < "data/$n.stdin" > "$tmp/$n.out" 2>/dev/null
	else $run "$tmp/$n" $args > "$tmp/$n.out" 2>/dev/null; fi
	if cmp -s "$tmp/$n.out" "$exp"; then pass=$((pass+1)); else echo "FAIL $f: output differs"; diff "$exp" "$tmp/$n.out" | head -5; fail=$((fail+1)); fi
done
echo "$pass passed, $fail failed"
[ $fail = 0 ]
