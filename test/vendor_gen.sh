#!/bin/sh
# The binding generators: every one compiles, and where its inputs are on this machine it regenerates
# into a temp folder and the result equals the committed files, so a hand edit to a generated file fails here.
# gl needs the pinned gl.xml in the temp dir (gen.py downloads it once), sdl3 needs cc and pkg-config sdl3,
# raylib needs raylib.h. A generator whose input is missing is skipped and says so.
# Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
# on Windows python3 can be a stub that only points at the Store, and the real one is named python
is3='import sys; sys.exit(sys.version_info[0] != 3)'
py=python3; python3 -c "$is3" > /dev/null 2>&1 || py=python
if ! $py -c "$is3" > /dev/null 2>&1; then echo "skipped vendor_gen: no python3"; echo "0 passed, 0 failed"; exit 0; fi
pass=0; fail=0
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
ok() { pass=$((pass+1)); }
bad() { echo "FAIL $*"; fail=$((fail+1)); }

for f in vendor/alloc_effects.py vendor/*/gen.py; do
	if $py -c "import sys, py_compile; py_compile.compile(sys.argv[1], cfile='$tmp/x.pyc', doraise=True)" "$f" 2> "$tmp/py.err"; then ok; else bad "$f does not compile"; tail -3 "$tmp/py.err"; fi
done
if $py -I vendor/alloc_effects_test.py > "$tmp/alloc.out" 2>&1; then ok; else bad "vendor/alloc_effects_test.py"; head "$tmp/alloc.out"; fi

same() {   # same name files...: each file under $tmp/name equals the committed vendor/file
	name=$1; shift
	for f in "$@"; do
		if cmp -s "vendor/$f" "$tmp/$name/$f"; then ok; else bad "vendor/$f differs from what its gen.py writes"; diff "vendor/$f" "$tmp/$name/$f" | head -10; fi
	done
}
xml=$($py -c 'import tempfile; print(tempfile.gettempdir())')/gl-1cdd228e.xml
if [ -f "$xml" ]; then
	if $py -I vendor/gl/gen.py "$xml" --out "$tmp/gl" > "$tmp/gl.out" 2>&1; then same gl gl.pmr gl/loader.c; else bad "vendor/gl/gen.py"; tail -5 "$tmp/gl.out"; fi
else echo "skip vendor/gl/gen.py: no $xml (run the generator once to fetch it)"; fi
if command -v cc > /dev/null && pkg-config --exists sdl3 2> /dev/null && [ -d /usr/include/SDL3 ]; then
	if $py -I vendor/sdl3/gen.py --out "$tmp/sdl3" > "$tmp/sdl3.out" 2>&1; then same sdl3 sdl3.pmr sdl3/skipped.txt; else bad "vendor/sdl3/gen.py"; tail -5 "$tmp/sdl3.out"; fi
else echo "skip vendor/sdl3/gen.py: no SDL3 headers or no cc"; fi
if [ -f /usr/include/raylib.h ]; then
	if $py -I vendor/raylib/gen.py --out "$tmp/raylib" > "$tmp/raylib.out" 2>&1; then same raylib raylib.pmr raylib/raymath.pmr raylib/raymath_glue.c; else bad "vendor/raylib/gen.py"; tail -5 "$tmp/raylib.out"; fi
else echo "skip vendor/raylib/gen.py: no /usr/include/raylib.h"; fi
echo "$pass passed, $fail failed"
[ $fail = 0 ]
