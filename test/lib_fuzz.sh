#!/bin/sh
# The compiler library (src/pomarc.c) checks code with syntax errors, so it must not crash on any of it.
# test/lib/fuzz.c cuts each test, example and std file short at CUTS places (default 20), and takes a
# few bytes out at each, then loads, checks and queries each version. One line per crash, then
# "N passed, M failed" over the files. ASAN=1 builds the driver with AddressSanitizer.
# test/lib/broken holds code that once crashed it, already cut short. CUTS=400 is a wider run (minutes).
cd "$(dirname "$0")/.."
CUTS=${CUTS:-20}
sh test/cc.sh --which > /dev/null 2>&1 || { echo "skipped: no C compiler"; echo "0 passed, 0 failed"; exit 0; }
tmp=$(mktemp -d)
flags="-O1 -g"
[ -n "$ASAN" ] && flags="-O1 -g --asan"
if ! sh test/cc.sh "$tmp/fuzz" $flags src/util.c src/lex.c src/parse.c src/types.c src/check.c src/load.c \
	src/fmt.c src/pomarc.c test/lib/fuzz.c 2> "$tmp/cc.err"; then
	echo "FAIL test/lib/fuzz.c does not compile"; head "$tmp/cc.err"; echo "0 passed, 1 failed"; rm -rf "$tmp"; exit 1
fi
ls test/ok/*.pmr test/err/*.pmr test/lib/broken/*.pmr examples/*.pmr std/*.pmr std/*/*.pmr vendor/*.pmr > "$tmp/files"
jobs=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
# timeout is GNU coreutils: macOS has it as gtimeout from Homebrew, or not at all; Windows' own timeout only waits
to=""; for t in timeout gtimeout; do $t --version > /dev/null 2>&1 && { to="$t 300"; break; }; done
# a crash prints a line; the file's last progress line names the cut
# the file comes as $1, not through -I: BSD xargs caps an -I command at 255 bytes
xargs -P "$jobs" -n 1 sh -c 'f=$1; e="'"$tmp"'/$(echo "$f" | tr / _).err"
	ASAN_OPTIONS=detect_leaks=0 '"$to"' "'"$tmp"'/fuzz" std '"$CUTS"' "$f" > /dev/null 2> "$e" ||
		echo "FAIL $f: $(grep -E "cut at|without" "$e" | tail -n 1)"' sh < "$tmp/files" > "$tmp/fails"
cat "$tmp/fails"
n=$(($(wc -l < "$tmp/files"))); f=$(($(wc -l < "$tmp/fails")))   # BSD wc pads the count
rm -rf "$tmp"
echo "$((n - f)) passed, $f failed"
[ "$f" = 0 ]
