#!/bin/sh
# Runs one test: sh test/one.sh KIND PATH. Prints what went wrong, then a last line
# "@@ pass|fail|skip PATH". run.sh and quick.sh both run their tests through here.
#   ok FILE      test/ok/FILE.pmr builds, runs and prints its .out (see run.sh for .aborts, .skip)
#   err FILE     the file fails to compile with every "// error: text" it lists, and none of its "// no error: text"; "// error once: text" must show exactly once (.skip as for ok)
#   fmt FILE     pomar fmt formats the file to a fixed point
#   fmtin FILE   pomar fmt formats x.input to x.pmr
#   project DIR  pomar build DIR runs and prints DIR/expected.out (DIR/skip as .skip for ok)
# POMAR, FLAGS and RUN as in run.sh.
cd "$(dirname "$0")/.."
unset POMAR_MEMREPORT   # golden output uses the fixture's build default
POMAR="${POMAR:-./build/pomar}"
export POMAR_SHORT_NAMES="${POMAR_SHORT_NAMES-off}"   # the tests keep their f(a, b)
kind=$1; f=$2
tmp=$(mktemp -d)
case "$FLAGS" in
	*windows-*) tos=windows ;; *macos-*) tos=macos ;; *linux-*) tos=linux ;; *android-*) tos=android ;;
	*) case $(uname -s) in Darwin) tos=macos ;; MINGW*|MSYS*|CYGWIN*) tos=windows ;; *) tos=linux ;; esac ;;
esac
skips="$tos"; [ -n "$RUN" ] && skips="$tos|$(basename "${RUN%% *}")"

# each returns 0 pass, 1 fail, 2 skip
t_ok() {
	name=$(basename "$f" .pmr)
	if [ -f "test/ok/$name.skip" ] && grep -qxE "$skips" "test/ok/$name.skip"; then return 2; fi
	exp="test/ok/$name.out"
	[ -f "test/ok/$name.$tos.out" ] && exp="test/ok/$name.$tos.out"
	flags=""; [ -f "test/ok/$name.flags" ] && flags=$(cat "test/ok/$name.flags")
	if ! $POMAR build "$f" --quiet $flags $FLAGS -o "$tmp/$name" 2> "$tmp/build.err"; then
		echo "FAIL $f: does not compile"; sed 's/^/    /' "$tmp/build.err" | head -20; return 1
	fi
	if [ ! -f "test/ok/$name.aborts" ]; then
		if ! $RUN "$tmp/$name" > "$tmp/got" 2>&1; then
			echo "FAIL $f: exited nonzero"; head -20 "$tmp/got"; return 1
		fi
		if [ -f "$exp" ] && ! cmp -s "$exp" "$tmp/got"; then
			echo "FAIL $f: output differs"; diff "$exp" "$tmp/got" | head -20; return 1
		fi
		return 0
	fi
	$RUN "$tmp/$name" > "$tmp/got" 2> "$tmp/stderr"
	if [ $? = 0 ]; then echo "FAIL $f: should abort but exited 0"; return 1; fi
	if [ -f "$exp" ] && ! cmp -s "$exp" "$tmp/got"; then
		echo "FAIL $f: stdout differs"; diff "$exp" "$tmp/got" | head -20; return 1
	fi
	bad=0
	if [ -f "test/ok/$name.stderr" ]; then
		while IFS= read -r want; do
			case "$want" in *[![:space:]]*) ;; *) continue ;; esac
			if ! grep -qF -- "$want" "$tmp/stderr"; then
				echo "FAIL $f: stderr lacks: $want"; sed 's/^/    /' "$tmp/stderr" | head -5; bad=1
			fi
		done < "test/ok/$name.stderr"
	fi
	return $bad
}

t_err() {
	name=$(basename "$f" .pmr)
	if [ -f "test/err/$name.skip" ] && grep -qxE "$skips" "test/err/$name.skip"; then return 2; fi
	if $POMAR check "$f" --quiet 2> "$tmp/err.txt"; then echo "FAIL $f: compiled but should not"; return 1; fi
	bad=0
	grep -o '// error: .*' "$f" | sed 's|// error: ||' > "$tmp/want.txt"
	while IFS= read -r want; do
		if ! grep -qF -- "$want" "$tmp/err.txt"; then echo "FAIL $f: missing error: $want"; sed 's/^/    /' "$tmp/err.txt" | head -10; bad=1; fi
	done < "$tmp/want.txt"
	grep -o '// error once: .*' "$f" | sed 's|// error once: ||' > "$tmp/once.txt"
	while IFS= read -r once; do
		if [ "$(grep -cF -- "$once" "$tmp/err.txt")" != 1 ]; then echo "FAIL $f: not exactly once: $once"; sed 's/^/    /' "$tmp/err.txt" | head -10; bad=1; fi
	done < "$tmp/once.txt"
	# "// no error: text" lists a follow-on error the file must not get
	grep -o '// no error: .*' "$f" | sed 's|// no error: ||' > "$tmp/not.txt"
	while IFS= read -r not; do
		if grep -qF -- "$not" "$tmp/err.txt"; then echo "FAIL $f: unwanted error: $not"; sed 's/^/    /' "$tmp/err.txt" | head -10; bad=1; fi
	done < "$tmp/not.txt"
	return $bad
}

t_fmt() {
	if ! $POMAR fmt --stdin < "$f" > "$tmp/fmt1.pmr" 2> "$tmp/fmt.err"; then echo "FAIL pomar fmt $f"; cat "$tmp/fmt.err"; return 1; fi
	if ! $POMAR fmt --stdin < "$tmp/fmt1.pmr" | cmp -s - "$tmp/fmt1.pmr"; then echo "FAIL pomar fmt $f: a second run changes it"; return 1; fi
}

t_fmtin() {
	if $POMAR fmt --stdin < "$f" 2> "$tmp/fmt.err" | cmp -s - "${f%.input}.pmr"; then return 0; fi
	echo "FAIL pomar fmt $f"; cat "$tmp/fmt.err"; $POMAR fmt --stdin < "$f" 2>/dev/null | diff "${f%.input}.pmr" - | head -20; return 1
}

t_project() {
	if [ -f "$f/skip" ] && grep -qxE "$skips" "$f/skip"; then return 2; fi
	exp="$f/expected.out"
	[ -f "$f/expected.$tos.out" ] && exp="$f/expected.$tos.out"
	if $POMAR build "$f" --quiet $FLAGS -o "$tmp/project" 2> "$tmp/project.err" && $RUN "$tmp/project" | cmp -s - "$exp"; then return 0; fi
	echo "FAIL $f"; cat "$tmp/project.err"; return 1
}

case "$kind" in
	ok|err|fmt|fmtin|project) ;;
	*) echo "usage: sh test/one.sh ok|err|fmt|fmtin|project PATH" >&2; exit 2 ;;
esac
# all of the output in one write, so parallel runs do not mix their lines
t_$kind "$f" > "$tmp/out" 2>&1
case $? in 0) st=pass ;; 2) st=skip ;; *) st=fail ;; esac
echo "@@ $st $f" >> "$tmp/out"
cat "$tmp/out"
rm -rf "$tmp"
[ $st != fail ]
