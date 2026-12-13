#!/bin/sh
# vendor/sdl3 with no display: test/vendor_sdl/x.pmr runs on SDL's dummy drivers and prints x.out.
# A library that is not installed is skipped. Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"
[ -x "$POMAR" ] || { echo "vendor_sdl.sh: no compiler at $POMAR: run make first, or set POMAR=/path/to/pomar" >&2; exit 1; }
pass=0; fail=0
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# timeout is GNU coreutils: macOS has it as gtimeout from Homebrew, or not at all
to=""; for t in timeout gtimeout; do command -v $t > /dev/null && { to="$t 20"; break; }; done
for n in sdl3; do
	if ! $POMAR build "test/vendor_sdl/$n.pmr" --quiet -o "$tmp/$n" > "$tmp/err" 2>&1; then   # MSVC's link reports on stdout
		if grep -q -e 'cannot find -l' -e 'LNK1181' -e 'library not found' -e "library '.*' not found" -e 'unable to find library' "$tmp/err"; then echo "skip $n: its library is not installed"; continue; fi
		echo "FAIL test/vendor_sdl/$n.pmr: does not compile"; head -5 "$tmp/err"; fail=$((fail+1)); continue
	fi
	# sdl3.pmr sets the drivers as hints, which these environment names would override
	env -u SDL_VIDEO_DRIVER -u SDL_VIDEODRIVER -u SDL_AUDIO_DRIVER -u SDL_AUDIODRIVER $to "$tmp/$n" > "$tmp/$n.out" 2> "$tmp/$n.err"
	status=$?
	if [ $status != 0 ]; then echo "FAIL test/vendor_sdl/$n.pmr: exit $status"; head -5 "$tmp/$n.err"; fail=$((fail+1))
	elif cmp -s "test/vendor_sdl/$n.out" "$tmp/$n.out"; then pass=$((pass+1))
	else echo "FAIL test/vendor_sdl/$n.pmr: output differs"; diff "test/vendor_sdl/$n.out" "$tmp/$n.out" | head -10; fail=$((fail+1)); fi
done
echo "$pass passed, $fail failed"
[ $fail = 0 ]
