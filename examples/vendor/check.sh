#!/bin/sh
# Builds every vendor example; the ones with expected/<name>.out are run and compared.
# The windowed ones (gl, sdl3, raylib) take --frames N: they open their window, draw FRAMES frames
# (60 unless set) and must exit 0 by themselves. Their output names the driver, so it is not compared.
# On Linux with no display they are only built.
# POMAR names the compiler. Prints failures, then a last line "N passed, M failed".
POMAR="${POMAR:-$(dirname "$0")/../../build/pomar}"
case "$POMAR" in /*|[A-Za-z]:*) ;; *) POMAR="$PWD/$POMAR" ;; esac   # the examples run from another folder
[ -x "$POMAR" ] || { echo "check.sh: no compiler at $POMAR: run make in the pomarlang folder first, or set POMAR=/path/to/pomar" >&2; exit 1; }
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
display=1
[ "$(uname -s)" = Linux ] && [ -z "$DISPLAY$WAYLAND_DISPLAY" ] && display=0
# a window that stays open would hang the suite: stopped after a minute where there is a timeout (not on macOS)
limit=""; command -v timeout > /dev/null 2>&1 && limit="timeout 60"
pass=0; fail=0
for f in *.pmr; do
	n=${f%.pmr}
	if ! "$POMAR" build "$f" --quiet -o "$tmp/$n" > "$tmp/err" 2>&1; then   # MSVC's link reports on stdout
		# a library that is not installed is not this example's failure: its .lib, or its own header (raylib.h)
		if grep -q -e 'cannot find -l' -e 'library not found' -e "library '.*' not found" -e 'unable to find library' -e "LNK1181: cannot open input file '.*\.lib'" \
			-e "include file: '$n\.h'" -e "$n\.h: No such file" "$tmp/err"; then echo "skip $f: its library is not installed"; continue; fi
		echo "FAIL $f: does not compile"; head -5 "$tmp/err"; fail=$((fail+1)); continue
	fi
	if grep -q '"--frames"' "$f"; then
		if [ $display = 0 ]; then echo "skip running $f: needs a display"; pass=$((pass+1)); continue; fi
		$limit "$tmp/$n" --frames "${FRAMES:-60}" > "$tmp/$n.out" 2> "$tmp/$n.err"
		status=$?
		# gl.pmr leaves with 0 where the context is older than it needs (macOS): it ran, it drew nothing
		if [ $status = 0 ] && grep -q '^this demo needs' "$tmp/$n.err"; then echo "skip $f: $(head -1 "$tmp/$n.err")"; continue; fi
		if [ $status = 0 ]; then pass=$((pass+1)); else echo "FAIL $f: exit $status from --frames ${FRAMES:-60}"; head -5 "$tmp/$n.err"; fail=$((fail+1)); fi
		continue
	fi
	exp="expected/$n.out"
	if [ ! -f "$exp" ]; then pass=$((pass+1)); continue; fi
	"$tmp/$n" > "$tmp/$n.out" 2>/dev/null
	if cmp -s "$tmp/$n.out" "$exp"; then pass=$((pass+1)); else echo "FAIL $f: output differs"; diff "$exp" "$tmp/$n.out" | head -5; fail=$((fail+1)); fi
done
echo "$pass passed, $fail failed"
[ $fail = 0 ]
