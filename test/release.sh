#!/bin/sh
# Release-build checks. run.sh only builds debug, where overflow panics; here every
# test/release/<name>.pmr is built with --release and its stdout must equal <name>.out.
# If test/release/<name>.aborts exists the program must exit nonzero instead (stdout
# still compared), and every nonblank line of <name>.stderr must be in its stderr, and no
# line of <name>.nostderr may be. Extra build flags (--stack-trace) go in <name>.flags.
# No line of <name>.nobin may be in the program's file: code the build must leave out.
# Prints failures, then a last line "N passed, M failed".
cd "$(dirname "$0")/.."
POMAR="${POMAR:-./build/pomar}"   # FLAGS and RUN as in run.sh
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
pass=0; fail=0
tmp=$(mktemp -d)
# <name>.skip as in run.sh: the OSes and runners the test does not run on, and msvc for cl
case "$FLAGS" in
	*windows-*) tos=windows ;; *macos-*) tos=macos ;; *linux-*) tos=linux ;;
	*) case $(uname -s) in Darwin) tos=macos ;; MINGW*|MSYS*|CYGWIN*) tos=windows ;; *) tos=linux ;; esac ;;
esac
skips="$tos"; [ -n "$RUN" ] && skips="$tos|$(basename "${RUN%% *}")"
# and the C compiler, when it is cl: a .skip line "msvc"
case "$FLAGS:$(uname -s)" in *--target*) ;; *:MINGW*|*:MSYS*|*:CYGWIN*) command -v cl >/dev/null 2>&1 && skips="$skips|msvc" ;; esac
# one test: prints its failures, returns 1 on a failure
one() {
	f=$1; name=$(basename "$f" .pmr); d="$tmp/$name"; mkdir "$d"
	exp="test/release/$name.out"
	flags=""; [ -f "test/release/$name.flags" ] && flags=$(cat "test/release/$name.flags")
	if ! $POMAR build "$f" --release --quiet $flags $FLAGS -o "$d/prog" 2> "$d/err"; then
		echo "FAIL $f: does not compile with --release"; sed 's/^/    /' "$d/err" | head -20; return 1
	fi
	$RUN "$d/prog" > "$d/got" 2> "$d/stderr"
	code=$?
	if [ -f "test/release/$name.aborts" ]; then
		if [ $code = 0 ]; then echo "FAIL $f: should abort but exited 0"; return 1; fi
	elif [ $code != 0 ]; then
		echo "FAIL $f: exited with $code"; sed 's/^/    /' "$d/stderr" | head -5; return 1
	fi
	if ! cmp -s "$exp" "$d/got"; then
		echo "FAIL $f: output differs"; diff "$exp" "$d/got" | head -20; return 1
	fi
	bad=0
	if [ -f "test/release/$name.stderr" ]; then
		while IFS= read -r want; do
			case "$want" in *[![:space:]]*) ;; *) continue ;; esac
			if ! grep -qF -- "$want" "$d/stderr"; then
				echo "FAIL $f: stderr lacks: $want"; bad=1
			fi
		done < "test/release/$name.stderr"
	fi
	if [ -f "test/release/$name.nostderr" ]; then
		while IFS= read -r unwanted; do
			case "$unwanted" in *[![:space:]]*) ;; *) continue ;; esac
			if grep -qF -- "$unwanted" "$d/stderr"; then
				echo "FAIL $f: stderr has: $unwanted"; bad=1
			fi
		done < "test/release/$name.nostderr"
	fi
	if [ -f "test/release/$name.nobin" ]; then
		while IFS= read -r unwanted; do
			case "$unwanted" in *[![:space:]]*) ;; *) continue ;; esac
			if grep -aqF -- "$unwanted" "$d/prog"*; then
				echo "FAIL $f: the program holds: $unwanted"; bad=1
			fi
		done < "test/release/$name.nobin"
	fi
	[ $bad = 0 ]
}
mkdir "$tmp/res"
# all at once, each into its own file; then the counts in name order
for f in test/release/*.pmr; do
	[ -f "$f" ] || continue
	name=$(basename "$f" .pmr)
	[ -f "test/release/$name.skip" ] && grep -qxE "$skips" "test/release/$name.skip" && continue
	{ one "$f" > "$tmp/res/$name" 2>&1; echo $? > "$tmp/res/$name.code"; } &
done
wait
for c in "$tmp"/res/*.code; do
	[ -f "$c" ] || continue
	cat "${c%.code}"
	if [ "$(cat "$c")" = 0 ]; then pass=$((pass+1)); else fail=$((fail+1)); fi
done
rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
