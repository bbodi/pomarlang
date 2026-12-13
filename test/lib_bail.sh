#!/bin/sh
# The compiler library (src/pomarc.c) after a check that stopped in the middle: the next check in the same
# process must give exactly what a fresh process gives. test/lib/bail.c checks a file A stopped at each of its
# errors in turn, and files B after each. A: every test/err and test/lib/broken file, a part of test/ok,
# test/lib/bail/stops.pmr, and files with more errors than the lexer or the parser reports (made here), which
# stop the load. B: test/lib/bail/after.pmr every time, and in turn a part of test/ok and test/err; each B is
# first checked alone in a process of its own. The files that stop the load are formatted too (pc_fmt), which
# must give up and return.
# One line per difference, then "N passed, M failed" over the A files. ASAN=1 builds the driver with AddressSanitizer.
# SRC is the compiler's source folder (default src). BAIL_EACH=N checks N of the Bs after each stop, not 2: a wider run.
cd "$(dirname "$0")/.."
SRC=${SRC:-src}
export POMAR_SHORT_NAMES=   # the lint is on: an extern fn turns it off for its parameters, and a stopped parse left it off
sh test/cc.sh --which > /dev/null 2>&1 || { echo "skipped: no C compiler"; echo "0 passed, 0 failed"; exit 0; }
tmp=$(mktemp -d)
flags="-O1 -g"
[ -n "$ASAN" ] && flags="-O1 -g --asan"
if ! sh test/cc.sh "$tmp/bail" $flags "$SRC/util.c" "$SRC/lex.c" "$SRC/parse.c" "$SRC/types.c" "$SRC/check.c" "$SRC/load.c" \
	"$SRC/fmt.c" "$SRC/pomarc.c" test/lib/bail.c 2> "$tmp/cc.err"; then
	echo "FAIL test/lib/bail.c does not compile"; head "$tmp/cc.err"; echo "0 passed, 1 failed"; rm -rf "$tmp"; exit 1
fi
# more than MAX_ERRORS errors, each inside something the lexer or the parser has open
mkdir "$tmp/storm" "$tmp/ref"
storm() {   # name, first line, the line repeated, last line
	{ echo "$2"; i=0; while [ $i -lt 2100 ]; do echo "$3"; i=$((i+1)); done; echo "$4"; } > "$tmp/storm/$1.pmr"
}
storm chars 'fn main() {' '    let a = `' '}'
storm extern 'extern fn c_call(' '    a: *fn(1),' ')'
storm params 'fn takes[T, m](' '    x: []m [, y: #block(' ') { }'
storm cases 'fn main() { let x = 1' '    if x == { 1 => ) }' '}'
storm conds 'fn main() { let x = 1' '    if x as ) { }' '}'
storm fills 'fn main() {' '    let a = [3]int(fill = ) )' '}'
storm decls 'struct S { a: int }' 'fn S.(x: ) -> { let = }' ''
echo test/lib/bail/after.pmr > "$tmp/b"
ls test/ok/*.pmr | awk 'NR % 9 == 1' >> "$tmp/b"
ls test/err/*.pmr | awk 'NR % 5 == 1' >> "$tmp/b"
{ ls test/lib/bail/stops.pmr test/err/*.pmr test/lib/broken/*.pmr "$tmp"/storm/*.pmr; ls test/ok/*.pmr | awk 'NR % 4 == 2'; } > "$tmp/a"
jobs=${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}
to=""; for t in timeout gtimeout; do $t --version > /dev/null 2>&1 && { to="$t 600"; break; }; done
# each B alone, in a fresh process
xargs -P "$jobs" -n 1 sh -c 'f=$1; ASAN_OPTIONS=detect_leaks=0 "'"$tmp"'/bail" std ref "$f" > "'"$tmp"'/ref/$(echo "$f" | tr / _)" 2> /dev/null ||
	echo "FAIL $f: the check alone crashed"' sh < "$tmp/b" > "$tmp/fails"
if [ -s "$tmp/fails" ]; then cat "$tmp/fails"; echo "0 passed, $(($(wc -l < "$tmp/fails"))) failed"; rm -rf "$tmp"; exit 1; fi
# each A, then the Bs; a crash or an exit says so, a difference prints its own lines
bs=$(tr '\n' ' ' < "$tmp/b")
xargs -P "$jobs" -n 1 sh -c 'f=$1; o="'"$tmp"'/$(echo "$f" | tr / _).out"
	ASAN_OPTIONS=detect_leaks=0 '"$to"' "'"$tmp"'/bail" std after "'"$tmp"'/ref" 1 "$f" '"$bs"' > "$o" 2> "$o.err"; rc=$?
	[ $rc = 0 ] && exit 0
	[ -s "$o" ] && { echo "FAIL $f: a check after it differs"; head -n 6 "$o"; exit 0; }
	echo "FAIL $f: exit $rc: $(tail -n 1 "$o.err")"' sh < "$tmp/a" > "$tmp/out"
# a format of each of the files with too many errors: it gives up, and the check after it is a fresh one's
for f in "$tmp"/storm/*.pmr; do
	echo "$f format" >> "$tmp/a"
	ASAN_OPTIONS=detect_leaks=0 $to "$tmp/bail" std fmt "$f" test/lib/bail/after.pmr > "$tmp/fmt.out" 2> "$tmp/fmt.err"; rc=$?
	if [ $rc != 0 ]; then echo "FAIL $f: exit $rc from its format: $(tail -n 1 "$tmp/fmt.err")"
	elif ! cmp -s "$tmp/fmt.out" "$tmp/ref/test_lib_bail_after.pmr"; then echo "FAIL $f: a check after it differs, after its format"; fi
done >> "$tmp/out"
sed "s|$tmp/storm/|storm/|g" "$tmp/out"
n=$(($(wc -l < "$tmp/a"))); f=$(grep -c '^FAIL .*: \(a check after it differs\|exit \)' "$tmp/out")
rm -rf "$tmp"
echo "$((n - f)) passed, $f failed"
[ "$f" = 0 ]
