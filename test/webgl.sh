#!/bin/sh
# vendor/gl under --target wasm, on the recording fake WebGL2 of test/webgl/fake.mjs, run by node.
# Needs `make wasm` (clang with wasm32) and node; skipped (exit 0, says so) when either is missing.
# Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="./build/pomar"
if [ ! -f build/rt_wasm.o ] || ! command -v node >/dev/null 2>&1; then echo "skipped webgl: no wasm runtime (make wasm) or no node"; echo "0 passed, 0 failed"; exit 0; fi
if ! clang --target=wasm32 -c -x c /dev/null -o /dev/null 2>/dev/null; then echo "skipped webgl: clang cannot build wasm32"; echo "0 passed, 0 failed"; exit 0; fi
pass=0; fail=0
tmp=$(mktemp -d)
ok() { pass=$((pass+1)); }
bad() { echo "FAIL $*"; fail=$((fail+1)); }

if node test/webgl/smoke.mjs > "$tmp/smoke.out" 2>&1; then ok; else bad "test/webgl/smoke.mjs"; sed 's/^/    /' "$tmp/smoke.out" | head -20; fi

run() {   # run name args...: the program under host.mjs with the fake; stdout, stderr and the calls in $tmp
	n=$1; shift
	PMR_WEBGL_LOG="$tmp/$n.calls" node --import ./test/webgl/fake.mjs rt/wasm/host.mjs "$tmp/$n.wasm" "$@" > "$tmp/$n.got" 2> "$tmp/$n.err"
}
for n in draw fail; do
	if ! $POMAR build "test/webgl/$n.pmr" --target wasm --quiet -o "$tmp/$n.wasm" 2> "$tmp/$n.err"; then bad "test/webgl/$n.pmr: does not compile"; sed 's/^/    /' "$tmp/$n.err" | head; fi
done
if [ -f "$tmp/draw.wasm" ]; then
	run draw
	if ! cmp -s test/webgl/draw.out "$tmp/draw.got"; then bad "test/webgl/draw.pmr: output differs"; diff test/webgl/draw.out "$tmp/draw.got" | head; cat "$tmp/draw.err" | head
	elif ! cmp -s test/webgl/draw.calls "$tmp/draw.calls"; then bad "test/webgl/draw.pmr: WebGL calls differ"; diff test/webgl/draw.calls "$tmp/draw.calls" | head -20
	else ok; fi
fi
if [ -f "$tmp/fail.wasm" ]; then
	for c in "lacks:not available in WebGL2: glPolygonMode" "debug:not available in WebGL2: glDebugMessageCallback (gl::debug_output)" \
		"compute:not available in WebGL2: glDispatchCompute" "nocanvas:vendor/gl: no canvas to draw on"; do
		arg=${c%%:*}; want=${c#*:}
		if [ "$arg" = nocanvas ]; then PMR_FAKE_NO_CANVAS=1 run fail "$arg"; else run fail "$arg"; fi
		if [ $? = 0 ] || grep -q "not reached" "$tmp/fail.got"; then bad "test/webgl/fail.pmr $arg: did not stop"
		elif grep -qF -- "$want" "$tmp/fail.err"; then ok; else bad "test/webgl/fail.pmr $arg: stderr lacks: $want"; head -5 "$tmp/fail.err"; fi
	done
fi
# which GL examples stay within WebGL2 (their windowing, vendor/sdl, is another matter)
for c in "examples/30_mini_minecraft.pmr:webgl2" "examples/31_mini_doom.pmr:webgl2" "examples/vendor/gl.pmr:outside: calls WebGL2 lacks"; do
	f=${c%%:*}; want=${c#*:}
	if ! $POMAR build "$f" --target wasm --quiet -o "$tmp/ex.wasm" 2> "$tmp/ex.err"; then bad "$f: does not compile for wasm"; head -5 "$tmp/ex.err"; continue; fi
	got=$(node test/webgl/imports.mjs "$tmp/ex.wasm")
	if [ "$got" = "$want" ]; then ok; else bad "$f under WebGL2: $got, expected $want"; fi
done
rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
