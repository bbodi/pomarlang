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
pass=0; fail=0
tmp=$(mktemp -d)
# <name>.skip as in run.sh: the OSes and runners the test does not run on
case "$FLAGS" in
	*windows-*) tos=windows ;; *macos-*) tos=macos ;; *linux-*) tos=linux ;;
	*) case $(uname -s) in Darwin) tos=macos ;; *) tos=linux ;; esac ;;
esac
skips="$tos"; [ -n "$RUN" ] && skips="$tos|$(basename "${RUN%% *}")"
for f in test/release/*.pmr; do
	[ -f "$f" ] || continue
	name=$(basename "$f" .pmr)
	[ -f "test/release/$name.skip" ] && grep -qxE "$skips" "test/release/$name.skip" && continue
	exp="test/release/$name.out"
	flags=""; [ -f "test/release/$name.flags" ] && flags=$(cat "test/release/$name.flags")
	if ! $POMAR build "$f" --release --quiet $flags $FLAGS -o "$tmp/$name" 2> "$tmp/$name.err"; then
		echo "FAIL $f: does not compile with --release"; sed 's/^/    /' "$tmp/$name.err" | head -20; fail=$((fail+1)); continue
	fi
	$RUN "$tmp/$name" > "$tmp/$name.got" 2> "$tmp/$name.stderr"
	code=$?
	if [ -f "test/release/$name.aborts" ]; then
		if [ $code = 0 ]; then echo "FAIL $f: should abort but exited 0"; fail=$((fail+1)); continue; fi
	elif [ $code != 0 ]; then
		echo "FAIL $f: exited with $code"; sed 's/^/    /' "$tmp/$name.stderr" | head -5; fail=$((fail+1)); continue
	fi
	if ! cmp -s "$exp" "$tmp/$name.got"; then
		echo "FAIL $f: output differs"; diff "$exp" "$tmp/$name.got" | head -20; fail=$((fail+1)); continue
	fi
	bad=0
	if [ -f "test/release/$name.stderr" ]; then
		while IFS= read -r want; do
			case "$want" in *[![:space:]]*) ;; *) continue ;; esac
			if ! grep -qF -- "$want" "$tmp/$name.stderr"; then
				echo "FAIL $f: stderr lacks: $want"; bad=1
			fi
		done < "test/release/$name.stderr"
	fi
	if [ -f "test/release/$name.nostderr" ]; then
		while IFS= read -r unwanted; do
			case "$unwanted" in *[![:space:]]*) ;; *) continue ;; esac
			if grep -qF -- "$unwanted" "$tmp/$name.stderr"; then
				echo "FAIL $f: stderr has: $unwanted"; bad=1
			fi
		done < "test/release/$name.nostderr"
	fi
	if [ -f "test/release/$name.nobin" ]; then
		while IFS= read -r unwanted; do
			case "$unwanted" in *[![:space:]]*) ;; *) continue ;; esac
			if grep -aqF -- "$unwanted" "$tmp/$name"*; then
				echo "FAIL $f: the program holds: $unwanted"; bad=1
			fi
		done < "test/release/$name.nobin"
	fi
	if [ $bad = 1 ]; then fail=$((fail+1)); continue; fi
	pass=$((pass+1))
done
rm -rf "$tmp"
echo "$pass passed, $fail failed"
[ $fail = 0 ]
